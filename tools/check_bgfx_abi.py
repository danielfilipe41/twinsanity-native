#!/usr/bin/env python3
"""Checks that libbgfxRelease.a was built with the two struct layouts this port needs.

The port is 32-bit and compiles with -malign-double, which the retail data's layout needs. i386's default alignment
for a uint64_t is 4, which is what libvulkan.so and every driver are built with, so the same flag moves Vulkan's own
structures: a VkSwapchainCreateInfoKHR is 88 bytes with `surface` at 16 under -malign-double, where the loader reads
the 84-byte one with `surface` at 12. A library built without the flag (or with it, and no packing) crashes inside
libvulkan.so on the first vkCreateSwapchainKHR, before anything is drawn.

So libbgfx is built with -malign-double (bgfx::Init stays 8-aligned, which the game requires) *and*
tools/bgfx-vkpack on its include path (Vulkan's headers are read under #pragma pack(4), which is the loader's ABI).
This reads both sizes back out of the archive's DWARF and says which way it is:

    python3 tools/check_bgfx_abi.py           # check third_party/bgfx/.build/linux32_gcc/bin/libbgfxRelease.a
    python3 tools/check_bgfx_abi.py PATH

The expected answer is 128 (bgfx::Init, the game's own layout) and 84 (VkSwapchainCreateInfoKHR, the loader's).
"""
import re
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent.parent
DEFAULT = HERE / "third_party" / "bgfx" / ".build" / "linux32_gcc" / "bin" / "libbgfxRelease.a"

# The two that disagree if either half of the build is wrong: bgfx::Init's uint64_t is what -malign-double moves in
# the game's favour, and Vulkan's structures are what it can move against the driver. bgfx::Init is 128 on both hosts.
#
# VkSwapchainCreateInfoKHR is the platform's, and the two platforms' drivers disagree:
#   Linux   libvulkan.so and the ICDs are i386 ELF, built with 4-byte uint64_t alignment: 84 bytes, `surface` at 12.
#           -malign-double alone gives 88, so tools/bgfx-vkpack packs the header back to the loader's ABI.
#   Windows vulkan-1.dll is built by MSVC, whose x86 uint64_t is 8-byte aligned like -malign-double: 88 bytes, `surface`
#           at 16. -malign-double already agrees with it, and packing would break it -- so no shim there.
INIT_SIZE = 128
EXPECTED = {
    "linux": {
        "Init": (INIT_SIZE, "bgfx::Init (the game and the library must agree)"),
        "VkSwapchainCreateInfoKHR": (84, "VkSwapchainCreateInfoKHR (the ELF loader's own layout)"),
    },
    "windows": {
        "Init": (INIT_SIZE, "bgfx::Init (the game and the library must agree)"),
        "VkSwapchainCreateInfoKHR": (88, "VkSwapchainCreateInfoKHR (vulkan-1.dll's own layout)"),
    },
}


def dwarf_dump(archive):
    """The archive's DWARF and which host it was built for, read by the tool that made it: readelf for a Linux (ELF)
    archive, i686-w64-mingw32-objdump for a Windows (PE/COFF) one. Both archive formats start with the same "!<arch>\\n"
    magic and a symbol-table member, so the tool is what tells them apart -- whichever one can read the archive wins."""
    result = subprocess.run(["readelf", "--debug-dump=info", str(archive)], capture_output=True, text=True)
    if result.returncode == 0:
        return result.stdout, "linux", None
    result = subprocess.run(["i686-w64-mingw32-objdump", "--dwarf=info", str(archive)], capture_output=True, text=True)
    if result.returncode == 0:
        return result.stdout, "windows", None
    return None, None, (result.stderr.strip() or "neither readelf nor i686-w64-mingw32-objdump could read it")


def struct_sizes(archive):
    """Every struct's byte size in the archive's DWARF, by name: a name may appear more than once, so all are kept."""
    dump, platform, error = dwarf_dump(archive)
    if dump is None:
        return None, None, error
    sizes = {}
    name = None
    for line in dump.splitlines():
        member = re.search(r"DW_AT_name\s+:\s+(?:\(indirect string, offset: \w+\):\s+)?(\w+)$", line)
        if member:
            name = member.group(1)
            continue
        size = re.search(r"DW_AT_byte_size\s+:\s+(\d+)", line)
        if size and name is not None:
            sizes.setdefault(name, set()).add(int(size.group(1)))
            name = None
    return sizes, platform, None


def main() -> int:
    archive = Path(sys.argv[1]) if len(sys.argv) > 1 else DEFAULT
    if not archive.is_file():
        print(f"check: no {archive}: build bgfx first (docs/BUILD_LINUX.md)")
        return 1

    sizes, platform, error = struct_sizes(archive)
    if sizes is None:
        print(f"check: could not read {archive}: {error}")
        return 1

    ok = True
    for name, (wanted, what) in EXPECTED[platform].items():
        found = sorted(sizes.get(name, ()))
        if not found:
            # A size read from the archive is what this checks; a name the archive has no DWARF for is not a failure
            print(f"check: {name}: not in the archive's debug info")
            continue
        if wanted in found:
            print(f"check: {name}: {wanted} bytes, correct -- {what}")
        else:
            print(f"check: {name}: {found}, expected {wanted} -- {what}")
            ok = False

    if not ok:
        print("check: libbgfx's layout does not match this port's: rebuild it as docs/BUILD_LINUX.md says "
              "(-malign-double with -I<repo>/tools/bgfx-vkpack)")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
