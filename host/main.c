// sc2 PROGRAM [ARGUMENT...]: runs one sc*2 program and draws it in a Wayland window, panel or
// popup, as the program asks.
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <unistd.h>

#include "host.h"

enum {
    COMMIT_READ_PATIENCE = 100000000,  // nanoseconds a program may keep commit_sequence odd
    CLOSE_PATIENCE       = 2000,       // milliseconds a program may take to exit once closed
};

static Host host;

bool failed(const char *reason) {
    fprintf(stderr, "sc2: %s\n", reason);
    return false;
}

// Between input_begin and input_end the host writes incoming. The program only reads whole
// input, and is woken only when it changed.
void input_begin(Host *host) {
    memcpy(host->input_before, (const char *)host->incoming + INPUT_START, INPUT_SIZE);
    sequence_write_begin(&host->shared->header.input_sequence);
}

void input_end(Host *host) {
    sequence_write_end(&host->shared->header.input_sequence);
    if (memcmp(host->input_before, (const char *)host->incoming + INPUT_START, INPUT_SIZE) == 0)
        return;
    uint64_t one = 1;
    write(host->input_event, &one, sizeof one);
}

CommitRead commit_read_begin(const Host *host) {
    return (CommitRead){
        .begun = sequence_read_begin(&host->shared->header.commit_sequence),
        .deadline = now() + COMMIT_READ_PATIENCE,
    };
}

// After a try at reading committed: false once a try saw one whole commit, or once the program
// has kept commit_sequence odd past the patience, so it cannot hang the host; true to try again.
bool commit_read_retry(const Host *host, CommitRead *read) {
    const uint32_t *sequence = &host->shared->header.commit_sequence;
    read->whole = sequence_read_valid(sequence, read->begun);
    if (read->whole || now() > read->deadline)
        return false;
    sched_yield();
    read->begun = sequence_read_begin(sequence);
    return true;
}

static bool commit_take(Host *host, Commit *commit) {
    const sc2_screen *committed = host->committed;
    CommitRead read = commit_read_begin(host);
    do {
        memcpy(commit->title, committed->title, sizeof commit->title);
        memcpy(commit->app_id, committed->app_id, sizeof commit->app_id);
        commit->paste_request = committed->paste_request;
        commit->paste_request_data = committed->paste_request_data;
        commit->drop_preference = committed->drop_preference;
        commit->copy_sequence = committed->copy_sequence;
        commit->surface_columns = committed->surface_columns;
        commit->surface_rows = committed->surface_rows;
        commit->surface_kind = committed->surface_kind;
        commit->surface_position = committed->surface_position;
        commit->surface_close_on_leave = committed->surface_close_on_leave;
    } while (commit_read_retry(host, &read));
    commit->title[sizeof commit->title - 1] = 0;
    commit->app_id[sizeof commit->app_id - 1] = 0;
    return read.whole;
}

// Sealed, so the program cannot shrink the memory under the host's reads.
static bool shared_create(Host *host) {
    host->memory_file = memfd_create("sc2-shared", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (host->memory_file < 0 || ftruncate(host->memory_file, sizeof(sc2_shared)) < 0
        || fcntl(host->memory_file, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) < 0)
        return failed("cannot make the shared memory");
    void *address = mmap(nullptr, sizeof(sc2_shared), PROT_READ | PROT_WRITE, MAP_SHARED, host->memory_file, 0);
    if (address == MAP_FAILED)
        return failed("cannot map the shared memory");
    host->shared = address;
    host->shared->header = (sc2_header){.magic = SC2_MAGIC, .version = SC2_VERSION};
    host->screen = &host->shared->screen;
    host->incoming = &host->shared->incoming;
    host->committed = &host->shared->committed;
    host->incoming->mouse_node = SC2_MOUSE_OUTSIDE;
    return true;
}

static bool events_create(Host *host) {
    host->commit_event = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    host->input_event = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    host->repeat_timer = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);  // a release between poll and read disarms it
    if (host->commit_event < 0 || host->input_event < 0 || host->repeat_timer < 0)
        return failed("cannot make the events");
    return true;
}

// Between fork and exec only async-signal-safe calls, since the GPU may have started threads.
// False, with errno set, when command could not start; a close-on-exec pipe carries exec's errno.
static bool program_start(Host *host, char **command) {
    int inherited[] = {host->memory_file, host->commit_event, host->input_event};
    int report[2];
    const char *names[] = {"SC2_SHARED_FD", "SC2_COMMIT_FD", "SC2_INPUT_FD"};
    for (int index = 0; index < 3; index++) {
        char number[16];
        snprintf(number, sizeof number, "%d", inherited[index]);
        setenv(names[index], number, 1);
    }
    if (pipe2(report, O_CLOEXEC) < 0)
        return false;
    pid_t program = fork();
    int error = errno;  // fork's, or exec's once the pipe brings it
    if (program == 0) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);  // the program ends with its host
        for (int index = 0; index < 3; index++)
            fcntl(inherited[index], F_SETFD, 0);
        execvp(command[0], command);
        error = errno;
        write(report[1], &error, sizeof error);
        _exit(127);
    }
    close(report[1]);
    bool started = program > 0 && read(report[0], &error, sizeof error) != sizeof error;
    close(report[0]);
    if (!started) {
        if (program > 0)
            waitpid(program, nullptr, 0);
        errno = error;
        return false;
    }
    host->program_id = program;
    host->program_exit = (int)syscall(SYS_pidfd_open, program, 0);
    if (host->program_exit < 0) {
        kill(program, SIGKILL);
        waitpid(program, nullptr, 0);
        host->program_id = 0;
        return false;
    }
    return true;
}

// What the program's last whole commit asked to follow its exit. A hand-off's words go into
// host->words; one that is malformed is a return.
static uint8_t exit_take(Host *host) {
    const sc2_screen *committed = host->committed;
    uint16_t length;
    uint8_t kind;
    CommitRead read = commit_read_begin(host);
    do {
        kind = committed->exit_kind;
        length = committed->exit_command_length;
        memcpy(host->command, committed->exit_command, sizeof host->command);
    } while (commit_read_retry(host, &read));
    if (!read.whole || kind > SC2_EXIT_CLOSE)
        return SC2_EXIT_RETURN;
    if (kind != SC2_EXIT_HAND_OFF)
        return kind;
    uint32_t count = 0, at = 0;
    bool ended = length > 0 && length <= sizeof host->command && host->command[length - 1] == 0;
    while (ended && at < length && count < SC2_EXIT_WORD_CAPACITY) {
        host->words[count++] = &host->command[at];
        at += strlen(&host->command[at]) + 1;
    }
    host->words[count] = nullptr;
    if (!ended || at != length || !host->words[0][0]) {
        failed("the program's hand-off is malformed");
        return SC2_EXIT_RETURN;
    }
    return SC2_EXIT_HAND_OFF;
}

static void program_reap(Host *host) {
    int status = 0;
    waitpid(host->program_id, &status, 0);
    close(host->program_exit);
    host->program_id = 0;
    host->program_exit = -1;
    host->exit_status = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

// Zeroes the memory but the header, as for the first program, so the next one, or the prompt,
// starts as that did. The surface is placed again at the next commit.
void memory_restart(Host *host) {
    uint64_t count;
    graphics_wait(&host->graphics);
    buffer_destroy(&host->graphics, &host->drawing.pixels);  // the import pins the old pages
    memset(host->drawing.copied_images, 0, sizeof host->drawing.copied_images);
    int16_t mouse_column = host->incoming->mouse_column, mouse_row = host->incoming->mouse_row;

    input_begin(host);
    if (fallocate(host->memory_file, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, sizeof(sc2_header),
                  sizeof(sc2_shared) - sizeof(sc2_header)) < 0)
        memset(&host->shared->screen, 0, sizeof(sc2_shared) - sizeof(sc2_header));
    host->incoming->mouse_node = SC2_MOUSE_OUTSIDE;
    host->incoming->mouse_column = mouse_column;
    host->incoming->mouse_row = mouse_row;
    settings_update(host);
    window_resize(host);
    keyboard_restart(host);
    clipboard_restart(host);
    input_end(host);
    read(host->commit_event, &count, sizeof count);
    read(host->input_event, &count, sizeof count);
    host->window.placed = false;
}

static void start_failed(Host *host, const char *name, int error) {
    snprintf(host->prompt.message, sizeof host->prompt.message, "%s: %s", name,
             error == ENOENT ? "not found" : strerror(error));
    fprintf(stderr, "sc2: %s\n", host->prompt.message);
}

// The program in host->words takes the window; the prompt does when it cannot start.
static void guest_start(Host *host) {
    memory_restart(host);
    host->prompt.shown = false;
    const char *slash = strrchr(host->words[0], '/');
    host->window.file_name = slash ? slash + 1 : host->words[0];
    if (program_start(host, host->words))
        return;
    start_failed(host, host->words[0], errno);
    prompt_show(host);
}

// What follows a program's exit: the prompt, the next program, or the end. False to close.
static bool program_ended(Host *host) {
    bool drew = host->window.placed;
    program_reap(host);
    uint8_t kind = exit_take(host);
    if (kind == SC2_EXIT_CLOSE)
        return false;
    if (kind == SC2_EXIT_HAND_OFF) {
        guest_start(host);
        return true;
    }
    host->prompt.message[0] = 0;
    if (!drew)
        snprintf(host->prompt.message, sizeof host->prompt.message, "%.200s: not an sc2 program (exit %d)",
                 host->window.file_name, host->exit_status);
    prompt_show(host);
    return true;
}

// Vulkan's WSI reads the display too, so events may already sit in the queue: dispatch them
// before polling, and read through prepare/read so neither reader steals the other's events.
// Wayland callbacks run inside an input section, so they write incoming freely.
// Runs until the window closes; false when the compositor was lost.
static bool host_run(Host *host) {
    struct wl_display *display = host->display;
    uint64_t count;
    for (;;) {
        if (draw_due(host))
            draw_frame(host);

        input_begin(host);
        while (wl_display_prepare_read(display) != 0)
            wl_display_dispatch_pending(display);
        input_end(host);
        wl_display_flush(display);

        struct pollfd waiting[5 + CLIPBOARD_PIPE_CAPACITY] = {
            {.fd = wl_display_get_fd(display), .events = POLLIN},
            {.fd = host->commit_event, .events = POLLIN},
            {.fd = host->repeat_timer, .events = POLLIN},
            {.fd = host->program_exit, .events = POLLIN},
            {.fd = host->config.notify, .events = POLLIN},  // -1 is skipped
        };
        poll(waiting, 5 + clipboard_poll(host, &waiting[5]), -1);
        bool display_lost = false;
        if (waiting[0].revents)
            display_lost = wl_display_read_events(display) < 0;
        else
            wl_display_cancel_read(display);

        input_begin(host);
        display_lost |= wl_display_dispatch_pending(display) < 0;
        if (display_lost)
            host->incoming->closed = 1;
        Commit commit;
        bool placing = false;
        if (waiting[1].revents && read(host->commit_event, &count, sizeof count) > 0 && commit_take(host, &commit)) {
            clipboard_serve(host, &commit);
            window_name(host, commit.title, commit.app_id);
            placing = !host->window.placed;
        }
        if (waiting[2].revents && read(host->repeat_timer, &count, sizeof count) > 0)
            keyboard_repeat(host);
        clipboard_transfer(host);
        input_end(host);
        if (placing)
            window_place(host, &commit);
        if (waiting[4].revents)
            settings_reload(host);
        if (display_lost)
            return failed("lost the compositor");
        if (host->incoming->closed)
            return true;
        if (waiting[3].revents && !program_ended(host))
            return true;
        if (host->prompt.shown) {
            int typed = prompt_update(host);
            if (typed == PROMPT_CLOSE)
                return true;
            if (typed == PROMPT_RUN)
                guest_start(host);
        }
    }
}

static void host_close(Host *host) {
    graphics_wait(&host->graphics);
    draw_close(host);
    atlas_close(host);
    graphics_close(&host->graphics);
    font_close(&host->font);
    window_close(host);
    wayland_disconnect(host);
    settings_close(host);
    if (host->shared)
        munmap(host->shared, sizeof(sc2_shared));
}

// The program learns of a close through closed. One that has not exited after the patience is killed,
// so a program cannot keep its window from closing.
static int program_wait(Host *host) {
    if (host->program_id <= 0)
        return host->exit_status;
    input_begin(host);
    host->incoming->closed = 1;
    input_end(host);
    struct pollfd exited = {.fd = host->program_exit, .events = POLLIN};
    if (poll(&exited, 1, CLOSE_PATIENCE) <= 0)
        kill(host->program_id, SIGKILL);
    program_reap(host);
    return host->exit_status;
}

// sc2 [PROGRAM [ARGUMENT...]]: PROGRAM is the first guest; without it, the prompt is.
// sc2 --install and sc2 --uninstall put sc2 in ~/.local/bin and take it out.
static const char notices[] = {  // build.sh writes it
#embed "NOTICES"
    , 0};
static const char readme[] = {
#embed "../README.md"
    , 0};

int main(int argument_count, char **arguments) {
    if (argument_count == 2 && strcmp(arguments[1], "--license") == 0)
        return fputs(notices, stdout) == EOF;
    if (argument_count == 2 && strcmp(arguments[1], "--readme") == 0)
        return fputs(readme, stdout) == EOF;
    if (argument_count == 2 && strcmp(arguments[1], "--install") == 0)
        return install();
    if (argument_count == 2 && strcmp(arguments[1], "--uninstall") == 0)
        return uninstall();
    signal(SIGPIPE, SIG_IGN);  // a closed clipboard pipe fails with EPIPE instead
    char **command = argument_count > 1 ? arguments + 1 : nullptr;
    const char *slash = command ? strrchr(command[0], '/') : nullptr;
    host.window.scale = 120;
    host.program_exit = -1;
    bool started = shared_create(&host);
    if (started)
        settings_open(&host);
    started = started
        && events_create(&host)
        && wayland_connect(&host)
        && (font_load(&host.font, &host.settings.font, host.settings.font_size, host.window.scale)
            || failed(host.font.problem))
        && window_open(&host, !command ? "sc2" : slash ? slash + 1 : command[0]);
    bool running = started && command && program_start(&host, command);  // before the GPU starts its threads
    if (started && command && !running)
        start_failed(&host, command[0], errno);
    started = started && graphics_open(&host) && atlas_open(&host) && draw_open(&host);
    if (started && !running)
        prompt_show(&host);
    bool kept_display = started && host_run(&host);
    int status = program_wait(&host);
    host_close(&host);
    return kept_display ? status : 1;
}
