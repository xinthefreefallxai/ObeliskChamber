#version 450
#extension GL_GOOGLE_include_directive : require
// The focus blur's last step (own_focus.h): the blurred picture over the sharp one, from a softness of 0.02 on and completely from 0.08 on.
#include "clean.glsl"
layout(location = 0) out vec4 o_color;
layout(set = 0, binding = 0) uniform sampler2D u_picture;
layout(set = 0, binding = 1) uniform sampler2D u_blurred;   // half its size
layout(std430, set = 0, binding = 2) readonly buffer Marks { uint marks[]; };   // focus_tiles.comp's
layout(push_constant) uniform Push { vec2 to_soft, half_texel, limit; uint first; int across, down; } pc;   // across, down: squares of 16 points
bool blurred_at(int x, int y) { return marks[pc.first + uint(y * pc.across + x)] != 0u; }
vec4 blurred(vec2 uv) { return textureLod(u_blurred, min(uv, pc.limit), 0.0); }
void main() {
    vec4 sharp = texelFetch(u_picture, ivec2(gl_FragCoord.xy), 0);
    sharp.rgb = clean(sharp.rgb);
    o_color = sharp;
    // u_blurred holds nothing of this frame in squares without a mark, and what is read here reaches two points into the next square. Beside one without
    // a mark nothing is soft (focus_tiles.comp leaves room), so such a point is as sharp as those in it.
    ivec2 at = ivec2(gl_FragCoord.xy), low = max(at - 2, ivec2(0)) / 16, high = min((at + 2) / 16, ivec2(pc.across, pc.down) - 1);
    if (!blurred_at(low.x, low.y) || !blurred_at(high.x, low.y) || !blurred_at(low.x, high.y) || !blurred_at(high.x, high.y)) return;
    vec2 uv = gl_FragCoord.xy / vec2(textureSize(u_picture, 0)) * pc.to_soft;
    vec2 a = uv - pc.half_texel, b = uv + pc.half_texel;
    vec4 soft = 0.25 * (blurred(a) + blurred(vec2(b.x, a.y)) + blurred(vec2(a.x, b.y)) + blurred(b));
    o_color.rgb = mix(sharp.rgb, soft.rgb, smoothstep(0.02, 0.08, soft.a));
}
