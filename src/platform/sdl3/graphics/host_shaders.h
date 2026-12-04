// Host shader registry: the renderer's shaders by name, so a draw never names a bytecode blob. The blobs are the
// outputs of tools/build_shaders.py; HostCreateShader hands back the one the initialized renderer takes (GLSL for
// bgfx's OpenGL renderer, SPIR-V for Vulkan).
#pragma once

#include <bgfx/bgfx.h>

namespace Platform::Graphics
{
// The renderer's programs' shaders, by role. The draws make their programs from these; the order is the blob table's
// in host_shaders.cpp, so the two lists have to move together
enum class HostShader
{
    Draw2DVertex,
    Draw2DFragment,
    Draw3DVertex,
    Draw3DSkinVertex,
    Draw3DFragment,
    // The same three with the GS's IIP bit cleared: a shader that asks for flat shading draws each triangle with its
    // provoking vertex's values instead of interpolating (varying_draw3dflat.def.sc). The draws pick between the two by
    // the pass's own gouraud setting (HostMaterialState::flat)
    Draw3DVertexFlat,
    Draw3DSkinVertexFlat,
    Draw3DFragmentFlat,
    // The two fragment shaders again without the alpha test, for a material whose test never rejects anything: the same
    // colour, but no discard, so the hardware can depth-test before the sample (fs_draw3dplain.sc)
    Draw3DFragmentPlain,
    Draw3DFragmentPlainFlat,
    // The overdraw map's fragment shader: one step of grey a draw, behind the geometry's own vertex shader (fs_overdraw.sc,
    // draws_host.cpp HostSetOverdraw)
    OverdrawFragment,
    ShadowVolumeFragment,
    ParticleVertex,
    ParticleFragment,
    StqVertex,
    StqFragment,
    ScreenFxVertex,
    ScreenFxFragment,
    SceneFogVertex,
    SceneFogFragment,
    ShadowResolveVertex,
    ShadowResolveFragment,
    SceneCompositeVertex,
    SceneCompositeFragment,
    FxaaFragment,
    SmaaEdgeFragment,
    SmaaWeightsFragment,
    SmaaBlendFragment,
    // The movie picture's YUV-to-RGB pass: the decoder's three planes to the RGBA8 picture the movie's draw samples
    // (movie/movie.cpp, fs_movieyuv.sc)
    MovieYuvVertex,
    MovieYuvFragment,
    Count,
};

// Creates the shader for the renderer bgfx initialized (the caller owns the handle). Invalid, with one line on stderr,
// for a renderer this build has no blobs for (WebGPU's WGSL, Metal's MSL, Direct3D's DXIL/DXBC today)
bgfx::ShaderHandle HostCreateShader(HostShader shader);
}
