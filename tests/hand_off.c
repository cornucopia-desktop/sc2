// A row of programs that hand the window on, for tests/run.sh: `hand_off STEP` checks it started
// on fresh memory, asks for its step's surface, waits for the grid the host gives it, then hands
// off to STEP + 1. The last step closes the window. A leave from a popup the host replaced must
// not close the popup after it. sc2 exits 0 when every step got its grid.
//   hand_off nowhere  hands off to a program that does not exist; sc2 says so and shows its prompt
#define _POSIX_C_SOURCE 200809L
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sc2.h"

enum { TICK_RATE = 60, PATIENCE_TICKS = 5 * TICK_RATE };

typedef struct {
    const char *name;
    uint8_t     kind, position;
    uint16_t    columns, rows;
} Step;

static const Step steps[] = {
    {"popup", SC2_SURFACE_POPUP, SC2_POSITION_CENTER, 20, 5},
    {"window", SC2_SURFACE_WINDOW, 0, 0, 0},
    {"corner popup", SC2_SURFACE_POPUP, SC2_POSITION_TOP_RIGHT, 30, 7},
    {"moved popup", SC2_SURFACE_POPUP, SC2_POSITION_BOTTOM_LEFT, 30, 7},
    {"smaller popup", SC2_SURFACE_POPUP, SC2_POSITION_BOTTOM_LEFT, 24, 6},
    {"panel", SC2_SURFACE_PANEL, SC2_POSITION_TOP, 0, 1},
};
enum { STEP_COUNT = sizeof steps / sizeof steps[0] };

static int fail(sc2_screen *screen, const char *name, const char *reason) {
    fprintf(stderr, "hand_off: %s %s, has %ux%u\n", name, reason, screen->columns, screen->rows);
    sc2_close_window(screen);
    return 3;
}

static bool placed(const sc2_screen *screen, const Step *step) {
    if (step->kind == SC2_SURFACE_PANEL)
        return screen->rows == step->rows;
    if (step->kind == SC2_SURFACE_WINDOW)  // the step before was a 20x5 popup
        return screen->columns && !(screen->columns == 20 && screen->rows == 5);
    return screen->columns == step->columns && screen->rows == step->rows;
}

int main(int argument_count, char **arguments) {
    bool nowhere = argument_count > 1 && strcmp(arguments[1], "nowhere") == 0;
    int index = argument_count > 1 && !nowhere ? atoi(arguments[1]) : 0;
    sc2_screen *screen = sc2_open();
    if (!screen || index < 0 || index >= STEP_COUNT)
        return 1;
    const Step *step = &steps[index];
    if (screen->title[0] || screen->nodes[0].kind != SC2_NODE_EMPTY || screen->exit_kind != SC2_EXIT_RETURN)
        return fail(screen, step->name, "started on the last program's memory");
    screen->idle_tick_rate = TICK_RATE;
    screen->surface_kind = step->kind;
    screen->surface_position = step->position;
    screen->surface_columns = step->columns;
    screen->surface_rows = step->rows;
    screen->surface_close_on_leave = step->kind == SC2_SURFACE_POPUP;
    snprintf(screen->title, sizeof screen->title, "hand_off %s", step->name);
    screen->nodes[0].kind = SC2_NODE_CELLS;
    int tick = 0;
    for (; tick < PATIENCE_TICKS && !placed(screen, step); tick++)
        if (!sc2_tick(screen))
            return fail(screen, step->name, "was closed");
    if (tick == PATIENCE_TICKS)
        return fail(screen, step->name, "never got its grid");
    for (tick = 0; tick < TICK_RATE / 4; tick++)  // long enough for a stray leave to close it
        if (!sc2_tick(screen))
            return fail(screen, step->name, "was closed");

    char next[16];
    snprintf(next, sizeof next, "%d", index + 1);
    const char *command[] = {nowhere ? "/nowhere/program" : arguments[0], next, NULL};
    if (index + 1 == STEP_COUNT && !nowhere)
        sc2_close_window(screen);
    else if (!sc2_hand_off(screen, command))
        return fail(screen, step->name, "could not hand off");
    return 0;
}
