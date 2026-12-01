# Building on Linux

The platform this port is developed on: OpenGL and Vulkan both run the game. The shared requirements (32-bit, Python,
submodules, disc data) are in [BUILDING.md](BUILDING.md).

## SDL3

The game links SDL3 in statically, built from the submodule: `configure.py` builds it on the first configure (through
`tools/build_sdl_static.sh`, which can also be run by hand) into `build/sdl3-static/install`. That is why the binary needs no
SDL3 package to run -- the 32-bit SDL3 many 64-bit distributions do not carry included. The version is the repository's
rather than the distribution's, and the C++ runtime and libgcc are linked in too (`-static-libstdc++ -static-libgcc`). What SDL links inside (X11, Wayland, the audio servers) it loads from the desktop at run time, so those are
the only shared libraries left beside libc. `SDL_STATIC=0` links the system's shared SDL3 instead (a 32-bit package,
`SDL_PREFIX` for a custom install).

## bgfx, bx and bimg

32-bit static libraries, built once. The two flags are not optional — see below:

```sh
cd third_party/bgfx
make config=release32 -C .build/projects/gmake-linux-gcc -B \
  CXXFLAGS=-malign-double CPPFLAGS="-I$(cd ../.. && pwd)/tools/bgfx-vkpack"
cd ../..
python3 tools/check_bgfx_abi.py        # Init 128, VkSwapchainCreateInfoKHR 84
```

That is Linux's renderer set: OpenGL and Vulkan (bgfx's desktop default also carries its WebGPU loader). They land in
`third_party/bgfx/.build/linux32_gcc/bin`.

**Both flags are required, and they pull in opposite directions.** This port compiles with `-malign-double`, because
the retail data's layout needs it: `bgfx::Init` holds a `uint64_t`, and a library laid out with i386's 4-byte
alignment puts every field after it four bytes early, so bgfx reads the game's callback as its allocator and aborts in
`bx::alloc` before the first frame. But i386's default 4-byte alignment for a `uint64_t` is what `libvulkan.so` and
every driver were built with, so the same flag also moves Vulkan's own structures:

| | `sizeof(VkSwapchainCreateInfoKHR)` | `surface` at |
|---|---|---|
| `libvulkan.so` and the drivers | 84 | 12 |
| `-malign-double` alone | 88 | 16 |

A library built with the flag alone segfaults inside `libvulkan.so` on the first `vkCreateSwapchainKHR`: the loader
reads the padding at 12 as the surface handle. `tools/bgfx-vkpack/` carries a `vulkan-local/vulkan.h` that includes
bgfx's own vendored header under `#pragma pack(4)`, so Vulkan's structures keep the loader's layout while everything
bgfx shares with the game (`bgfx::Init`, `bgfx::Caps`) keeps the 8-byte alignment the game needs. Putting that
directory first on bgfx's include path is what the `CPPFLAGS` above does; the vendored headers stay untouched.
`tools/check_bgfx_abi.py` reads both sizes back out of the archive's DWARF and fails when either is wrong.

**This is Linux's problem only.** Windows' `vulkan-1.dll` is MSVC-built, and MSVC's x86 `uint64_t` is 8-byte aligned, so
`-malign-double` already matches it (88 bytes) and [BUILD_WINDOWS.md](BUILD_WINDOWS.md) builds bgfx without the shim. The
checker expects 84 on a Linux archive and 88 on a Windows one, told apart by the toolchain that built it.

bgfx compiles its GL renderer for one profile at a time — defining both `BGFX_CONFIG_RENDERER_OPENGL` and
`BGFX_CONFIG_RENDERER_OPENGLES` is a compile error — so an OpenGL ES platform (Android) takes:

```sh
make config=release32 -C .build/projects/gmake-linux-gcc -B bgfx \
  CPPFLAGS="-DBGFX_CONFIG_RENDERER_OPENGLES=1 -DBGFX_CONFIG_RENDERER_VULKAN=1"
python3 tools/build_shaders.py --platform android
```

`-B` is needed because the make project does not track the defines, and the game has to be relinked after. An ES build
needs the EGL and GLES development headers and libraries.

## The game

```sh
python3 -m venv .venv
.venv/bin/python -m pip install -r requirements.txt
PLATFORM=sdl3 .venv/bin/python configure.py
ninja game
```

`build/host/sdl3/game-with-data` is the result, and needs no SDL3 at run time (only the desktop's X11 and GL or Vulkan).
The game reads its files relative to the working directory, so run it
from `disc/` -- or point it at your own disc image, which needs no extraction (see
[Saves and settings](../README.md#saves-and-settings)):

```sh
cd disc
../build/host/sdl3/game-with-data
TWINSANITY_RENDERER=vulkan ../build/host/sdl3/game-with-data
../build/host/sdl3/game-with-data --disc "../Crash Twinsanity (Europe).iso"
../build/host/sdl3/game-with-data --disc "../Crash Twinsanity (Europe).iso" --verify-disc   # which dump it is
```

Renderers and shader blobs are [here](BUILDING.md#renderers).

## A build that carries none of the disc's data

`DATA=runtime` builds the same game with none of the retail data baked in: the disc's executable is read at the first start,
its data put where the code reads it, and every pointer in it pointed at this port's own function or at the image itself.

```sh
DATA=runtime PLATFORM=sdl3 .venv/bin/python configure.py
ninja game
build/host/sdl3/game-with-data --disc "../Crash Twinsanity (Europe).iso" --verify-data   # the load, then exit
```

`SLES_525.68` has to be the European release's (its SHA-1 is checked): the addresses in `tools/retail_symbols.h` are that
program's. A disc of another region carries another one, so the European file is named instead with `--exe SLES_525.68` (or
`TWINSANITY_EXE`), and the run plays that disc's data at its own field rate. More in [the README](../README.md#building-without-the-retail-data-dataruntime).

## Compiling without a platform layer

`PLATFORM=null .venv/bin/python configure.py` builds the same game C++ against the null platform with the system
compiler, and `ninja compile` checks that every TU compiles. How the decompilation and its tools work is in
[DEVELOPMENT.md](DEVELOPMENT.md).
