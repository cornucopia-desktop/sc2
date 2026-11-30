# sc\*2

sc\*2 (shared cell screen contract) lets a program describe its screen in shared
memory as a tree of nodes holding cell grids and images. A host reads that memory,
draws it, and writes the input back. The program makes no draw calls and sends no
messages: it writes its screen and calls `sc2_tick` once per frame.

This repo has three parts:

- `include/`: the contract. `sc2.h` is the shared memory layout, and
  `contract.md` has the rules for anyone writing their own host.
- `libsc2/`: the small library programs link. It has no Wayland and no GPU code.
- `host/`: `sc2`, a reference host that draws one program in a Wayland
  window with Vulkan and FreeType.

## Build

You need clang, pkg-config, glslc, and the development files for wayland-client,
wayland-cursor, xkbcommon and vulkan.

```
./download-deps.sh   # wayland-protocols, wlr-protocols and FreeType into vendor/
./build.sh
```

## Run

```
build/sc2 build/examples/hello
build/sc2 build/examples/image
```

`sc2 --install` puts sc2 in `~/.local/bin` and `--uninstall` takes it and `~/.config/sc2` out;
`--license` prints its license and those of what it has built in, and `--readme` this file.

`sc2 [PROGRAM [ARGUMENT...]]` starts the program and shows it in a window, panel
or popup as the program asks (`include/contract.md`, "Placement"). The window
outlives it, as a terminal outlives what runs in it. A program can hand the
window to the next one, or close it; one that just exits brings back sc2's
prompt, a centered line where you type the next command (words split on
spaces, no shell). Ctrl+D on an empty line, or Ctrl+Shift+Q, closes the window. `sc2` alone
starts on the prompt. sc2 exits with the last program's exit status.

## A program

```c
#include <sc2.h>

int main(void) {
    sc2_screen *screen = sc2_open();
    if (!screen)
        return 1;
    const char *text = "hello";
    while (sc2_tick(screen)) {
        screen->styles[1] = (sc2_style){.foreground = screen->host_palette[5], .background = screen->host_palette[0]};
        screen->nodes[0] = (sc2_node){.kind = SC2_NODE_CELLS,
                                      .content_width = screen->columns, .content_height = screen->rows};
        for (int index = 0; text[index]; index++)
            screen->cells[index] = (sc2_cell)text[index] << SC2_CELL_CODEPOINT_SHIFT | 1u << SC2_CELL_STYLE_SHIFT;
    }
    sc2_close(screen);
    return 0;
}
```

```
cc -std=c99 -I include program.c build/libsc2.a -o program
build/sc2 ./program
```

`examples/` has two larger programs: `hello` covers typing, the mouse, scrolling,
the clipboard and zoom, and `image` covers pixel nodes and dragging.

## Settings

The host owns the font, size and colors; programs follow them. Ctrl+=, Ctrl+- and
Ctrl+0 zoom, and Ctrl+Shift+Q ends the program, or at the prompt closes the window; programs
never see these keys.
sc2 reads `~/.config/sc2/sc2.conf`, and reads it again when it changes. `examples/sc2.conf`
lists every value with its default. Without `:font`, or when that font will not load, sc2 draws
in a built-in Go Mono with Latin only and says where to set `:font`; without `:theme`, or when
that file is missing, its colors are a built-in gruvbox dark.

## Tests

```
tests/run.sh
```

The contract tests need no display. The tests that run programs under sc2
need a Wayland session and are skipped without one.

This was previously called omni when in development.
## License

GPLv3, in `LICENSE`.
