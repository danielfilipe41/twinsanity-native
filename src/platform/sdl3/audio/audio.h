// The host's side of the sound: the module (soundmodule.cpp) behind Platform::Audio, its mix handed to SDL, and the movie's
// own sound -- which retail plays through libsdr's block transfer, straight past the module -- mixed on top of it.
//
// Every call into the module takes the audio lock, because the game drives the module from its own thread while the device
// pulls frames on SDL's. The lock is held for as long as a mix of one chunk takes, which is the same bargain the module's
// retail counterpart makes with the I/O processor.
#pragma once

#include "common.h"

namespace SdlAudio
{
// The movie's demuxed PCM, 48 kHz stereo: opened empty when the movie is, appended to as the movie's file is read (the room
// for all of it can be reserved up front, so an append never moves what the device is playing), ended once the last of it is
// in, started with its volume (0 to 1), and let go when the movie is closed. It plays outside the module's voices, as the
// movie's sound does on the PS2, where it goes through libsdr into the processor's input. Until it is ended, a device that
// catches up with the appends plays silence for the frames that are missing and keeps counting them, so the sound stays on
// the movie's clock; once it is ended, running out is the sound's end
void MoviePcmOpen();
void MoviePcmReserve(u32 frames);
void MoviePcmAppend(u32 frames, const s16* stereo);
void MoviePcmEnd();
// The frames appended that the device has not played yet
u32 MoviePcmAhead();
void MoviePcmStart(f32 volume);
void MoviePcmStop();

// Lock/unlock the audio mutex for manual synchronization (stream.cpp bypasses Platform::Audio and calls module directly)
void LockAudio();
void UnlockAudio();

// The web's audio worklet (web/audio_worklet.cpp, linked into the threaded page only): starts the browser's audio thread with
// the module's mix behind it, and says whether it did. Every other build has the weak answer in audio.cpp, false, and plays
// through SDL's device as before
bool WebWorkletStart(s32 rate);
// What the worklet's thread renders, one block of `frames` into the two planar channels. It mixes ahead into a ring of its own
// whenever the game is not holding the module (it never waits for it: a busy module is a block of what was mixed before, or
// silence), so the browser's audio thread is never parked behind the game's
void WorkletRender(f32* left, f32* right, u32 frames);
}
