// ~/.config/sc2/sc2.conf, read through libforms and read again when it or a file it takes from
// changes. examples/sc2.conf lists every value.
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <unistd.h>

#include "forms.h"
#include "host.h"

enum { FONT_SIZE_LOWEST = 6, FONT_SIZE_HIGHEST = 200, ZOOM_STEP = 2 };  // pixels of cell height at scale 1

static const char config_path[] = "~/.config/sc2/sc2.conf";

// What sc2 uses for anything sc2.conf leaves out.
static const Settings defaults = {
    .font = {.kind = FONT_BUILT_IN},
    .font_size = 20,
    .palette = {  // base16 gruvbox dark, as oranger's built-in scheme
        0x282828ff, 0x3c3836ff, 0x504945ff, 0x665c54ff, 0x928374ff, 0xebdbb2ff, 0xfbf1c7ff, 0xf9f5d7ff,
        0xcc241dff, 0xd65d0eff, 0xd79921ff, 0x98971aff, 0x689d6aff, 0x458588ff, 0xb16286ff, 0x9d0006ff,
    },
    .window_columns = 80,
    .window_rows = 24,
    .wheel_rows = 3,
    .cursor_theme = "",
    .cursor_size = 24,
};

static const forms_value *form_find(const forms_file *file, const char *kind) {
    const forms_value *all = forms_all(file);
    for (uint32_t index = 0; index < all->length; index++)
        if (strcmp(forms_kind(&all->items[index]), kind) == 0)
            return &all->items[index];
    return nullptr;
}

// 0 when form lacks :key, or it is a list.
static const char *field_text(forms_file *file, const forms_value *form, const char *key) {
    const forms_value *value = form ? forms_field(file, form, key) : nullptr;
    if (value && value->type == FORMS_LIST) {
        fprintf(stderr, "sc2: sc2.conf: :%s takes a symbol or text\n", key);
        return nullptr;
    }
    return value ? value->text : nullptr;
}

// true when form has :key as a full or ~/ path that fits, now in path.
static bool path_take(forms_file *file, const forms_value *form, const char *key, char *path, size_t size) {
    const char *text = field_text(file, form, key);
    char expanded[PATH_MAX];
    if (!text)
        return false;
    if (!forms_path(text, expanded, sizeof expanded) || strlen(expanded) >= size) {
        fprintf(stderr, "sc2: sc2.conf: :%s takes a full path or ~/, under %zu bytes\n", key, size);
        return false;
    }
    memcpy(path, expanded, strlen(expanded) + 1);
    return true;
}

static int64_t number_read(forms_file *file, const forms_value *form, const char *key,
                           int64_t low, int64_t high, int64_t fallback) {
    const forms_value *value = form ? forms_field(file, form, key) : nullptr;
    int64_t number = fallback;
    if (value && !forms_integer(value, low, high, &number))
        fprintf(stderr, "sc2: sc2.conf: :%s takes a whole number from %ld to %ld; using %ld\n",
                key, low, high, fallback);
    return number;
}

static bool font_usable(const FontSource *source, uint32_t size) {
    Font font = {};
    bool loaded = font_load(&font, source, size, 120);
    font_close(&font);
    return loaded;
}

// A font file that will not load keeps the font before it, which at start is the built-in one.
static void font_take(Config *config, Settings *settings) {
    const FontSource *previous = &config->settings.font;
    bool changed = !config->read_once || !font_source_same(&settings->font, previous);
    if (settings->font.kind == FONT_FILE && changed && !font_usable(&settings->font, settings->font_size)) {
        if (previous->kind == FONT_FILE)
            fprintf(stderr, "sc2: %s is not a usable font; keeping %s\n", settings->font.path, previous->path);
        else
            fprintf(stderr, "sc2: no usable font at %s, so the built-in Go Mono; set :font in %s\n",
                    settings->font.path, config_path);
        settings->font = *previous;
    } else if (settings->font.kind == FONT_BUILT_IN && changed) {
        fprintf(stderr, "sc2: no :font, so the built-in Go Mono; set :font in %s\n", config_path);
    }
}

// On the file's folder, so an editor that replaces the file is seen too.
static void watch_add(Config *config, const char *path) {
    const char *slash = strrchr(path, '/');
    char folder[PATH_MAX];
    if (config->notify < 0 || !slash || config->watch_count == WATCH_CAPACITY
        || strlen(slash + 1) >= sizeof config->names[0])
        return;
    snprintf(folder, sizeof folder, "%.*s", slash == path ? 1 : (int)(slash - path), path);
    int watch = inotify_add_watch(config->notify, folder,
                                  IN_CLOSE_WRITE | IN_MOVED_TO | IN_MOVED_FROM | IN_CREATE | IN_DELETE);
    if (watch < 0)
        return;
    config->watches[config->watch_count] = watch;
    strcpy(config->names[config->watch_count++], slash + 1);
}

static void watches_set(Config *config, const forms_file *file, const char *theme) {
    if (config->notify >= 0)
        close(config->notify);
    config->notify = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    config->watch_count = 0;
    for (uint32_t index = 0; forms_source(file, index); index++)
        watch_add(config, forms_source(file, index));
    if (theme)
        watch_add(config, theme);
}

// Out of any input section: it reads files, and loads a new font once to prove it.
static void config_read(Host *host) {
    Config *config = &host->config;
    Settings settings = defaults;
    char path[PATH_MAX], theme[PATH_MAX];
    forms_file *file = forms_path(config_path, path, sizeof path) ? forms_read(path) : nullptr;
    if (!file) {
        font_take(config, &settings);
        config->settings = settings;
        config->read_once = true;
        return;
    }
    const forms_value *look = form_find(file, "look"), *window = form_find(file, "window"),
                      *mouse = form_find(file, "mouse");
    const char *cursor_theme = field_text(file, mouse, "cursor-theme");
    bool themed = path_take(file, look, "theme", theme, sizeof theme);
    if (path_take(file, look, "font", settings.font.path, sizeof settings.font.path))
        settings.font.kind = FONT_FILE;
    settings.font_size = number_read(file, look, "cells", FONT_SIZE_LOWEST, FONT_SIZE_HIGHEST, defaults.font_size);
    settings.window_columns = number_read(file, window, "columns", 1, 1000, defaults.window_columns);
    settings.window_rows = number_read(file, window, "rows", 1, 1000, defaults.window_rows);
    settings.wheel_rows = number_read(file, mouse, "wheel-rows", 1, 100, defaults.wheel_rows);
    settings.cursor_size = number_read(file, mouse, "cursor-size", 8, 256, defaults.cursor_size);
    if (cursor_theme)
        snprintf(settings.cursor_theme, sizeof settings.cursor_theme, "%s", cursor_theme);
    if (themed && access(theme, F_OK) == 0 && !scheme_read(theme, settings.palette))
        fprintf(stderr, "sc2: %s is not a readable base16 scheme; using the built-in colors\n", theme);
    if (forms_problem(file))
        fprintf(stderr, "sc2: %s\n", forms_problem(file));
    watches_set(config, file, themed ? theme : nullptr);
    forms_close(file);

    font_take(config, &settings);
    config->settings = settings;
    config->read_once = true;
}

static int32_t zoomed_size(const Host *host, int32_t steps) {
    return (int32_t)host->config.settings.font_size + steps * ZOOM_STEP;
}

// Runs at start, and before each draw inside an input section. A font or palette change shows on that draw.
void settings_update(Host *host) {
    host->settings = host->config.settings;
    host->settings.font_size = (uint32_t)zoomed_size(host, host->zoom_steps);
    memcpy(host->incoming->host_palette, host->settings.palette, sizeof host->settings.palette);
    host->incoming->host_font_kind = host->settings.font.kind == FONT_BUILT_IN ? SC2_FONT_BUILT_IN : SC2_FONT_FILE;
    memcpy(host->incoming->host_font_path, host->settings.font.path, sizeof host->settings.font.path);
}

void settings_open(Host *host) {
    host->config.notify = -1;
    host->config.settings = defaults;
    config_read(host);
    settings_update(host);
}

void settings_close(Host *host) {
    if (host->config.notify >= 0)
        close(host->config.notify);
}

static bool watched(const Config *config, const struct inotify_event *event) {
    if (event->mask & IN_Q_OVERFLOW)
        return true;
    for (uint32_t index = 0; index < config->watch_count; index++)
        if (config->watches[index] == event->wd && event->len && strcmp(config->names[index], event->name) == 0)
            return true;
    return false;
}

// Out of any input section, once notify is readable.
void settings_reload(Host *host) {
    alignas(struct inotify_event) char events[4096];
    bool changed = false;
    ssize_t length;
    while ((length = read(host->config.notify, events, sizeof events)) > 0)
        for (char *at = events; at < events + length;) {
            const struct inotify_event *event = (const struct inotify_event *)at;
            changed |= watched(&host->config, event);
            at += sizeof *event + event->len;
        }
    if (!changed)
        return;
    config_read(host);
    int32_t size = zoomed_size(host, host->zoom_steps);
    if (size < FONT_SIZE_LOWEST || size > FONT_SIZE_HIGHEST)
        host->zoom_steps = 0;
    input_begin(host);
    settings_update(host);
    input_end(host);
}

// Inside an input section: one step bigger or smaller, held between the lowest and highest size.
void settings_zoom(Host *host, int32_t steps) {
    int32_t size = zoomed_size(host, host->zoom_steps + steps);
    if (size < FONT_SIZE_LOWEST || size > FONT_SIZE_HIGHEST)
        return;
    host->zoom_steps += steps;
    settings_update(host);
}

// Inside an input section: back to the configured size.
void settings_zoom_reset(Host *host) {
    host->zoom_steps = 0;
    settings_update(host);
}
