#pragma once

#include "common.h"

// The game's files, by their paths on the disc ("Crash6\\Crash.bh", either slash, any case), and descriptors
namespace Platform::Files
{
enum OpenFlags : s32
{
    OpenRead = 0x1,
    OpenWrite = 0x2,
    OpenReadWrite = 0x3,
    OpenAppend = 0x100,
    OpenCreate = 0x200,
    OpenTruncate = 0x400,
};

enum Whence : s32
{
    SeekSet = 0,
    SeekCurrent = 1,
    SeekEnd = 2,
};

// The directory the game's own paths are read from: empty for the working directory (a run started in the disc's folder),
// or the folder the launch found the files in (Platform::GameData::Locate). Set once, before the game opens anything
void SetRoot(const char* path);
// The directory the game's own paths are read from ("" for the working directory); the mods folder defaults to mods/ in it
const char* Root();
// Whether the disc being read is the European release's build, which ran at 50 fields a second: the North American and
// Japanese builds ran at 60. The game's own flag for it (g_Pal) is a word of the retail data, which this port has from the
// European build, so the disc's serial at its root is what says which it is
bool DiscIsPal();
// Whether the disc being read is the Japanese release's build: its texts and voice banks are Japanese whatever slot they sit in
// (the file layer serves them under the european names)
bool DiscIsJapanese();
// Forgets what it knew of the file system (open again after the I/O processor restarted)
void Reset();
// Returns the descriptor, negative on failure
s32 Open(const char* path, s32 flags);
s32 Close(s32 file);
// Return the bytes read or written, negative on failure
s32 Read(s32 file, void* buffer, s32 size);
s32 Write(s32 file, const void* buffer, s32 size);
// Returns the new position
s32 Seek(s32 file, s32 offset, Whence whence);
// Reads size bytes at offset without moving the descriptor's read position. The stream channels read in the background,
// two of them possibly from one file, so a read that moved the shared position would race: this leaves it alone. Returns
// the bytes read, negative on failure
s32 ReadAt(s32 file, u32 offset, void* buffer, s32 size);
// The disc image's own offset of what ReadAt would copy, when the read is exactly a range of the image and nothing has to be
// undone on the way (no raw-sector remapping, no patch, no mod's file): a host that can fetch part of the image itself (the
// page's disc) reads it without this layer. False when the host must go through ReadAt
bool ImageRange(s32 file, u32 offset, u32 size, u32* imageOffset);
// The web's JSPI build: whether the wasm stack running now may suspend on a disc read the page has to fetch (the start-up's
// and a frame's step, entered through WebAssembly.promising), rather than block on it. Off by default and everywhere else
void SetReadsMaySuspend(bool maySuspend);
}
