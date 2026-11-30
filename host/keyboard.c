#include <signal.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include "host.h"

enum { XKB_KEYCODE_OFFSET = 8 };  // xkb keycodes are evdev scancodes + 8

// Scancode 0 stops the repeat.
static void repeat_arm(Host *host, uint32_t scancode) {
    Keyboard *keyboard = &host->keyboard;
    keyboard->repeat_scancode = scancode;
    struct itimerspec timing = {};
    if (scancode && keyboard->repeat_rate > 0) {
        uint64_t interval = 1000000000 / keyboard->repeat_rate;
        uint64_t delay = keyboard->repeat_delay > 0 ? keyboard->repeat_delay * 1000000ull : interval;
        timing = (struct itimerspec){.it_value = from_nanoseconds(delay), .it_interval = from_nanoseconds(interval)};
    }
    timerfd_settime(host->repeat_timer, 0, &timing, nullptr);
}

static void keyboard_keymap(void *data, struct wl_keyboard *, uint32_t format, int32_t file, uint32_t size) {
    Keyboard *keyboard = &((Host *)data)->keyboard;
    char *text = format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 ? mmap(nullptr, size, PROT_READ, MAP_PRIVATE, file, 0) : MAP_FAILED;
    close(file);
    if (text == MAP_FAILED)
        return;
    struct xkb_keymap *keymap = xkb_keymap_new_from_string(keyboard->context, text, XKB_KEYMAP_FORMAT_TEXT_V1,
                                                           XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(text, size);
    if (!keymap)
        return;
    xkb_state_unref(keyboard->state);
    xkb_keymap_unref(keyboard->keymap);
    keyboard->keymap = keymap;
    keyboard->state = xkb_state_new(keymap);
}

// Keys held on enter are ignored: they were pressed for another window. Its serial lets a copy happen before any key.
static void keyboard_enter(void *data, struct wl_keyboard *, uint32_t serial, struct wl_surface *, struct wl_array *) {
    ((Host *)data)->input_serial = serial;
}

// Releases every held key, since their releases go to the window that has focus now. A popup that
// asked to closes; a leave from a surface the host replaced arrives as 0 and closes nothing.
static void keyboard_leave(void *data, struct wl_keyboard *, uint32_t, struct wl_surface *surface) {
    Host *host = data;
    for (int scancode = 0; scancode < KEY_CAPACITY; scancode++) {
        transition_set(&host->incoming->key_transitions[scancode], false);
        host->keyboard.reserved[scancode] = false;
    }
    repeat_arm(host, 0);
    if (host->window.close_on_leave && surface == host->window.surface)
        host->incoming->closed = 1;
}

// Inside an input section, for a new program: no key it did not press repeats, and every held key's
// release goes to it.
void keyboard_restart(Host *host) {
    memset(host->keyboard.reserved, 0, sizeof host->keyboard.reserved);
    repeat_arm(host, 0);
}

// The keys the contract keeps for the host, under Ctrl: =, + and - zoom, 0 zooms back, and Shift+Q
// ends the guest, sends SIGTERM to a program that never drew, or at the prompt closes the window.
// True when scancode was one of them, which then ran.
static bool reserved_key_run(Host *host, uint32_t scancode) {
    struct xkb_state *state = host->keyboard.state;
    if (xkb_state_mod_name_is_active(state, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) <= 0)
        return false;
    bool shift = xkb_state_mod_name_is_active(state, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0;
    switch (xkb_state_key_get_one_sym(state, scancode + XKB_KEYCODE_OFFSET)) {
    case XKB_KEY_equal:
    case XKB_KEY_plus:
        settings_zoom(host, 1);
        return true;
    case XKB_KEY_minus:
        settings_zoom(host, -1);
        return true;
    case XKB_KEY_0:
        settings_zoom_reset(host);
        return true;
    case XKB_KEY_Q:
    case XKB_KEY_q:
        if (!shift)
            return false;
        if (host->prompt.shown)
            host->prompt.closing = true;
        else if (host->program_id > 0 && !host->window.placed)  // never committed, so it reads no end_sequence
            kill(host->program_id, SIGTERM);
        else
            host->incoming->end_sequence++;
        return true;
    default:
        return false;
    }
}

static void keyboard_key(void *data, struct wl_keyboard *, uint32_t serial, uint32_t, uint32_t scancode, uint32_t state) {
    Host *host = data;
    Keyboard *keyboard = &host->keyboard;
    bool pressed = state == WL_KEYBOARD_KEY_STATE_PRESSED;
    host->input_serial = serial;
    if (scancode < KEY_CAPACITY && pressed && keyboard->state && reserved_key_run(host, scancode)) {
        keyboard->reserved[scancode] = true;
        return;
    }
    if (scancode < KEY_CAPACITY && !pressed && keyboard->reserved[scancode]) {
        keyboard->reserved[scancode] = false;
        return;
    }
    if (scancode < KEY_CAPACITY)
        transition_set(&host->incoming->key_transitions[scancode], pressed);
    if (!keyboard->state)
        return;
    if (!pressed) {
        if (scancode == keyboard->repeat_scancode)
            repeat_arm(host, 0);
        return;
    }
    uint32_t codepoint = xkb_state_key_get_utf32(keyboard->state, scancode + XKB_KEYCODE_OFFSET);
    if (!codepoint)
        return;
    text_append(host, codepoint);
    if (xkb_keymap_key_repeats(keyboard->keymap, scancode + XKB_KEYCODE_OFFSET))
        repeat_arm(host, scancode);
}

static void keyboard_modifiers(void *data, struct wl_keyboard *, uint32_t, uint32_t depressed, uint32_t latched,
                               uint32_t locked, uint32_t group) {
    Keyboard *keyboard = &((Host *)data)->keyboard;
    if (keyboard->state)
        xkb_state_update_mask(keyboard->state, depressed, latched, locked, 0, 0, group);
}

static void keyboard_repeat_info(void *data, struct wl_keyboard *, int32_t rate, int32_t delay) {
    Keyboard *keyboard = &((Host *)data)->keyboard;
    keyboard->repeat_rate = rate;
    keyboard->repeat_delay = delay;
}

static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = keyboard_keymap,
    .enter = keyboard_enter,
    .leave = keyboard_leave,
    .key = keyboard_key,
    .modifiers = keyboard_modifiers,
    .repeat_info = keyboard_repeat_info,
};

void keyboard_attach(Host *host) {
    Keyboard *keyboard = &host->keyboard;
    keyboard->context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    keyboard->keyboard = wl_seat_get_keyboard(host->globals.seat);
    wl_keyboard_add_listener(keyboard->keyboard, &keyboard_listener, host);
}

// Leaves the repeat timer armed: a late tick finds no repeat_scancode and types nothing.
void keyboard_detach(Host *host) {
    Keyboard *keyboard = &host->keyboard;
    if (keyboard->keyboard)
        wl_keyboard_release(keyboard->keyboard);
    xkb_state_unref(keyboard->state);
    xkb_keymap_unref(keyboard->keymap);
    xkb_context_unref(keyboard->context);
    *keyboard = (Keyboard){};
}

// The repeat timer fired: the held key types its text again, under the modifiers held now.
void keyboard_repeat(Host *host) {
    Keyboard *keyboard = &host->keyboard;
    if (!keyboard->repeat_scancode || !keyboard->state)
        return;
    uint32_t codepoint = xkb_state_key_get_utf32(keyboard->state, keyboard->repeat_scancode + XKB_KEYCODE_OFFSET);
    if (codepoint)
        text_append(host, codepoint);
}

// Runs inside an input section.
void text_append(Host *host, uint32_t codepoint) {
    sc2_screen *incoming = host->incoming;
    incoming->text[incoming->text_write_index % SC2_TEXT_CAPACITY] = codepoint;
    incoming->text_write_index++;
}
