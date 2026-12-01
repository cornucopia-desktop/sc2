// A minimal host using only the contract, running itself as the program. Protects what any host
// relies on: whole commits, input waking an idle program, closed ending it, versions checked.
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "contract.h"

enum { COLUMNS = 8, WAIT_MILLISECONDS = 2000 };

typedef struct {
    sc2_shared *shared;
    int         commit_event, input_event;
    pid_t       program_id;
} Hosted;

static int failures;

static void check(bool passed, const char *requirement) {
    printf("%s %s\n", passed ? "ok  " : "FAIL", requirement);
    failures += !passed;
}

static atomic_bool woken;
static sc2_screen *opened;

// The program's own thread: finishes its work while the program is idle, then wakes it.
static void *worker_run(void *) {
    usleep(300000);
    atomic_store(&woken, true);
    sc2_wake(opened);
    return nullptr;
}

// Whether a child the program starts would see the connection: a variable left, or an fd it inherits.
static bool connection_leaks(const int files[3]) {
    const char *names[] = {"SC2_SHARED_FD", "SC2_COMMIT_FD", "SC2_INPUT_FD"};
    for (int index = 0; index < 3; index++)
        if (getenv(names[index]) || !(fcntl(files[index], F_GETFD) & FD_CLOEXEC))
            return true;
    return false;
}

// The program: shows what was typed, else "woken" once its thread is done, else "ready", or
// "leaks" when a child would see the connection. Typed text is also the path it drags, after a
// /; text starting with d shows "drag" alone, so later typing changes only the drag.
static int program_run(void) {
    int files[] = {atoi(getenv("SC2_SHARED_FD")), atoi(getenv("SC2_COMMIT_FD")), atoi(getenv("SC2_INPUT_FD"))};
    sc2_screen *screen = sc2_open();
    if (!screen)
        return 1;
    bool leaks = connection_leaks(files);
    opened = screen;
    pthread_t worker;
    pthread_create(&worker, nullptr, worker_run, nullptr);
    while (sc2_tick(screen)) {
        uint32_t typed = screen->text_write_index;
        screen->nodes[0] = (sc2_node){.kind = SC2_NODE_CELLS, .columns = COLUMNS, .rows = 1,
                                      .content_width = COLUMNS, .content_height = 1};
        const char *shown = leaks ? "leaks" : atomic_load(&woken) ? "woken" : "ready";
        bool dragging = typed && screen->text[0] == 'd';
        for (int column = 0; column < COLUMNS; column++)
            screen->cells[column] = dragging ? (column < 4 ? (uint32_t)"drag"[column] : ' ')
                                  : typed ? (column < (int)typed ? screen->text[column] : ' ')
                                          : (column < 5 ? (uint32_t)shown[column] : ' ');
        if (typed && typed < COLUMNS) {
            screen->drag[0] = '/';
            for (uint32_t index = 0; index < typed; index++)
                screen->drag[index + 1] = (uint8_t)screen->text[index];
            screen->drag[typed + 1] = 0;
            screen->drag_length = typed + 2;
            screen->drag_kind = SC2_DRAG_PATHS;
        }
    }
    sc2_close(screen);
    return 0;
}

static Hosted program_start(const char *self, uint32_t version) {
    Hosted hosted = {};
    int memory_file = memfd_create("contract-test", 0);
    ftruncate(memory_file, sizeof(sc2_shared));
    hosted.shared = mmap(nullptr, sizeof(sc2_shared), PROT_READ | PROT_WRITE, MAP_SHARED, memory_file, 0);
    hosted.shared->header = (sc2_header){.magic = SC2_MAGIC, .version = version};
    hosted.shared->incoming.columns = COLUMNS;
    hosted.shared->incoming.end_sequence = 3;  // ends from before the program opened; they must not end it
    hosted.shared->incoming.rows = 1;
    hosted.commit_event = eventfd(0, 0);
    hosted.input_event = eventfd(0, 0);
    int inherited[] = {memory_file, hosted.commit_event, hosted.input_event};
    const char *names[] = {"SC2_SHARED_FD", "SC2_COMMIT_FD", "SC2_INPUT_FD"};
    for (int index = 0; index < 3; index++) {
        char number[16];
        snprintf(number, sizeof number, "%d", inherited[index]);
        setenv(names[index], number, 1);
    }
    hosted.program_id = fork();
    if (hosted.program_id == 0) {
        execl(self, self, "program", (char *)nullptr);
        _exit(127);
    }
    close(memory_file);
    return hosted;
}

static bool commit_arrives(const Hosted *hosted) {
    struct pollfd waiting = {.fd = hosted->commit_event, .events = POLLIN};
    uint64_t count;
    return poll(&waiting, 1, WAIT_MILLISECONDS) > 0 && read(hosted->commit_event, &count, sizeof count) > 0;
}

// The committed cells as text, read from one whole commit.
static void committed_text(const Hosted *hosted, char *text) {
    const uint32_t *sequence = &hosted->shared->header.commit_sequence;
    for (;;) {
        uint32_t begun = sequence_read_begin(sequence);
        for (int column = 0; column < COLUMNS; column++)
            text[column] = (char)hosted->shared->committed.cells[column];
        text[COLUMNS] = 0;
        if (sequence_read_valid(sequence, begun))
            return;
        sched_yield();
    }
}

// True once a commit shows expected; false when commits stop coming first.
static bool commit_shows(const Hosted *hosted, const char *expected) {
    char text[COLUMNS + 1];
    while (commit_arrives(hosted)) {
        committed_text(hosted, text);
        if (strcmp(text, expected) == 0)
            return true;
    }
    return false;
}

// True once a whole commit's drag is the path expected, the one now included; false when commits
// stop coming first.
static bool drag_shows(const Hosted *hosted, const char *expected) {
    const uint32_t *sequence = &hosted->shared->header.commit_sequence;
    const sc2_screen *committed = &hosted->shared->committed;
    size_t length = strlen(expected) + 1;
    do {
        bool same;
        uint32_t begun;
        do {
            begun = sequence_read_begin(sequence);
            same = committed->drag_kind == SC2_DRAG_PATHS && committed->drag_length == length
                && memcmp(committed->drag, expected, length) == 0;
        } while (!sequence_read_valid(sequence, begun));
        if (same)
            return true;
    } while (commit_arrives(hosted));
    return false;
}

static void input_write(Hosted *hosted, const char *typed, bool closed) {
    sc2_screen *incoming = &hosted->shared->incoming;
    sequence_write_begin(&hosted->shared->header.input_sequence);
    for (const char *character = typed; *character; character++)
        incoming->text[incoming->text_write_index++ % SC2_TEXT_CAPACITY] = (uint8_t)*character;
    incoming->closed = closed;
    sequence_write_end(&hosted->shared->header.input_sequence);
    uint64_t one = 1;
    write(hosted->input_event, &one, sizeof one);
}

// The host's end-guest key.
static void end_write(Hosted *hosted) {
    sequence_write_begin(&hosted->shared->header.input_sequence);
    hosted->shared->incoming.end_sequence++;
    sequence_write_end(&hosted->shared->header.input_sequence);
    uint64_t one = 1;
    write(hosted->input_event, &one, sizeof one);
}

static int exit_status(pid_t program_id) {
    int status;
    for (int waited = 0; waited < WAIT_MILLISECONDS; waited += 10) {
        if (waitpid(program_id, &status, WNOHANG) == program_id)
            return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        usleep(10000);
    }
    kill(program_id, SIGKILL);
    waitpid(program_id, &status, 0);
    return -1;
}

int main(int argument_count, char **arguments) {
    if (argument_count > 1 && strcmp(arguments[1], "program") == 0)
        return program_run();

    unsetenv("SC2_SHARED_FD");
    check(sc2_open() == nullptr, "a program without a host fails to open");

    Hosted hosted = program_start(arguments[0], SC2_VERSION);
    check(commit_shows(&hosted, "ready   "), "the program's drawing arrives in a whole commit, and no child it starts sees the connection");
    check(commit_shows(&hosted, "woken   "), "the program's own thread wakes it through the input eventfd");

    input_write(&hosted, "hi", false);
    check(commit_shows(&hosted, "hi      "), "typed text wakes an idle program and reaches it");

    input_write(&hosted, "", true);
    check(exit_status(hosted.program_id) == 0, "closed ends the program");

    Hosted ended = program_start(arguments[0], SC2_VERSION);
    check(commit_shows(&ended, "ready   "), "an end from before the program opened does not end it");
    end_write(&ended);
    check(exit_status(ended.program_id) == 0, "the end-guest key ends the program");

    Hosted dragging = program_start(arguments[0], SC2_VERSION);
    check(commit_shows(&dragging, "ready   "), "a second program starts");
    input_write(&dragging, "d1", false);
    check(commit_shows(&dragging, "drag    ") && drag_shows(&dragging, "/d1"), "a commit carries the program's drag paths");
    input_write(&dragging, "2", false);
    check(drag_shows(&dragging, "/d12"), "a change to the drag paths alone is a commit");
    input_write(&dragging, "", true);
    check(exit_status(dragging.program_id) == 0, "closed ends it");

    Hosted wrong_version = program_start(arguments[0], SC2_VERSION + 1);
    check(exit_status(wrong_version.program_id) == 1, "a program refuses another contract version");

    return failures ? 1 : 0;
}
