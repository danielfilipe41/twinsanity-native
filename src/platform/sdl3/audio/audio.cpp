// The host's side of the sound: the module behind Platform::Audio, the module's mix handed to SDL, and the movie's PCM mixed
// on top of it.
#include "audio.h"

#include "soundmodule.h"

#include "platform/audio.h"
#include "platform/sound.h"
#include "../settings.h"

#include <SDL3/SDL.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>

#include "platform/time.h"
#include <cstring>
#include <vector>

namespace
{
using namespace SdlAudio::Spu2;

constexpr s32 MixRate = 48000;
constexpr s32 MixChannels = 2;
constexpr s32 MixFrames = 1024;

SDL_AudioStream* g_AudioStream = nullptr;

#if defined(__EMSCRIPTEN__)
// The web's lock: the game's thread (the page's) is the only one that waits for it, and it may take it again while it holds it, as
// SDL's mutex lets it. The audio worklet's thread, where the threaded page mixes, only ever tries it (WorkletRender): the browser's
// audio thread must not wait, and a pthread mutex would park it on a futex there. Owner 0 is free, 1 the page, 2 the worklet
std::atomic<u32> g_AudioOwner{0};
u32 g_AudioDepth = 0;
#else
SDL_Mutex* g_AudioLock = nullptr;

SDL_Mutex* AudioLock()
{
    if (g_AudioLock == nullptr)
    {
        g_AudioLock = SDL_CreateMutex();
    }

    return g_AudioLock;
}
#endif

} // namespace

#if defined(__EMSCRIPTEN__)
void SdlAudio::LockAudio()
{
    if (g_AudioOwner.load(std::memory_order_relaxed) == 1u)
    {
        g_AudioDepth++;
        return;
    }

    u32 expected = 0;
    while (!g_AudioOwner.compare_exchange_weak(expected, 1u, std::memory_order_acquire, std::memory_order_relaxed))
    {
        // The worklet holds it for one mix of a few hundred frames at most
        expected = 0;
    }
    g_AudioDepth = 1;
}

void SdlAudio::UnlockAudio()
{
    if (--g_AudioDepth == 0)
    {
        g_AudioOwner.store(0, std::memory_order_release);
    }
}
#else
void SdlAudio::LockAudio()
{
    SDL_LockMutex(AudioLock());
}

void SdlAudio::UnlockAudio()
{
    SDL_UnlockMutex(AudioLock());
}
#endif

namespace
{
using SdlAudio::LockAudio;
using SdlAudio::UnlockAudio;


// The movie's sound: its frames, how far through them the device is, and the volume being ramped to (a movie stopped with its
// sound still sounding would otherwise be cut mid-waveform)
constexpr s32 MovieVolumeShift = 12;

struct MoviePcm
{
    bool playing = false;
    // Whether every frame is in (MoviePcmEnd): until then the frames are still being appended as the movie is read
    bool complete = true;
    std::vector<s16> frames;
    u32 position = 0;
    s32 volume = 0;
    s32 targetVolume = 0;
};

MoviePcm g_MoviePcm;

// The movie's frames added to the module's, both held to the range as the DAC does
void MixMoviePcm(s16* stereo, u32 frames)
{
    if (!g_MoviePcm.playing || (g_MoviePcm.frames.empty() && g_MoviePcm.complete))
    {
        return;
    }

    for (u32 frame = 0; frame < frames; frame++)
    {
        if (g_MoviePcm.volume != g_MoviePcm.targetVolume)
        {
            s32 step = (g_MoviePcm.targetVolume - g_MoviePcm.volume) / 64;
            g_MoviePcm.volume += step != 0 ? step : (g_MoviePcm.volume < g_MoviePcm.targetVolume ? 1 : -1);
        }

        u32 at = g_MoviePcm.position * 2;
        if (at + 1 >= g_MoviePcm.frames.size())
        {
            if (!g_MoviePcm.complete)
            {
                // The movie's file has not been read this far yet: silence, counted, so what is appended next still lands
                // on its own time
                g_MoviePcm.position++;
                continue;
            }
            // Its sound is over: the movie's sound runs its length and does not start again
            g_MoviePcm.targetVolume = 0;
            return;
        }

        s32 left = stereo[frame * 2] + g_MoviePcm.frames[at] * g_MoviePcm.volume / (1 << MovieVolumeShift);
        s32 right = stereo[frame * 2 + 1] + g_MoviePcm.frames[at + 1] * g_MoviePcm.volume / (1 << MovieVolumeShift);
        stereo[frame * 2] = static_cast<s16>(Saturate(left));
        stereo[frame * 2 + 1] = static_cast<s16>(Saturate(right));
        g_MoviePcm.position++;
    }
}

void SDLCALL FeedAudio(void* userdata, SDL_AudioStream* stream, int additional, int total)
{
    (void)userdata;
    (void)total;
    if (additional <= 0)
    {
        return;
    }

    s32 frames = additional / (MixChannels * static_cast<s32>(sizeof(s16)));
    if (frames <= 0)
    {
        return;
    }

    // The options the player set are written by the game thread's own tick (HostSettingsTick, Platform::Graphics::
    // BeginLogicFrame), not here: this callback must not read the game's state while the game thread writes it, nor
    // touch the filesystem while the device waits on it

    // SDL asks for what the stream needs right now: filling less than asked leaves it short and the device underruns (the
    // audible pop). The request is served whole, one MixFrames chunk at a time, rather than truncated at a cap
    static s16 mixed[MixFrames * 2];
    while (frames > 0)
    {
        s32 chunk = frames > MixFrames ? MixFrames : frames;
        LockAudio();
        Module().Mix(mixed, static_cast<u32>(chunk));
        MixMoviePcm(mixed, static_cast<u32>(chunk));
        UnlockAudio();

        SDL_PutAudioStreamData(stream, mixed, chunk * MixChannels * static_cast<s32>(sizeof(s16)));

        frames -= chunk;
    }
}

bool g_WorkletAudio = false;

#if defined(__EMSCRIPTEN__)
// The worklet's own ring of mixed frames: only the worklet's thread reads or writes it, so it needs no lock. RingFrames is a power
// of two; WorkletAhead is how far ahead of the browser it keeps (about 21 ms at 48 kHz, on top of the browser's own block), and
// WorkletChunk how much one go at the module mixes
constexpr u32 RingFrames = 4096;
constexpr u32 WorkletAhead = 1024;
constexpr u32 WorkletChunk = 256;
s16 g_Ring[RingFrames * 2];
u32 g_RingRead = 0;
u32 g_RingWrite = 0;
#endif

bool StartAudio()
{
    if (g_AudioStream != nullptr || g_WorkletAudio)
    {
        return true;
    }

#if defined(__EMSCRIPTEN__)
    // The threaded page mixes on the browser's audio thread rather than in SDL's callback on the page's. The module and the
    // processor are made here first: their constructors are not safe to run for the first time on the worklet's thread
    Module();
    SoundProcessor();
    if (SdlAudio::WebWorkletStart(MixRate))
    {
        g_WorkletAudio = true;
        std::fprintf(stderr, "sdl3: sound on the audio worklet's thread, %d Hz, %d channels\n", MixRate, MixChannels);
        return true;
    }
#endif

    SDL_AudioSpec spec;
    spec.format = SDL_AUDIO_S16;
    spec.channels = MixChannels;
    spec.freq = MixRate;
    g_AudioStream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, FeedAudio, nullptr);
    if (g_AudioStream == nullptr)
    {
        std::fprintf(stderr, "sdl3: SDL_OpenAudioDeviceStream failed: %s\n", SDL_GetError());
        return false;
    }

    if (!SDL_ResumeAudioStreamDevice(g_AudioStream))
    {
        std::fprintf(stderr, "sdl3: SDL_ResumeAudioStreamDevice failed: %s\n", SDL_GetError());
        SDL_DestroyAudioStream(g_AudioStream);
        g_AudioStream = nullptr;
        return false;
    }

    std::fprintf(stderr, "sdl3: sound device %d Hz, %d channels\n", MixRate, MixChannels);
    return true;
}
}

void SdlAudio::MoviePcmOpen()
{
    LockAudio();
    g_MoviePcm = MoviePcm();
    g_MoviePcm.complete = false;
    UnlockAudio();
}

void SdlAudio::MoviePcmReserve(u32 frames)
{
    LockAudio();
    g_MoviePcm.frames.reserve(static_cast<size_t>(frames) * 2);
    UnlockAudio();
}

void SdlAudio::MoviePcmAppend(u32 frames, const s16* stereo)
{
    if (frames == 0 || stereo == nullptr)
    {
        return;
    }

    LockAudio();
    g_MoviePcm.frames.insert(g_MoviePcm.frames.end(), stereo, stereo + static_cast<size_t>(frames) * 2);
    UnlockAudio();
}

void SdlAudio::MoviePcmEnd()
{
    LockAudio();
    g_MoviePcm.complete = true;
    UnlockAudio();
}

u32 SdlAudio::MoviePcmAhead()
{
    LockAudio();
    const u32 appended = static_cast<u32>(g_MoviePcm.frames.size() / 2);
    const u32 ahead = appended > g_MoviePcm.position ? appended - g_MoviePcm.position : 0;
    UnlockAudio();
    return ahead;
}

void SdlAudio::MoviePcmStart(f32 volume)
{
    LockAudio();
    g_MoviePcm.playing = !g_MoviePcm.frames.empty() || !g_MoviePcm.complete;
    g_MoviePcm.position = 0;
    s32 scaled = static_cast<s32>(volume * (1 << MovieVolumeShift));
    g_MoviePcm.volume = scaled < 0 ? 0 : scaled;
    g_MoviePcm.targetVolume = g_MoviePcm.volume;
    UnlockAudio();
}

void SdlAudio::MoviePcmStop()
{
    // Let go of at once (the game has the screen back) and wipe the state so a silent movie after one with PCM does not replay
    // the previous soundtrack (the retail audio init zeroes the IOP ring size and flags for any mode other than 48 kHz stereo)
    LockAudio();
    g_MoviePcm.playing = false;
    g_MoviePcm.complete = true;
    g_MoviePcm.frames.clear();
    g_MoviePcm.frames.shrink_to_fit();
    g_MoviePcm.position = 0;
    g_MoviePcm.volume = g_MoviePcm.targetVolume = 0;
    UnlockAudio();
}

s32 Platform::Sound::InitialiseRemote()
{
    return StartAudio() ? 0 : -1;
}

// ---- Platform::Audio, over the module ----

void Platform::Audio::Reset()
{
    // The processor starts fresh first: that is what puts every group at full and every core where its start-up leaves it. The
    // host's settings file, if there is one, is put over that afterwards (it calls SetGroupVolume). The other way round the file
    // went in and the reset took it straight back out, and the game's own ApplyGroupVolumes - which writes the values it keeps -
    // then wrote the file's zeros to the module: a run that read a file written before the game set its options was silent
    LockAudio();
    Module().Reset();
    UnlockAudio();
    HostSettingsApplyOnce();
}

void Platform::Audio::PauseAll()
{
    LockAudio();
    Module().PauseAll();
    UnlockAudio();
}

void Platform::Audio::ResumeAll()
{
    LockAudio();
    Module().ResumeAll();
    UnlockAudio();
}

s32 Platform::Audio::LendToMovie()
{
    // The module's key-ons are taken away for the movie. Nothing it holds is let go of: the game's music players are still in
    // their playing state when the module comes back, and the game never re-starts a track it believes is playing
    LockAudio();
    Module().LendToMovie();
    UnlockAudio();
    return 0;
}

s32 Platform::Audio::ReclaimFromMovie()
{
    LockAudio();
    Module().ReclaimFromMovie();
    UnlockAudio();
    return 0;
}

void Platform::Audio::CompactSoundMemory()
{
    LockAudio();
    Module().CompactSoundMemory();
    UnlockAudio();
}

u32 Platform::Audio::SoundMemoryUsed()
{
    LockAudio();
    u32 used = Module().MemoryUsed();
    UnlockAudio();
    return used;
}

u32 Platform::Audio::SoundMemoryTotal()
{
    // The processor's memory size, a constant: no lock for the same reason as PitchOfRate below
    return Module().MemoryTotal();
}

u32 Platform::Audio::LoadedSoundCount()
{
    LockAudio();
    u32 count = Module().LoadedSoundCount();
    UnlockAudio();
    return count;
}

u32 Platform::Audio::LoadedSoundId(u32 index)
{
    LockAudio();
    u32 id = Module().LoadedSoundId(index);
    UnlockAudio();
    return id;
}

u32 Platform::Audio::LoadedSoundIds(u32* ids, u32 capacity)
{
    // One lock for the whole list: the game asks for it every keep-alive, and a lock a sound would hold the mixer off that many times
    LockAudio();
    u32 count = Module().LoadedSoundIds(ids, capacity);
    UnlockAudio();
    return count;
}

u32 Platform::Audio::LoadedSoundWords()
{
    LockAudio();
    u32 words = Module().LoadedSoundWords();
    UnlockAudio();
    return words;
}

void Platform::Audio::NoteSceneBegin()
{
    LockAudio();
    Module().NoteSceneBegin();
    UnlockAudio();
}

void Platform::Audio::HoldSilent(u32 held, const s32* musicGroups, u32 musicGroupCount)
{
    LockAudio();
    Module().HoldSilent(held != 0, musicGroups, musicGroupCount);
    UnlockAudio();
}

void Platform::Audio::SetGroupVolume(s32 group, u32 left, u32 right)
{
    LockAudio();
    Module().SetGroupVolume(group, left, right);
    UnlockAudio();
}

s32 Platform::Audio::SetVoiceVolume(s32 voice, s16 left, s16 right)
{
    LockAudio();
    s32 result = Module().SetVoiceVolume(voice, left, right);
    UnlockAudio();
    return result;
}

s32 Platform::Audio::SetVoicePitch(s32 voice, u16 pitch)
{
    LockAudio();
    s32 result = Module().SetVoicePitch(voice, pitch);
    UnlockAudio();
    return result;
}

void Platform::Audio::SetVoiceReverb(s32 voice, bool on)
{
    LockAudio();
    Module().SetVoiceReverb(voice, on);
    UnlockAudio();
}

void Platform::Audio::ReleaseVoice(s32 voice, u32 rate)
{
    LockAudio();
    Module().ReleaseVoice(voice, rate);
    UnlockAudio();
}

s32 Platform::Audio::IsVoiceFree(s32 voice)
{
    LockAudio();
    s32 result = Module().IsVoiceFree(voice);
    UnlockAudio();
    return result;
}

void Platform::Audio::SetReverb(s32 core, s32 mode, u16 depthLeft, u16 depthRight, u16 delay, u16 feedback)
{
    LockAudio();
    Module().SetReverb(core, mode, depthLeft, depthRight, delay, feedback);
    UnlockAudio();
}

void Platform::Audio::ClearReverb(s32 core)
{
    LockAudio();
    Module().ClearReverb(core);
    UnlockAudio();
}

void Platform::Audio::SetReverbVolume(s32 core, s16 left, s16 right)
{
    LockAudio();
    Module().SetReverbVolume(core, left, right);
    UnlockAudio();
}

u32 Platform::Audio::ReserveSoundMemory(u32 size)
{
    LockAudio();
    u32 address = Module().ReserveSoundMemory(size);
    UnlockAudio();
    return address;
}

void Platform::Audio::SoundBankLoaded(u16 bank)
{
    LockAudio();
    Module().SoundBankLoaded(bank);
    UnlockAudio();
}

void Platform::Audio::ReserveSounds(u16 count)
{
    LockAudio();
    Module().ReserveSounds(count);
    UnlockAudio();
}

void Platform::Audio::ReleaseSound(u32 sound)
{
    LockAudio();
    Module().ReleaseSound(sound);
    UnlockAudio();
}

s32 Platform::Audio::PlaySound(u32 sound, u32 voiceAndGroup, s16 left, s16 right, u16 pitch, u32 attack, u32 release,
                               u32 loops)
{
    LockAudio();
    s32 result = Module().PlaySound(sound, voiceAndGroup, left, right, pitch, attack, release, loops);
    UnlockAudio();
    return result;
}

s32 Platform::Audio::PitchOfRate(s32 rate)
{
    // No lock: the pitch a rate plays at is arithmetic over the rate and reads no module state (unlike the calls around
    // it, which the device's thread may be mixing against)
    return Module().PitchOfRate(rate);
}

u32 Platform::Audio::ChannelBufferAddress(s32 channel)
{
    LockAudio();
    u32 address = Module().ChannelBufferAddress(channel);
    UnlockAudio();
    return address;
}

void Platform::Audio::ReadMusic(s32 file, u32 offset, u32 size)
{
    LockAudio();
    Module().ReadMusic(file, offset, size);
    UnlockAudio();
}

s32 Platform::Audio::StreamMusic(s32 file, s32 channel, u32 voiceAndGroup, u16 pitch, bool once)
{
    // The track's region is read here, with the device lock not held: a disc read under it parks the mixer for the read's
    // length, and the device underruns while it waits. The stream's start then only installs bytes it was handed
    std::vector<u8> prepared;
    // TEMPORARY probe (TWINSANITY_TEST_AUDIO=1): how long the track's region takes to read, which is the game's thread parked while
    // the menu's music waits
    static const bool testAudio = std::getenv("TWINSANITY_TEST_AUDIO") != nullptr;
    const u64 before = testAudio
                           ? Platform::Time::Ticks() / (Platform::Time::TicksPerSecond / 1000)
                           : 0;
    Module().PrepareStream(file, &prepared);
    if (testAudio)
    {
        const u64 after = Platform::Time::Ticks() / (Platform::Time::TicksPerSecond / 1000);
        std::fprintf(stderr, "audio: [%llu ms] stream read %u bytes took %llu ms\n", static_cast<unsigned long long>(after),
                     static_cast<u32>(prepared.size()), static_cast<unsigned long long>(after - before));
    }

    LockAudio();
    s32 result = Module().StreamMusic(file, channel, voiceAndGroup, pitch, once, &prepared);
    UnlockAudio();
    return result;
}

void Platform::Audio::InterleaveMusic(s32 channel, u32 blockSize)
{
    LockAudio();
    Module().InterleaveMusic(channel, blockSize);
    UnlockAudio();
}

void Platform::Audio::AddMusicChannel(s32 child, s32 parent, u32 voiceAndGroup, u32 soundAddress)
{
    LockAudio();
    Module().AddMusicChannel(child, parent, voiceAndGroup, soundAddress);
    UnlockAudio();
}

void Platform::Audio::SetMusicEnd(s32 channel, u32 end)
{
    LockAudio();
    Module().SetMusicEnd(channel, end);
    UnlockAudio();
}

void Platform::Audio::PrepareMusic(s32 channel)
{
    LockAudio();
    Module().PrepareMusic(channel);
    UnlockAudio();
}

bool Platform::Audio::IsMusicReady(s32 channel)
{
    LockAudio();
    bool ready = Module().IsMusicReady(channel);
    UnlockAudio();
    return ready;
}

s32 Platform::Audio::PlayMusic(s32 channel)
{
    LockAudio();
    s32 result = Module().PlayMusic(channel);
    UnlockAudio();
    return result;
}

bool Platform::Audio::IsMusicPlaying(s32 channel)
{
    LockAudio();
    bool playing = Module().IsMusicPlaying(channel);
    UnlockAudio();
    return playing;
}

void Platform::Audio::StopMusic(s32 channel)
{
    LockAudio();
    Module().StopMusic(channel);
    UnlockAudio();
}

#if defined(__EMSCRIPTEN__)
// The page's builds without the worklet (web/audio_worklet.cpp is linked into the threaded one only) answer no here and play
// through SDL's device
__attribute__((weak)) bool SdlAudio::WebWorkletStart(s32 rate)
{
    (void)rate;
    return false;
}

void SdlAudio::WorkletRender(f32* left, f32* right, u32 frames)
{
    // Mix ahead while the module is free. Only ever tried: the game's thread holds it while it drives the module, and the audio
    // thread waits for nobody -- what is already in the ring plays meanwhile
    while (g_RingWrite - g_RingRead < WorkletAhead + frames)
    {
        u32 expected = 0;
        if (!g_AudioOwner.compare_exchange_strong(expected, 2u, std::memory_order_acquire, std::memory_order_relaxed))
        {
            break;
        }

        s16 mixed[WorkletChunk * 2];
        Module().Mix(mixed, WorkletChunk);
        MixMoviePcm(mixed, WorkletChunk);
        g_AudioOwner.store(0, std::memory_order_release);

        for (u32 frame = 0; frame < WorkletChunk; frame++)
        {
            const u32 at = (g_RingWrite + frame) & (RingFrames - 1);
            g_Ring[at * 2] = mixed[frame * 2];
            g_Ring[at * 2 + 1] = mixed[frame * 2 + 1];
        }
        g_RingWrite += WorkletChunk;
    }

    constexpr f32 Scale = 1.0f / 32768.0f;
    for (u32 frame = 0; frame < frames; frame++)
    {
        if (g_RingRead == g_RingWrite)
        {
            // Run dry (the game held the module through all of it): silence until it lets go
            left[frame] = 0.0f;
            right[frame] = 0.0f;
            continue;
        }

        const u32 at = g_RingRead & (RingFrames - 1);
        left[frame] = static_cast<f32>(g_Ring[at * 2]) * Scale;
        right[frame] = static_cast<f32>(g_Ring[at * 2 + 1]) * Scale;
        g_RingRead++;
    }
}
#endif
