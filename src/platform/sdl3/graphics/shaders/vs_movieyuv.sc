// The movie picture's YUV-to-RGB pass (movie.cpp): the fullscreen triangle's positions arrive in clip space. Nothing is
// passed on: the fragment shader finds its texels from the pixel it writes.
$input a_position

#include <bgfx_shader.sh>

void main()
{
    gl_Position = vec4(a_position.xy, 0.0, 1.0);
}
