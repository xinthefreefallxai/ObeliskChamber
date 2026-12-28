#version 450
// The open sky as the finished picture has it (own_sky_rim.cpp). Its alpha is 0: it only adds its light to what is around it.
layout(location = 0) out vec4 o_color;
layout(set = 1, binding = 0) uniform sampler2D u_scene;
layout(set = 1, binding = 1) uniform sampler2D u_depth;
void main() {
    ivec2 at = ivec2(gl_FragCoord.xy) * 2;
    if (texelFetch(u_depth, at, 0).r > 0.0) discard;
    o_color = vec4(clamp(texelFetch(u_scene, at, 0).rgb, 0.0, 65000.0), 0.0);
}
