#!/usr/bin/env bash
# Checks the promises bindings and hosts rely on. Run after ./build.sh.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="$ROOT/build"

echo "sc2.h parses as strict C99"
echo '#include "sc2.h"' | clang -std=c99 -pedantic-errors -Werror -fsyntax-only -I "$ROOT/include" -x c -

echo "sc2.h parses as C++"
echo '#include "sc2.h"' | clang -std=c++17 -pedantic-errors -Werror -fsyntax-only -I "$ROOT/include" -x c++ -

echo "libsc2.so and libsc2.a export only sc2_*"
extra="$( { nm -D --defined-only "$BUILD/libsc2.so"; nm -g --defined-only "$BUILD/libsc2.a"; } \
    | awk 'NF == 3 { print $3 }' | grep -v '^sc2_' || true)"
if [ -n "$extra" ]; then
    echo "unexpected exports:" >&2
    echo "$extra" >&2
    exit 1
fi

echo "the uri-list a drag sends and a drop is read from"
"${CC:-clang}" -std=c23 -Wall -Wextra -fsanitize=address,undefined -I "$ROOT/host" \
    "$ROOT/tests/uri_list.c" "$ROOT/host/uri_list.c" -o "$BUILD/uri_list"
"$BUILD/uri_list"

echo "the contract between libsc2 and a host"
"${CC:-clang}" -std=c23 -D_GNU_SOURCE -Wall -Wextra -I "$ROOT/include" -I "$ROOT/libsc2" \
    "$ROOT/tests/contract.c" "$BUILD/libsc2.a" -o "$BUILD/contract"
"$BUILD/contract"

if [ -n "${WAYLAND_DISPLAY:-}" ]; then
    echo "sc2 survives programs that break the contract (each opens a window for 2 s)"
    "${CC:-clang}" -std=c99 -Wall -Wextra -I "$ROOT/include" "$ROOT/tests/hostile.c" "$BUILD/libsc2.a" \
        -o "$BUILD/hostile"
    for mode in garbage shrink; do
        status=0
        timeout 20 "$BUILD/sc2" "$BUILD/hostile" "$mode" || status=$?
        if [ "$status" -ne 0 ]; then
            echo "FAIL sc2 with a $mode program: exit $status" >&2
            exit 1
        fi
        echo "ok   $mode"
    done
    status=0
    timeout 6 "$BUILD/sc2" "$BUILD/hostile" stuck || status=$?
    if [ "$status" -ne 124 ]; then  # still on its prompt when the timeout ends it
        echo "FAIL sc2 with a stuck program: exit $status, not back on the prompt" >&2
        exit 1
    fi
    echo "ok   stuck"

    echo "sc2 hands its window from program to program: popup, window, popups, panel (one window, 8 s)"
    "${CC:-clang}" -std=c99 -Wall -Wextra -I "$ROOT/include" "$ROOT/tests/hand_off.c" "$BUILD/libsc2.a" \
        -o "$BUILD/hand_off"
    status=0
    timeout 60 "$BUILD/sc2" "$BUILD/hand_off" 0 || status=$?
    if [ "$status" -ne 0 ]; then
        echo "FAIL sc2 handing the window on: exit $status" >&2
        exit 1
    fi
    echo "ok   hand-off"

    echo "sc2 shows its prompt with no program, and when a program cannot start (three windows, 3 s each)"
    prompted() {  # COMMAND... : sc2 COMMAND is still up when the timeout ends it, and said why
        local said status=0
        said="$(timeout 3 "$BUILD/sc2" "$@" 2>&1)" || status=$?
        if [ "$status" -ne 124 ] || ! grep -q "${expected:-.}" <<< "${said:-.}"; then
            echo "FAIL sc2 $*: exit $status, said: $said" >&2
            exit 1
        fi
    }
    expected="" prompted
    expected="sc2: /nowhere/program: not found" prompted /nowhere/program
    expected="sc2: /nowhere/program: not found" prompted "$BUILD/hand_off" nowhere
    echo "ok   prompt"

    echo "sc2 reads sc2.conf, follows its from, and reloads when that file changes (two more windows)"
    "${CC:-clang}" -std=c99 -Wall -Wextra -I "$ROOT/include" "$ROOT/tests/look.c" "$BUILD/libsc2.a" \
        -o "$BUILD/look"
    config="$(mktemp -d)"
    trap 'rm -rf "$config"' EXIT
    mkdir "$config/sc2"
    scheme() { for digit in 0 1 2 3 4 5 6 7 8 9 a b c d e f; do echo "base0$digit: \"$1\""; done; }
    scheme 112233 > "$config/one.yaml"
    scheme 445566 > "$config/two.yaml"
    echo "(look :theme \"$config/one.yaml\")" > "$config/global.conf"
    echo "(look :theme (from \"$config/global.conf\" :theme) :cells 24)" > "$config/sc2/sc2.conf"
    XDG_CONFIG_HOME="$config" timeout 20 "$BUILD/sc2" "$BUILD/look" change > "$config/seen" &
    running=$!
    for _ in $(seq 100); do [ -s "$config/seen" ] && break; sleep 0.1; done
    echo "(look :theme \"$config/two.yaml\")" > "$config/global.conf.new"
    mv "$config/global.conf.new" "$config/global.conf"  # as an editor saves
    status=0
    wait "$running" || status=$?
    if [ "$status" -ne 0 ] || [ "$(cat "$config/seen")" != "$(printf '112233ff\n445566ff')" ]; then
        echo "FAIL sc2.conf reload: exit $status, saw $(tr '\n' ' ' < "$config/seen")" >&2
        exit 1
    fi
    echo "ok   reload"

    echo "sc2 runs on its defaults when sc2.conf is broken"
    for broken in '(look :theme' \
        '(look :font "/nowhere.ttf" :cells big :theme "/nowhere.yaml") (window :columns -3) (mouse :cursor-theme (a b))'; do
        echo "$broken" > "$config/sc2/sc2.conf"
        status=0
        XDG_CONFIG_HOME="$config" timeout 20 "$BUILD/sc2" "$BUILD/look" once > "$config/seen" 2> /dev/null || status=$?
        if [ "$status" -ne 0 ] || [ "$(cat "$config/seen")" != 282828ff ]; then
            echo "FAIL sc2 with sc2.conf $broken: exit $status, saw $(cat "$config/seen")" >&2
            exit 1
        fi
    done
    echo "ok   broken"

    echo "sc2 falls back to its built-in Go Mono and says where to set :font; a missing scheme is quiet"
    font="$(find /usr/share/fonts -name '*.ttf' -print -quit)"
    fallback() {  # CONFIG EXPECTED SAID: sc2 with sc2.conf CONFIG shows font EXPECTED; SAID is in its stderr, or "" for nothing
        echo "$1" > "$config/sc2/sc2.conf"
        local status=0
        XDG_CONFIG_HOME="$config" timeout 20 "$BUILD/sc2" "$BUILD/look" font > "$config/seen" 2> "$config/said" || status=$?
        if [ "$status" -ne 0 ] || [ "$(cat "$config/seen")" != "$2" ] \
            || { [ -n "$3" ] && ! grep -qF "$3" "$config/said"; } || { [ -z "$3" ] && [ -s "$config/said" ]; }; then
            echo "FAIL sc2 with sc2.conf $1: exit $status, font $(cat "$config/seen"), said $(cat "$config/said")" >&2
            exit 1
        fi
    }
    fallback '(look :cells 20)' built-in "no :font, so the built-in Go Mono; set :font in ~/.config/sc2/sc2.conf"
    fallback '(look :font "/nowhere.ttf")' built-in "no usable font at /nowhere.ttf, so the built-in Go Mono"
    fallback "(look :font \"$font\" :theme \"/nowhere.yaml\")" "file $font" ""
    echo "ok   font fallback"
else
    echo "skipped sc2 against programs that break the contract: needs a Wayland session"
fi

echo "all passed"
