// Prints host_palette[0] as the host gives it, for tests/run.sh to check sc2.conf.
//   once    prints it and exits
//   change  prints it, then again once it changes; exit 3 when it never does in 10 s
//   font    prints the host's font, "built-in" or "file PATH", and exits
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <string.h>

#include "sc2.h"

enum { TICK_RATE = 60, PATIENCE_TICKS = 10 * TICK_RATE };

int main(int argument_count, char **arguments) {
    int wanted = argument_count > 1 && strcmp(arguments[1], "change") == 0 ? 2 : 1, printed = 0;
    uint32_t shown = 0;
    sc2_screen *screen = sc2_open();
    if (!screen)
        return 1;
    screen->idle_tick_rate = TICK_RATE;
    if (argument_count > 1 && strcmp(arguments[1], "font") == 0) {
        if (screen->host_font_kind == SC2_FONT_BUILT_IN)
            printf("built-in\n");
        else
            printf("file %.*s\n", (int)sizeof screen->host_font_path, screen->host_font_path);
        sc2_close_window(screen);
        return 0;
    }
    for (int tick = 0; sc2_tick(screen) && tick < PATIENCE_TICKS; tick++) {
        if (printed && screen->host_palette[0] == shown)
            continue;
        shown = screen->host_palette[0];
        printf("%08x\n", (unsigned)shown);
        fflush(stdout);
        if (++printed == wanted) {
            sc2_close_window(screen);
            return 0;
        }
    }
    sc2_close_window(screen);
    return 3;
}
