#version 450
// SPDX-License-Identifier: GPL-3.0-or-later
#extension GL_GOOGLE_include_directive : require
#include "frame.glsl"
layout(set = 1, binding = 0) uniform sampler2D scene_depth;
layout(set = 1, binding = 1) uniform sampler2D surface_image;
layout(set = 1, binding = 2) uniform sampler2D pattern;
layout(std430, set = 1, binding = 3) readonly buffer Ground {
    vec4 grid;      // centre xz, reciprocal width, tiling of the moving pattern
    vec4 level;     // bottom, reciprocal span, drift xz
    vec4 colour;    // linear tint, opacity
    vec4 control;   // exposure when known, share on people
    vec4 middle, right, up;   // w of the first two holds the depth scale and offset
    float field[4096];
} ground;
layout(std430, set = 1, binding = 4) readonly buffer Meter { float exposure; };
layout(location = 0) out vec4 result;
const float kSight = 20000.0;   // metres along the view, as in final.frag: where nothing stands the veil lies on a place that far away

float cell(ivec2 q) {
    q = clamp(q, ivec2(0), ivec2(63));
    return ground.field[64 * q.y + q.x];
}
float cover(vec2 uv) {
    vec2 p = clamp(uv, 0.0, 1.0) * 64.0 - 0.5;
    ivec2 q = ivec2(floor(p));
    vec2 t = fract(p);
    float a = mix(cell(q), cell(q + ivec2(1, 0)), t.x);
    float b = mix(cell(q + ivec2(0, 1)), cell(q + ivec2(1)), t.x);
    float seen = 1.0 - smoothstep(0.0, 1.0, mix(a, b, t.y));
    return 1.0 - seen * seen;
}

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    float depth = texelFetch(scene_depth, p, 0).x;
    vec2 screen = (gl_FragCoord.xy * frame.screen.zw * 2.0 - 1.0) * vec2(1, frame.jitter.w);
    vec3 ray = ground.middle.xyz + screen.x * ground.right.xyz + screen.y * ground.up.xyz;
    vec3 world = frame.eye.xyz + ray * min(ground.middle.w / max(depth - ground.right.w, 1e-9), kSight);
    vec2 uv = 0.5 + (world.xz - ground.grid.xy) * ground.grid.z;
    float high = smoothstep(0.0, 1.0, (world.y - ground.level.x) * ground.level.y);
    high *= high;
    float alpha = ground.colour.a * cover(uv) * (1.0 - high * high);
    if (texelFetch(surface_image, p, 0).a >= 0.5) alpha *= ground.control.y;
    vec2 noise_uv = (uv - ground.level.zw) * ground.grid.w;
    float light = textureLod(pattern, fract(noise_uv), 0.0).r;
    float gain = ground.control.x > 0 ? ground.control.x : exposure;
    result = vec4(to_working(ground.colour.rgb) * (light / max(gain, 1e-8)), alpha);
}
