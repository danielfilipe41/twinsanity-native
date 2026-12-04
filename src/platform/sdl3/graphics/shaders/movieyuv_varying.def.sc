// The movie picture's YUV-to-RGB pass: one fullscreen triangle in clip space and no varyings at all -- the fragment shader
// addresses the planes by its own pixel (gl_FragCoord), never by an interpolated coordinate.
vec3 a_position  : POSITION;
