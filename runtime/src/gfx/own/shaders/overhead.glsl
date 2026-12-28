// SPDX-License-Identifier: GPL-3.0-or-later
// The two layers of the overhead map need separate height cutoffs, e.g. above and below a bridge.
layout(set = 0, binding = 4) uniform sampler2D overhead;
layout(std140, set = 0, binding = 5) uniform Area {
    vec4 eye;                  // w: minimum visibility
    vec4 uv;
    vec4 height;               // scale, origin, shift along the normal, power or zero when absent
    vec4 layers;               // rates, receiver thresholds
    vec4 more;                 // x: there are dark spots. y: 0 people hide what is not known, 1 there are none, 2 ground_image has what they hide
} area;

float baked_visibility(vec3 relative, vec3 normal) {
    vec3 p = area.eye.xyz + relative;
    vec2 uv = (p.xz + normal.xz * area.height.z) * area.uv.xy + area.uv.zw;
    vec2 h = textureLod(overhead, uv, 0.0).rg;
    float y = p.y * area.height.x + area.height.y;
    vec2 fade = smoothstep(area.layers.zw - 0.1 * area.height.x, area.layers.zw, vec2(max(-1.0, y)));
    // Limit height before applying the rates. A strong layer can still close a partially faded gap.
    vec2 loss = clamp(h - y, 0.0, 1.0) * area.layers.xy * fade;
    return max(area.eye.w, pow(1.0 - min(1.0, max(loss.x, loss.y)), area.height.w));
}
