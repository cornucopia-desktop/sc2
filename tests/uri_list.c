// The uri-list a drag sends and a drop is read from: paths survive the trip whole, and a list that
// is not plainly local files is never taken for paths.
#include <stdio.h>
#include <string.h>

#include "uri_list.h"

static int failures;

static void check(bool passed, const char *requirement) {
    printf("%s %s\n", passed ? "ok  " : "FAIL", requirement);
    failures += !passed;
}

static uint8_t list[4096], paths[4096];
static size_t list_length, paths_length;

static bool encodes(const char *given, size_t length) {
    return uri_list_encode((const uint8_t *)given, length, list, &list_length);
}

static bool decodes(const char *given) {
    return uri_list_decode((const uint8_t *)given, strlen(given), paths, &paths_length);
}

int main(void) {
    static const char odd[] = "/tmp/a b%c\n\r#ü/\x01\xff\0/plain\0";
    check(encodes(odd, sizeof odd - 1) && uri_list_decode(list, list_length, paths, &paths_length)
              && paths_length == sizeof odd - 1 && memcmp(paths, odd, paths_length) == 0,
          "paths with spaces, %, line breaks, # and any byte come back as they went");
    check(memchr(list, ' ', list_length) == nullptr && memcmp(list, "file:///tmp/a%20b%25c%0A%0D%23", 30) == 0,
          "a path is escaped into one line of a file URI");

    check(!encodes("relative\0", 9), "a relative path is never sent");
    check(!encodes("/a\0\0", 4), "an empty path is never sent");
    check(!encodes("/a", 2), "paths not ending in a 0 are never sent");
    check(!encodes("", 0), "no paths, no drag");

    check(decodes("# a comment\r\nfile:///a\r\n\r\nfile://localhost/b\n") && paths_length == 6
              && memcmp(paths, "/a\0/b\0", 6) == 0,
          "comments and blank lines are skipped, CRLF and LF both end a line, localhost is local");
    check(!decodes("file://elsewhere/a\r\n"), "a file on another host is not a path");
    check(!decodes("https://example.com/a\r\n"), "a web URI is not a path");
    check(!decodes("file:///a\r\nhttps://example.com/b\r\n"), "one foreign URI keeps the whole list from being paths");
    check(!decodes("file:///a%00b\r\n"), "an escaped 0 is refused, so a path never splits");
    check(!decodes("file:///a%4\r\n") && !decodes("file:///a%zz\r\n") && !decodes("file:///a%"), "a cut or bad escape is refused");
    check(!decodes("file:a\r\n") && !decodes("file://\r\n") && !decodes("file:///"), "a URI with no absolute path is refused");
    check(!decodes("") && !decodes("# only a comment\r\n"), "a list of no URIs is not paths");

    char in_place[] = "file:///x%20y\r\nfile:///z\r\n";
    size_t length;
    check(uri_list_decode((uint8_t *)in_place, strlen(in_place), (uint8_t *)in_place, &length)
              && length == 8 && memcmp(in_place, "/x y\0/z\0", 8) == 0,
          "a list decodes in place");
    return failures ? 1 : 0;
}
