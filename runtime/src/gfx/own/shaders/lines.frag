#version 450
// SPDX-License-Identifier: GPL-3.0-or-later
// The thin lines inside clothes, where one piece lies over another or cloth folds (own_lines.cpp). They are found in the picture: by a step in the
// distance, a turn of the surface or a part of the figure that begins. A line is drawn in a darker tone of what lies in front.
layout(set = 0, binding = 0) uniform sampler2D u_depth;
layout(set = 0, binding = 1) uniform sampler2D u_surface;  // on people: the normal, with folds and bumps; the line's width in 1/16 units and the number of the part, in the low six bits of b and a.
                                                           // Under the hull round them it is what was there: nobody's beside a figure, where a is 128 and nothing more
layout(set = 0, binding = 2) uniform sampler2D u_color;    // on people: the colour of a line there, RGB9E5 in four bytes. The lowest bit is set on that hull
layout(push_constant) uniform Push {                       // LinesPush in own_lines.cpp
    vec4 dx, dy, origin;   // Rays in own_surfaces.h
    vec4 right, up;        // of the view, in the world. w: pixels in a unit, 1/1080 of the height; how far a line less than two units wide fades
    ivec4 last;            // the last pixel that holds a picture; z: 1 when the rows go up
} pc;
layout(location = 0) out vec4 o_color;                     // laid over what is there
const float kNobody = 1000.0;                              // how far away a pixel without a body is, in metres

ivec2 at(ivec2 p, ivec2 way, float units) {                // way: x to the right, y up
    // A pixel's middle. What is less than half a unit may end in the same pixel; more than that is one at least, as it is where a unit is a pixel.
    int n = max(int(ceil(units * pc.right.w - 0.51)), units > 0.5 ? 1 : 0);
    return clamp(p + ivec2(way.x, pc.last.z != 0 ? way.y : -way.y) * n, ivec2(0), pc.last.xy);
}
bool person(vec4 surface) { return surface.a >= 0.5; }
bool body(vec4 surface) { return int(surface.a * 255.0 + 0.5) > 128; }
float width(vec4 surface) { return body(surface) ? float(int(surface.b * 255.0 + 0.5) & 63) / 16.0 : 0.0; }
int part(vec4 surface) { return body(surface) ? int(surface.a * 255.0 + 0.5) & 63 : 0; }
float distance_at(ivec2 p, vec4 surface) {
    if (!body(surface)) return kNobody;
    vec3 ray = pc.origin.xyz + pc.dx.xyz * float(p.x) + pc.dy.xyz * float(p.y);
    return length(ray) * pc.origin.w / max(texelFetch(u_depth, p, 0).x, 1e-12);
}
vec3 stored_normal(vec4 surface) {                         // as the look needs it: in the view and pressed into 0 to 1
    vec2 e = vec2(float(int(surface.r * 255.0 + 0.5) >> 1) / 127.0, surface.g) * 2.0 - 1.0;   // the lowest bit is not of the normal
    vec3 n = vec3(e, 1.0 - abs(e.x) - abs(e.y));
    n.xy -= sign(n.xy) * max(-n.z, 0.0);
    n = normalize(n);
    vec2 v = vec2(dot(n, pc.right.xyz), dot(n, pc.up.xyz));
    return vec3(v, sqrt(max(0.0, 1.0 - dot(v, v)))) * 0.5 + 0.5;
}
vec3 line_color(ivec2 p) {
    uint v = packUnorm4x8(texelFetch(u_color, p, 0));
    return vec3(v & 511u, v >> 9 & 511u, v >> 18 & 511u) * exp2(float(v >> 27) - 24.0);
}

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec4 here = texelFetch(u_surface, p, 0);
    if (!person(here)) discard;
    float reach = 0.5 * width(here);
    // Skin and hair have no lines of their own, but cloth beside them reaches over.
    for (float far = 2.0; reach == 0.0 && far < 5.0; far += 2.0) {
        float nearest = 9999.0;
        for (int i = 0; i < 4; ++i) {
            ivec2 q = at(p, ivec2(2 * (i & 1) - 1, 1 - (i & 2)), far);
            vec4 s = texelFetch(u_surface, q, 0);
            float d = distance_at(q, s);
            if (d <= nearest) {                            // of equals the last one, here and below
                nearest = d;
                reach = width(s);
            }
        }
    }
    if (reach == 0.0) discard;
    float d[9], nearest = 9999.0, wide = 0.0;
    vec3 n[9];
    int m = 4;
    for (int i = 0; i < 9; ++i) {                          // from the top left to the bottom right
        ivec2 q = i == 4 ? p : at(p, ivec2(i % 3 - 1, 1 - i / 3), reach);
        vec4 s = texelFetch(u_surface, q, 0);
        d[i] = distance_at(q, s);
        n[i] = stored_normal(s);
        if (d[i] <= nearest) {
            nearest = d[i];
            wide = width(s);
            m = i;
        }
    }
    vec2 g = vec2(d[2] + 2.0 * d[5] + d[8] - d[0] - 2.0 * d[3] - d[6], d[0] + 2.0 * d[1] + d[2] - d[6] - 2.0 * d[7] - d[8]);
    float strength = clamp(length(g) - 1.0, 0.0, 1.0);     // over something at least a good hand's width behind
    if (strength < 0.5) {
        float f[9];
        for (int i = 0; i < 9; ++i) f[i] = i == 4 ? 0.0 : dot(n[4], n[i]);
        const float k = 2.0;                               // what a tap can give at most. The four beside the middle nearly always do: the corners find the folds
        vec2 t = vec2(clamp(f[2], -k, k) + clamp(2.0 * f[5], -k, k) + clamp(f[8], -k, k) - clamp(f[0], -k, k) - clamp(2.0 * f[3], -k, k) - clamp(f[6], -k, k),
                      clamp(f[0], -k, k) + clamp(2.0 * f[1], -k, k) + clamp(f[2], -k, k) - clamp(f[6], -k, k) - clamp(2.0 * f[7], -k, k) - clamp(f[8], -k, k));
        if (d[4] - nearest <= 0.01) strength = 0.0;
        strength += clamp(2.0 * min(length(t), 1.0) - 1.0, 0.0, 1.0);
    } else if (d[4] - nearest <= 0.01) {
        strength = 0.0;
    }
    int begins = 0, mine = (packUnorm4x8(texelFetch(u_color, p, 0)) & 1u) != 0u ? 0 : part(here);   // the hull is no part
    if (wide > 0.0)
        for (int i = 0; i < 9; ++i)
            if (i != 4) begins += int(part(texelFetch(u_surface, at(p, ivec2(i % 3 - 1, 1 - i / 3), wide), 0)) > mine);
    strength = clamp(strength + min(float(begins) * 0.25, 1.0), 0.0, 1.0) * (1.0 + pc.up.w * (clamp(0.5 * wide, 0.0, 1.0) - 1.0));
    if (strength < 1.0 / 512.0) discard;
    ivec2 way = ivec2(m % 3 - 1, 1 - m / 3), q = at(p, way, wide);
    // So far out there can be nobody any more, and the light of the wall behind is not in this picture. The nearest place is always a person's.
    if (!person(texelFetch(u_surface, q, 0))) q = m == 4 ? p : at(p, way, reach);
    o_color = vec4(line_color(q), strength);
}
