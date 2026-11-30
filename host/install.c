// `sc2 --install` and `--uninstall`, shaped like kippsrv's: the binary into ~/.local/bin, each path
// printed as it is written or removed.
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "forms.h"
#include "host.h"

static const char binaries_path[] = "~/.local/bin";
static const char binary_path[] = "~/.local/bin/sc2";

static bool expand(const char *path, char expanded[PATH_MAX]) {
    if (forms_path(path, expanded, PATH_MAX))
        return true;
    fprintf(stderr, "sc2: %s does not expand; is $HOME set?\n", path);
    return false;
}

// path's bytes, length set to their count; nullptr when unreadable.
static char *bytes_read(const char *path, size_t *length) {
    FILE *stream = fopen(path, "re");
    char *bytes = nullptr;
    long size;
    if (!stream)
        return nullptr;
    if (fseek(stream, 0, SEEK_END) == 0 && (size = ftell(stream)) >= 0 && fseek(stream, 0, SEEK_SET) == 0
        && (bytes = malloc((size_t)size + 1))) {
        if (fread(bytes, 1, (size_t)size, stream) == (size_t)size) {
            *length = (size_t)size;
        } else {
            free(bytes);
            bytes = nullptr;
        }
    }
    fclose(stream);
    return bytes;
}

// Staged beside target, synced and renamed over it, so a running copy keeps its old file and a
// link at target is replaced, not followed.
static bool publish(const char *target, const char *bytes, size_t length) {
    char staged[PATH_MAX + 16];
    snprintf(staged, sizeof staged, "%s.XXXXXX", target);
    int descriptor = mkostemp(staged, O_CLOEXEC);
    if (descriptor < 0)
        return false;
    size_t written = 0;
    while (written < length) {
        ssize_t count = write(descriptor, bytes + written, length - written);
        if (count > 0)
            written += (size_t)count;
        else if (count == 0 || errno != EINTR)
            break;
    }
    bool filled = written == length && fchmod(descriptor, 0755) == 0 && fsync(descriptor) == 0;
    filled = close(descriptor) == 0 && filled;
    if (!filled || rename(staged, target) != 0) {
        unlink(staged);
        return false;
    }
    return true;
}

static bool on_path(const char *folder) {
    const char *entry = getenv("PATH");
    size_t length = strlen(folder);
    while (entry && *entry) {
        if (strncmp(entry, folder, length) == 0 && (entry[length] == ':' || entry[length] == '\0'))
            return true;
        entry = strchr(entry, ':');
        entry = entry ? entry + 1 : nullptr;
    }
    return false;
}

int install(void) {
    char binaries[PATH_MAX], target[PATH_MAX], running[PATH_MAX];
    if (!expand(binaries_path, binaries) || !expand(binary_path, target))
        return 1;
    if (mkdir(binaries, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "sc2: cannot create %s (%s)\n", binaries, strerror(errno));
        return 1;
    }
    if (!realpath("/proc/self/exe", running) || strcmp(running, target) != 0) {
        size_t length;
        char *bytes = bytes_read("/proc/self/exe", &length);
        bool published = bytes && publish(target, bytes, length);
        free(bytes);
        if (!published) {
            fprintf(stderr, "sc2: cannot write %s\n", target);
            return 1;
        }
    }
    printf("  %s\n", target);
    if (!on_path(binaries))
        printf("  %s is not on your PATH. Add it:\n    export PATH=\"%s:$PATH\"\n", binaries, binaries);
    printf("installed. Run it as: sc2\n");
    return 0;
}

static int entry_remove(const char *path, const struct stat *status, int kind, struct FTW *walk) {
    (void)status, (void)kind, (void)walk;
    return remove(path);
}

// The binary and the config folder, which is the user's but sc2's alone.
int uninstall(void) {
    static const char *const owned[] = {binary_path, "~/.config/sc2"};
    char path[PATH_MAX];
    int removed = 0, failed = 0;
    for (size_t index = 0; index < sizeof owned / sizeof owned[0]; index++) {
        struct stat status;
        if (!expand(owned[index], path))
            return 1;
        if (lstat(path, &status) != 0)
            continue;
        if (S_ISDIR(status.st_mode) ? nftw(path, entry_remove, 16, FTW_DEPTH | FTW_PHYS) : unlink(path)) {
            fprintf(stderr, "  cannot remove %s\n", path);
            failed++;
            continue;
        }
        printf("  removed %s\n", path);
        removed++;
    }
    if (failed) {
        fprintf(stderr, "uninstall left files it had no rights to remove.\n");
        return 1;
    }
    printf(removed ? "uninstalled.\n" : "nothing of sc2 is here to remove.\n");
    return 0;
}
