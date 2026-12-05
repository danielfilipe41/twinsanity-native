#!/usr/bin/env python3
"""Writes build.ninja and build/compile_commands.json. The retail executable is split into asm first (tools/split.py), then
`ninja` assembles it, compiles src/ and links build/SLES_525.68.elf with PS2SDK in place of the Sony SDK functions ps2sdk.txt
lists.

    python configure.py [--matching]

--matching links the asm alone (no src/, no PS2SDK), for `ninja check`, which compares the load image with the retail one.
PROFILE=1 (a web build) keeps the wasm's function names, so a profiler reading a phone's frame says the C++ function it was
in instead of wasm-function[1234]. That is a name table in the wasm: nothing about the code or its speed changes.

PLATFORM (an environment variable, ps2 by default) picks the platform layer's side in src/platform/. Where the toolchain is comes
from tools/local_config.py ($PS2DEV, local.json, else /usr/local/ps2dev or C:/ps2dev). The commands run the tools with the
Python running this script, so the same works on Linux and Windows (where ninja runs commands without a shell).

TARGET (an environment variable, windows on a Windows host and linux elsewhere) picks the host build's target: linux is the
32-bit x86 build with the system's g++, windows the 32-bit MinGW build of the same sdl3 platform ($CXX crosses to it from
Linux). PLATFORM=web writes the wasm32 (Emscripten) build.
"""
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE / "tools"))
import local_config
import toolchain_dlls

WINDOWS = os.name == "nt"
PS2SDK = local_config.ps2sdk()

# The asm keeps the game's own calling convention (the EABI with 64 bit registers, float arguments from $f12 on), but it's
# assembled as n32, the ABI of the C++ and PS2SDK's libraries, since the linker takes one ABI. splat names registers the n32 way
ASFLAGS = ["-EL", "-march=r5900", "-mabi=n32", "-msingle-float", "-G0", "-no-pad-sections", "-I", "include", "-I", "."]
# C++ is PS2SDK's n32: EABI's stack is only kept 8 byte aligned by GCC, and the retail code (lq/sq) needs 16. The two agree on
# integer and pointer arguments; calls mixing ints and floats go through thunks (see docs/DEVELOPMENT.md). The retail code
# expects $f20-$f31 kept across calls, n32 only the even ones: GCC 15 accepts -fcall-saved-$f21... and still uses the odd
# ones without saving them (RigidBody::Step clobbered StepPhysicsWorld's $f21), so the C++ doesn't use them at all. C++26 for
# asm statements made of constant expressions (abi.h's thunks). The retail code's divisions don't trap on 0
CALL_SAVED_FPRS = [f"-ffixed-$f{n}" for n in range(21, 32, 2)]
CXXFLAGS = (["-march=r5900", "-mabi=n32", "-msingle-float", "-mno-abicalls", "-G0", "-O2", "-std=gnu++26", "-D_EE",
             "-fno-exceptions", "-fno-rtti", "-fno-threadsafe-statics", "-fno-asynchronous-unwind-tables", "-fno-common",
             "-fno-strict-aliasing", "-ffunction-sections", "-mno-check-zero-division", "-ffp-contract=off",
             "-fno-delete-null-pointer-checks", "-Wall", "-Wno-invalid-offsetof"] + CALL_SAVED_FPRS +
            ["-Iinclude", f"-I{PS2SDK}/ee/include", f"-I{PS2SDK}/common/include"])

# NAME=value arguments set the environment variables below, so a ninja rule can pass them on every shell (inline VAR=x cmd is
# no cmd.exe syntax). --signature prints the configuration line tools/build.py compares build.ninja's header with
for _arg in sys.argv[1:]:
    if "=" in _arg and not _arg.startswith("-"):
        os.environ[_arg.split("=", 1)[0]] = _arg.split("=", 1)[1]

# Every input that changes what build.ninja says: the header of each writer (and tools/build.py) records them, with the defaults
# resolved so that the generator re-running itself with the values spelled out writes the same header
_SIGNATURE_ENV = ["CXX", "EMXX", "SDL_STATIC", "SDL_PREFIX", "BGFX_PREFIX", "BGFX_WEB_PREFIX"]


def config_signature(matching=False):
    platform = os.environ.get("PLATFORM", "ps2")
    parts = [f"os={os.name}", f"platform={platform}"]
    if platform in ("null", "sdl3"):
        parts.append("target=" + os.environ.get("TARGET", "windows" if os.name == "nt" else "linux"))
    else:
        matching = matching and platform == "ps2"
    parts.append(f"matching={int(matching)}")
    parts += [f"{name.lower()}={os.environ.get(name, '')}" for name in ("DATA", "WEBGPU", "PROFILE")]
    parts += [f"{name}={os.environ[name]}" for name in _SIGNATURE_ENV if name in os.environ]
    return "# config: " + " ".join(parts)


PLATFORM = os.environ.get("PLATFORM", "ps2")
TARGET = os.environ.get("TARGET", "windows" if os.name == "nt" else "linux")
WINDOWS = TARGET == "windows"
# DATA=runtime: a host build that links none of the retail data and reads it out of the player's own SLES_525.68 at the
# first start (src/platform/null/retaildata.cpp). Every other build bakes the split's data in, as before
RUNTIME_DATA = os.environ.get("DATA") == "runtime"
RUNTIME_DATA_FLAGS = ["-DTWINSANITY_RUNTIME_DATA", f"-I{(HERE / 'tools').as_posix()}",
                      f"-I{(HERE / 'build' / 'host' / 'runtime').as_posix()}"] if RUNTIME_DATA else []
# PROFILE=1 (PLATFORM=web): the link keeps the wasm's function names for a profiler (see the docstring)
PROFILE = os.environ.get("PROFILE") == "1"
# WEBGPU=1 (PLATFORM=web): the page can run bgfx's WebGPU renderer as well as WebGL. The module never suspends: bgfx waits
# on the browser (wgpuInstanceWaitAny) only to get an adapter and a device, so the page (web/shell.html) makes the device
# itself and the game hands it to bgfx as an external one (bgfx_context.cpp), and the GPU timer's readback takes bgfx's
# asynchronous path. That is why there is no Asyncify in this build. The published page is still one WebGL build that plays
# everywhere; a comparison build is made locally with WEBGPU=1 and opened as ?renderer=webgpu (or ?renderer=webgl, for the
# same module's other renderer)
WEBGPU = os.environ.get("WEBGPU") == "1"

# Host builds (PLATFORM=null/sdl3): 32-bit x86 keeps the retail 32-bit-pointer layouts, so CHECK_SIZE/OFFSET hold.
# -malign-double matches the MIPS ABI's 8-byte doubles; SSE2 avoids x87 extended precision. No -mno-check-zero-division:
# x86 idiv traps on zero by hardware (retail didn't); game code guards its divisors in practice. -no-pie: the retail data
# holds absolute addresses (jump tables, baked pointers) that only make sense at a fixed load base
HOST = PLATFORM in ("null", "sdl3")
# The web: Emscripten, wasm32. It builds the same sdl3 platform layer (src/platform/sdl3 over the null stubs) and the game's
# C++, and its renderers are WebGL (bgfx's GL ES) and WebGPU -- see tools/build_shaders.py's web backends
WEB = PLATFORM == "web"
HOST_CXXFLAGS = (["-m32", "-malign-double", "-msse2", "-mfpmath=sse", "-O2", "-g", "-std=gnu++26", "-fno-pie",
                  "-fno-exceptions", "-fno-rtti", "-fno-threadsafe-statics", "-fno-asynchronous-unwind-tables",
                  "-fno-common", "-fno-strict-aliasing", "-ffunction-sections",
                  "-ffp-contract=off", "-fno-delete-null-pointer-checks", "-Wall", "-Wno-invalid-offsetof",
                  # A crash under gdb wants a real stack: the host build keeps frame pointers and unwind info
                  "-fasynchronous-unwind-tables", "-fno-omit-frame-pointer",
                  "-Iinclude", "-Iinclude/host", "-Ithird_party/miniz"])


def quote(argument):
    """An argument of a ninja command: POSIX ninja runs commands through /bin/sh, Windows' straight through CreateProcess"""
    if WINDOWS:
        return f'"{argument}"' if re.search(r'[\s"]', argument) else argument

    return argument if re.fullmatch(r"[\w@%+=:,./-]+", argument) else "'" + argument.replace("'", "'\\''") + "'"


def command(arguments):
    return " ".join(quote(argument).replace("$", "$$") for argument in arguments)


def toolchain_library_dirs():
    """Where the toolchain's newlib and libgcc are: the link runs ld, which isn't told by gcc's driver"""
    dirs = []
    for name in ("libc_nano.a", "libgcc.a"):
        try:
            result = subprocess.run([local_config.ee_tool("gcc"), f"-print-file-name={name}"], capture_output=True, text=True,
                                    timeout=60)
        except (OSError, subprocess.TimeoutExpired):
            continue

        path = Path(result.stdout.strip())
        if path.is_absolute() and path.exists():
            dirs.append(Path(os.path.normpath(path.parent)).as_posix())

    return dirs


def toolchain_includes():
    """Where the toolchain's g++ looks for its own headers (the C++ library's, newlib's), for the editors' code models: clangd
    (with another target) and VS Code's C/C++ extension don't ask a cross compiler for them"""
    try:
        result = subprocess.run([local_config.ee_tool("g++"), "-E", "-v", "-x", "c++", os.devnull], capture_output=True,
                                text=True, timeout=60)
    except (OSError, subprocess.TimeoutExpired):
        return []

    lines = result.stderr.splitlines()
    if "#include <...> search starts here:" not in lines:
        return []

    start = lines.index("#include <...> search starts here:") + 1
    end = lines.index("End of search list.", start)
    return [Path(os.path.normpath(line.strip())).as_posix() for line in lines[start:end]]


# The static SDL3 a Linux host build links in (tools/build_sdl_static.sh writes it). Linking it is the default, so the
# binary runs on a machine with no SDL3 package -- a 64-bit distribution rarely has the 32-bit one, which the port needs.
# $SDL_PREFIX names another install, SDL_STATIC=0 links the system's shared SDL3 instead
SDL_STATIC_INSTALL = HERE / "build" / "sdl3-static" / "install"


def build_sdl_static():
    """Builds the static SDL3 (tools/build_sdl_static.sh) into SDL_STATIC_INSTALL. configure.py runs it itself, so a
    checkout needs no step before the first configure; the script is the same one a person can run by hand, and it leaves
    the install in place for every later configure."""
    script = HERE / "tools" / "build_sdl_static.sh"
    if not script.is_file():
        raise SystemExit("SDL_STATIC: tools/build_sdl_static.sh is missing; set SDL_STATIC=0 to link the system's SDL3")
    print(f"SDL_STATIC: {SDL_STATIC_INSTALL.as_posix()}/lib/libSDL3.a is missing: building it with {script.name}",
          file=sys.stderr)
    # bash rather than the script's own shebang: the executable bit is not something a configure step can count on
    if subprocess.run(["bash", script.as_posix()]).returncode != 0:
        raise SystemExit("SDL_STATIC: tools/build_sdl_static.sh failed (it needs CMake and the 32-bit toolchain); set "
                         "SDL_STATIC=0 to link the system's SDL3")


def sdl_flags():
    """SDL3 compile and link flags for a 32-bit host build: $SDL_PREFIX (headers + 32-bit library) when set, else the
    static SDL3 this repository builds, else the system's. With SDL_STATIC the prefix's libSDL3.a is linked in whole; the
    drivers inside SDL (X11, Wayland, the audio servers) are dlopen'd from the desktop either way, so the game's only
    remaining run-time libraries are the desktop's own."""
    static = os.environ.get("SDL_STATIC", "1") != "0"
    prefix = os.environ.get("SDL_PREFIX")
    if prefix is None and static:
        # The checkout's own static SDL3, built here the first time: a fresh clone then needs no step between
        # `git submodule update --init` and configure
        local = SDL_STATIC_INSTALL / "lib" / "libSDL3.a"
        if not local.is_file():
            build_sdl_static()
        if not local.is_file():
            raise SystemExit("SDL_STATIC: the static SDL3 build produced no libSDL3.a; set SDL_STATIC=0 to link the "
                             "system's SDL3")
        prefix = SDL_STATIC_INSTALL.as_posix()
    elif prefix is None:
        prefix = "/usr"
    libdir = Path(prefix) / ("lib32" if (Path(prefix) / "lib32").is_dir() else "lib")
    cflags = [f"-I{prefix}/include/SDL3"]
    if not static:
        return cflags, [f"-L{libdir.as_posix()}", "-lSDL3"]
    if not (libdir / "libSDL3.a").is_file():
        build_sdl_static()
        if not (libdir / "libSDL3.a").is_file():
            raise SystemExit(f"SDL_STATIC: {libdir / 'libSDL3.a'} is still missing after the build; set SDL_STATIC=0 to link "
                             "the system's SDL3")
    # -Bstatic around SDL3's own archive only: the archive's backends dlopen their libraries, so X11/GL/the audio servers
    # stay the system's shared ones (and nothing has to be installed for them)
    return cflags, [f"-L{libdir.as_posix()}", "-Wl,-Bstatic", "-lSDL3", "-Wl,-Bdynamic", "-lm", "-ldl", "-lpthread"]


def bgfx_archives(directory, prefix="lib"):
    """The four static libraries a bgfx link uses, as paths rather than -l flags: ninja tracks the inputs of a build and not
    what a flag names, so without them a rebuilt library does not relink anything. That once ran a binary compiled against one
    bgfx::Init layout with a library built for another, and bgfx read the game's callback as its allocator and aborted before
    the first frame."""
    return [f"{directory}/{prefix}{name}Release.a" for name in ("bgfx", "bimg", "bimg_decode", "bx")]


def with_archive_inputs(lines, archives):
    """Puts the archives in every link edge's inputs (`build ...: link ... | archive`), so ninja relinks when one changes"""
    if not archives:
        return lines
    inputs = " " + " ".join(archives)
    return [f"{line} |{inputs}" if line.startswith("build ") and ": link " in line and " | " not in line else line
            for line in lines]


def CheckBgfxAbi(archive, what):
    """Refuses a libbgfx whose struct layout does not match this port's, as a build error rather than a crash at the first
    vkCreateSwapchainKHR (bgfx_flags' docstring has the two layouts and why they pull in opposite directions). The sizes are
    read back out of the archive's DWARF, so a library built without -malign-double and one built with it but without
    tools/bgfx-vkpack are both caught. A release build of bgfx carries no debug info; then there is nothing to read and the
    build goes on, which is also what a player's binary gets."""
    if not archive.is_file():
        return
    try:
        result = subprocess.run([sys.executable, str(HERE / "tools" / "check_bgfx_abi.py"), str(archive)],
                                capture_output=True, text=True, timeout=120)
    except (OSError, subprocess.TimeoutExpired) as error:
        print(f"configure: could not check {archive} ({error}); the build goes on", file=sys.stderr)
        return
    if result.returncode == 0:
        return
    for line in result.stdout.splitlines():
        print(f"configure: {line}", file=sys.stderr)
    raise SystemExit(f"configure: {what}'s bgfx has the wrong struct layout, so its Vulkan renderer would crash inside the "
                     f"driver on the first frame. Rebuild it with -malign-double and -I<repo>/tools/bgfx-vkpack on its "
                     f"include path (docs/BUILD_LINUX.md).")


def bgfx_flags():
    """bgfx+bx+bimg compile and link flags for a 32-bit host build. The libraries are built once from third_party/
    (bgfx's GENie flow: genie --gcc=linux-gcc gmake, then make config=release32 in third_party/bgfx/.build/projects/
    gmake-linux-gcc; the toolchain script already passes -m32 for the x32 platform) into .build/linux32_gcc/bin;
    SDL3 headers come from third_party/SDL, the link from the system's 32-bit SDL3.

    CXXFLAGS=-malign-double must be passed to that make, because it is what this game is compiled with (and what the MIPS ABI
    needs): bgfx::Init holds a uint64_t member, so a library laid out with i386's 4-byte alignment puts every field after it
    four bytes early, and bgfx then reads the game's callback as its allocator and aborts in bx::alloc before the first frame.
    bimg needs CXXFLAGS/CFLAGS=-DASTCENC_POPCNT=0 as well: its astc-encoder calls _mm_popcnt_u64, which GCC declares only for
    x86-64, so a 32-bit build of it does not compile otherwise.

    CPPFLAGS=-I<repo>/tools/bgfx-vkpack must be passed with it, on Linux. The same -malign-double also moves Vulkan's own
    structures off the layout libvulkan.so and every driver are built with (a VkSwapchainCreateInfoKHR of 88 bytes with
    `surface` at 16, where the ELF loader reads the 84-byte one with `surface` at 12), so the first vkCreateSwapchainKHR
    segfaults inside the loader. tools/bgfx-vkpack/vulkan-local/vulkan.h includes bgfx's own vendored header under
    #pragma pack(4), which is the ELF loader's ABI, while the structures bgfx shares with this game (bgfx::Init, bgfx::Caps)
    keep the 8-byte alignment it needs. Windows needs no shim: its vulkan-1.dll is MSVC-built, whose x86 uint64_t is
    8-byte aligned already (see main_windows). `python3 tools/check_bgfx_abi.py` checks both sizes in the built archive,
    expecting 84 for a Linux archive and 88 for a Windows one."""
    bgfx_lib = HERE / "third_party" / "bgfx" / ".build" / "linux32_gcc" / "bin"
    CheckBgfxAbi(bgfx_lib / "libbgfxRelease.a", "this host build")
    cflags = ["-DBX_CONFIG_DEBUG=0",
              "-Ithird_party/bgfx/include", "-Ithird_party/bx/include", "-Ithird_party/bimg/include",
              "-Ithird_party/SDL/include"]
    libs = [f"-L{bgfx_lib.as_posix()}", "-lbgfxRelease", "-lbimgRelease", "-lbimg_decodeRelease", "-lbxRelease",
            "-lX11", "-lGL", "-lpthread", "-ldl", "-lrt"]
    return cflags, libs


# wasm32 is 32-bit, so the retail pointer layouts hold, but there is no -m32 and no fixed load base: em++ makes a relocatable
# module. -ffp-contract=off and -fno-delete-null-pointer-checks are the retail arithmetic's, as on the other hosts. SDL3
# comes from the emsdk's port (-sUSE_SDL=3) rather than third_party/SDL: it carries the Emscripten backend. No -flto: the
# WEBGPU=1 build linked with it stops at start-up with "RuntimeError: unreachable" inside libc's printf_core and fopen
WEB_CXXFLAGS = ["-O3", "-std=gnu++26", "-fno-exceptions", "-fno-rtti", "-fno-threadsafe-statics", "-fno-common",
                # wasm SIMD128: the game's vector and colour loops are the arithmetic that carries the load (asset parsing,
                # texture converts, the renderer's transforms), and the browser has had it as a baseline feature for years
                "-msimd128",
                # Wasm atomics and bulk memory in every object: the threaded page (game-mt, below) links the same objects
                # into shared memory, which wasm-ld only allows when every one of them carries both. Without -pthread, so
                # nothing compiles differently for it (no __EMSCRIPTEN_PTHREADS__), and the other two links stay as they were.
                # bgfx, bx and bimg have to be built with both as well (BUILD_WEB.md, .github/workflows/pages.yml)
                "-matomics", "-mbulk-memory",
                "-fno-strict-aliasing", "-ffunction-sections", "-ffp-contract=off", "-fno-delete-null-pointer-checks",
                "-Wall", "-Wno-invalid-offsetof", "-Iinclude", "-Iinclude/host",
                "-Ithird_party/miniz",
                "-Ithird_party/bgfx/include", "-Ithird_party/bx/include", "-Ithird_party/bimg/include",
                "-sUSE_SDL=3"]


def web_bgfx_flags():
    """bgfx+bx+bimg for wasm32: bgfx's gmake-web project (genie --gcc=... then make in .build/projects/gmake-web) lands
    its libraries in .build/wasm32-emscripten/bin, or wherever $BGFX_WEB_PREFIX says"""
    prefix = Path(os.environ.get("BGFX_WEB_PREFIX", "third_party/bgfx/.build/wasm"))
    # The wasm libraries keep bgfx's own names (bgfxRelease.a, no lib prefix), so they are named by path rather than -l
    return [(prefix / "bin" / f"{name}Release.a").as_posix() for name in ("bgfx", "bimg", "bimg_decode", "bx")]


def main_windows():
    """Windows build (TARGET=windows, PLATFORM=sdl3): the same sdl3 platform layer and game C++ with a 32-bit MinGW
    compiler, so the retail 32-bit pointer layouts and absolute addresses hold. It is a console program: the port logs to
    stdout, and SDL_MAIN_HANDLED keeps the entry's own main instead of SDL's WinMain shim. Cross-compiling from Linux works
    with mingw-w64's i686 g++ ($CXX overrides the compiler); SDL3 comes from $SDL_PREFIX, bgfx+bx+bimg (bgfx's gmake-mingw-gcc
    project) from $BGFX_PREFIX. Renderers: Vulkan (the default), Direct3D 12, Direct3D 11 and OpenGL. Direct3D's DXBC
    blobs are checked in (tools/build_shaders.py --platform windows --d3d makes them on a Windows machine)"""
    if PLATFORM != "sdl3":
        raise SystemExit("TARGET=windows builds the sdl3 platform: PLATFORM=sdl3 TARGET=windows python configure.py")
    cxx_name = os.environ.get("CXX", "g++" if os.name == "nt" else "i686-w64-mingw32-g++")
    cxx = command([cxx_name])
    # A MinGW SDL3 install (MSYS2's /mingw32, Arch's mingw-w64-sdl3 at /usr/i686-w64-mingw32) when there is one, else a
    # source build's install prefix
    mingw_sysroot = Path("/usr/i686-w64-mingw32")
    sdl_prefix = os.environ.get("SDL_PREFIX", mingw_sysroot.as_posix() if (mingw_sysroot / "include" / "SDL3").is_dir()
                                else "third_party/SDL/install")
    bgfx_prefix = os.environ.get("BGFX_PREFIX", "third_party/bgfx/.build/win32_mingw-gcc")
    CheckBgfxAbi(HERE / bgfx_prefix / "bin" / "libbgfxRelease.a", "this Windows build")
    # Direct3D 11 and 12 take DXBC, which only a shaderc built for Windows makes (tools/build_shaders.py --d3d); the
    # blobs are optional, so the build carries the renderers only when the generated headers are there
    # The blobs are one generated set (tools/build_shaders.py writes every shader in one run), so the build takes them only
    # when the set is whole: the flat-shaded three are the newest mail, and a set made before them would leave the Direct3D
    # rows without bytecode
    shaders = HERE / "src" / "platform" / "sdl3" / "graphics" / "shaders"
    if (shaders / "vs_draw2d_dxbc.bin.h").is_file() and (shaders / "vs_draw3dflat_dxbc.bin.h").is_file():
        cflags_extra = ["-DTWINSANITY_HAVE_DXBC=1"]
    else:
        cflags_extra = []
    cflags = ["-O2", "-g", "-std=gnu++26", "-fno-exceptions", "-fno-rtti", "-fno-threadsafe-statics", "-fno-common",
              "-fno-strict-aliasing", "-ffunction-sections", "-ffp-contract=off", "-fno-delete-null-pointer-checks",
              "-fno-omit-frame-pointer", "-Wall", "-Wno-invalid-offsetof", "-Wno-attributes", "-msse2", "-mfpmath=sse",
              "-malign-double",
              "-DSDL_MAIN_HANDLED", "-Iinclude", "-Iinclude/host", "-Ithird_party/miniz",
              f"-I{sdl_prefix}/include",
              "-Ithird_party/bgfx/include", "-Ithird_party/bx/include", "-Ithird_party/bimg/include"] + cflags_extra
    # DATA=runtime: the image the loader fills at the first start, and the tables that name it (tools/retail_map.py)
    if RUNTIME_DATA:
        cflags += RUNTIME_DATA_FLAGS
    # SDL3 statically (the MinGW package ships both libSDL3.a and the DLL import library), so the build is one .exe. bgfx
    # dlopens vulkan-1.dll itself, so the Vulkan renderer needs no import library to link against.
    libs = [f"-L{sdl_prefix}/lib", "-Wl,-Bstatic", "-lSDL3", "-Wl,-Bdynamic",
            f"-L{bgfx_prefix}/bin", "-lbgfxRelease", "-lbimgRelease", "-lbimg_decodeRelease", "-lbxRelease",
            "-lopengl32", "-lgdi32", "-lole32", "-luuid", "-loleaut32", "-lm",
            # SDL3's own Windows dependencies (its MinGW build's SDL3.pc), and the C++ runtime linked in: one .exe to ship
            "-limm32", "-lwinmm", "-lversion", "-lsetupapi", "-ladvapi32", "-lshell32", "-luser32", "-lhid",
            "-lws2_32", "-lcomdlg32", "-ldinput8", "-ldxguid", "-luxtheme", "-lksuser",
            # the GCC runtime too, libwinpthread included: the .exe needs no DLLs beside it. -Bstatic is set last because the
            # -Bdynamic after SDL3 (which the import libraries need) leaves ld there for the runtime the driver adds
            "-static", "-static-libgcc", "-static-libstdc++", "-Wl,-Bstatic"]
    lines = [
        "# host platform: sdl3 (windows, 32-bit MinGW)",
        config_signature(),
        "ninja_required_version = 1.10",
        f"cxx = {cxx}",
        f"cxxflags = {command(cflags)}",
        f"ldflags = {command(libs)}",
        "",
        "rule cxx",
        "  command = $cxx $cxxflags -MMD -MF $out.d -c -o $out $in",
        "  depfile = $out.d",
        "  deps = gcc",
        "  description = CXX $in",
        "rule link",
        # PE's leading underscore and the retail asm labels spell some symbols differently: pe_link bridges them
        f"  command = {quote(sys.executable)} tools/pe_link.py --nm " + cxx_name.replace("g++", "nm") + " -- $cxx -o $out $in $ldflags",
        "  description = LINK $out",
        "rule hostdata",
        f"  command = {quote(sys.executable)} tools/host_data.py --coff --file $in $out.host.s && $cxx -c $out.host.s -o $out",
        "  description = HOSTDATA $in",
        "rule asmhost",
        "  command = $cxx -c -o $out $in",
        "  description = ASM $in",
        "rule configure",
        f"  command = {quote(sys.executable)} configure.py PLATFORM=sdl3 TARGET=windows{' DATA=runtime' if RUNTIME_DATA else ''}",
        "  generator = 1",
        "",
    ]
    sdl3_names = {path.name for path in (HERE / "src" / "platform" / "sdl3").rglob("*.cpp")} | {"sound.cpp"}
    src = sorted(path.relative_to(HERE).as_posix() for path in (HERE / "src").rglob("*.cpp")
                 if (path.relative_to(HERE / "src").parts[:1] != ("platform",)
                     or path.relative_to(HERE / "src").parts[1] == "sdl3")
                 and path.name not in ("bgfx_test.cpp", "draw2d_test.cpp", "screenfx_test.cpp", "shadows_test.cpp",
                                       "particles_test.cpp"))
    src += sorted(path.relative_to(HERE).as_posix() for path in (HERE / "src" / "platform" / "null").rglob("*.cpp")
                  if path.name not in sdl3_names)
    # The mods' zips (the community ships crates as one): miniz, compiled with the rest
    src.append("third_party/miniz/miniz.c")
    src_objects = []
    compile_commands = []
    for path in src:
        obj = f"build/win32/{path}.o"
        src_objects.append(obj)
        lines.append(f"build {obj}: cxx {path}")
        compile_commands.append({"directory": HERE.as_posix(), "file": path, "output": obj,
                                 "arguments": [cxx_name] + cflags + ["-c", "-o", obj, path]})
    data_objects = []
    if RUNTIME_DATA:
        # No baked data: the image's symbols and the host table are written from the checked-in symbol map, and the
        # loader fills the image out of the player's executable at the first start (src/platform/null/retaildata.cpp)
        subprocess.run([sys.executable, "tools/retail_map.py", "--emit", "build/host/runtime"], check=True)
        data_objects = ["build/win32/runtime/retail_code_table.cpp.o", "build/win32/runtime/retail_data_symbols.o"]
        lines += [
            "build build/win32/runtime/retail_code_table.cpp.o: cxx build/host/runtime/retail_code_table.cpp",
            "build build/win32/runtime/retail_data_symbols.o: asmhost build/host/runtime/retail_data_symbols.s | "
            "tools/retail_map.py",
            f"build build/win32/game-with-data.exe: link {' '.join(src_objects + data_objects)} | tools/pe_link.py",
            "build game: phony build/win32/game-with-data.exe",
        ]
    elif (HERE / "asm" / "data").is_dir():
        for path in sorted((HERE / "asm" / "data").rglob("*.s")):
            obj = f"build/win32/data/{path.stem}.o"
            data_objects.append(obj)
            lines.append(f"build {obj}: hostdata {path.relative_to(HERE).as_posix()} | tools/host_data.py")
        # The link itself is tools/pe_link.py's call (the leading-underscore bridge), so its edits relink
        lines.append(f"build build/win32/game-with-data.exe: link {' '.join(src_objects + data_objects)}"
                     " | tools/pe_link.py")
        lines.append("build game: phony build/win32/game-with-data.exe")
    # No code-only link edge: the retail data objects define the symbols the game code references, so an executable
    # without them cannot link
    lines += [
        f"build compile: phony {' '.join(src_objects)}",
        f"build build.ninja: configure | configure.py",
        "default compile",
        "",
    ]
    lines = with_archive_inputs(lines, bgfx_archives("third_party/bgfx/.build/win32_mingw-gcc/bin"))
    (HERE / "build.ninja").write_text("\n".join(lines), newline="\n")
    (HERE / "build").mkdir(exist_ok=True)
    (HERE / "build" / "compile_commands.json").write_text(json.dumps(compile_commands, indent=1), newline="\n")
    print(f"build.ninja: {len(src)} C++ files for windows (32-bit MinGW)")
    if not shutil.which(cxx_name):
        print(f"{cxx_name} is not on PATH: install mingw-w64 (i686) or set CXX to a 32-bit MinGW g++", file=sys.stderr)


def main_web():
    """Web build (PLATFORM=web): the sdl3 layer and the game's C++ compiled to wasm32 with em++, in the same source split
    the sdl3 host build uses. Shaders are the web's own: WebGL takes the GLSL ES 300 blobs and WebGPU the WGSL ones, both
    checked in (tools/build_shaders.py --platform web). DATA=runtime's image symbols are emitted in the wasm assembler's
    dialect (retail_data_symbols_wasm.s): .data with the sizes it wants, and the same aliases the x86 build uses. The link
    still needs bgfx built for wasm, so this build's target is compile: every TU and the data objects as wasm32."""
    cxx = command([os.environ.get("EMXX", "em++")])
    lines = [
        "# host platform: web (wasm32, Emscripten)",
        config_signature(),
        "ninja_required_version = 1.10",
        f"cxx = {cxx}",
        f"cxxflags = {command(WEB_CXXFLAGS + (RUNTIME_DATA_FLAGS if RUNTIME_DATA else []))}",
        # The browser's WebGPU comes from the emsdk's Dawn port (Emscripten 4.0 and later: -sUSE_WEBGPU is gone and
        # --use-port=emdawnwebgpu replaces it), which is the header set bgfx's webgpu renderer compiles against
        # The page (web/shell.html) takes the disc image and passes --disc to the game, so the run starts when it says: the
        # module does not run main on load, and the file system it writes the image into is there for it
        f"ldflags = {command(WEB_CXXFLAGS + ['-sALLOW_MEMORY_GROWTH=1', '-sMAXIMUM_MEMORY=4GB', '-sSTACK_SIZE=1048576',
                                          '-sMIN_WEBGL_VERSION=2', '-sMAX_WEBGL_VERSION=2', '-sOFFSCREEN_FRAMEBUFFER=1',
                                          '--use-port=emdawnwebgpu', '-sGL_ENABLE_GET_PROC_ADDRESS',
                                          # Function names stay out of the module (--profiling-funcs adds a few hundred
                                          # kilobytes) unless PROFILE=1 asks for them. --emit-symbol-map writes
                                          # game.js.symbols beside the page instead: it maps the "wasm-function[3286]" in a
                                          # stack trace a user reports to the C++ name, so the report can still be acted on
                                          '--emit-symbol-map',
                                          # Start-up footprint (the game's retail heap and the page's file system), so the
                                          # first seconds do not pay for a run of memory.grow; ALLOW_MEMORY_GROWTH covers the rest
                                          '-sINITIAL_MEMORY=256MB',
                                          '-sINVOKE_RUN=0', '-sFORCE_FILESYSTEM=1', '-lidbfs.js',
                                          '-sEXPORTED_RUNTIME_METHODS=callMain,FS,IDBFS,HEAPU8',
                                          # The disc's reads and the frame's entry, which the two links below answer
                                          # differently (synchronous, or suspending under JSPI)
                                          '--js-library', 'web/disc_library.js'] +
                                (['--profiling-funcs'] if PROFILE else []) +
                                web_bgfx_flags())}",
        # The page (game.html, game.js): every browser runs it, its disc reads synchronous requests on the page's thread
        "ldflags_page = $ldflags --shell-file web/shell.html",
        # The JSPI build (game-jspi.js), linked from the same objects: JS Promise Integration is a link-time wrapping of the
        # module's imports and exports, so a disc read the page does not hold suspends the wasm stack (twinsanity_disc_read,
        # __async in web/disc_library.js) and the browser goes on instead of blocking on the request. main (by default) and
        # a frame's step (HostWebStepAsync, main.cpp) are the promising exports every such read is reached from. The page
        # (web/shell.html) loads it where WebAssembly.Suspending exists and game.js elsewhere (Safari)
        f"ldflags_jspi = $ldflags {command(['-sJSPI', '-sJSPI_EXPORTS=HostWebStepAsync'])}",
        # The threaded page (game-mt.js), for a cross-origin isolated page (web/coi-sw.js makes GitHub Pages one): the JSPI
        # build's link over shared memory, with the browser's audio worklet thread mixing the sound (web/audio_worklet.cpp)
        # instead of SDL's callback on the page's own thread. -pthread is the link's only: it brings SDL3's threaded port
        # and the threaded libc, which the worklet needs; the game starts no thread of its own. Shared memory has to name
        # its most, and 2 GB is what a phone's browser reserves without refusing
        f"ldflags_mt = $ldflags_jspi {command(['-pthread', '-sAUDIO_WORKLET=1', '-sWASM_WORKERS=1', '-sMAXIMUM_MEMORY=2GB', '-Wno-pthreads-mem-growth'])}",
        "",
        "rule cxx",
        "  command = $cxx $cxxflags -MMD -MF $out.d -c -o $out $in",
        "  depfile = $out.d",
        "  deps = gcc",
        "  description = CXX $in",
        "rule asmhost",
        "  command = $cxx -c -o $out $in",
        "  description = ASM $in",
        "rule link",
        "  command = $cxx -o $out $in $ldflags_page",
        "  description = LINK $out",
        "rule link_jspi",
        "  command = $cxx -o $out $in $ldflags_jspi",
        "  description = LINK $out (JSPI)",
        "rule link_mt",
        "  command = $cxx -o $out $in $ldflags_mt",
        "  description = LINK $out (threaded)",
        "rule copy",
        "  command = cp $in $out",
        "  description = COPY $out",
        # Each retail function's wasm signature, read from the objects themselves, for CallVirtual's check (include/wasmcall.h)
        "rule wasmsigs",
        f"  command = {quote(sys.executable)} tools/wasm_signatures.py $out build/host/runtime/retail_code_table.cpp $in",
        "  description = SIGNATURES $out",
        "rule configure",
        # The flags this build was configured with, so ninja's own re-run of the generator (when this script is newer than
        # build.ninja) writes the same build again instead of quietly dropping them
        f"  command = {quote(sys.executable)} configure.py PLATFORM=web{' DATA=runtime' if RUNTIME_DATA else ''}"
        f"{' WEBGPU=1' if WEBGPU else ''}{' PROFILE=1' if PROFILE else ''}",
        "  generator = 1",
        "",
    ]
    sdl3_names = {path.name for path in (HERE / "src" / "platform" / "sdl3").rglob("*.cpp")} | {"sound.cpp"}
    src = sorted(path.relative_to(HERE).as_posix() for path in (HERE / "src").rglob("*.cpp")
                 if (path.relative_to(HERE / "src").parts[:1] != ("platform",)
                     or path.relative_to(HERE / "src").parts[1] == "sdl3")
                 and path.name not in ("bgfx_test.cpp", "draw2d_test.cpp", "screenfx_test.cpp", "shadows_test.cpp",
                                       "particles_test.cpp"))
    src += sorted(path.relative_to(HERE).as_posix() for path in (HERE / "src" / "platform" / "null").rglob("*.cpp")
                  if path.name not in sdl3_names)
    # The mods' zips (the community ships crates as one): miniz, compiled with the rest
    src.append("third_party/miniz/miniz.c")
    # DATA=runtime: the game carries none of the retail data and the loader fills it at the first start, so what the
    # build needs is the symbol map's headers and tables (tools/retail_map.py --emit), not host data objects
    data_objects = []
    if RUNTIME_DATA:
        subprocess.run([sys.executable, "tools/retail_map.py", "--emit", "build/host/runtime"], check=True)
        # The image's symbols in the wasm dialect (retail_data_symbols_wasm.s): .data, sized, the same aliases
        data_objects = ["build/web/runtime/retail_code_table.cpp.o", "build/web/runtime/retail_data_symbols.o",
                        "build/web/runtime/retail_signatures.cpp.o"]
    src_objects = []
    compile_commands = []
    for path in src:
        obj = f"build/web/{path}.o"
        src_objects.append(obj)
        lines.append(f"build {obj}: cxx {path}")
        compile_commands.append({"directory": HERE.as_posix(), "file": path, "output": obj,
                                 "arguments": [os.environ.get("EMXX", "em++")] + WEB_CXXFLAGS +
                                 (RUNTIME_DATA_FLAGS if RUNTIME_DATA else []) + ["-c", "-o", obj, path]})
    if RUNTIME_DATA:
        lines += [
            "build build/web/runtime/retail_code_table.cpp.o: cxx build/host/runtime/retail_code_table.cpp",
            # The signatures of the functions the objects define, written from the objects (so never a link behind them)
            f"build build/web/runtime/retail_signatures.cpp: wasmsigs {' '.join(src_objects)} "
            "build/web/runtime/retail_code_table.cpp.o | tools/wasm_signatures.py",
            "build build/web/runtime/retail_signatures.cpp.o: cxx build/web/runtime/retail_signatures.cpp",
            "build build/web/runtime/retail_data_symbols.o: asmhost build/host/runtime/retail_data_symbols_wasm.s |"
            " tools/retail_map.py",
            f"build data: phony {' '.join(data_objects)}",
            # The page's build: every TU, the data's symbols and the code table, bgfx for wasm and SDL3's port
            # Their implicit inputs carry the bgfx archives themselves (with_archive_inputs passes over an edge that has some)
            f"build build/web/game.html: link {' '.join(src_objects + data_objects)} | web/shell.html web/disc_library.js "
            f"{' '.join(str(path) for path in web_bgfx_flags())}",
            # The same objects again, for the browsers with JSPI (game-jspi.js and game-jspi.wasm, beside game.js)
            f"build build/web/game-jspi.js: link_jspi {' '.join(src_objects + data_objects)} | web/disc_library.js "
            f"{' '.join(str(path) for path in web_bgfx_flags())}",
            # The page's own Montserrat (variable, so one file is every weight) and its licence, kept in web/ with the page
            # and served beside it: the start screen makes no request to a font CDN, and looks the same offline
            # The threaded page: the same objects and the audio worklet's (web/audio_worklet.cpp, which only this link has)
            "build build/web/web/audio_worklet.cpp.o: cxx web/audio_worklet.cpp",
            f"build build/web/game-mt.js: link_mt {' '.join(src_objects + data_objects)} build/web/web/audio_worklet.cpp.o | "
            f"web/disc_library.js {' '.join(str(path) for path in web_bgfx_flags())}",
            # The service worker that makes a host which sends no isolation headers of its own (GitHub Pages) cross-origin
            # isolated, so the page can load game-mt
            "build build/web/coi-sw.js: copy web/coi-sw.js",
            "build build/web/montserrat.woff2: copy web/fonts/montserrat.woff2",
            "build build/web/OFL.txt: copy web/fonts/OFL.txt",
            "build game: phony build/web/game.html build/web/game-jspi.js build/web/game-mt.js build/web/coi-sw.js "
            "build/web/montserrat.woff2 build/web/OFL.txt",
        ]
    lines += [
        f"build compile: phony {' '.join(src_objects + data_objects)}",
        f"build build.ninja: configure | configure.py",
        "default compile",
        "",
    ]
    lines = with_archive_inputs(lines, [str(path) for path in web_bgfx_flags()])
    (HERE / "build.ninja").write_text("\n".join(lines), newline="\n")
    (HERE / "build").mkdir(exist_ok=True)
    (HERE / "build" / "compile_commands.json").write_text(json.dumps(compile_commands, indent=1), newline="\n")
    print(f"build.ninja: {len(src)} C++ files for wasm32 (Emscripten)")
    if not shutil.which(os.environ.get("EMXX", "em++")):
        print("em++ is not on PATH: install emsdk and source its emsdk_env.sh, then configure again", file=sys.stderr)


def main_host():
    """Host build (PLATFORM=null/sdl3): compiles the game's C++ and the platform side for 32-bit x86 with the system
    compiler. No asm split, no PS2SDK, no retail link script: `ninja compile` checks every TU compiles. The game links
    against the host platform layer once the data converter supplies the retail data as host objects."""
    cxx = command(["g++"])
    # The sdl3 platform's entry includes SDL3 and links it; null needs neither. The bgfx context's headers and the
    # prebuilt bgfx+bx+bimg static libraries join both compiles and links on sdl3, so bgfx_context.cpp builds with the
    # game and the standalone test links the same libraries
    sdl_cflags, sdl_libs = sdl_flags() if PLATFORM == "sdl3" else ([], [])
    bgfx_cflags, bgfx_libs = bgfx_flags() if PLATFORM == "sdl3" else ([], [])
    lines = [
        f"# host platform: {PLATFORM}",
        config_signature(),
        "ninja_required_version = 1.10",
        f"cxx = {cxx}",
        f"cxxflags = {command(HOST_CXXFLAGS + RUNTIME_DATA_FLAGS + sdl_cflags + bgfx_cflags)}",
        # -static-libstdc++/-static-libgcc: the C++ runtime and libgcc linked in as well, so the only shared libraries the
        # binary needs are the desktop's own (libc, libm, X11 and GL or Vulkan)
        f"ldflags = {command(['-m32', '-no-pie', '-rdynamic', '-static-libstdc++', '-static-libgcc'] + sdl_libs + bgfx_libs)}",
        "",
        "rule cxx",
        "  command = $cxx $cxxflags -MMD -MF $out.d -c -o $out $in",
        "  depfile = $out.d",
        "  deps = gcc",
        "  description = CXX $in",
        "rule link",
        "  command = $cxx -o $out $in $ldflags",
        "  description = LINK $out",
        "rule cxxlink",
        "  command = $cxx $cxxflags $ldflags -o $out $in",
        "  description = CXXLINK $in",
        "rule asmhost",
        "  command = $cxx -m32 -c -o $out $in",
        "  description = ASM $in",
        "rule configure",
        # The platform and target this build was configured with: ninja re-runs this when configure.py changes, and a bare
        # `python3 configure.py` would fall back to the PS2 build
        f"  command = {quote(sys.executable)} configure.py PLATFORM={PLATFORM} TARGET={TARGET}{' DATA=runtime' if RUNTIME_DATA else ''}",
        "  generator = 1",
        "",
    ]
    src = sorted(path.relative_to(HERE).as_posix() for path in (HERE / "src").rglob("*.cpp")
                 if (path.relative_to(HERE / "src").parts[:1] != ("platform",)
                     or path.relative_to(HERE / "src").parts[1] == PLATFORM)
                 # The standalone tests have their own mains; they build as build/host/bgfx_test,
                 # build/host/draw2d_test and build/host/screenfx_test, not into the game
                 and path.name not in ("bgfx_test.cpp", "draw2d_test.cpp", "screenfx_test.cpp", "shadows_test.cpp",
                                       "particles_test.cpp"))
    # The sdl3 platform starts on the null platform's stubs (its own entry opens the window): every null file compiles
    # too, except the ones sdl3 replaces with its own — same-named files anywhere under sdl3/, plus sound.cpp whose
    # Sound::InitialiseRemote lives in sdl3/audio/audio.cpp next to the mixer
    if PLATFORM == "sdl3":
        sdl3_names = {path.name for path in (HERE / "src" / "platform" / "sdl3").rglob("*.cpp")} | {"sound.cpp"}
        src += sorted(path.relative_to(HERE).as_posix() for path in (HERE / "src" / "platform" / "null").rglob("*.cpp")
                      if path.name not in sdl3_names)
    # The mods' zips (the community ships crates as one): miniz, compiled with the rest
    src.append("third_party/miniz/miniz.c")
    src_objects = []
    compile_commands = []
    for path in src:
        obj = f"build/host/{PLATFORM}/{path}.o"
        src_objects.append(obj)
        lines.append(f"build {obj}: cxx {path}")
        compile_commands.append({"directory": HERE.as_posix(), "file": path, "output": obj,
                                 "arguments": ["g++"] + HOST_CXXFLAGS + sdl_cflags + bgfx_cflags + ["-c", "-o", obj, path]})
    data_objects = []
    if RUNTIME_DATA:
        # No baked data: the data objects are not built. The image's symbols (one per data symbol, at its retail offset)
        # and the code-pointer table are written from the checked-in symbol map instead, and the loader fills the image
        # out of the player's executable at the first start
        subprocess.run([sys.executable, "tools/retail_map.py", "--emit", "build/host/runtime"], check=True)
        lines += [
            "build build/host/runtime/retail_code_table.cpp.o: cxx build/host/runtime/retail_code_table.cpp",
            "build build/host/runtime/retail_data_symbols.o: asmhost build/host/runtime/retail_data_symbols.s",
        ]
        data_objects = ["build/host/runtime/retail_code_table.cpp.o", "build/host/runtime/retail_data_symbols.o"]
        lines += [
            f"build build/host/{PLATFORM}/game-with-data: link {' '.join(src_objects + data_objects)}",
            "build game: phony " + f"build/host/{PLATFORM}/game-with-data",
        ]
    elif (HERE / "asm" / "data").is_dir():
        lines += [
            "rule hostdata",
            f"  command = {quote(sys.executable)} tools/host_data.py --file $in $out.host.s && "
            "$cxx -m32 -c $out.host.s -o $out",
            "  description = HOSTDATA $in",
        ]
        data_objects = []
        for path in sorted((HERE / "asm" / "data").rglob("*.s")):
            obj = f"build/host/data/{path.stem}.o"
            data_objects.append(obj)
            lines.append(f"build {obj}: hostdata {path.relative_to(HERE).as_posix()} | tools/host_data.py")
        lines += [
            f"build build/host/{PLATFORM}/game-with-data: link {' '.join(src_objects + data_objects)}",
            "build game: phony " + f"build/host/{PLATFORM}/game-with-data",
        ]
    lines += [
        f"build build/host/{PLATFORM}/game: link {' '.join(src_objects)}",
        f"build compile: phony {' '.join(src_objects)}",
        "build build/host/vtable_test: cxxlink tools/host_vtable_test.cpp",
        "build vtable-test: phony build/host/vtable_test",
        f"build build.ninja: configure | configure.py",
        f"default compile",
        "",
    ]
    if PLATFORM == "sdl3":
        # The standalone bgfx test: its own SDL main plus the platform's bgfx context, linked against the prebuilt
        # bgfx+bx+bimg static libraries (bgfx_libs rides in ldflags); reachable via `ninja bgfx-test`
        bgfx_context_obj = "build/host/sdl3/src/platform/sdl3/graphics/bgfx_context.cpp.o"
        # draws_host.cpp now composes the light directions into each model's space (VuTransposeRotation /
        # VuRotateVector), so the host VU maths rides along in every test that links it
        vumath_obj = ("build/host/sdl3/src/platform/null/vumath.cpp.o "
                      "build/host/sdl3/src/platform/null/math.cpp.o")
        lines += [
            "build build/host/sdl3/src/platform/sdl3/graphics/bgfx_test.cpp.o: cxx "
            "src/platform/sdl3/graphics/bgfx_test.cpp",
            f"build build/host/bgfx_test: link build/host/sdl3/src/platform/sdl3/graphics/bgfx_test.cpp.o "
            f"{bgfx_context_obj}",
            "build bgfx-test: phony build/host/bgfx_test",
            # The draw2d headless test: the 2D draws and the material system through the same context and the
            # sdl3 graphics layer (which carries the null stubs for everything else); `ninja draw2d-test`
            "build build/host/sdl3/src/platform/sdl3/graphics/draw2d_test.cpp.o: cxx "
            "src/platform/sdl3/graphics/draw2d_test.cpp",
            f"build build/host/draw2d_test: link build/host/sdl3/src/platform/sdl3/graphics/draw2d_test.cpp.o "
            f"{bgfx_context_obj} {vumath_obj} "
            "build/host/sdl3/src/platform/sdl3/graphics/draws_host.cpp.o "
            "build/host/sdl3/src/platform/sdl3/graphics/host_shaders.cpp.o "
            "build/host/sdl3/src/platform/sdl3/graphics/mesh_builder.cpp.o "
            "build/host/sdl3/src/platform/sdl3/graphics/draw2d.cpp.o "
            "build/host/sdl3/src/platform/sdl3/graphics/material_system.cpp.o "
            "build/host/sdl3/src/platform/sdl3/graphics/texture_decoder.cpp.o",
            "build draw2d-test: phony build/host/draw2d_test",
            # The screenfx headless test: the depth-as-palette filter through the same context (the R32F depth
            # pre-pass, the palette indexed by depth, the checksum over the readback); `ninja screenfx-test`
            "build build/host/sdl3/src/platform/sdl3/graphics/screenfx_test.cpp.o: cxx "
            "src/platform/sdl3/graphics/screenfx_test.cpp",
            f"build build/host/screenfx_test: link build/host/sdl3/src/platform/sdl3/graphics/screenfx_test.cpp.o "
            # graphics.cpp's frustum/particle-page readers reach the game's own symbols (G_RendRel, the tables,
            # TextureFromStream), so the proof links the whole game (minus the platform entry, whose main this proof
            # replaces) the way texture-material-proof does, rather than a curated subset
            + " ".join(obj for obj in src_objects + data_objects if not obj.endswith("entry.cpp.o")),
            "build screenfx-test: phony build/host/screenfx_test",
            # The draws headless test: one rigid + one skinned mesh from beach.rm2 through the game-facing draws on
            # bgfx's Noop renderer (mesh_builder parse -> buffer cache -> uniforms -> submit); `ninja draws-test`
            "build build/host/tools/draws_proof.o: cxx tools/draws_proof.cpp",
            f"build build/host/draws_proof: link build/host/tools/draws_proof.o "
            # Same as the other proofs: graphics.cpp reaches the game's symbols, so the whole game links (minus the
            # platform entry this proof's main replaces)
            + " ".join(obj for obj in src_objects + data_objects if not obj.endswith("entry.cpp.o")),
            "build draws-test: phony build/host/draws_proof",
            # The shadows headless test: the half-res offscreen target, the synthetic volume mesh through the
            # rigid-mesh path and the reverse-subtract resolve, with the frame read back and checksummed before
            # and after (nothing in the run reaches graphics.cpp's stubs, so it isn't linked); `ninja shadows-test`
            "build build/host/sdl3/src/platform/sdl3/graphics/shadows_test.cpp.o: cxx "
            "src/platform/sdl3/graphics/shadows_test.cpp",
            f"build build/host/shadows_test: link build/host/sdl3/src/platform/sdl3/graphics/shadows_test.cpp.o "
            f"{bgfx_context_obj} {vumath_obj} "
            "build/host/sdl3/src/platform/sdl3/graphics/shadows.cpp.o "
            "build/host/sdl3/src/platform/sdl3/graphics/draws_host.cpp.o "
            "build/host/sdl3/src/platform/sdl3/graphics/host_shaders.cpp.o "
            "build/host/sdl3/src/platform/sdl3/graphics/mesh_builder.cpp.o "
            "build/host/sdl3/src/platform/sdl3/graphics/draw2d.cpp.o "
            "build/host/sdl3/src/platform/sdl3/graphics/material_system.cpp.o "
            "build/host/sdl3/src/platform/sdl3/graphics/texture_decoder.cpp.o",
            "build shadows-test: phony build/host/shadows_test",
            # The particles headless test: a chain of particle blocks, a system's render table, an aged decal block
            # and a frame copy through the host's DrawParticleBlock/DrawDecals/DrawDistortionBlock, printing each
            # one's vertices and checksum; `ninja particles-test`
            "build build/host/sdl3/src/platform/sdl3/graphics/particles_test.cpp.o: cxx "
            "src/platform/sdl3/graphics/particles_test.cpp",
            f"build build/host/particles_test: link build/host/sdl3/src/platform/sdl3/graphics/particles_test.cpp.o "
            # Same as screenfx-test: graphics.cpp reaches the game's symbols, so the whole game links (minus the
            # platform entry this proof's main replaces)
            + " ".join(obj for obj in src_objects + data_objects if not obj.endswith("entry.cpp.o")),
            "build particles-test: phony build/host/particles_test",
            # The material/texture linkage proof: a real chunk's textures and materials through the game's own
            # ReadTexture/ReadMaterial and the SubmitQuad bind path, headless on bgfx's Noop renderer. Links the whole
            # game (minus the platform entry, whose main the proof replaces) so the graphics tables and the resources'
            # streams are the real ones; `ninja texture-material-proof`
            "build build/host/tools/texture_material_proof.o: cxx tools/texture_material_proof.cpp",
            f"build build/host/texture_material_proof: link "
            + " ".join(obj for obj in src_objects if not obj.endswith("entry.cpp.o"))
            + " " + " ".join(data_objects) + " build/host/tools/texture_material_proof.o",
            "build texture-material-proof: phony build/host/texture_material_proof",
            # The picture-cache proof: a real level-title .psm through the game's own Shape2D::Read twice, the second time
            # with its texture still cached -- the state the pause screen's level card went white in (the material parsed out
            # of the texture's bytes, which is a cached material with no texture). `ninja picture-cache-proof`
            "build build/host/tools/picture_cache_proof.o: cxx tools/picture_cache_proof.cpp",
            f"build build/host/picture_cache_proof: link "
            + " ".join(obj for obj in src_objects if not obj.endswith("entry.cpp.o"))
            + " " + " ".join(data_objects) + " build/host/tools/picture_cache_proof.o",
            "build picture-cache-proof: phony build/host/picture_cache_proof",
            # The particle pages' picture proof: the default chunk's particle section's three page records and the
            # texture each page's material samples (through the game's own g_MaterialTable.Acquire and ReadMaterial),
            # written out as a PPM so the page's art can be looked at; `ninja page-proof`
            # The material-pass proof: the submissions a material's submodel draw makes (its shaders in turn, each with the
            # registers it sends, and each shader's rejected samples), for materials built by hand -- so it needs no disc.
            # Links the whole game the way the other graphics proofs do, since graphics.cpp reaches the game's symbols;
            # `ninja material-pass-proof`
            "build build/host/tools/material_passes_proof.o: cxx tools/material_passes_proof.cpp",
            f"build build/host/material_passes_proof: link "
            + " ".join(obj for obj in src_objects if not obj.endswith("entry.cpp.o"))
            + " " + " ".join(data_objects) + " build/host/tools/material_passes_proof.o",
            "build material-pass-proof: phony build/host/material_passes_proof",
            # The joint tree proof: the animations SetJointAnimations builds from a model's joints, for skeletons built
            # by hand -- in retail's own parent-first order, child-first (the order that crashed), and the shapes a
            # model's data cannot have (a self-parent, a parent past the joints, more children than an animation holds).
            # Links the whole game the way the other proofs do; `ninja joint-tree-proof`
            "build build/host/tools/joint_tree_proof.o: cxx tools/joint_tree_proof.cpp",
            f"build build/host/joint_tree_proof: link "
            + " ".join(obj for obj in src_objects if not obj.endswith("entry.cpp.o"))
            + " " + " ".join(data_objects) + " build/host/tools/joint_tree_proof.o",
            "build joint-tree-proof: phony build/host/joint_tree_proof",
            "build build/host/tools/pageproof.o: cxx tools/pageproof.cpp",
            f"build build/host/page_proof: link "
            + " ".join(obj for obj in src_objects if not obj.endswith("entry.cpp.o"))
            + " " + " ".join(data_objects) + " build/host/tools/pageproof.o",
            "build page-proof: phony build/host/page_proof",
            "",
        ]
        compile_commands.append({"directory": HERE.as_posix(), "file": "src/platform/sdl3/graphics/bgfx_test.cpp",
                                 "output": "build/host/sdl3/src/platform/sdl3/graphics/bgfx_test.cpp.o",
                                 "arguments": ["g++"] + HOST_CXXFLAGS + sdl_cflags + bgfx_cflags +
                                 ["-c", "-o", "build/host/sdl3/src/platform/sdl3/graphics/bgfx_test.cpp.o",
                                  "src/platform/sdl3/graphics/bgfx_test.cpp"]})
        # The sound processor's headless checks: the interpolation table, the ADPCM decoder, the envelope and volume registers,
        # the mix's saturation, the effect network, the sound memory's compaction, the module's channels and the music's
        # streamed rings, all against the numbers the hardware's own arithmetic gives; `ninja audio-proof` then run
        # build/host/audio_proof from the repo root. It needs no disc and no game.
        lines += [
            "build build/host/tools/audio_spu2_proof.o: cxx tools/audio_spu2_proof.cpp",
            "build build/host/audio_proof: link build/host/tools/audio_spu2_proof.o "
            "build/host/sdl3/src/platform/sdl3/audio/spu2.cpp.o "
            "build/host/sdl3/src/platform/sdl3/audio/soundmemory.cpp.o "
            "build/host/sdl3/src/platform/sdl3/audio/soundmodule.cpp.o "
            # The module's probes stamp what they say with the clock (AudioProbeMs), so the host's timer comes with it
            "build/host/sdl3/src/platform/null/time.cpp.o",
            "build audio-proof: phony build/host/audio_proof",
            "",
        ]
        compile_commands.append({"directory": HERE.as_posix(), "file": "tools/audio_spu2_proof.cpp",
                                 "output": "build/host/tools/audio_spu2_proof.o",
                                 "arguments": ["g++"] + HOST_CXXFLAGS + sdl_cflags + bgfx_cflags +
                                 ["-c", "-o", "build/host/tools/audio_spu2_proof.o", "tools/audio_spu2_proof.cpp"]})
        # The disc's own sound, read and decoded by itself: a region of a bank file or of the music file walked block by block,
        # its shape and level reported and its samples written to a wav if asked; `ninja audio-disc` then run
        # build/host/audio_disc <file> <offset> <size> from the repo root. It says what the data is, where the port's own checks
        # say what the engine does with it.
        lines += [
            "build build/host/tools/audio_disc.o: cxx tools/audio_disc.cpp",
            "build build/host/audio_disc: link build/host/tools/audio_disc.o",
            "build audio-disc: phony build/host/audio_disc",
            "",
        ]
        compile_commands.append({"directory": HERE.as_posix(), "file": "tools/audio_disc.cpp",
                                 "output": "build/host/tools/audio_disc.o",
                                 "arguments": ["g++"] + HOST_CXXFLAGS +
                                 ["-c", "-o", "build/host/tools/audio_disc.o", "tools/audio_disc.cpp"]})
    lines = with_archive_inputs(lines, bgfx_archives("third_party/bgfx/.build/linux32_gcc/bin"))
    (HERE / "build.ninja").write_text("\n".join(lines), newline="\n")


def main():
    if "--signature" in sys.argv[1:]:
        print(config_signature("--matching" in sys.argv[1:]))
        return
    if WEB:
        main_web()
        return
    if HOST and WINDOWS:
        main_windows()
        return
    if HOST:
        main_host()
        return

    toolchain_dlls.check()
    matching = "--matching" in sys.argv[1:]
    asm = sorted((path.relative_to(HERE).as_posix() for path in (HERE / "asm").rglob("*.s")))
    # The platform layer's side for the platform built for (src/platform/<platform>/), and none of the others
    src = sorted(path.relative_to(HERE).as_posix() for path in (HERE / "src").rglob("*.cpp")
                 if path.relative_to(HERE / "src").parts[:1] != ("platform",)
                 or path.relative_to(HERE / "src").parts[1] == PLATFORM)
    if matching:
        src = []
    if not asm:
        raise SystemExit("There's no asm yet: run tools/split.py first")

    python = command([sys.executable, "-X", "utf8"])
    libs = "" if matching else " ".join("-l" + lib for lib in LIBRARIES)
    lines = [
        f"# host: {os.name}",
        config_signature(matching),
        "ninja_required_version = 1.10",
        f"as = {command([local_config.ee_tool('as')])}",
        f"cxx = {command([local_config.ee_tool('g++')])}",
        f"ld = {command([local_config.ee_tool('ld')])}",
        f"nm = {command([local_config.ee_tool('nm')])}",
        f"python = {python}",
        f"asflags = {command(ASFLAGS)}",
        f"libdir = {command(['-L' + directory for directory in [PS2SDK + '/ee/lib'] + toolchain_library_dirs()])}",
        f"libs = {libs}",
        f"cxxflags = {command(CXXFLAGS)}",
        "",
        "rule as",
        "  command = $as $asflags -o $out $in",
        "  description = AS $in",
        "rule cxx",
        "  command = $cxx $cxxflags -MMD -MF $out.d -c -o $out $in",
        "  depfile = $out.d",
        "  deps = gcc",
        "  description = CXX $in",
        "rule ldscript",
        f"  command = $python tools/make_ld.py $out --nm $nm {'--matching ' if matching else ''}$in",
        "  description = LDSCRIPT $out",
        "rule link",
        "  command = $ld -m elf32lr5900n32 -T build/link.ld -Map build/SLES_525.68.map -o $out $libdir --start-group $libs --end-group",
        "  description = LINK $out",
        "rule check",
        "  command = $python tools/compare.py $in SLES_525.68 build/SLES_525.68.map --touch $out",
        "  description = CHECK $in",
        "rule configure",
        f"  command = $python configure.py{' --matching' if matching else ''}",
        "  generator = 1",
        "",
    ]
    asm_objects = []
    for path in asm:
        obj = f"build/{path}.o"
        asm_objects.append(obj)
        lines.append(f"build {obj}: as {path} | include/macro.inc")

    src_objects = []
    compile_commands = []
    system_includes = [argument for path in toolchain_includes() for argument in ("-isystem", path)] if src else []
    for path in src:
        obj = f"build/{path}.o"
        src_objects.append(obj)
        lines.append(f"build {obj}: cxx {path}")
        compile_commands.append({"directory": HERE.as_posix(), "file": path, "output": obj,
                                 "arguments": [local_config.ee_tool("g++")] + CXXFLAGS + system_includes +
                                              ["-c", "-o", obj, path]})

    lines += [
        f"build build/link.ld: ldscript {' '.join(src_objects)} | tools/make_ld.py ps2sdk.txt retired.txt fragments.txt build/splat.yaml build/undefined_syms_auto.txt",
        f"build build/SLES_525.68.elf: link | build/link.ld {' '.join(asm_objects)} {' '.join(src_objects)}",
        "build build/check.ok: check build/SLES_525.68.elf",
        "build check: phony build/check.ok",
        "build build.ninja: configure | configure.py tools/local_config.py",
        "default build/SLES_525.68.elf",
        "",
    ]
    (HERE / "build.ninja").write_text("\n".join(lines), newline="\n")
    # For the editors' code models (VS Code's C/C++ extension, clangd): the C++ as it's compiled. A matching configuration keeps
    # the last one, which has every file
    if src:
        (HERE / "build").mkdir(exist_ok=True)
        (HERE / "build" / "compile_commands.json").write_text(json.dumps(compile_commands, indent=1), newline="\n")

    print(f"build.ninja: {len(asm)} asm files, {len(src)} C++ files{', matching' if matching else ''}")


main()
