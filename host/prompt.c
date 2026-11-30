// sc2's own line, shown while no program runs: with no program given, and after one that exits
// without a hand-off. It writes committed as a program would, so drawing has no second path.
// Words split on spaces; no quotes, pipes, & or variables.
#include <stdio.h>
#include <string.h>

#include "host.h"

enum { LINE_WIDTH_LIMIT = 60, SIGIL_WIDTH = 2 };
enum { STYLE_TYPED, STYLE_SIGIL, STYLE_CURSOR, STYLE_MESSAGE };
enum { NODE_LINE = 1, NODE_MESSAGE = 2 };
enum {
    CONTROL_D = 0x04, BACKSPACE = 0x08, LINE_FEED = 0x0a, RETURN = 0x0d, CONTROL_U = 0x15,
    CONTROL_W = 0x17, DELETE = 0x7f,
};

static sc2_cell cell(uint32_t codepoint, uint32_t style) {
    return codepoint << SC2_CELL_CODEPOINT_SHIFT | style << SC2_CELL_STYLE_SHIFT;
}

// A cells node at the grid's center column, width wide, at row.
static void node_center(sc2_node *node, uint32_t storage_offset, uint16_t width, uint16_t columns, int16_t row) {
    *node = (sc2_node){
        .storage_offset = storage_offset, .kind = SC2_NODE_CELLS,
        .column = (int16_t)((columns - width) / 2), .row = row,
        .columns = width, .rows = 1, .content_width = width, .content_height = 1,
    };
}

// Inside a commit: the message centered over the line, then "> " and the tail of what is typed.
static void prompt_draw(Host *host) {
    Prompt *prompt = &host->prompt;
    sc2_screen *committed = host->committed;
    const uint32_t *palette = host->settings.palette;
    uint16_t columns = host->incoming->columns, rows = host->incoming->rows;
    prompt->columns = columns;
    prompt->rows = rows;
    memcpy(prompt->palette, palette, sizeof prompt->palette);
    committed->styles[STYLE_TYPED] = (sc2_style){.foreground = palette[5], .background = palette[0]};
    committed->styles[STYLE_SIGIL] = (sc2_style){.foreground = palette[13], .background = palette[0], .bold = 1};
    committed->styles[STYLE_CURSOR] = (sc2_style){.foreground = palette[0], .background = palette[5]};
    committed->styles[STYLE_MESSAGE] = (sc2_style){.foreground = palette[3], .background = palette[0]};
    snprintf(committed->title, sizeof committed->title, "sc2");
    snprintf(committed->app_id, sizeof committed->app_id, "sc2");
    memset(committed->nodes, 0, sizeof committed->nodes);
    if (columns <= SIGIL_WIDTH || !rows)
        return;

    uint16_t width = columns < LINE_WIDTH_LIMIT ? columns : LINE_WIDTH_LIMIT;
    uint32_t shown = width - SIGIL_WIDTH - 1;  // and the cursor
    uint32_t first = prompt->length > shown ? prompt->length - shown : 0;
    sc2_cell *cells = committed->cells;
    for (uint16_t column = 0; column < width; column++)
        cells[column] = cell(' ', STYLE_TYPED);
    cells[0] = cell('>', STYLE_SIGIL);
    for (uint32_t index = first; index < prompt->length; index++)
        cells[SIGIL_WIDTH + index - first] = cell(prompt->typed[index], STYLE_TYPED);
    cells[SIGIL_WIDTH + prompt->length - first] = cell(' ', STYLE_CURSOR);
    node_center(&committed->nodes[NODE_LINE], 0, width, columns, (int16_t)(rows / 2));

    uint16_t length = (uint16_t)strnlen(prompt->message, sizeof prompt->message);
    uint16_t message_width = length < columns ? length : columns;
    if (!message_width || rows < 3)
        return;
    for (uint16_t column = 0; column < message_width; column++)
        cells[width + column] = cell((unsigned char)prompt->message[column], STYLE_MESSAGE);
    node_center(&committed->nodes[NODE_MESSAGE], width, message_width, columns, (int16_t)(rows / 2 - 2));
}

static void prompt_commit(Host *host) {
    sequence_write_begin(&host->shared->header.commit_sequence);
    prompt_draw(host);
    sequence_write_end(&host->shared->header.commit_sequence);
}

// The prompt takes the window on zeroed memory; prompt.message, set by the caller, shows over it.
void prompt_show(Host *host) {
    Prompt *prompt = &host->prompt;
    memory_restart(host);
    prompt->length = 0;
    prompt->text_read_index = 0;
    prompt->shown = true;
    prompt_commit(host);
    Commit commit = {.surface_kind = SC2_SURFACE_WINDOW};
    snprintf(commit.title, sizeof commit.title, "sc2");
    snprintf(commit.app_id, sizeof commit.app_id, "sc2");
    window_name(host, commit.title, commit.app_id);
    window_place(host, &commit);
}

static int utf8_encode(uint32_t codepoint, char *bytes) {
    if (codepoint < 0x80) {
        bytes[0] = (char)codepoint;
        return 1;
    }
    int count = codepoint < 0x800 ? 2 : codepoint < 0x10000 ? 3 : 4;
    for (int index = count - 1; index > 0; index--, codepoint >>= 6)
        bytes[index] = (char)(0x80 | (codepoint & 0x3f));
    bytes[0] = (char)((0xf0 << (4 - count)) | codepoint);
    return count;
}

// What is typed, split on spaces, into host->command and host->words; false when it has no word
// or does not fit.
static bool words_take(Host *host) {
    const Prompt *prompt = &host->prompt;
    uint32_t length = 0, count = 0;
    bool in_word = false;
    for (uint32_t index = 0; index < prompt->length; index++) {
        uint32_t codepoint = prompt->typed[index];
        if (codepoint == ' ') {
            if (in_word)
                host->command[length++] = 0;
            in_word = false;
            continue;
        }
        if (length + 5 > sizeof host->command || (!in_word && count == SC2_EXIT_WORD_CAPACITY))
            return false;
        if (!in_word)
            host->words[count++] = &host->command[length];
        in_word = true;
        length += utf8_encode(codepoint, &host->command[length]);
    }
    if (in_word)
        host->command[length] = 0;
    host->words[count] = nullptr;
    return count > 0;
}

// Takes what was typed since the last call. Run: the command is in host->words.
int prompt_update(Host *host) {
    Prompt *prompt = &host->prompt;
    if (prompt->closing)
        return PROMPT_CLOSE;
    const sc2_screen *incoming = host->incoming;
    bool changed = prompt->columns != incoming->columns || prompt->rows != incoming->rows
                || memcmp(prompt->palette, host->settings.palette, sizeof prompt->palette) != 0;
    for (; prompt->text_read_index != incoming->text_write_index; prompt->text_read_index++) {
        uint32_t codepoint = incoming->text[prompt->text_read_index % SC2_TEXT_CAPACITY];
        changed = true;
        if (codepoint == RETURN || codepoint == LINE_FEED) {
            if (words_take(host)) {
                prompt->text_read_index++;
                prompt->shown = false;
                return PROMPT_RUN;
            }
            snprintf(prompt->message, sizeof prompt->message, "%s", prompt->length ? "too long" : "");
        } else if (codepoint == CONTROL_D && !prompt->length)
            return PROMPT_CLOSE;
        else if ((codepoint == BACKSPACE || codepoint == DELETE) && prompt->length)
            prompt->length--;
        else if (codepoint == CONTROL_U)
            prompt->length = 0;
        else if (codepoint == CONTROL_W) {
            while (prompt->length && prompt->typed[prompt->length - 1] == ' ')
                prompt->length--;
            while (prompt->length && prompt->typed[prompt->length - 1] != ' ')
                prompt->length--;
        } else if (codepoint >= ' ' && codepoint != DELETE && prompt->length < PROMPT_CAPACITY)
            prompt->typed[prompt->length++] = codepoint;
    }
    if (changed)
        prompt_commit(host);
    return PROMPT_TYPING;
}
