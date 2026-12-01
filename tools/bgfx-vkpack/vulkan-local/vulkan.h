// The loader's ABI for Vulkan's own structures, kept while the port compiles with -malign-double.
//
// This port is 32-bit and built with -malign-double, which the retail data's layout needs (bgfx::Init's uint64_t
// aligns to 8 in both the game and libbgfx, and CHECK_SIZE holds it). i386's default alignment for a uint64_t is 4,
// which is what libvulkan.so and every driver were built with: with -malign-double a VkSwapchainCreateInfoKHR is 88
// bytes with `surface` at 16, where the loader reads the 84-byte one with `surface` at 12 -- it read our padding as
// the surface handle and segfaulted inside the loader on the first vkCreateSwapchainKHR.
//
// So the Vulkan headers are read under #pragma pack(4) while everything bgfx shares with this port keeps the
// 8-byte alignment. This file is put before bgfx's own 3rdparty/khronos on its include path when libbgfx is built
// (configure.py's bgfx_flags, docs/BUILD_LINUX.md); the vendored headers are unchanged, and this is the only place
// the two alignments have to meet.
#pragma once
#pragma pack(push, 4)
#include_next <vulkan-local/vulkan.h>
#pragma pack(pop)
