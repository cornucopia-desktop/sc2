// sc2: runs one sc*2 program and draws it in a Wayland window.
#pragma once

#include <poll.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>
#define VK_USE_PLATFORM_WAYLAND_KHR
#include <vulkan/vulkan.h>
#include <wayland-client.h>
#include <wayland-cursor.h>
#include <xkbcommon/xkbcommon.h>
#include "contract.h"
#include "cursor-shape-v1.h"
#include "fractional-scale-v1.h"
#include "text-input-unstable-v3.h"
#include "viewporter.h"
#include "wlr-layer-shell-unstable-v1.h"
#include "xdg-shell.h"
#include "font.h"

enum { SWAPCHAIN_IMAGE_LIMIT = 8 };

enum {  // powers of two, so draw.comp wraps with a mask
    SLOT_CAPACITY        = 4096,
    GLYPH_TABLE_CAPACITY = 2 * SLOT_CAPACITY,  // at most half full, so a probe always ends
    MISS_TABLE_CAPACITY  = 1024,
};

typedef struct {
    struct wl_compositor                  *compositor;
    struct wl_seat                        *seat;
    struct wl_shm                         *shared_memory;
    struct wl_data_device_manager         *data_device_manager;
    struct xdg_wm_base                    *window_manager;
    struct wp_viewporter                  *viewporter;
    struct wp_fractional_scale_manager_v1 *fractional_scale_manager;
    struct wp_cursor_shape_manager_v1     *cursor_shape_manager;
    struct zwp_text_input_manager_v3      *text_input_manager;
    struct zwlr_layer_shell_v1            *layer_shell;
} Globals;  // 0 where the compositor lacks one

typedef struct {
    struct wl_surface             *surface;
    struct xdg_surface            *shell_surface;
    struct xdg_toplevel           *toplevel;
    struct zwlr_layer_surface_v1  *layer_surface;     // instead of the two above, for a panel or popup
    struct wp_viewport            *viewport;          // 0 without fractional scale
    struct wp_fractional_scale_v1 *fractional_scale;
    uint32_t surface_width, surface_height;    // the compositor's units
    uint32_t width, height;                    // pixels: the surface size times the scale
    uint32_t requested_width, requested_height;  // from the last toplevel configure; 0 lets us choose
    const char *file_name;                     // of the program; the title while the program sets none
    char     title[256], app_id[64];           // as last sent to the compositor; app_id is a layer's namespace
    uint32_t scale;                            // 120ths, from the compositor; font.scale is the one drawn
    bool     configured;                       // the first configure is acknowledged
    struct wl_callback *frame_callback;        // 0 unless frame_pending
    bool     frame_pending;                    // a frame callback is outstanding
    bool     named;                            // has a role, given at the first program's first commit, so rules see its app id
    bool     placed;                           // the current program's first commit placed it
    uint16_t columns, rows;                    // a panel's or popup's cells, as placed
    uint8_t  kind;                             // SC2_SURFACE_, as placed
    uint8_t  position;                         // SC2_POSITION_, as placed
    bool     close_on_leave;                   // a popup that closes when it loses the keyboard
} Window;

enum { KEY_CAPACITY = 512 };  // scancodes in key_transitions

typedef struct {
    struct wl_keyboard *keyboard;
    struct xkb_context *context;
    struct xkb_keymap  *keymap;
    struct xkb_state   *state;
    int32_t  repeat_rate, repeat_delay;        // per second, milliseconds
    uint32_t repeat_scancode;                  // 0 when nothing repeats
    bool     reserved[KEY_CAPACITY];           // held keys the host took; their releases are its too
} Keyboard;

typedef struct {
    struct wl_pointer                *pointer;
    struct wp_cursor_shape_device_v1 *cursor_shape;
    struct wl_cursor_theme           *cursor_theme;    // only without cursor-shape-v1
    struct wl_surface                *cursor_surface;
    struct wl_cursor_image           *cursor_image;
    uint32_t axis_source;                      // of the current pointer frame
    double   wheel_remainder;                  // eighths not yet in wheel_total
    uint32_t press_serial;                     // of the left press a drag starts from
    int16_t  press_column, press_row;          // eighths, where that press was
    bool     press_armed;                      // held since, and neither a drag nor refused one yet
    bool     inside;                           // the mouse is over the window
} Pointer;

typedef struct {
    struct zwp_text_input_v3 *text_input;
} TextInput;

enum { SEND_CAPACITY = 4, CLIPBOARD_PIPE_CAPACITY = 1 + SEND_CAPACITY };

typedef struct {
    struct wl_data_offer *dropped;             // a drop's offer, finished once its bytes arrive
    int      pipe;
    uint32_t length;                           // bytes read so far
    int16_t  drop_column, drop_row;            // eighths, where the drop happened
    uint8_t  drop_node;
    uint8_t  drop_action;                      // SC2_ACTION_ the compositor chose
    uint8_t  data;                             // SC2_DATA_ bit
    uint8_t  source;                           // SC2_PASTE_CLIPBOARD or SC2_PASTE_DROP
    bool     active;
} Receive;  // the paste or drop being read

typedef struct {
    const uint8_t *bytes;                      // the copy offered, or our drag's uri-list
    uint32_t total;                            // of bytes
    uint32_t length;                           // bytes written so far
    int      pipe;
} Send;  // another client reading our copy or drag

typedef struct {
    struct wl_data_device *data_device;
    struct wl_data_offer  *selection;          // the clipboard now
    struct wl_data_offer  *drag;               // dragged over the window now
    struct wl_data_source *source;             // set while the copy owns the clipboard
    struct wl_data_source *drag_source;        // set while our drag runs
    struct wl_surface     *drag_icon;          // by the pointer while our drag runs, when the program gave one
    struct wp_viewport    *drag_icon_viewport; // shows the icon's pixels at the scale cells take
    struct wl_buffer      *drag_icon_buffer;
    uint8_t *received;                         // bytes read so far; incoming gets them once complete
    uint8_t *offered;                          // the copy we offer, taken from one whole commit
    uint8_t *drag_paths;                       // our drag's paths, taken from one whole commit
    uint8_t *dragged;                          // them as the uri-list our drag sends
    Receive  receive;
    Send     sends[SEND_CAPACITY];
    uint32_t send_count;
    uint32_t paste_request;                    // last request served
    uint32_t copy_sequence;                    // last copy offered
    uint32_t copy_length;                      // of offered
    uint32_t dragged_length;
    uint32_t drag_serial;                      // of the enter of the drag over the window
    uint16_t newest_types;                     // a bit per data_types row, of the offer just announced
    uint16_t selection_types, drag_types;
    int16_t  drag_column, drag_row;            // eighths
    uint8_t  drag_action;                      // SC2_ACTION_ the compositor chose for the drag over the window
    uint8_t  drop_preference;                  // SC2_ACTION_, as the program last committed it
} Clipboard;

typedef struct {
    FontSource font;
    char     cursor_theme[64];                 // only without cursor-shape-v1; "" is the default theme
    uint32_t palette[16];                      // RGBA, base16 order; the window background and host_palette
    uint32_t font_size;                        // cell height in pixels at scale 1
    uint32_t cursor_size;                      // pixels
    uint16_t window_columns, window_rows;      // the window's size until the compositor picks one
    uint8_t  wheel_rows;                       // rows per wheel notch
} Settings;

enum { WATCH_CAPACITY = 16 };

typedef struct {
    Settings settings;                         // as read, before any zoom
    int      notify;                           // inotify; readable when a watched file changed
    int      watches[WATCH_CAPACITY];          // per file read, a watch on its folder
    char     names[WATCH_CAPACITY][256];       // the file's name in that folder
    uint32_t watch_count;
    bool     read_once;                        // so the first read says when it falls back to the built-in font
} Config;  // sc2.conf, and the files it takes from

typedef struct {
    VkBuffer        buffer;
    VkDeviceMemory  memory;
    VkDeviceAddress address;
    void           *mapped;
    VkDeviceSize    size;
} Buffer;  // host visible, read by shaders through its address

typedef struct {
    VkInstance            instance;
    VkPhysicalDevice      physical_device;
    VkDevice              device;
    uint32_t              queue_family;
    VkQueue               queue;
    VkSurfaceKHR          surface;
    VkFormat              format;
    VkSwapchainKHR        swapchain;
    VkExtent2D            extent;              // 0 forces a new swapchain
    uint32_t              image_count;
    VkImage               images[SWAPCHAIN_IMAGE_LIMIT];
    VkImageView           views[SWAPCHAIN_IMAGE_LIMIT];
    VkDescriptorSet       descriptor_sets[SWAPCHAIN_IMAGE_LIMIT];
    VkSemaphore           rendered[SWAPCHAIN_IMAGE_LIMIT];
    VkDescriptorSetLayout descriptor_layout;
    VkDescriptorPool      descriptor_pool;
    VkPipelineLayout      pipeline_layout;
    VkPipeline            pipeline;
    VkCommandPool         command_pool;
    VkCommandBuffer       commands;
    VkSemaphore           acquired;
    VkFence               frame_done;          // one frame in flight
    bool                  host_import;         // pixels import in place; false copies images instead
    VkDeviceSize          import_alignment;
    PFN_vkGetMemoryHostPointerPropertiesEXT memory_host_pointer_properties;
} Graphics;

typedef struct {
    Buffer   coverage;                         // one cell-sized slot per glyph, a byte per pixel
    Buffer   glyph_table;                      // key, slot pairs; the shader looks glyphs up here
    Buffer   miss_table;                       // keys the shader found no slot for
    Buffer   slot_frames;                      // per slot, the last frame that drew it
    uint32_t free_slots[SLOT_CAPACITY];
    uint32_t free_count;
} Atlas;

typedef struct {
    uint32_t storage_offset, size, sequence;
} CopiedImage;  // what a node's image was when last copied to the GPU

typedef struct {
    Buffer   frame;                            // DrawFrame, see draw.c
    Buffer   cells;                            // committed cells, packed per node
    Buffer   styles;                           // committed styles
    Buffer   pixels;                           // pixels from 0 to the last byte drawn: imported, or a copy
    CopiedImage copied_images[NODE_COUNT];  // copy only; all zero after the copy grows
    uint32_t drawn_sequence;                   // commit_sequence of the commit last drawn
    uint32_t drawn_background;                 // palette[0] of the frame last built
    uint32_t frame_number;                     // of the last frame built
} Drawing;


typedef struct {
    char     title[256], app_id[64];           // terminated, not yet checked as UTF-8
    uint32_t paste_request, copy_sequence;
    uint16_t surface_columns, surface_rows;
    uint8_t  surface_kind, surface_position, surface_close_on_leave;
    uint8_t  paste_request_data;
    uint8_t  drop_preference;
} Commit;  // the small fields of one whole commit that the host acts on

enum { PROMPT_CAPACITY = 1024 };  // codepoints typed

typedef struct {
    uint32_t typed[PROMPT_CAPACITY];
    uint32_t length;                           // of typed
    uint32_t text_read_index;                  // into incoming's text ring
    char     message[256];                     // over the line: why the last program ended
    uint16_t columns, rows;                    // the grid it was last drawn for
    uint32_t palette[16];                      // and the colors
    bool     shown;                            // no program runs, and the prompt has the window
    bool     closing;                          // the end-guest key at the prompt: the window closes
} Prompt;  // sc2's own line, where a command is typed

enum { PROMPT_TYPING, PROMPT_RUN, PROMPT_CLOSE };

typedef struct {
    uint32_t begun;                            // commit_sequence when this try began
    uint64_t deadline;                         // CLOCK_MONOTONIC nanoseconds; the read gives up after it
    bool     whole;                            // the last try saw one whole commit
} CommitRead;

typedef struct { int32_t left, top, right, bottom; } Rectangle;  // eighths of a cell, screen space

typedef struct {
    Rectangle area;                            // the node's visible area
    Rectangle clip;                            // area cut by every ancestor; empty when hidden
    int32_t   content_left, content_top;       // area's top left, less the scroll
} Placement;

typedef struct {
    sc2_shared *shared;                        // the memory shared with the program
    sc2_screen *screen;                        // the program's own; read only for pixels
    sc2_screen *incoming;                      // written only between input_begin and input_end
    sc2_screen *committed;                     // read only under commit_sequence
    uint8_t     input_before[INPUT_SIZE];      // incoming's input at input_begin, to tell if it changed
    int         memory_file;                   // memfd behind shared
    int         commit_event;                  // eventfd; the program writes it after each commit
    int         input_event;                   // eventfd; input_end writes it when input changed
    int         repeat_timer;                  // timerfd; keyboard arms it
    int         program_exit;                  // pidfd; readable once the program exits
    pid_t       program_id;                    // 0 once reaped
    int         exit_status;                   // of the program reaped last
    char        command[SC2_EXIT_COMMAND_CAPACITY];  // the words of the last hand-off
    char       *words[SC2_EXIT_WORD_CAPACITY + 1];   // into command, 0 ended
    uint32_t    input_serial;                  // of the last input event; copy needs it
    int32_t     zoom_steps;                    // from the settings' font_size, by the reserved zoom keys

    struct wl_display *display;
    Globals   globals;
    Window    window;
    Keyboard  keyboard;
    Pointer   pointer;
    TextInput text_input;
    Clipboard clipboard;
    Font      font;
    Graphics  graphics;
    Atlas     atlas;
    Drawing   drawing;
    Settings  settings;                        // changed only in settings_update
    Config    config;
    Prompt    prompt;
    Placement placements[NODE_COUNT];       // drawn nodes, flattened
} Host;

static inline int64_t floor_divide(int64_t dividend, int64_t divisor) {
    int64_t quotient = dividend / divisor;
    return quotient - (dividend % divisor != 0 && (dividend < 0) != (divisor < 0));
}

// wl_fixed is 24.8 fixed point, in surface units; scale in 120ths turns them into pixels.
static inline int16_t fixed_to_eighths(wl_fixed_t position, uint32_t cell_size, uint32_t scale) {
    return floor_divide((int64_t)position * 8 * scale, (int64_t)cell_size * 256 * 120);
}

static inline uint64_t now(void) {
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return (uint64_t)time.tv_sec * 1000000000 + time.tv_nsec;
}

static inline struct timespec from_nanoseconds(uint64_t nanoseconds) {
    return (struct timespec){.tv_sec = nanoseconds / 1000000000, .tv_nsec = nanoseconds % 1000000000};
}

// For key_transitions and mouse_transitions: moves only when the held state changes. Odd means held.
static inline void transition_set(uint8_t *transitions, bool held) {
    if ((*transitions % 2 == 1) != held)
        (*transitions)++;
}

// main.c
bool       failed(const char *reason);
void       input_begin(Host *host);
void       input_end(Host *host);
CommitRead commit_read_begin(const Host *host);
bool       commit_read_retry(const Host *host, CommitRead *read);
void       memory_restart(Host *host);

// prompt.c
void prompt_show(Host *host);
int  prompt_update(Host *host);

// wayland.c
bool wayland_connect(Host *host);
void wayland_disconnect(Host *host);

// window.c
bool window_open(Host *host, const char *title);
void window_close(Host *host);
void window_request_frame(Host *host);
void window_resize(Host *host);
void window_name(Host *host, const char *title, const char *app_id);
void window_place(Host *host, const Commit *commit);
void window_fit(Host *host);

// scale.c
void scale_attach(Host *host);
void scale_detach(Host *host);

// keyboard.c
void keyboard_attach(Host *host);
void keyboard_detach(Host *host);
void keyboard_repeat(Host *host);
void keyboard_restart(Host *host);
void text_append(Host *host, uint32_t codepoint);

// pointer.c
void pointer_attach(Host *host);
void pointer_detach(Host *host);
void pointer_hit(Host *host);

// text_input.c
void text_input_attach(Host *host);

// clipboard.c
void   clipboard_attach(Host *host);
void   clipboard_detach(Host *host);
void   clipboard_serve(Host *host, const Commit *commit);
size_t clipboard_poll(const Host *host, struct pollfd *waiting);
void   clipboard_transfer(Host *host);
void   clipboard_restart(Host *host);
void   drag_try(Host *host);

// install.c
int install(void);
int uninstall(void);

// settings.c
void settings_open(Host *host);
void settings_close(Host *host);
void settings_reload(Host *host);
void settings_update(Host *host);
void settings_zoom(Host *host, int32_t steps);
void settings_zoom_reset(Host *host);

// scheme.c
bool scheme_read(const char *path, uint32_t palette[16]);


// flatten.c
void     flatten(const sc2_node nodes[NODE_COUNT], Rectangle window, Placement placements[NODE_COUNT]);
uint8_t  node_at(const Placement placements[NODE_COUNT], int32_t column, int32_t row);

// graphics.c
bool graphics_open(Host *host);
void graphics_close(Graphics *graphics);
void graphics_surface_close(Graphics *graphics);
bool graphics_surface_open(Host *host);
bool graphics_resize(Graphics *graphics, uint32_t width, uint32_t height);
void graphics_wait(Graphics *graphics);
bool graphics_present(Graphics *graphics, VkDeviceAddress frame);
bool buffer_create(Graphics *graphics, VkDeviceSize size, Buffer *buffer);
bool buffer_import(Graphics *graphics, void *host_memory, VkDeviceSize size, Buffer *buffer);
bool buffer_reserve(Graphics *graphics, Buffer *buffer, VkDeviceSize size);
void buffer_destroy(Graphics *graphics, Buffer *buffer);

// atlas.c
bool atlas_open(Host *host);
void atlas_close(Host *host);
bool atlas_fill_misses(Host *host);

// draw.c
bool draw_open(Host *host);
void draw_close(Host *host);
bool draw_font_apply(Host *host);
bool draw_due(Host *host);
void draw_frame(Host *host);
