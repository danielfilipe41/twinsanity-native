// The threaded page's sound: the browser's audio worklet thread runs the module's mix (SdlAudio::WorkletRender) instead of SDL's
// callback on the page's own thread, where every frame's game and drawing also run. Linked into game-mt only (configure.py):
// its Emscripten calls need -sAUDIO_WORKLET, which needs the shared memory only a cross-origin isolated page has. The other two
// builds keep audio.cpp's weak SdlAudio::WebWorkletStart, which says no.
#include "../src/platform/sdl3/audio/audio.h"

#include <emscripten.h>
#include <emscripten/webaudio.h>

#include <cstdio>

namespace
{
// The worklet thread's stack: the module's mix is a few kilobytes deep, the rest is room
alignas(16) u8 g_WorkletStack[64 * 1024];
EMSCRIPTEN_WEBAUDIO_T g_Context = 0;

bool Render(int inputCount, const AudioSampleFrame* inputs, int outputCount, AudioSampleFrame* outputs, int paramCount,
            const AudioParamFrame* params, void* userData)
{
    (void)inputCount;
    (void)inputs;
    (void)paramCount;
    (void)params;
    (void)userData;
    if (outputCount < 1 || outputs[0].numberOfChannels < 2)
    {
        return true;
    }

    // Planar: the left channel's block, then the right's
    const u32 frames = static_cast<u32>(outputs[0].samplesPerChannel);
    f32* left = outputs[0].data;
    SdlAudio::WorkletRender(left, left + frames, frames);
    return true;
}

// The browser starts an audio context suspended until the player does something on the page; the page's first touch, click or
// key resumes it (as SDL's own device does for the other builds)
EM_JS(void, twinsanity_audio_resume_on_input, (EMSCRIPTEN_WEBAUDIO_T handle), {
    const context = emscriptenGetAudioObject(handle);
    if (!context) {
        return;
    }
    const resume = () => {
        if (context.state !== 'running') {
            context.resume();
        }
    };
    for (const name of ['pointerdown', 'touchend', 'keydown', 'mousedown']) {
        document.addEventListener(name, resume, { capture: true });
    }
    resume();
});

void NodeCreated(EMSCRIPTEN_WEBAUDIO_T context, bool success, void* userData)
{
    (void)userData;
    if (!success)
    {
        std::fprintf(stderr, "web: the audio worklet's processor could not be made: no sound\n");
        return;
    }

    int outputChannels[1] = {2};
    EmscriptenAudioWorkletNodeCreateOptions options = {};
    options.numberOfInputs = 0;
    options.numberOfOutputs = 1;
    options.outputChannelCounts = outputChannels;
    const EMSCRIPTEN_WEBAUDIO_T node =
        emscripten_create_wasm_audio_worklet_node(context, "twinsanity-mix", &options, Render, nullptr);
    emscripten_audio_node_connect(node, context, 0, 0);
    twinsanity_audio_resume_on_input(context);
}

void ThreadStarted(EMSCRIPTEN_WEBAUDIO_T context, bool success, void* userData)
{
    (void)userData;
    if (!success)
    {
        std::fprintf(stderr, "web: the audio worklet's thread could not start: no sound\n");
        return;
    }

    WebAudioWorkletProcessorCreateOptions options = {};
    options.name = "twinsanity-mix";
    emscripten_create_wasm_audio_worklet_processor_async(context, &options, NodeCreated, nullptr);
}
}

bool SdlAudio::WebWorkletStart(s32 rate)
{
    if (g_Context != 0)
    {
        return true;
    }

    // The module mixes at its own rate; a context at that rate leaves the browser no resampling to do on this side of it
    EmscriptenWebAudioCreateAttributes attributes = {};
    attributes.latencyHint = "interactive";
    attributes.sampleRate = static_cast<u32>(rate);
    g_Context = emscripten_create_audio_context(&attributes);
    if (g_Context == 0)
    {
        return false;
    }

    emscripten_start_wasm_audio_worklet_thread_async(g_Context, g_WorkletStack, sizeof(g_WorkletStack), ThreadStarted,
                                                     nullptr);
    return true;
}
