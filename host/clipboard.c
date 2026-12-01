#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "viewporter.h"

#include "host.h"
#include "uri_list.h"

enum { DRAG_DISTANCE = 4 };  // eighths a left press moves before it drags
static const char uri_list_type[] = "text/uri-list";

typedef struct {
    const char *mime_type;
    uint8_t     data;  // SC2_DATA_ bit
} DataType;

// A drop takes the first row its offer has. A paste takes the first row with the requested bit.
static const DataType data_types[] = {
    {"text/uri-list",            SC2_DATA_URI_LIST},
    {"image/png",                SC2_DATA_PNG},
    {"image/jpeg",               SC2_DATA_JPEG},
    {"image/webp",               SC2_DATA_WEBP},
    {"image/avif",               SC2_DATA_AVIF},
    {"text/plain;charset=utf-8", SC2_DATA_TEXT},
    {"text/plain",               SC2_DATA_TEXT},
    {"UTF8_STRING",              SC2_DATA_TEXT},
    {"text/html",                SC2_DATA_HTML},
};

enum { DATA_TYPE_COUNT = sizeof data_types / sizeof *data_types, DATA_ANY = UINT8_MAX };
static_assert(DATA_TYPE_COUNT <= 16, "an offer's types are one uint16_t, a bit per row");

// Folds an offer's rows into SC2_DATA_ bits.
static uint8_t data_bits(uint16_t types) {
    uint8_t bits = 0;
    for (int row = 0; row < DATA_TYPE_COUNT; row++)
        if (types & 1u << row)
            bits |= data_types[row].data;
    return bits;
}

// The first row the offer has with one of the wanted SC2_DATA_ bits, or -1.
static int data_type_find(uint16_t types, uint8_t wanted) {
    for (int row = 0; row < DATA_TYPE_COUNT; row++)
        if (types & 1u << row && data_types[row].data & wanted)
            return row;
    return -1;
}

static void receive_close(Receive *receive, bool arrived) {
    if (receive->pipe >= 0)
        close(receive->pipe);
    if (receive->dropped) {
        if (arrived && wl_data_offer_get_version(receive->dropped) >= 3)
            wl_data_offer_finish(receive->dropped);
        wl_data_offer_destroy(receive->dropped);
    }
    *receive = (Receive){};
}

// Every request and every drop gets one answer: the bytes, or none when the read failed. A dropped
// uri-list of local files arrives as their paths.
static void receive_end(Host *host, bool arrived) {
    Clipboard *clipboard = &host->clipboard;
    Receive *receive = &clipboard->receive;
    sc2_screen *incoming = host->incoming;
    uint32_t length = arrived ? receive->length : 0;
    uint8_t data = receive->data;
    size_t paths_length;
    if (receive->source == SC2_PASTE_DROP && data == SC2_DATA_URI_LIST && length
        && uri_list_decode(clipboard->received, length, incoming->paste, &paths_length)) {
        length = (uint32_t)paths_length;
        data = SC2_DATA_PATHS;
    } else if (length) {
        memcpy(incoming->paste, clipboard->received, length);
    }
    incoming->paste_length = length;
    incoming->paste_data = data;
    incoming->paste_source = receive->source;
    if (receive->source == SC2_PASTE_DROP) {
        incoming->drop_column = receive->drop_column;
        incoming->drop_row = receive->drop_row;
        incoming->drop_node = receive->drop_node;
        incoming->drop_action = receive->drop_action;
    }
    incoming->paste_sequence++;
    receive_close(receive, arrived);
}

// Reads one row of offer into received. A read still running is answered empty first.
static void receive_start(Host *host, Receive request, struct wl_data_offer *offer, int row) {
    Receive *receive = &host->clipboard.receive;
    if (receive->active)
        receive_end(host, false);
    *receive = request;
    receive->active = true;
    receive->pipe = -1;
    int pipe_ends[2];
    if (row < 0 || pipe2(pipe_ends, O_CLOEXEC | O_NONBLOCK) < 0) {
        receive_end(host, false);
        return;
    }
    wl_data_offer_receive(offer, data_types[row].mime_type, pipe_ends[1]);
    close(pipe_ends[1]);
    receive->pipe = pipe_ends[0];
}

// received holds one byte past SC2_PASTE_CAPACITY, so a paste too large to keep shows up.
static void receive_read(Host *host) {
    Clipboard *clipboard = &host->clipboard;
    Receive *receive = &clipboard->receive;
    ssize_t count = -1;
    while (receive->length <= SC2_PASTE_CAPACITY
           && (count = read(receive->pipe, clipboard->received + receive->length,
                            SC2_PASTE_CAPACITY + 1 - receive->length)) > 0)
        receive->length += count;
    if (receive->length > SC2_PASTE_CAPACITY)
        receive_end(host, false);
    else if (count == 0)
        receive_end(host, true);
    else if (errno != EAGAIN)
        receive_end(host, false);
}

static void paste_start(Host *host, uint8_t wanted) {
    Clipboard *clipboard = &host->clipboard;
    Receive request = {.data = wanted, .source = SC2_PASTE_CLIPBOARD};
    receive_start(host, request, clipboard->selection, data_type_find(clipboard->selection_types, wanted));
}

static void send_close(Clipboard *clipboard, uint32_t index) {
    close(clipboard->sends[index].pipe);
    clipboard->sends[index] = clipboard->sends[--clipboard->send_count];
}

// Cuts off every send of bytes, which are about to change.
static void sends_close(Clipboard *clipboard, const uint8_t *bytes) {
    for (uint32_t index = 0; index < clipboard->send_count;)
        if (clipboard->sends[index].bytes == bytes)
            send_close(clipboard, index);
        else
            index++;
}

// Writes what each pipe takes now.
static void sends_write(Clipboard *clipboard) {
    for (uint32_t index = 0; index < clipboard->send_count;) {
        Send *send = &clipboard->sends[index];
        ssize_t count = -1;
        while (send->length < send->total
               && (count = write(send->pipe, send->bytes + send->length, send->total - send->length)) > 0)
            send->length += count;
        bool waiting = send->length < send->total && count < 0 && errno == EAGAIN;
        if (waiting)
            index++;
        else
            send_close(clipboard, index);
    }
}

static void send_add(Clipboard *clipboard, int32_t pipe, const uint8_t *bytes, uint32_t total) {
    if (clipboard->send_count == SEND_CAPACITY) {
        close(pipe);
        return;
    }
    fcntl(pipe, F_SETFL, O_NONBLOCK);
    clipboard->sends[clipboard->send_count++] = (Send){.bytes = bytes, .total = total, .pipe = pipe};
}

static void source_send(void *data, struct wl_data_source *, const char *, int32_t pipe) {
    Clipboard *clipboard = &((Host *)data)->clipboard;
    send_add(clipboard, pipe, clipboard->offered, clipboard->copy_length);
}

// Another client took the clipboard.
static void source_cancelled(void *data, struct wl_data_source *source) {
    wl_data_source_destroy(source);
    ((Host *)data)->clipboard.source = nullptr;
}

static void source_target(void *, struct wl_data_source *, const char *) {}
static void source_drop_performed(void *, struct wl_data_source *) {}
static void source_finished(void *, struct wl_data_source *) {}
static void source_action(void *, struct wl_data_source *, uint32_t) {}

static const struct wl_data_source_listener source_listener = {
    .target = source_target,
    .send = source_send,
    .cancelled = source_cancelled,
    .dnd_drop_performed = source_drop_performed,
    .dnd_finished = source_finished,
    .action = source_action,
};

// Takes the program's copy from one whole commit into offered. Sends still running are cut off
// first, since their bytes are about to be gone. False when no whole commit could be read.
static bool copy_take(Host *host, uint8_t *copy_data) {
    Clipboard *clipboard = &host->clipboard;
    const sc2_screen *committed = host->committed;
    sends_close(clipboard, clipboard->offered);
    CommitRead read = commit_read_begin(host);
    do {
        *copy_data = committed->copy_data;
        clipboard->copy_length = committed->copy_length < SC2_COPY_CAPACITY ? committed->copy_length : SC2_COPY_CAPACITY;
        memcpy(clipboard->offered, committed->copy, clipboard->copy_length);
    } while (commit_read_retry(host, &read));
    return read.whole;
}

// copy_data 0 empties the clipboard.
static void copy_offer(Host *host, uint8_t copy_data) {
    Clipboard *clipboard = &host->clipboard;
    struct wl_data_source *source = nullptr;
    if (copy_data) {
        source = wl_data_device_manager_create_data_source(host->globals.data_device_manager);
        wl_data_source_add_listener(source, &source_listener, host);
        for (int row = 0; row < DATA_TYPE_COUNT; row++)
            if (data_types[row].data & copy_data)
                wl_data_source_offer(source, data_types[row].mime_type);
    }
    wl_data_device_set_selection(clipboard->data_device, source, host->input_serial);
    if (clipboard->source)
        wl_data_source_destroy(clipboard->source);
    clipboard->source = source;
}

static void offer_type(void *data, struct wl_data_offer *, const char *mime_type) {
    Clipboard *clipboard = &((Host *)data)->clipboard;
    for (int row = 0; row < DATA_TYPE_COUNT; row++)
        if (strcmp(mime_type, data_types[row].mime_type) == 0)
            clipboard->newest_types |= 1u << row;
}

static uint32_t wayland_action(uint8_t action) {
    if (action == SC2_ACTION_COPY)
        return WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
    if (action == SC2_ACTION_MOVE)
        return WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE;
    return WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
}

static void offer_source_actions(void *, struct wl_data_offer *, uint32_t) {}

// Only a drag's offer is told an action.
static void offer_action(void *data, struct wl_data_offer *offer, uint32_t action) {
    Clipboard *clipboard = &((Host *)data)->clipboard;
    if (offer != clipboard->drag)
        return;
    clipboard->drag_action = action == WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE ? SC2_ACTION_MOVE
                           : action == WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY ? SC2_ACTION_COPY
                           : SC2_ACTION_NONE;
}

static const struct wl_data_offer_listener offer_listener = {
    .offer = offer_type,
    .source_actions = offer_source_actions,
    .action = offer_action,
};

// An offer's types arrive right after it is announced, before the enter or selection that uses it.
static void device_data_offer(void *data, struct wl_data_device *, struct wl_data_offer *offer) {
    Host *host = data;
    host->clipboard.newest_types = 0;
    wl_data_offer_add_listener(offer, &offer_listener, host);
}

static void device_selection(void *data, struct wl_data_device *, struct wl_data_offer *offer) {
    Host *host = data;
    Clipboard *clipboard = &host->clipboard;
    if (clipboard->selection)
        wl_data_offer_destroy(clipboard->selection);
    clipboard->selection = offer;
    clipboard->selection_types = offer ? clipboard->newest_types : 0;
    host->incoming->paste_offered = data_bits(clipboard->selection_types);
}

// incoming's drag fields from the drag over the window, if any.
static void drag_over_show(Host *host) {
    const Clipboard *clipboard = &host->clipboard;
    sc2_screen *incoming = host->incoming;
    bool over = clipboard->drag != nullptr;
    incoming->dragged_over = over;
    incoming->drag_offered = over ? data_bits(clipboard->drag_types) : 0;
    incoming->drag_column = clipboard->drag_column;
    incoming->drag_row = clipboard->drag_row;
    incoming->drag_node = over ? node_at(host->placements, clipboard->drag_column, clipboard->drag_row) : SC2_MOUSE_OUTSIDE;
    incoming->drag_running = clipboard->drag_source != nullptr;
}

static void drag_move(Host *host, wl_fixed_t x, wl_fixed_t y) {
    Clipboard *clipboard = &host->clipboard;
    clipboard->drag_column = fixed_to_eighths(x, host->font.cell_width, host->font.scale);
    clipboard->drag_row = fixed_to_eighths(y, host->font.cell_height, host->font.scale);
    drag_over_show(host);
}

static void drag_discard(Host *host) {
    Clipboard *clipboard = &host->clipboard;
    if (clipboard->drag)
        wl_data_offer_destroy(clipboard->drag);
    clipboard->drag = nullptr;
    drag_over_show(host);
}

// The drag over the window is taken as the program's drop_preference says, copy or move, the
// compositor choosing between them by its keys. A drag the program refuses, or of nothing we
// know, never drops here.
static void drag_accept(Host *host) {
    Clipboard *clipboard = &host->clipboard;
    struct wl_data_offer *offer = clipboard->drag;
    if (!offer)
        return;
    int row = data_type_find(clipboard->drag_types, DATA_ANY);
    bool taken = row >= 0 && clipboard->drop_preference != SC2_ACTION_NONE;
    wl_data_offer_accept(offer, clipboard->drag_serial, taken ? data_types[row].mime_type : nullptr);
    if (wl_data_offer_get_version(offer) < 3)
        return;
    uint32_t both = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY | WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE;
    wl_data_offer_set_actions(offer, taken ? both : WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE,
                              taken ? wayland_action(clipboard->drop_preference) : WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE);
}

static void device_enter(void *data, struct wl_data_device *, uint32_t serial, struct wl_surface *,
                         wl_fixed_t x, wl_fixed_t y, struct wl_data_offer *offer) {
    Host *host = data;
    Clipboard *clipboard = &host->clipboard;
    drag_discard(host);
    if (!offer)
        return;
    clipboard->drag = offer;
    clipboard->drag_types = clipboard->newest_types;
    clipboard->drag_serial = serial;
    clipboard->drag_action = SC2_ACTION_NONE;
    drag_accept(host);
    drag_move(host, x, y);
}

static void device_leave(void *data, struct wl_data_device *) {
    drag_discard(data);
}

static void device_motion(void *data, struct wl_data_device *, uint32_t, wl_fixed_t x, wl_fixed_t y) {
    drag_move(data, x, y);
}

// The bytes arrive after the drag ends, so the receive keeps the offer and where it dropped.
static void device_drop(void *data, struct wl_data_device *) {
    Host *host = data;
    Clipboard *clipboard = &host->clipboard;
    if (!clipboard->drag)
        return;
    int row = data_type_find(clipboard->drag_types, DATA_ANY);
    Receive request = {
        .source = SC2_PASTE_DROP,
        .data = row < 0 ? 0 : data_types[row].data,
        .dropped = clipboard->drag,
        .drop_column = clipboard->drag_column,
        .drop_row = clipboard->drag_row,
        .drop_node = node_at(host->placements, clipboard->drag_column, clipboard->drag_row),
        .drop_action = wl_data_offer_get_version(clipboard->drag) >= 3 ? clipboard->drag_action : SC2_ACTION_COPY,
    };
    clipboard->drag = nullptr;
    drag_over_show(host);
    receive_start(host, request, request.dropped, row);
}

static const struct wl_data_device_listener device_listener = {
    .data_offer = device_data_offer,
    .enter = device_enter,
    .leave = device_leave,
    .motion = device_motion,
    .drop = device_drop,
    .selection = device_selection,
};

static void drag_icon_destroy(Clipboard *clipboard) {
    if (clipboard->drag_icon_viewport)
        wp_viewport_destroy(clipboard->drag_icon_viewport);
    if (clipboard->drag_icon)
        wl_surface_destroy(clipboard->drag_icon);
    if (clipboard->drag_icon_buffer)
        wl_buffer_destroy(clipboard->drag_icon_buffer);
    clipboard->drag_icon_viewport = nullptr;
    clipboard->drag_icon = nullptr;
    clipboard->drag_icon_buffer = nullptr;
}

static void drag_end(Host *host) {
    Clipboard *clipboard = &host->clipboard;
    wl_data_source_destroy(clipboard->drag_source);
    clipboard->drag_source = nullptr;
    drag_icon_destroy(clipboard);
    drag_over_show(host);
}

static void drag_send(void *data, struct wl_data_source *, const char *, int32_t pipe) {
    Clipboard *clipboard = &((Host *)data)->clipboard;
    send_add(clipboard, pipe, clipboard->dragged, clipboard->dragged_length);
}

static void drag_cancelled(void *data, struct wl_data_source *) {
    drag_end(data);
}

// The receiver moves or copies the files itself, so a move deletes nothing here.
static void drag_finished(void *data, struct wl_data_source *) {
    drag_end(data);
}

static const struct wl_data_source_listener drag_listener = {
    .target = source_target,
    .send = drag_send,
    .cancelled = drag_cancelled,
    .dnd_drop_performed = source_drop_performed,
    .dnd_finished = drag_finished,
    .action = source_action,
};

typedef struct {
    uint32_t offset;
    uint16_t width, height;
    int16_t  left, top;
    uint8_t  shown;
} DragIcon;  // as one whole commit gave it

// The icon's pixels from the program's own memory, premultiplied for wl_shm, on a surface of its
// own; none when there is no image, it is too large or it runs past the pixel area.
static void drag_icon_make(Host *host, DragIcon icon) {
    Clipboard *clipboard = &host->clipboard;
    uint64_t size = (uint64_t)icon.width * icon.height * 4;
    if (!icon.shown || !host->globals.shared_memory || icon.width == 0 || icon.height == 0
        || icon.width > SC2_DRAG_ICON_CAPACITY || icon.height > SC2_DRAG_ICON_CAPACITY || icon.offset % 4
        || icon.offset > SC2_PIXEL_CAPACITY || size > SC2_PIXEL_CAPACITY - icon.offset)
        return;
    int file = memfd_create("sc2-drag-icon", MFD_CLOEXEC);
    if (file < 0)
        return;
    uint8_t *mapped = MAP_FAILED;
    if (ftruncate(file, (off_t)size) == 0)
        mapped = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
    if (mapped == MAP_FAILED) {
        close(file);
        return;
    }
    const uint8_t *source = &host->screen->pixels[icon.offset];
    for (uint64_t index = 0; index < size; index += 4) {
        uint32_t alpha = source[index + 3];
        mapped[index + 0] = (uint8_t)(source[index + 2] * alpha / 255);  // ARGB8888 is B, G, R, A in memory
        mapped[index + 1] = (uint8_t)(source[index + 1] * alpha / 255);
        mapped[index + 2] = (uint8_t)(source[index + 0] * alpha / 255);
        mapped[index + 3] = (uint8_t)alpha;
    }
    munmap(mapped, size);
    struct wl_shm_pool *pool = wl_shm_create_pool(host->globals.shared_memory, file, (int32_t)size);
    clipboard->drag_icon_buffer = wl_shm_pool_create_buffer(pool, 0, icon.width, icon.height, icon.width * 4,
                                                            WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(file);
    uint32_t scale = host->font.scale;
    clipboard->drag_icon = wl_compositor_create_surface(host->globals.compositor);
    if (host->globals.viewporter) {
        clipboard->drag_icon_viewport = wp_viewporter_get_viewport(host->globals.viewporter, clipboard->drag_icon);
        wp_viewport_set_destination(clipboard->drag_icon_viewport, (int32_t)((icon.width * 120 + scale / 2) / scale),
                                    (int32_t)((icon.height * 120 + scale / 2) / scale));
    }
    wl_surface_attach(clipboard->drag_icon, clipboard->drag_icon_buffer, 0, 0);
    wl_surface_offset(clipboard->drag_icon, icon.left * 120 / (int32_t)scale, icon.top * 120 / (int32_t)scale);
    wl_surface_damage_buffer(clipboard->drag_icon, 0, 0, INT32_MAX, INT32_MAX);
    wl_surface_commit(clipboard->drag_icon);
}

// The paths the program's newest whole commit drags from the left press, as our uri-list, and
// the icon it shows. False while that commit is from before the program saw this press, and
// when it drags nothing.
static bool drag_take(Host *host, bool *current, DragIcon *icon) {
    Clipboard *clipboard = &host->clipboard;
    const sc2_screen *committed = host->committed;
    uint8_t kind, press;
    uint32_t length;
    CommitRead read = commit_read_begin(host);
    do {
        kind = committed->drag_kind;
        press = committed->drag_press;
        length = drag_size(committed);
        memcpy(clipboard->drag_paths, committed->drag, length);
        *icon = (DragIcon){committed->drag_icon_offset, committed->drag_icon_width, committed->drag_icon_height,
                           committed->drag_icon_left, committed->drag_icon_top, committed->drag_icon_shown};
    } while (commit_read_retry(host, &read));
    *current = read.whole && press == host->incoming->mouse_transitions[SC2_MOUSE_LEFT];
    if (!*current || kind != SC2_DRAG_PATHS)
        return false;
    size_t list_length;
    if (!uri_list_encode(clipboard->drag_paths, length, clipboard->dragged, &list_length))
        return false;
    clipboard->dragged_length = (uint32_t)list_length;
    return true;
}

// Once the left press has moved far enough, starts our drag of what the program says that press
// carries. The drag takes the button, so the press is released here.
void drag_try(Host *host) {
    Pointer *pointer = &host->pointer;
    Clipboard *clipboard = &host->clipboard;
    sc2_screen *incoming = host->incoming;
    int32_t moved_columns = incoming->mouse_column - pointer->press_column;
    int32_t moved_rows = incoming->mouse_row - pointer->press_row;
    if (!pointer->press_armed || !clipboard->data_device || clipboard->drag_source
        || (abs(moved_columns) < DRAG_DISTANCE && abs(moved_rows) < DRAG_DISTANCE))
        return;
    sends_close(clipboard, clipboard->dragged);
    bool current;
    DragIcon icon;
    bool dragging = drag_take(host, &current, &icon);
    if (!current)
        return;  // the program's next commit tries again
    pointer->press_armed = false;
    if (!dragging)
        return;
    struct wl_data_source *source = wl_data_device_manager_create_data_source(host->globals.data_device_manager);
    wl_data_source_add_listener(source, &drag_listener, host);
    wl_data_source_offer(source, uri_list_type);
    wl_data_source_set_actions(source, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY | WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE);
    drag_icon_destroy(clipboard);
    drag_icon_make(host, icon);
    wl_data_device_start_drag(clipboard->data_device, source, host->window.surface, clipboard->drag_icon,
                              pointer->press_serial);
    clipboard->drag_source = source;
    transition_set(&incoming->mouse_transitions[SC2_MOUSE_LEFT], false);
    drag_over_show(host);
}

static void *buffer_map(size_t size) {
    return mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
}

enum { DRAGGED_CAPACITY = URI_LIST_SIZE((size_t)SC2_DRAG_CAPACITY) };

void clipboard_attach(Host *host) {
    Clipboard *clipboard = &host->clipboard;
    if (!host->globals.data_device_manager)
        return;
    void *received = buffer_map(SC2_PASTE_CAPACITY + 1);
    void *offered = buffer_map(SC2_COPY_CAPACITY);
    void *drag_paths = buffer_map(SC2_DRAG_CAPACITY);
    void *dragged = buffer_map(DRAGGED_CAPACITY);
    if (received == MAP_FAILED || offered == MAP_FAILED || drag_paths == MAP_FAILED || dragged == MAP_FAILED) {
        if (received != MAP_FAILED)
            munmap(received, SC2_PASTE_CAPACITY + 1);
        if (offered != MAP_FAILED)
            munmap(offered, SC2_COPY_CAPACITY);
        if (drag_paths != MAP_FAILED)
            munmap(drag_paths, SC2_DRAG_CAPACITY);
        if (dragged != MAP_FAILED)
            munmap(dragged, DRAGGED_CAPACITY);
        return;
    }
    clipboard->received = received;
    clipboard->offered = offered;
    clipboard->drag_paths = drag_paths;
    clipboard->dragged = dragged;
    clipboard->data_device = wl_data_device_manager_get_data_device(host->globals.data_device_manager,
                                                                    host->globals.seat);
    wl_data_device_add_listener(clipboard->data_device, &device_listener, host);
}

void clipboard_detach(Host *host) {
    Clipboard *clipboard = &host->clipboard;
    if (!clipboard->data_device)
        return;
    if (clipboard->receive.active)
        receive_end(host, false);
    while (clipboard->send_count)
        send_close(clipboard, 0);
    if (clipboard->drag)
        wl_data_offer_destroy(clipboard->drag);
    if (clipboard->selection)
        wl_data_offer_destroy(clipboard->selection);
    if (clipboard->source)
        wl_data_source_destroy(clipboard->source);
    if (clipboard->drag_source)
        wl_data_source_destroy(clipboard->drag_source);
    drag_icon_destroy(clipboard);
    wl_data_device_release(clipboard->data_device);
    munmap(clipboard->received, SC2_PASTE_CAPACITY + 1);
    munmap(clipboard->offered, SC2_COPY_CAPACITY);
    munmap(clipboard->drag_paths, SC2_DRAG_CAPACITY);
    munmap(clipboard->dragged, DRAGGED_CAPACITY);
    *clipboard = (Clipboard){};
}

// Runs after each commit, inside an input section. Without a data device, a paste is answered empty.
void clipboard_serve(Host *host, const Commit *commit) {
    Clipboard *clipboard = &host->clipboard;
    if (commit->paste_request != clipboard->paste_request) {
        clipboard->paste_request = commit->paste_request;
        paste_start(host, commit->paste_request_data);
    }
    if (commit->copy_sequence != clipboard->copy_sequence && clipboard->data_device) {
        clipboard->copy_sequence = commit->copy_sequence;
        uint8_t copy_data;
        if (copy_take(host, &copy_data))
            copy_offer(host, copy_data);
    }
    if (commit->drop_preference != clipboard->drop_preference) {
        clipboard->drop_preference = commit->drop_preference;
        drag_accept(host);
    }
    drag_try(host);
}

// Inside an input section, for a new program on zeroed memory. A paste in flight is dropped, since
// the program that asked is gone; the serve trackers match the zeroed commit, and the clipboard's
// types show again. The copy stays offered, as a terminal's does once its program exits, and a
// drag over the window shows again, refused until the new program takes drops.
void clipboard_restart(Host *host) {
    Clipboard *clipboard = &host->clipboard;
    if (clipboard->receive.active)
        receive_close(&clipboard->receive, false);
    clipboard->paste_request = 0;
    clipboard->copy_sequence = 0;
    clipboard->drop_preference = SC2_ACTION_NONE;
    host->incoming->paste_offered = data_bits(clipboard->selection_types);
    drag_accept(host);
    drag_over_show(host);
}

size_t clipboard_poll(const Host *host, struct pollfd *waiting) {
    const Clipboard *clipboard = &host->clipboard;
    size_t count = 0;
    if (clipboard->receive.active)
        waiting[count++] = (struct pollfd){.fd = clipboard->receive.pipe, .events = POLLIN};
    for (uint32_t index = 0; index < clipboard->send_count; index++)
        waiting[count++] = (struct pollfd){.fd = clipboard->sends[index].pipe, .events = POLLOUT};
    return count;
}

// Pipes are non-blocking, so every pipe in flight is tried, ready or not.
void clipboard_transfer(Host *host) {
    if (host->clipboard.receive.active)
        receive_read(host);
    sends_write(&host->clipboard);
}
