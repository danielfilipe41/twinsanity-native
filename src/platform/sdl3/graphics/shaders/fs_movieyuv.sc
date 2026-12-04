// The movie picture's YUV-to-RGB pass (movie.cpp): the decoder's three 8-bit planes (Y full size, Cb and Cr half size
// each way) to one RGBA8 picture the size of the movie's, which the movie's draw then samples exactly as it sampled the
// CPU's converted picture. Bit-identical to movie.cpp's ConvertYuvToRgba (BT.601 studio swing, clamped):
//   c = Y - 16, d = Cb - 128, e = Cr - 128
//   R = (298c + 409e + 128) >> 8, G = (298c - 100d - 208e + 128) >> 8, B = (298c + 516d + 128) >> 8, each clamped to 0..255
// The integers are carried in floats, which hold them exactly: every intermediate is an integer of at most 18 bits (|298c +
// 516d + 128| < 2^18), well under the 2^24 a float holds without rounding, and the division by 256 is a power of two, so
// floor((...) / 256) is the C code's arithmetic shift (a floor division for the negative values too, not a truncation)
// Every texel is read at its own centre with point sampling, so no two are ever blended: pixel (x, y) reads Y at (x, y)
// and Cb/Cr at (x / 2, y / 2), the C code's chroma of a 2x2 group. The planes are R8 UNORM, so a byte k reads as k / 255
// and k is recovered by rounding. The result is written to an RGBA8 UNORM target as (k + 0.25) / 255, which stores k
// whether the backend's float-to-UNORM conversion rounds to nearest (what Vulkan, Direct3D, WebGPU and GL 4.2+ ask for) or
// truncates: a bare k / 255 is compiled to k * fl(1 / 255), which can land a hair under k, and a truncating conversion
// would store k - 1 there. 255.25 / 255 is past 1.0 and saturates to 255, as 255 does.
// gl_FragCoord's row is the target texel's row on every backend (a render target's first row is fragment row 0 on GL's
// lower-left origin and on the upper-left ones alike), and the planes' first row is the picture's top, as is the target's.

#if BGFX_SHADER_LANGUAGE_ESSL
// WebGL (ESSL) requires a fragment shader to state its float precision; desktop GLSL does not. highp is what makes the
// integers above exact: mediump may be a half float
precision highp float;
#endif

#include <bgfx_shader.sh>

SAMPLER2D(s_movieY, 0);
SAMPLER2D(s_movieCb, 1);
SAMPLER2D(s_movieCr, 2);

// xy the luma plane's size, zw the chroma planes' (half of it each way), in texels
uniform vec4 u_movieSize;

// An R8 UNORM sample back to its byte
float MovieByte(float value)
{
    return floor(value * 255.0 + 0.5);
}

void main()
{
    vec2 pixel = floor(gl_FragCoord.xy);
    vec2 chroma = floor(pixel * 0.5);
    float luma = MovieByte(texture2D(s_movieY, (pixel + 0.5) / u_movieSize.xy).x);
    float cb = MovieByte(texture2D(s_movieCb, (chroma + 0.5) / u_movieSize.zw).x);
    float cr = MovieByte(texture2D(s_movieCr, (chroma + 0.5) / u_movieSize.zw).x);
    float c = luma - 16.0;
    float d = cb - 128.0;
    float e = cr - 128.0;
    vec3 rgb = vec3(298.0 * c + 409.0 * e + 128.0,
                    298.0 * c - 100.0 * d - 208.0 * e + 128.0,
                    298.0 * c + 516.0 * d + 128.0);
    rgb = clamp(floor(rgb / 256.0), 0.0, 255.0);
    gl_FragColor = vec4((rgb + 0.25) / 255.0, 1.0);
}
