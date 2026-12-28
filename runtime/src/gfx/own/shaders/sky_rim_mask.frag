#version 450
// Where a mark on an opening is seen: what is there shines itself and gets none of the light that comes through the opening (own_sky_rim.cpp).
layout(location = 1) in float v_high;
layout(location = 0) out float o_open;
layout(set = 1, binding = 1) uniform sampler2D u_depth;
void main() {
    if (texelFetch(u_depth, ivec2(gl_FragCoord.xy), 0).r > gl_FragCoord.z) discard;
    o_open = smoothstep(0.0, 1.0, v_high);
}
