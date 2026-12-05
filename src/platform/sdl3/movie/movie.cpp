// Movie player: Platform::Movie over the software MPEG-2 core (mpeg2.h). The PS2's player
// (src/platform/ps2/movie/player.cpp) streams sectors, decodes on the IPU into the depth buffer's page and draws
// bucket-27 sprites from the vertical blank; the host streams the PSS through Platform::Files too -- Open reads only the
// head the first pictures and the first of the sound need, and every Step reads on (a bounded amount, only as far as it
// has to stay ahead), demuxes what came in, feeds the video to the decoder and appends the sound -- decodes to planar YUV
// and presents through bgfx view 27 (the Movies bucket). The shared 2D program only samples RGBA, so each picture's three
// planes go up as R8 textures and a pass of their own (view 38, fs_movieyuv.sc) converts them on the GPU into an RGBA8
// target the picture's size (BT.601 studio swing, clamped, bit-identical to ConvertYuvToRgba), which the draw samples as
// it would an uploaded picture. ConvertYuvToRgba on the CPU is the fallback (no shader blob for the renderer, no R8 or
// RGBA8 target, TWINSANITY_MOVIE_CPU=1) and what the debug checksum is hashed from, on demand. LentMemorySize bytes are lent until Close and ignored (heap vectors, so nullptr is safe); the selected PCM
// sub-stream goes to the movie's own PCM as it is read, playing like retail's ring until Close.
#include "../audio/audio.h"
#include "../graphics/host_graphics.h"
#include "../graphics/draws_host.h"
#include "../graphics/host_shaders.h"
#include "movie_debug.h"
#include "mpeg2.h"
#include "platform/files.h"
#include "platform/movie.h"

#include <algorithm>
#include <bgfx/bgfx.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#if defined(__EMSCRIPTEN__)
#include <emscripten.h>
#endif

// BgfxWindowWidth/Height live in the graphics context's header, which pulls SDL headers; the movie only needs the
// two sizes, restated here (entry.cpp's fixed 960x540 window)
// The Movies bucket's view: the picture quad draws here, over the frame's view 0
constexpr bgfx::ViewId MovieView = 27;
// The picture's YUV-to-RGB pass, into the movie's own target: ordered just before the Movies bucket (bgfx_context.cpp
// OrderViews), so the draw in view 27 samples the picture converted in the same frame
constexpr bgfx::ViewId MovieConvertView = 38;
// TWINSANITY_MOVIE_GPU_CHECK's readback: a blit of the converted picture, in a view after the conversion's (a view's blits
// run before its draws, so the conversion's own view would copy the previous picture)
constexpr bgfx::ViewId MovieCheckView = 39;

// A quad vertex matching the shared 2D program's layout (Position 3f, TexCoord0 2f, Color0 4f): kept local so this
// file never touches the sibling-owned 2D objects
struct MovieVertex
{
    f32 x;
    f32 y;
    f32 z;
    f32 s;
    f32 t;
    f32 red;
    f32 green;
    f32 blue;
    f32 alpha;
};

bgfx::VertexLayout MovieLayout()
{
    bgfx::VertexLayout layout;
    layout.begin()
        .add(bgfx::Attrib::Position, 3, bgfx::AttribType::Float)
        .add(bgfx::Attrib::TexCoord0, 2, bgfx::AttribType::Float)
        .add(bgfx::Attrib::Color0, 4, bgfx::AttribType::Float)
        .end();
    return layout;
}

MovieVertex MovieCorner(f32 fractionX, f32 fractionY, f32 s, f32 t)
{
    f32 clipX = 0.0f;
    f32 clipY = 0.0f;
    Platform::Graphics::HostMapToClip(fractionX, fractionY, &clipX, &clipY);
    return {clipX, clipY, 0.0f, s, t, 1.0f, 1.0f, 1.0f, 1.0f};
}
namespace
{
// The host player, kept in the game's PlayerSize bytes (Construct zero-fills then placement-news it)
constexpr u32 QueueSlots = 2;
constexpr u32 AudioProbeBytes = 64;
// The selected PCM sub-stream's header (SShd then SSbd: rate, channels,
// interleave and body size, retail's MovieAudioHeader) and its body's bytes
constexpr u32 AudioHeaderBytes = 0x28;
constexpr u32 AudioHeaderRate = 12;
constexpr u32 AudioHeaderChannels = 16;
constexpr u32 AudioHeaderInterleave = 20;
constexpr u32 AudioHeaderBodySize = 36;
constexpr s32 MoviePcmRate = 48000;
constexpr s32 MoviePcmChannels = 2;

// The streaming's sizes. A read is a piece at a time (the web build's file layer fetches the disc in 256 KB chunks, so a
// piece is a quarter of one fetch). Open reads until the first pictures and a half second of sound are in, but never more than
// its cap; a Step reads only while the stream is less than the lead ahead of what plays, and never more than its budget,
// which is about five times what a retail PSS (video and sound, ~53 KB) spends in a picture's time, so the read
// keeps up from a Step at the movie's rate, and pulls ahead from a host that steps faster. A decoder that runs dry all the
// same (a stall) reads on right there, a piece at a time, until it has its picture
constexpr u32 ReadPieceBytes = 0x10000;
constexpr u32 OpenReadBytes = 0x100000;
constexpr u32 StepReadBytes = 0x40000;
constexpr u32 OpenLeadPictures = 4;
constexpr u32 OpenLeadAudioFrames = MoviePcmRate / 2;
constexpr u32 LeadPictures = 30;
constexpr u32 LeadAudioFrames = MoviePcmRate * 3 / 2;

// The selected sound's state as the stream is read: its header not all in yet, then playable (48 kHz stereo) or not
enum class AudioState : u8
{
    Header,
    Streaming,
    Silent,
};

struct HostPlayer
{
    bool opened = false;
    bool finished = false;
    void (*present)() = nullptr;
    u32 audioChannel = 0;
    // The file, open while there is more of it to read: its size, how much has been read, and the piece read into. The
    // demuxer keeps what it has not taken apart yet; demuxDone once it has reached the end (or given up on a bad stream)
    s32 descriptor = -1;
    u32 fileSize = 0;
    u32 fileRead = 0;
    // Where the page was last asked to fetch ahead from (UINT32_MAX: not yet): it is asked again once the read has moved on
    // a chunk, not every step
    u32 prefetchAskedAt = UINT32_MAX;
    std::vector<u8> piece;
    std::unique_ptr<HostMovie::Demux> demux;
    bool demuxDone = false;
    HostMovie::Decoder decoder;
    // The selected PCM sub-stream: its total bytes, its first bytes, its
    // header's bytes so far and its body's bytes past the header that are
    // not a whole left-right pair of blocks yet
    u32 audioBytes = 0;
    u8 audioProbe[AudioProbeBytes] = {};
    u32 audioProbeLength = 0;
    u8 audioHeader[AudioHeaderBytes] = {};
    u32 audioHeaderBytes = 0;
    AudioState audioState = AudioState::Header;
    u32 audioInterleave = 0;
    std::vector<u8> audioBody;
    std::vector<s16> stereo;
    // Times the decoder ran dry and a Step had to read on before it had its picture, and the longest a Step's read-ahead
    // took (the log at Close)
    u32 starved = 0;
    std::chrono::steady_clock::duration worstReadAhead{};
    // Retail's staging, exactly: the last decoded picture (player->decoded) waits while fewer than two queue
    HostMovie::YuvFrame staging;
    bool stagingValid = false;
    HostMovie::YuvFrame queue[QueueSlots];
    u32 queued = 0;
    // The picture on screen (QueuePicture's), its CPU-converted RGBA, its checksum and its bgfx texture
    HostMovie::YuvFrame current;
    bool hasCurrent = false;
    // The CPU conversion: made by the fallback's upload, or on demand for the checksum. rgbaCurrent is whether it holds
    // the current picture's
    std::vector<u8> rgba;
    bool rgbaCurrent = false;
    u32 lastChecksum = 0;
    // lastChecksum is only read by debug/test code: hashed from rgba on demand instead of every picture
    bool checksumDirty = false;
    u32 presented = 0;
    // The fallback's picture: the CPU's RGBA, uploaded
    bgfx::TextureHandle texture = BGFX_INVALID_HANDLE;
    u32 textureWidth = 0;
    u32 textureHeight = 0;
    // The GPU path: the three planes (Y, Cb, Cr) as R8 textures, and the RGBA8 target the conversion pass writes (its
    // texture is what the draw samples). gpuPicture is whether the picture on screen is the target's (else the fallback's)
    bgfx::TextureHandle planes[3] = {BGFX_INVALID_HANDLE, BGFX_INVALID_HANDLE, BGFX_INVALID_HANDLE};
    bgfx::FrameBufferHandle converted = BGFX_INVALID_HANDLE;
    bgfx::TextureHandle convertedTexture = BGFX_INVALID_HANDLE;
    u32 convertedWidth = 0;
    u32 convertedHeight = 0;
    bool gpuPicture = false;
    // QueuePicture's own time over the movie (the log at Close)
    std::chrono::steady_clock::duration queueTime{};
    u32 queueCount = 0;
    u32 frames = 0;
    // The next present's scheduled time (WaitFrame paces to the movie's frame rate; the host loop is unpaced)
    std::chrono::steady_clock::time_point nextPresent{};
};
static_assert(sizeof(HostPlayer) <= Platform::Movie::PlayerSize, "host player must fit the game's storage");
HostPlayer* AsHost(Platform::Movie::Player* player)
{
    return reinterpret_cast<HostPlayer*>(player);
}

const HostPlayer* AsHost(const Platform::Movie::Player* player)
{
    return reinterpret_cast<const HostPlayer*>(player);
}

// Whether bgfx runs (a display's GL context exists): every GPU call goes through this, so the headless proof
// (no BgfxInit) still decodes, converts and checksums without touching bgfx. The caps are what bgfx itself publishes for
// that question (null until it is initialised); the internal data's context pointer is not: the web build's bgfx keeps it
// null even while it renders, so a movie there made no texture and drew nothing at all
bool GpuReady()
{
    return bgfx::getCaps() != nullptr;
}

u32 Fnv1a(const u8* bytes, u32 length)
{
    u32 hash = 2166136261u;
    for (u32 i = 0; i < length; i++)
    {
        hash ^= bytes[i];
        hash *= 16777619u;
    }
    return hash;
}

// The PSS's disc name ("\\FMV\\INTRO.PSS;1") to a host path: slashes as they are, the leading root and the ";1"
// suffix stripped (the null files layer then matches case-insensitively)
std::string HostMoviePath(const char* file)
{
    std::string path(file != nullptr ? file : "");
    u32 start = 0;
    while (start < path.size() && (path[start] == '\\' || path[start] == '/'))
    {
        start++;
    }
    if (start != 0)
    {
        path = path.substr(start);
    }
    const char* suffix = Platform::Movie::FileSuffix;
    u32 suffixLength = static_cast<u32>(std::strlen(suffix));
    if (path.size() >= suffixLength && path.compare(path.size() - suffixLength, suffixLength, suffix) == 0)
    {
        path.resize(path.size() - suffixLength);
    }
    return path;
}

// BT.601 studio swing to RGBA, clamped: the CPU convert QueuePicture uploads
void ConvertYuvToRgba(const HostMovie::YuvFrame& frame, std::vector<u8>* rgba)
{
    u32 width = frame.width;
    u32 height = frame.height;
    // Every byte is written below, so only the invalid-input path needs the zero fill
    rgba->resize(static_cast<size_t>(width) * height * 4);
    if (width == 0 || height == 0 || frame.pixels.size() < static_cast<size_t>(width) * height)
    {
        std::fill(rgba->begin(), rgba->end(), static_cast<u8>(0));
        return;
    }
    const u8* yPlane = frame.pixels.data();
    size_t ySize = static_cast<size_t>(width) * height;
    size_t chromaSize = static_cast<size_t>(width / 2) * (height / 2);
    const u8* cbPlane = yPlane + ySize;
    const u8* crPlane = frame.pixels.size() >= ySize + chromaSize * 2 ? cbPlane + chromaSize : nullptr;
    u8* out = rgba->data();
    // The chroma planes are half size in each direction, so a 2x2 group of pixels shares one Cb/Cr pair: the pair is
    // read once here and used for both pixels of the row and both rows of the group, instead of being indexed and
    // bounds-checked per pixel. The clamp of the old inner loop also never fired -- the planes are always exactly
    // width/2 by height/2, so chromaX and chromaY are already in range -- and it is gone with it. The arithmetic per
    // pixel is unchanged, so the bytes written are the same
    const bool hasChroma = crPlane != nullptr;
    const u32 chromaWidth = width / 2;
    const u32 lumaWidth = width;
    for (u32 y = 0; y < height; y++)
    {
        const u8* luma = yPlane + static_cast<size_t>(y) * lumaWidth;
        const u8* cbRow = hasChroma ? cbPlane + static_cast<size_t>(y / 2) * chromaWidth : nullptr;
        const u8* crRow = hasChroma ? crPlane + static_cast<size_t>(y / 2) * chromaWidth : nullptr;
        u8* outRow = out + static_cast<size_t>(y) * lumaWidth * 4;
        for (u32 x = 0; x < width; x++)
        {
            const s32 c = static_cast<s32>(luma[x]) - 16;
            s32 d = 0;
            s32 e = 0;
            if (hasChroma)
            {
                d = static_cast<s32>(cbRow[x / 2]) - 128;
                e = static_cast<s32>(crRow[x / 2]) - 128;
            }
            s32 red = (298 * c + 409 * e + 128) >> 8;
            s32 green = (298 * c - 100 * d - 208 * e + 128) >> 8;
            s32 blue = (298 * c + 516 * d + 128) >> 8;
            u8* pixel = outRow + static_cast<size_t>(x) * 4;
            pixel[0] = static_cast<u8>(red < 0 ? 0 : red > 255 ? 255 : red);
            pixel[1] = static_cast<u8>(green < 0 ? 0 : green > 255 ? 255 : green);
            pixel[2] = static_cast<u8>(blue < 0 ? 0 : blue > 255 ? 255 : blue);
            pixel[3] = 0xFF;
        }
    }
}

void DropTexture(HostPlayer* host)
{
    if (bgfx::isValid(host->texture))
    {
        if (GpuReady())
        {
            bgfx::destroy(host->texture);
        }
        host->texture = BGFX_INVALID_HANDLE;
    }
    host->textureWidth = 0;
    host->textureHeight = 0;
}

// The GPU path's planes and target let go (Close, a new picture size, or a creation that failed)
void DropConverted(HostPlayer* host)
{
    const bool live = GpuReady();
    for (bgfx::TextureHandle& plane : host->planes)
    {
        if (bgfx::isValid(plane) && live)
        {
            bgfx::destroy(plane);
        }
        plane = BGFX_INVALID_HANDLE;
    }
    // The target owns its texture (created with destroyTexture set), so the one handle takes both
    if (bgfx::isValid(host->converted) && live)
    {
        bgfx::destroy(host->converted);
    }
    host->converted = BGFX_INVALID_HANDLE;
    host->convertedTexture = BGFX_INVALID_HANDLE;
    host->convertedWidth = 0;
    host->convertedHeight = 0;
    host->gpuPicture = false;
}

// The conversion pass's program and uniforms, made once for every player (like the screen filter's, screenfx.cpp). usable
// is false where the pass can't run and every picture takes the CPU path instead: a renderer this build has no blob for
// (HostCreateShader's invalid handle: Direct3D without the movie's DXBC, Metal), a renderer without R8 textures or RGBA8
// targets (or with R8 only emulated, which would repack the planes), or TWINSANITY_MOVIE_CPU=1
struct MovieYuvPass
{
    bool made = false;
    bool usable = false;
    bgfx::ProgramHandle program = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle samplers[3] = {BGFX_INVALID_HANDLE, BGFX_INVALID_HANDLE, BGFX_INVALID_HANDLE};
    bgfx::UniformHandle size = BGFX_INVALID_HANDLE;
};
MovieYuvPass g_yuvPass;

bool MakeYuvPass()
{
    if (g_yuvPass.made)
    {
        return g_yuvPass.usable;
    }
    g_yuvPass.made = true;
    const char* forced = std::getenv("TWINSANITY_MOVIE_CPU");
    if (forced != nullptr && std::strcmp(forced, "0") != 0)
    {
        std::fprintf(stderr, "movie: TWINSANITY_MOVIE_CPU set, pictures convert on the CPU\n");
        return false;
    }
    const bgfx::Caps* caps = bgfx::getCaps();
    const u32 r8 = caps->formats[bgfx::TextureFormat::R8];
    const u32 rgba8 = caps->formats[bgfx::TextureFormat::RGBA8];
    if ((r8 & BGFX_CAPS_FORMAT_TEXTURE_2D) == 0 || (r8 & BGFX_CAPS_FORMAT_TEXTURE_2D_EMULATED) != 0 ||
        (rgba8 & BGFX_CAPS_FORMAT_TEXTURE_FRAMEBUFFER) == 0)
    {
        std::fprintf(stderr, "movie: the %s renderer has no R8 texture or RGBA8 target, pictures convert on the CPU\n",
                     bgfx::getRendererName(bgfx::getRendererType()));
        return false;
    }
    bgfx::ShaderHandle vs = Platform::Graphics::HostCreateShader(Platform::Graphics::HostShader::MovieYuvVertex);
    bgfx::ShaderHandle fs = Platform::Graphics::HostCreateShader(Platform::Graphics::HostShader::MovieYuvFragment);
    if (!bgfx::isValid(vs) || !bgfx::isValid(fs))
    {
        if (bgfx::isValid(vs))
        {
            bgfx::destroy(vs);
        }
        if (bgfx::isValid(fs))
        {
            bgfx::destroy(fs);
        }
        std::fprintf(stderr, "movie: no YUV shader for the %s renderer, pictures convert on the CPU\n",
                     bgfx::getRendererName(bgfx::getRendererType()));
        return false;
    }
    g_yuvPass.program = bgfx::createProgram(vs, fs, true);
    if (!bgfx::isValid(g_yuvPass.program))
    {
        std::fprintf(stderr, "movie: the YUV program failed, pictures convert on the CPU\n");
        return false;
    }
    g_yuvPass.samplers[0] = bgfx::createUniform("s_movieY", bgfx::UniformType::Sampler);
    g_yuvPass.samplers[1] = bgfx::createUniform("s_movieCb", bgfx::UniformType::Sampler);
    g_yuvPass.samplers[2] = bgfx::createUniform("s_movieCr", bgfx::UniformType::Sampler);
    g_yuvPass.size = bgfx::createUniform("u_movieSize", bgfx::UniformType::Vec4);
    g_yuvPass.usable = true;
    return true;
}

// A fullscreen triangle's vertex for the conversion pass: clip-space position only (fs_movieyuv.sc addresses the planes by
// the pixel it writes)
struct MovieYuvVertex
{
    f32 x;
    f32 y;
    f32 z;
};

bgfx::VertexLayout MovieYuvLayout()
{
    bgfx::VertexLayout layout;
    layout.begin().add(bgfx::Attrib::Position, 3, bgfx::AttribType::Float).end();
    return layout;
}

// TWINSANITY_MOVIE_GPU_CHECK=<n>: the first n pictures the GPU converts are read back and compared byte for byte with
// ConvertYuvToRgba's (one line each on stderr), one at a time. The readback is asynchronous: the comparison waits a few
// pictures for the frames that carry it out, and the CPU's conversion of the same picture waits beside it. The blit copies
// what the target holds at the end of the frame it was asked in, which is the checked picture because every QueuePicture
// is a frame of its own (it follows a present)
struct MovieGpuCheck
{
    u32 wanted = 0;
    u32 started = 0;
    u32 identical = 0;
    u32 different = 0;
    bool pending = false;
    u32 pendingPicture = 0;
    u32 waited = 0;
    u32 width = 0;
    u32 height = 0;
    bgfx::TextureHandle readback = BGFX_INVALID_HANDLE;
    // The read's destination is handed to bgfx until its frame has run: a check abandoned before then (a Close) lets the
    // buffer go rather than freeing it under the renderer
    std::vector<u8>* gpu = nullptr;
    std::vector<u8> cpu;
};
MovieGpuCheck g_gpuCheck;

u32 GpuChecksWanted()
{
    static const u32 wanted = [] {
        const char* value = std::getenv("TWINSANITY_MOVIE_GPU_CHECK");
        return value != nullptr ? static_cast<u32>(std::strtoul(value, nullptr, 10)) : 0u;
    }();
    return wanted;
}

void EndGpuCheck(bool abandon)
{
    if (bgfx::isValid(g_gpuCheck.readback) && GpuReady())
    {
        bgfx::destroy(g_gpuCheck.readback);
    }
    g_gpuCheck.readback = BGFX_INVALID_HANDLE;
    if (!abandon)
    {
        delete g_gpuCheck.gpu;
    }
    g_gpuCheck.gpu = nullptr;
    g_gpuCheck.pending = false;
}

// A pending check's comparison, once its readback has had the frames to land (every alpha the pass writes is 255, and the
// buffer starts at 0, so a read that hasn't landed yet shows)
void PollGpuCheck()
{
    if (!g_gpuCheck.pending || ++g_gpuCheck.waited < 4)
    {
        return;
    }
    const std::vector<u8>& gpu = *g_gpuCheck.gpu;
    bool landed = true;
    for (size_t at = 3; at < gpu.size(); at += 4)
    {
        if (gpu[at] != 0xFF)
        {
            landed = false;
            break;
        }
    }
    if (!landed && g_gpuCheck.waited < 60)
    {
        return;
    }
    size_t mismatches = 0;
    size_t first = 0;
    for (size_t at = 0; at < gpu.size(); at++)
    {
        if (gpu[at] != g_gpuCheck.cpu[at])
        {
            if (mismatches == 0)
            {
                first = at;
            }
            mismatches++;
        }
    }
    if (mismatches == 0)
    {
        g_gpuCheck.identical++;
        std::fprintf(stderr, "movie: GPU check, picture %u (%ux%u, %s): identical to the CPU's, %zu bytes\n",
                     g_gpuCheck.pendingPicture, g_gpuCheck.width, g_gpuCheck.height,
                     bgfx::getRendererName(bgfx::getRendererType()), gpu.size());
    }
    else
    {
        g_gpuCheck.different++;
        const size_t pixel = first / 4;
        std::fprintf(stderr,
                     "movie: GPU check, picture %u (%ux%u, %s): %zu of %zu bytes DIFFER%s, first at pixel (%zu, %zu) "
                     "channel %zu: GPU %u, CPU %u\n",
                     g_gpuCheck.pendingPicture, g_gpuCheck.width, g_gpuCheck.height,
                     bgfx::getRendererName(bgfx::getRendererType()), mismatches, gpu.size(),
                     landed ? "" : " (the readback never landed)", pixel % g_gpuCheck.width,
                     pixel / g_gpuCheck.width, first % 4, gpu[first], g_gpuCheck.cpu[first]);
    }
    EndGpuCheck(false);
}

// Starts a check on the picture just converted, when one is wanted and none is pending
void StartGpuCheck(HostPlayer* host)
{
    if (g_gpuCheck.pending || g_gpuCheck.started >= GpuChecksWanted())
    {
        return;
    }
    const u32 width = host->convertedWidth;
    const u32 height = host->convertedHeight;
    g_gpuCheck.readback = bgfx::createTexture2D(static_cast<u16>(width), static_cast<u16>(height), false, 1,
                                                bgfx::TextureFormat::RGBA8,
                                                BGFX_TEXTURE_BLIT_DST | BGFX_TEXTURE_READ_BACK | BGFX_SAMPLER_POINT |
                                                    BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP);
    if (!bgfx::isValid(g_gpuCheck.readback))
    {
        return;
    }
    g_gpuCheck.started++;
    g_gpuCheck.pending = true;
    g_gpuCheck.pendingPicture = host->presented;
    g_gpuCheck.waited = 0;
    g_gpuCheck.width = width;
    g_gpuCheck.height = height;
    g_gpuCheck.gpu = new std::vector<u8>(static_cast<size_t>(width) * height * 4, 0);
    ConvertYuvToRgba(host->current, &g_gpuCheck.cpu);
    bgfx::setViewRect(MovieCheckView, 0, 0, static_cast<u16>(width), static_cast<u16>(height));
    bgfx::blit(MovieCheckView, {.handle = g_gpuCheck.readback}, {.handle = host->convertedTexture});
    bgfx::read({.handle = g_gpuCheck.readback}, g_gpuCheck.gpu->data());
}

// The GPU path: the current picture's planes uploaded as they are (each at its own pitch, so nothing is repacked: the copy
// bgfx needs, 1.5 bytes a pixel, is the CPU's whole cost) and the conversion pass submitted into the movie's target. False
// where it can't (no pass on this renderer, a picture the planes can't describe, an object that failed): the picture then
// takes the CPU path
bool ConvertOnGpu(HostPlayer* host)
{
    const HostMovie::YuvFrame& frame = host->current;
    const u32 width = frame.width;
    const u32 height = frame.height;
    const u32 chromaWidth = width / 2;
    const u32 chromaHeight = height / 2;
    const size_t lumaBytes = static_cast<size_t>(width) * height;
    const size_t chromaBytes = static_cast<size_t>(chromaWidth) * chromaHeight;
    // Odd sizes and short frames are ConvertYuvToRgba's edge cases (a last column/row past the chroma planes, the zero
    // fill, the grey of a picture without chroma): the CPU keeps them. MPEG-2's pictures are whole macroblocks, so these
    // never come up in a retail stream
    if ((width & 1) != 0 || (height & 1) != 0 || width > 0xFFFF || height > 0xFFFF ||
        frame.pixels.size() < lumaBytes + chromaBytes * 2 || !MakeYuvPass())
    {
        return false;
    }
    if (bgfx::getAvailTransientVertexBuffer(3, MovieYuvLayout()) != 3)
    {
        return false;
    }
    if (!bgfx::isValid(host->converted) || host->convertedWidth != width || host->convertedHeight != height)
    {
        DropConverted(host);
        // Point-sampled and clamped: the shader reads every texel at its centre, so nothing is ever blended
        const u64 planeFlags = BGFX_SAMPLER_POINT | BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP;
        host->planes[0] = bgfx::createTexture2D(static_cast<u16>(width), static_cast<u16>(height), false, 1,
                                                bgfx::TextureFormat::R8, planeFlags, nullptr);
        for (u32 plane = 1; plane < 3; plane++)
        {
            host->planes[plane] = bgfx::createTexture2D(static_cast<u16>(chromaWidth), static_cast<u16>(chromaHeight),
                                                        false, 1, bgfx::TextureFormat::R8, planeFlags, nullptr);
        }
        // The target's texture carries the CPU picture's sampler state (BGFX_TEXTURE_NONE's defaults: filtered, wrapped),
        // not createFrameBuffer's clamped default, so the draw samples it exactly as it sampled the uploaded picture
        host->convertedTexture = bgfx::createTexture2D(static_cast<u16>(width), static_cast<u16>(height), false, 1,
                                                       bgfx::TextureFormat::RGBA8, BGFX_TEXTURE_RT, nullptr);
        if (bgfx::isValid(host->convertedTexture))
        {
            host->converted = bgfx::createFrameBuffer(1, &host->convertedTexture, true);
            if (!bgfx::isValid(host->converted))
            {
                bgfx::destroy(host->convertedTexture);
                host->convertedTexture = BGFX_INVALID_HANDLE;
            }
        }
        if (!bgfx::isValid(host->planes[0]) || !bgfx::isValid(host->planes[1]) || !bgfx::isValid(host->planes[2]) ||
            !bgfx::isValid(host->converted))
        {
            DropConverted(host);
            return false;
        }
        host->convertedWidth = width;
        host->convertedHeight = height;
    }
    // Copies, not bgfx::makeRef over the frame: a reference has to stay unchanged for two bgfx::frame calls (bgfx.h's note
    // on makeRef), and this is the player's own picture, replaced at the next QueuePicture
    const u8* luma = frame.pixels.data();
    bgfx::updateTexture2D(host->planes[0], 0, 0, 0, 0, static_cast<u16>(width), static_cast<u16>(height),
                          bgfx::copy(luma, static_cast<u32>(lumaBytes)), static_cast<u16>(width));
    for (u32 plane = 1; plane < 3; plane++)
    {
        const u8* chroma = luma + lumaBytes + chromaBytes * (plane - 1);
        bgfx::updateTexture2D(host->planes[plane], 0, 0, 0, 0, static_cast<u16>(chromaWidth),
                              static_cast<u16>(chromaHeight), bgfx::copy(chroma, static_cast<u32>(chromaBytes)),
                              static_cast<u16>(chromaWidth));
    }
    // One triangle over the whole target
    bgfx::TransientVertexBuffer buffer;
    bgfx::allocTransientVertexBuffer(&buffer, 3, MovieYuvLayout());
    auto* at = reinterpret_cast<MovieYuvVertex*>(buffer.data);
    at[0] = {-1.0f, -1.0f, 0.0f};
    at[1] = {3.0f, -1.0f, 0.0f};
    at[2] = {-1.0f, 3.0f, 0.0f};
    bgfx::setViewMode(MovieConvertView, bgfx::ViewMode::Sequential);
    bgfx::setViewRect(MovieConvertView, 0, 0, static_cast<u16>(width), static_cast<u16>(height));
    bgfx::setViewFrameBuffer(MovieConvertView, host->converted);
    bgfx::setState(BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A);
    for (u32 plane = 0; plane < 3; plane++)
    {
        bgfx::setTexture(static_cast<u8>(plane), g_yuvPass.samplers[plane], host->planes[plane]);
    }
    const f32 size[4] = {static_cast<f32>(width), static_cast<f32>(height), static_cast<f32>(chromaWidth),
                         static_cast<f32>(chromaHeight)};
    bgfx::setUniform(g_yuvPass.size, size);
    bgfx::setVertexBuffer(0, &buffer);
    bgfx::submit(MovieConvertView, g_yuvPass.program);
    host->gpuPicture = true;
    return true;
}

// The CPU conversion of the current picture, made only when something asks for it (the fallback's upload, the checksum)
void ConvertCurrentOnCpu(HostPlayer* host)
{
    if (!host->rgbaCurrent)
    {
        ConvertYuvToRgba(host->current, &host->rgba);
        host->rgbaCurrent = true;
    }
}

s32 AudioHeaderField(const HostPlayer* host, u32 at)
{
    return static_cast<s32>(host->audioHeader[at]) | (static_cast<s32>(host->audioHeader[at + 1]) << 8) |
           (static_cast<s32>(host->audioHeader[at + 2]) << 16) | (static_cast<s32>(host->audioHeader[at + 3]) << 24);
}

// The selected channel's header is all in: parses it (rate, channels, interleave) and decides whether the sound plays.
// Anything but 48 kHz stereo stays silent: every retail PSS is that. The body's size, as the header gives it (no more than
// the file), reserves the mixer's room for all of it, so the appends never move the frames the device is playing
void BeginMovieAudio(HostPlayer* host)
{
    s32 rate = AudioHeaderField(host, AudioHeaderRate);
    s32 channels = AudioHeaderField(host, AudioHeaderChannels);
    s32 interleave = AudioHeaderField(host, AudioHeaderInterleave);
    if (rate != MoviePcmRate || channels != MoviePcmChannels || interleave <= 0)
    {
        host->audioState = AudioState::Silent;
        SdlAudio::MoviePcmEnd();
        return;
    }
    host->audioState = AudioState::Streaming;
    host->audioInterleave = static_cast<u32>(interleave);
    u32 body = static_cast<u32>(AudioHeaderField(host, AudioHeaderBodySize));
    if (body > host->fileSize)
    {
        body = host->fileSize;
    }
    SdlAudio::MoviePcmReserve(body / (static_cast<u32>(sizeof(s16)) * MoviePcmChannels));
}

// The body's bytes as they are demuxed: blocks of interleave bytes alternating left, right (like the music banks'),
// de-interleaved into stereo frames a whole pair of blocks at a time and handed to the mixer; a pair not all in yet waits
// for the rest. The pairs count from the body's start as they did over the whole body, and a last block without its
// partner is left out the same way, so the frames are the same ones
void AppendMovieAudio(HostPlayer* host, const u8* data, u32 length)
{
    if (host->audioState != AudioState::Streaming || length == 0)
    {
        return;
    }
    host->audioBody.insert(host->audioBody.end(), data, data + length);
    const u32 pairBytes = host->audioInterleave * MoviePcmChannels;
    const u32 pairs = static_cast<u32>(host->audioBody.size()) / pairBytes;
    if (pairs == 0)
    {
        return;
    }
    const u32 blockSamples = host->audioInterleave / 2;
    const auto* raw = reinterpret_cast<const s16*>(host->audioBody.data());
    host->stereo.resize(static_cast<size_t>(pairs) * blockSamples * MoviePcmChannels);
    size_t outIndex = 0;
    for (u32 pair = 0; pair < pairs; pair++)
    {
        const s16* leftBlock = raw + static_cast<size_t>(pair * 2) * blockSamples;
        const s16* rightBlock = raw + static_cast<size_t>(pair * 2 + 1) * blockSamples;
        for (u32 sample = 0; sample < blockSamples; sample++)
        {
            host->stereo[outIndex++] = leftBlock[sample];
            host->stereo[outIndex++] = rightBlock[sample];
        }
    }
    if (!host->stereo.empty())
    {
        SdlAudio::MoviePcmAppend(static_cast<u32>(host->stereo.size()) / MoviePcmChannels, host->stereo.data());
    }
    host->audioBody.erase(host->audioBody.begin(), host->audioBody.begin() + static_cast<size_t>(pairs) * pairBytes);
}

// The selected channel's stream: its 0x28 header (SShd then SSbd, like
// retail's MovieAudioHeader) then its body. The header can span packets,
// so it accumulates aside until complete, the body after it.
void TakeMovieAudio(HostPlayer* host, const u8* data, u32 length)
{
    host->audioBytes += length;
    u32 take = length;
    if (take > AudioProbeBytes - host->audioProbeLength)
    {
        take = AudioProbeBytes - host->audioProbeLength;
    }
    if (take != 0)
    {
        std::memcpy(host->audioProbe + host->audioProbeLength, data, take);
        host->audioProbeLength += take;
    }
    u32 headerMissing = AudioHeaderBytes > host->audioHeaderBytes ? AudioHeaderBytes - host->audioHeaderBytes : 0;
    if (headerMissing != 0)
    {
        u32 headerTake = length < headerMissing ? length : headerMissing;
        std::memcpy(host->audioHeader + host->audioHeaderBytes, data, headerTake);
        host->audioHeaderBytes += headerTake;
        data += headerTake;
        length -= headerTake;
        if (host->audioHeaderBytes == AudioHeaderBytes)
        {
            BeginMovieAudio(host);
        }
    }
    AppendMovieAudio(host, data, length);
}

void CloseMovieFile(HostPlayer* host)
{
    if (host->descriptor >= 0)
    {
        Platform::Files::Close(host->descriptor);
        host->descriptor = -1;
    }
}

// The demuxer has reached the stream's end (or stopped at a bad stream, as the whole-file demux did): nothing more is read,
// and the sound is all in -- a pair of blocks still missing its second half never comes
void FinishDemux(HostPlayer* host)
{
    host->demuxDone = true;
    CloseMovieFile(host);
    if (host->audioState != AudioState::Silent)
    {
        SdlAudio::MoviePcmEnd();
    }
    host->audioBody.clear();
    host->audioBody.shrink_to_fit();
}

// Takes apart every pack the bytes read so far hold whole: the video goes to the decoder, the selected sound to the mixer
void DemuxAvailable(HostPlayer* host)
{
    if (host->demuxDone || host->demux == nullptr)
    {
        return;
    }
    const std::function<void(const HostMovie::VideoPacket&)> video = [host](const HostMovie::VideoPacket& packet)
    { host->decoder.Feed(packet.data, packet.length); };
    const std::function<void(const u8*, u32)> audio = [host](const u8* data, u32 length)
    { TakeMovieAudio(host, data, length); };
    while (true)
    {
        if (host->demux->Ended())
        {
            FinishDemux(host);
            return;
        }
        if (!host->demux->Next(video, audio))
        {
            if (!host->demux->NeedsMore())
            {
                FinishDemux(host);
            }
            return;
        }
    }
}

#if defined(__EMSCRIPTEN__)
// The page's chunk cache (web/shell.html), as stream.cpp uses it: a range copied out only when every chunk of it is held
// (0 when one is not, -1 when the page reads its disc some other way), and a range the page fetches in the background
EM_JS(s32, MovieCopyCached, (u32 offset, u32 size, void* destination), {
    // Unsigned again (>>> 0): EM_JS passes them as signed, and a movie past the image's first 2 GB would name a negative chunk
    return Module.twinsanityCopyCached ? Module.twinsanityCopyCached(offset >>> 0, size >>> 0, destination >>> 0) : -1;
});

EM_JS(void, MoviePrefetchRange, (u32 offset, u32 size), {
    if (Module.twinsanityPrefetchRange) {
        Module.twinsanityPrefetchRange(offset >>> 0, size >>> 0);
    }
});

// How far past what has been read the page is asked to fetch ahead: a second or so of a retail PSS, a few of the page's chunks
constexpr u32 PrefetchBytes = 0x180000;
#endif

// Reads the file's next piece and demuxes it. At the file's end (or a read that fails) the demuxer is told no more is
// coming, which takes the last pack apart and ends the stream. False when nothing was read. On a page, a read is a blocking
// request for each chunk the page does not hold: one that may not wait (the read-ahead) takes the piece only when the page
// already holds it, and leaves it to the background fetch otherwise (false, with nothing read and the file still open)
bool ReadPiece(HostPlayer* host, bool wait)
{
    if (host->descriptor < 0)
    {
        return false;
    }
    u32 want = host->fileSize - host->fileRead;
    if (want > ReadPieceBytes)
    {
        want = ReadPieceBytes;
    }
    s32 got = -1;
#if defined(__EMSCRIPTEN__)
    u32 imageOffset = 0;
    if (want != 0 && Platform::Files::ImageRange(host->descriptor, host->fileRead, want, &imageOffset))
    {
        const s32 copied = MovieCopyCached(imageOffset, want, host->piece.data());
        if (copied == static_cast<s32>(want))
        {
            got = copied;
        }
        else if (copied == 0 && !wait)
        {
            return false;
        }
    }
#else
    (void)wait;
#endif
    if (got < 0)
    {
        got = want != 0 ? Platform::Files::ReadAt(host->descriptor, host->fileRead, host->piece.data(), static_cast<s32>(want))
                        : 0;
    }
    if (got > 0)
    {
        host->fileRead += static_cast<u32>(got);
        host->demux->Push(host->piece.data(), static_cast<u32>(got));
    }
    if (got <= 0 || host->fileRead >= host->fileSize)
    {
        CloseMovieFile(host);
        host->demux->Finish();
    }
    DemuxAvailable(host);
    return got > 0;
}

// Whether the stream read so far is less than the lead ahead of what plays: too few whole pictures waiting for the decoder,
// or too little sound ahead of the device. The selected sound's header comes in the first packs of every retail PSS: it is
// looked for through the head, and past that a channel the movie does not have (a language it was not made with) is no
// reason to read on, or the whole file would be read ahead of a picture that never needed it
bool BehindLead(HostPlayer* host, u32 pictures, u32 audioFrames)
{
    if (host->demuxDone)
    {
        return false;
    }
    if (host->decoder.PendingPictures() < pictures)
    {
        return true;
    }
    if (host->audioState == AudioState::Header)
    {
        return host->fileRead < OpenReadBytes;
    }
    return host->audioState == AudioState::Streaming && SdlAudio::MoviePcmAhead() < audioFrames;
}

// Reads on while behind the lead, a piece at a time, at most budget bytes. One that may not wait stops at the first piece the
// page does not hold yet, having asked the page to fetch what comes next
void ReadAhead(HostPlayer* host, u32 budget, u32 pictures, u32 audioFrames, bool wait)
{
#if defined(__EMSCRIPTEN__)
    // The page's chunks are 256 KB: asking again before the read has moved a chunk on asks for the same chunks, which the page
    // only finds already held or on their way -- a walk of the range in the page's script every step for nothing
    constexpr u32 PrefetchStep = 0x40000;
    if (!wait && host->descriptor >= 0 && host->fileRead < host->fileSize &&
        (host->prefetchAskedAt == UINT32_MAX || host->fileRead - host->prefetchAskedAt >= PrefetchStep))
    {
        host->prefetchAskedAt = host->fileRead;
        u32 span = host->fileSize - host->fileRead;
        if (span > PrefetchBytes)
        {
            span = PrefetchBytes;
        }
        u32 imageOffset = 0;
        if (Platform::Files::ImageRange(host->descriptor, host->fileRead, span, &imageOffset))
        {
            MoviePrefetchRange(imageOffset, span);
        }
    }
#endif
    u32 spent = 0;
    while (spent < budget && host->descriptor >= 0 && BehindLead(host, pictures, audioFrames))
    {
        if (!ReadPiece(host, wait))
        {
            return;
        }
        spent += ReadPieceBytes;
    }
}

// The next display-order picture into staging; on stream end (or a short buffer) staging goes invalid and the
// movie is finished. A decoder that wants bytes not read yet gets them now (the read-ahead fell behind)
void DecodeNext(HostPlayer* host)
{
    // Kept between calls, so a picture is decoded into a buffer that already has its size instead of a new one each time
    static HostMovie::YuvFrame frame;
    while (true)
    {
        s32 got = host->decoder.NextFrame(&frame);
        if (got == 1)
        {
            std::swap(host->staging, frame);
            host->stagingValid = true;
            return;
        }
        if (got == 0 && !host->demuxDone && host->descriptor >= 0)
        {
            host->starved++;
            ReadPiece(host, true);
            continue;
        }
        break;
    }
    host->stagingValid = false;
    host->finished = true;
}

// Retail's QueueDecoded: the staged picture waits while fewer than two queue
bool QueueDecoded(HostPlayer* host)
{
    if (!host->stagingValid || host->queued >= QueueSlots)
    {
        return false;
    }
    // Swapped, not copied: staging is decoded into again before it is read (every QueueDecoded is followed by DecodeNext)
    std::swap(host->queue[host->queued], host->staging);
    host->queued++;
    return true;
}
}

void Platform::Movie::Construct(Player* player)
{
    std::memset(player, 0, PlayerSize);
    new (player) HostPlayer();
}

void Platform::Movie::BeginPresenting(Player* player, void (*present)())
{
    HostPlayer* host = AsHost(player);
    host->present = present;
    host->queued = 0;
}

bool Platform::Movie::Open(Player* player, const char* file, u32 audioChannel, s32 width, void* lentMemory)
{
    (void)width;
    (void)lentMemory; // LentMemorySize semantics: the heap holds the stream, the lent pointer stays untouched
    HostPlayer* host = AsHost(player);
    if (host->opened)
    {
        Close(player);
    }
    const std::chrono::steady_clock::time_point opening = std::chrono::steady_clock::now();
    std::string path = HostMoviePath(file);
    s32 descriptor = Platform::Files::Open(path.c_str(), Platform::Files::OpenRead);
    if (descriptor < 0)
    {
        return false;
    }
    s32 size = Platform::Files::Seek(descriptor, 0, Platform::Files::SeekEnd);
    Platform::Files::Seek(descriptor, 0, Platform::Files::SeekSet);
    if (size <= 0)
    {
        Platform::Files::Close(descriptor);
        return false;
    }
    // The file stays open while the movie plays: only its head is read here, the rest as it plays (Step)
    host->descriptor = descriptor;
    host->fileSize = static_cast<u32>(size);
    host->fileRead = 0;
    host->prefetchAskedAt = UINT32_MAX;
    host->piece.resize(ReadPieceBytes);
    host->audioChannel = audioChannel;
    host->audioBytes = 0;
    host->audioProbeLength = 0;
    host->audioHeaderBytes = 0;
    host->audioState = AudioState::Header;
    host->audioInterleave = 0;
    host->audioBody.clear();
    host->starved = 0;
    host->worstReadAhead = {};
    host->decoder = HostMovie::Decoder();
    host->demux.reset(new HostMovie::Demux());
    host->demuxDone = false;
    // Retail's channel: the game's audioChannel picks the PCM sub-stream (one
    // per language, FF A0 00 channel), 0 when the movie has one language
    host->demux->SelectAudioChannel(audioChannel);
    // The movie's sound starts empty and fills as the file is read
    SdlAudio::MoviePcmStop();
    SdlAudio::MoviePcmOpen();
    if (!ReadPiece(host, true))
    {
        CloseMovieFile(host);
        host->demux.reset();
        SdlAudio::MoviePcmStop();
        return false;
    }
    // The head: enough for the first pictures and the first of the sound, within its cap
    ReadAhead(host, OpenReadBytes - ReadPieceBytes, OpenLeadPictures, OpenLeadAudioFrames, true);
    // Retail's two-picture prime: the first waits, the second stages
    host->stagingValid = false;
    host->queued = 0;
    host->finished = false;
    host->frames = 0;
    host->hasCurrent = false;
    host->nextPresent = std::chrono::steady_clock::now();
    DecodeNext(host);
    QueueDecoded(host);
    DecodeNext(host);
    host->opened = true;
    const double openMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - opening).count();
    std::fprintf(stderr, "movie: %s, %u bytes (%u read to start, in %.1f ms), frame rate code %u\n", path.c_str(),
                 host->fileSize, host->fileRead, openMs, host->decoder.FrameRateCode());
    return true;
}

void Platform::Movie::StartSound(Player* player, f32 volume)
{
    (void)player;
    // Retail loops its filled ring from here with the movie group's volume
    SdlAudio::MoviePcmStart(volume);
}

bool Platform::Movie::Step(Player* player)
{
    HostPlayer* host = AsHost(player);
    if (!host->opened || host->finished)
    {
        return false;
    }
    // The stream read on, as far as the lead and the budget go, before the next picture is decoded from it
    const std::chrono::steady_clock::time_point reading = std::chrono::steady_clock::now();
    ReadAhead(host, StepReadBytes, LeadPictures, LeadAudioFrames, false);
    const std::chrono::steady_clock::duration readTime = std::chrono::steady_clock::now() - reading;
    if (readTime > host->worstReadAhead)
    {
        host->worstReadAhead = readTime;
    }
    if (QueueDecoded(host))
    {
        DecodeNext(host);
        host->frames++;
    }
    return true;
}

void Platform::Movie::WaitFrame(Player* player)
{
    // Retail's vertical blank presents every second one (the handler's g_BlankToggle), so a picture shows every
    // two TV fields; WaitFrame waits for that present while reading on. The host has no vertical blank (the frame
    // loop is unpaced), so pace the presents to the movie's own frame rate, else the whole loop runs many times a
    // frame and the movie plays at several times its speed. Headless (no presenter) nothing blocks.
    HostPlayer* host = AsHost(player);
    if (host->present == nullptr)
    {
        return;
    }
    // frame_rate_code (6.2.2.1): 1 = 23.976, 2 = 24, 3 = 25, 4 = 29.97, 5 = 30, 6 = 50, 7 = 59.94, 8 = 60
    static constexpr double Rates[] = {0.0,          24000.0 / 1001.0, 24.0,          25.0, 30000.0 / 1001.0,
                                       30.0,         50.0,            60000.0 / 1001.0, 60.0};
    u32 code = host->decoder.FrameRateCode();
    double rate = code < sizeof(Rates) / sizeof(Rates[0]) && Rates[code] > 0.0 ? Rates[code] : 25.0;
    const std::chrono::steady_clock::duration interval =
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(1.0 / rate));
    std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
#if defined(__EMSCRIPTEN__)
    // A page's thread is the browser's: blocking it for a frame's length stops everything - the run's own display frames
    // (which are only drawn when a callback returns), the game's sound (its callback runs between those frames) and the page
    // itself. So a picture is presented when the movie's next one falls due and the one on screen stays up in between (the game
    // draws it every step), which keeps the movie to its own rate, wall clock by wall clock, without stopping anything: the
    // presents are what take a picture out of the queue, so the frames between them are not lost, they are simply not shown
    if (now < host->nextPresent)
    {
        return;
    }

    // The schedule moves on by the movie's interval, not from this present: a callback lands on the display's grid, so a
    // present that was due between two callbacks goes up on the later one, and a schedule restarted from the moment each
    // picture appeared carried that rounding into the next one (a 25 a second movie asks for a present every 40 ms, which
    // a 60 Hz page only gives at 50 ms), slowing the picture down frame by frame until it trailed the sound. Kept on the
    // movie's own clock, one present's lateness is made up by the next.
    host->nextPresent += interval;
    // A picture or more behind now (a stall, or a page the browser throttled): the pictures that went by are dropped
    // instead of played late, so the video stays with the sound rather than drifting further from it
    while (now - host->nextPresent > interval)
    {
        host->nextPresent += interval;
        if (host->queued > 0)
        {
            if (host->queued > 1)
            {
                std::swap(host->queue[0], host->queue[1]);
            }
            host->queued--;
        }
    }

    host->present();
#else
    host->nextPresent += interval;
    if (host->nextPresent > now)
    {
        std::this_thread::sleep_for(host->nextPresent - now);
    }
    else
    {
        // Fallen behind (a stall): start the schedule again from now rather than racing to catch up
        host->nextPresent = now;
    }
    host->present();
#endif
}

void Platform::Movie::QueuePicture(Player* player)
{
    HostPlayer* host = AsHost(player);
    if (host->queued == 0)
    {
        return;
    }
    // Pictures move between the slots by swapping their buffers: a slot past `queued` is never read, so what a swap leaves
    // there is only storage for the next picture, and a 640x480 picture is no longer copied (460 KB) twice a step
    std::swap(host->current, host->queue[0]);
    host->hasCurrent = true;
    if (host->queued > 1)
    {
        std::swap(host->queue[0], host->queue[1]);
    }
    host->queued--;
    host->rgbaCurrent = false;
    host->checksumDirty = true;
    host->presented++;
    // Headless (no bgfx), nothing is converted at all: the checksum converts on demand
    if (!GpuReady() || host->current.width == 0 || host->current.height == 0)
    {
        return;
    }
    const std::chrono::steady_clock::time_point queueing = std::chrono::steady_clock::now();
    PollGpuCheck();
    if (ConvertOnGpu(host))
    {
        StartGpuCheck(host);
        host->queueTime += std::chrono::steady_clock::now() - queueing;
        host->queueCount++;
        return;
    }
    // The CPU path: converted here and uploaded at 4 bytes a pixel
    host->gpuPicture = false;
    ConvertCurrentOnCpu(host);
    if (!bgfx::isValid(host->texture) || host->textureWidth != host->current.width ||
        host->textureHeight != host->current.height)
    {
        DropTexture(host);
        host->texture = bgfx::createTexture2D(static_cast<u16>(host->current.width),
                                              static_cast<u16>(host->current.height), false, 1,
                                              bgfx::TextureFormat::RGBA8, BGFX_TEXTURE_NONE, nullptr);
        host->textureWidth = host->current.width;
        host->textureHeight = host->current.height;
    }
    if (bgfx::isValid(host->texture))
    {
        // A copy, not bgfx::makeRef over the decoded frame: a reference has to stay unchanged for two bgfx::frame calls
        // (bgfx.h's note on makeRef), and this buffer is the decoder's own -- the next picture is converted into it on the
        // next step, while the frame that referenced it may still be rendering. The copy costs one frame's worth of bytes
        // per picture, which is small beside the decode that made them
        const bgfx::Memory* memory = bgfx::copy(host->rgba.data(), static_cast<u32>(host->rgba.size()));
        u16 pitch = static_cast<u16>(host->current.width * 4);
        bgfx::updateTexture2D(host->texture, 0, 0, 0, 0, static_cast<u16>(host->current.width),
                              static_cast<u16>(host->current.height), memory, pitch);
    }
    host->queueTime += std::chrono::steady_clock::now() - queueing;
    host->queueCount++;
}

void Platform::Movie::Draw(Player* player, const Area& area, s32 width, s32 height, u32 skippedRows)
{
    HostPlayer* host = AsHost(player);
    // Nothing until two pictures decoded since Open, nothing without a queued picture or a display
    // The picture on screen: the GPU pass's target, or the CPU path's upload
    const bgfx::TextureHandle picture = host->gpuPicture ? host->convertedTexture : host->texture;
    if (host->frames < 2 || !host->hasCurrent || !GpuReady() || !bgfx::isValid(picture))
    {
        return;
    }
    // The area in screen fractions: the game's area is in the display's pixels (MoviePlayer::Draw measures it from
    // g_DisplayWidth/Height), which the frame start reported to HostSetDisplaySize. skippedRows crops the picture's
    // top and bottom, not the area
    f32 displayWidth = static_cast<f32>(Platform::Graphics::HostDisplayWidth());
    f32 displayHeight = static_cast<f32>(Platform::Graphics::HostDisplayHeight());
    if (displayWidth <= 0.0f || displayHeight <= 0.0f)
    {
        return;
    }
    f32 left = static_cast<f32>(area.x) / displayWidth;
    f32 top = static_cast<f32>(area.y) / displayHeight;
    f32 right = static_cast<f32>(area.x + area.width) / displayWidth;
    f32 bottom = static_cast<f32>(area.y + area.height) / displayHeight;
    f32 pictureHeight = height != 0 ? static_cast<f32>(height) : static_cast<f32>(host->current.height);
    f32 vTop = (static_cast<f32>(skippedRows) + 0.5f) / pictureHeight;
    f32 vBottom = (pictureHeight - static_cast<f32>(skippedRows) - 0.5f) / pictureHeight;
    (void)width;
    const MovieVertex vertices[4] = {
        MovieCorner(left, top, 0.0f, vTop),
        MovieCorner(left, bottom, 0.0f, vBottom),
        MovieCorner(right, top, 1.0f, vTop),
        MovieCorner(right, bottom, 1.0f, vBottom),
    };
    if (bgfx::getAvailTransientVertexBuffer(4, MovieLayout()) != 4)
    {
        return;
    }
    bgfx::TransientVertexBuffer buffer;
    bgfx::allocTransientVertexBuffer(&buffer, 4, MovieLayout());
    auto* at = reinterpret_cast<MovieVertex*>(buffer.data);
    for (u32 vertex = 0; vertex < 4; vertex++)
    {
        at[vertex] = vertices[vertex];
    }
    bgfx::setViewMode(MovieView, bgfx::ViewMode::Sequential);
    // The movie lands on the scene target, like every other pass: the composite at the frame's end copies the whole
    // frame (the PS2 draws everything into one frame buffer), so drawing to the backbuffer would be covered
    Platform::Graphics::HostSceneSetView(MovieView);
    // The bars around a movie are black (a 4:3 movie on a 16:9 TV, or a wide one on a 4:3 TV): the picture alone doesn't cover
    // the frame, and what's under it is the frame's debug clear colour
    bgfx::setViewClear(MovieView, BGFX_CLEAR_COLOR | BGFX_CLEAR_DEPTH, 0x000000ff, 1.0f, 0);
    bgfx::setState(BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A | BGFX_STATE_BLEND_ALPHA |
                   BGFX_STATE_PT_TRISTRIP);
    bgfx::setTexture(0, Platform::Graphics::HostDraw2DSampler(), picture);
    bgfx::setVertexBuffer(0, &buffer);
    bgfx::submit(MovieView, Platform::Graphics::HostDraw2DProgram());
}

void Platform::Movie::Close(Player* player)
{
    SdlAudio::MoviePcmStop();
    HostPlayer* host = AsHost(player);
    DropTexture(host);
    DropConverted(host);
    // A readback still in flight is let go with the movie (its buffer with it, never freed under the renderer)
    if (g_gpuCheck.pending)
    {
        EndGpuCheck(true);
    }
    if (host->opened)
    {
        std::fprintf(stderr,
                     "movie: closed, %u of %u bytes read, longest read-ahead in a step %.2f ms, ran dry %u times, "
                     "%u pictures queued in %.2f ms (%.3f ms each)\n",
                     host->fileRead, host->fileSize,
                     std::chrono::duration<double, std::milli>(host->worstReadAhead).count(), host->starved,
                     host->queueCount, std::chrono::duration<double, std::milli>(host->queueTime).count(),
                     host->queueCount != 0
                         ? std::chrono::duration<double, std::milli>(host->queueTime).count() / host->queueCount
                         : 0.0);
    }
    host->queueTime = {};
    host->queueCount = 0;
    CloseMovieFile(host);
    host->demux.reset();
    host->demuxDone = false;
    host->piece.clear();
    host->piece.shrink_to_fit();
    // The decoder's stream and pictures go too (it is made anew at the next Open)
    host->decoder = HostMovie::Decoder();
    host->audioBody.clear();
    host->audioBody.shrink_to_fit();
    host->stereo.clear();
    host->stereo.shrink_to_fit();
    host->audioHeaderBytes = 0;
    host->audioState = AudioState::Header;
    // The checksum stays lazy past Close: the last picture (current, kept until the next Open's) is converted only if
    // HostMovieDebug_LastChecksum asks
    host->rgba.clear();
    host->rgba.shrink_to_fit();
    host->rgbaCurrent = false;
    host->opened = false;
    host->finished = false;
    host->stagingValid = false;
    host->queued = 0;
    host->hasCurrent = false;
    host->frames = 0;
}

u32 HostMovieDebug_LastChecksum(const Platform::Movie::Player* player)
{
    HostPlayer* host = AsHost(const_cast<Platform::Movie::Player*>(player));
    if (host->checksumDirty)
    {
        // The CPU conversion is made here only, for the GPU path's pictures: the hash is over the same bytes either way
        ConvertCurrentOnCpu(host);
        host->lastChecksum = Fnv1a(host->rgba.data(), static_cast<u32>(host->rgba.size()));
        host->checksumDirty = false;
    }
    return host->lastChecksum;
}

u32 HostMovieDebug_LastYuvChecksum(const Platform::Movie::Player* player)
{
    const HostPlayer* host = AsHost(player);
    if (!host->hasCurrent || host->current.pixels.empty())
    {
        return 0;
    }
    return Fnv1a(host->current.pixels.data(), static_cast<u32>(host->current.pixels.size()));
}

u32 HostMovieDebug_Presented(const Platform::Movie::Player* player)
{
    return AsHost(player)->presented;
}

u32 HostMovieDebug_AudioBytes(const Platform::Movie::Player* player)
{
    return AsHost(player)->audioBytes;
}
