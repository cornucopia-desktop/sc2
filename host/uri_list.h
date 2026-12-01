// text/uri-list (RFC 2483) and paths: a drag sends one, a drop of local files arrives as paths.
#pragma once
#include <stddef.h>
#include <stdint.h>

// The most bytes paths of length bytes take as a uri-list: every byte escaped, and a "file://"
// and a line end for each path, which is at least two bytes.
#define URI_LIST_SIZE(length) ((length) * 3 + ((length) / 2 + 1) * 9)

// paths, each absolute and ending in a 0, as file URIs, a line each, into list, which holds
// URI_LIST_SIZE(length) bytes. False, and nothing to send, when paths is not that or is empty.
bool uri_list_encode(const uint8_t *paths, size_t length, uint8_t *list, size_t *list_length);

// A uri-list whose every URI is a local file, as absolute paths each ending in a 0, into paths,
// which holds length bytes and may be list itself. False when any URI is not one, a path holds a
// 0, or there are none.
bool uri_list_decode(const uint8_t *list, size_t length, uint8_t *paths, size_t *paths_length);
