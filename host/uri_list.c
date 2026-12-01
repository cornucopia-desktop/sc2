#include <string.h>

#include "uri_list.h"

static const char hex_digits[] = "0123456789ABCDEF";

// RFC 3986's unreserved characters, and / between path segments.
static bool kept(uint8_t byte) {
    return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9')
        || byte == '-' || byte == '.' || byte == '_' || byte == '~' || byte == '/';
}

bool uri_list_encode(const uint8_t *paths, size_t length, uint8_t *list, size_t *list_length) {
    size_t written = 0;
    if (length == 0 || paths[length - 1] != 0)
        return false;
    for (size_t start = 0; start < length;) {
        const uint8_t *end = memchr(paths + start, 0, length - start);
        size_t path_length = (size_t)(end - (paths + start));
        if (path_length == 0 || paths[start] != '/')
            return false;
        memcpy(list + written, "file://", 7);
        written += 7;
        for (size_t index = start; index < start + path_length; index++) {
            uint8_t byte = paths[index];
            if (kept(byte)) {
                list[written++] = byte;
            } else {
                list[written++] = '%';
                list[written++] = hex_digits[byte >> 4];
                list[written++] = hex_digits[byte & 15];
            }
        }
        list[written++] = '\r';
        list[written++] = '\n';
        start += path_length + 1;
    }
    *list_length = written;
    return true;
}

static int hex_value(uint8_t digit) {
    if (digit >= '0' && digit <= '9')
        return digit - '0';
    if (digit >= 'a' && digit <= 'f')
        return digit - 'a' + 10;
    if (digit >= 'A' && digit <= 'F')
        return digit - 'A' + 10;
    return -1;
}

// The path a local file URI names, after "file://" and an empty or localhost authority.
static bool uri_path(const uint8_t *uri, size_t length, size_t *path_start) {
    static const char localhost[] = "file://localhost/";
    if (length > 8 && memcmp(uri, "file:///", 8) == 0) {
        *path_start = 7;
        return true;
    }
    if (length > sizeof localhost - 1 && memcmp(uri, localhost, sizeof localhost - 1) == 0) {
        *path_start = sizeof localhost - 2;
        return true;
    }
    return false;
}

bool uri_list_decode(const uint8_t *list, size_t length, uint8_t *paths, size_t *paths_length) {
    size_t written = 0, count = 0;
    for (size_t start = 0; start < length;) {
        const uint8_t *found = memchr(list + start, '\n', length - start);
        size_t line_end = found ? (size_t)(found - list) : length;
        size_t next = found ? line_end + 1 : length;
        if (line_end > start && list[line_end - 1] == '\r')
            line_end--;
        if (line_end == start || list[start] == '#') {
            start = next;
            continue;
        }
        size_t path_start;
        if (!uri_path(list + start, line_end - start, &path_start))
            return false;
        // written never passes the read position, so list and paths may be one buffer
        for (size_t index = start + path_start; index < line_end; index++) {
            uint8_t byte = list[index];
            if (byte == '%') {
                int high = index + 2 < line_end ? hex_value(list[index + 1]) : -1;
                int low = high >= 0 ? hex_value(list[index + 2]) : -1;
                if (low < 0)
                    return false;
                byte = (uint8_t)(high * 16 + low);
                index += 2;
            }
            if (byte == 0)
                return false;
            paths[written++] = byte;
        }
        paths[written++] = 0;
        count++;
        start = next;
    }
    *paths_length = written;
    return count > 0;
}
