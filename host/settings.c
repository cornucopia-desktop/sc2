#include <string.h>

#include "host.h"

enum { FONT_SIZE_LOWEST = 6, FONT_SIZE_HIGHEST = 200, ZOOM_STEP = 2 };  // pixels of cell height at scale 1

// Users vendor sc*2 and patch these. sc2 stops when its own font is missing.
// (hole host-config :tags config :sev gap) built in only; the host should read ~/.config/sc2/sc2.conf through libforms, pinned from ~/Projects/forms, watched by inotify in the poll loop, and fall back to these; scheme_take (scheme.c) has no caller until its theme names a file.
static const Settings defaults = {
    .font_path = "/usr/share/fonts/TTF/DejaVuSansMono.ttf",
    .font_size = 20,
    .palette = {  // base16 default dark
        0x181818ff, 0x282828ff, 0x383838ff, 0x585858ff, 0xb8b8b8ff, 0xd8d8d8ff, 0xe8e8e8ff, 0xf8f8f8ff,
        0xab4642ff, 0xdc9656ff, 0xf7ca88ff, 0xa1b56cff, 0x86c1b9ff, 0x7cafc2ff, 0xba8bafff, 0xa16946ff,
    },
    .window_columns = 80,
    .window_rows = 24,
    .wheel_rows = 3,
    .cursor_theme = "",
    .cursor_size = 24,
};

static int32_t zoomed_size(int32_t steps) {
    return (int32_t)defaults.font_size + steps * ZOOM_STEP;
}

// Runs at start, and before each draw inside an input section. The seam for a setting that
// changes at run time. A font or palette change shows on that draw.
void settings_update(Host *host) {
    host->settings = defaults;
    host->settings.font_size = (uint32_t)zoomed_size(host->zoom_steps);
    if (host->scheme.read)
        memcpy(host->settings.palette, host->scheme.palette, sizeof host->settings.palette);
    memcpy(host->incoming->host_palette, host->settings.palette, sizeof host->settings.palette);
}

// Inside an input section: one step bigger or smaller, held between the lowest and highest size.
void settings_zoom(Host *host, int32_t steps) {
    int32_t size = zoomed_size(host->zoom_steps + steps);
    if (size < FONT_SIZE_LOWEST || size > FONT_SIZE_HIGHEST)
        return;
    host->zoom_steps += steps;
    settings_update(host);
}

// Inside an input section: back to the settings' own font_size.
void settings_zoom_reset(Host *host) {
    host->zoom_steps = 0;
    settings_update(host);
}
