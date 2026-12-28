#version 450
// SPDX-License-Identifier: GPL-3.0-or-later
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_nonuniform_qualifier : require
#include "spots.glsl"
layout(location = 0) flat in int instance;
layout(set = 1, binding = 0) uniform sampler2D textures[];
layout(set = 2, binding = 0) uniform sampler2D depth_image;
layout(location = 0) out float result;

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    float depth = texelFetch(depth_image, p, 0).r;
    if (depth <= 0.0) discard;
    vec3 ray = target.origin.xyz + float(p.x) * target.dx.xyz + float(p.y) * target.dy.xyz;
    vec4 place = vec4(frame.eye.xyz + ray * (target.origin.w / depth), 1.0);
    Spot spot = boxes[instance];
    vec3 q = vec3(dot(spot.box[0], place), dot(spot.box[1], place), dot(spot.box[2], place));
    if (any(greaterThan(abs(q + vec3(0, 0.5, 0)), vec3(0.5)))) discard;
    vec2 uv = (q.xz + 0.5) * spot.uv.xy + spot.uv.zw;
    result = (1.0 - textureLod(textures[nonuniformEXT(spot.picture)], uv, 0.0).r) * spot.strength;
}
