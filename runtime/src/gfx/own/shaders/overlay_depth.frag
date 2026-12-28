// The scene's depth, taken over into a picture of another size (own_overlay.h). Unfiltered: there is nothing between two depths.
#version 450
layout(set = 0, binding = 0) uniform sampler2D u_depth;
layout(set = 0, binding = 1) uniform sampler2D u_unused;
layout(push_constant) uniform Push { vec4 to_scene, limit; } push;
void main() {
    vec2 uv = min(gl_FragCoord.xy * push.to_scene.xy + push.to_scene.zw, push.limit.xy);
    ivec2 size = textureSize(u_depth, 0);
    gl_FragDepth = texelFetch(u_depth, clamp(ivec2(floor(uv * vec2(size))), ivec2(0), size - 1), 0).r;
}
