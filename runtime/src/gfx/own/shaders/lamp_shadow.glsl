// SPDX-License-Identifier: GPL-3.0-or-later
// How much of a lamp's light people leave to a place on the scenery or in an effect. A point lamp has six square maps around it and a spot one: how far away the first
// thing is, as a share of the lamp's reach. own_lamp_shadows.cpp draws them, only where somebody stands near a lamp that the game picked.
#ifndef OWN_LAMP_SHADOWS
float lamp_open(uint number, Lamp light, vec3 world) { return 1.0; }
#else
// Solid scenery has a pipeline for places where one can lie, which has the marks on the ground as well, and so has lit smoke. No other has the registers and the reads.
layout(constant_id = 2) const bool lamp_shadows_here = false;
#ifndef OWN_LAMP_POINTS
#define OWN_LAMP_POINTS lamp_shadows.softness.x   // 0: the plain filter
#endif
struct LampView {
    vec4 cone;            // towards those who stand near, and the cosine of how far they and the filter reach around it
    vec4 maps;            // the share of the reach that is free in every direction, the first map
};
layout(set = 2, binding = 16) uniform sampler2DArray lamp_maps;
layout(std430, set = 2, binding = 17) readonly buffer LampShadows {
    uvec4 none;           // an empty list of marks (ground_marks.glsl)
    vec4 softness;        // points that turn or 0, how far away they are as a share of a map, this picture's shift, 1: they turn with it
    uint count, unused[3];
    uint numbers[64];     // of each lamp of the view, four to a word: one more than its place in views, or 0
    LampView views[8];
} lamp_shadows;

// A map has one more texel on each side than it needs, so what is read at an edge blends with the right neighbour.
const float kLampInner = 0.5 * 512.0 / 514.0;
// As lamp_side in own_lamp_sides.h.
float lamp_around(float first, vec3 way) {
    vec3 a = abs(way);
    vec3 v = way;         // the last one is the axis
    float side = 4.0;
    if (a.x >= a.y && a.x >= a.z) { v = way.yzx; side = 0.0; }
    else if (a.y >= a.z) { v = way.zxy; side = 2.0; }
    vec2 at = vec2(v.x / v.z, v.y / abs(v.z));
    return textureLod(lamp_maps, vec3(0.5 + kLampInner * at, first + side + (v.z < 0.0 ? 1.0 : 0.0)), 0.0).r;
}
float lamp_ahead(float map, vec2 at) { return textureLod(lamp_maps, vec3(0.5 + kLampInner * at, map), 0.0).r; }

// Our own points. They fill a ball and a disk evenly: 1.4 is as far as one goes from the middle, which is their mean.
const vec3 kFewPoints[8] = vec3[8](
    vec3(0.4161, -0.3746, 0.0456), vec3(-0.4892, 0.2777, -0.5831), vec3(0.0068, 0.8575, 0.4328), vec3(0.6996, 0.6239, -0.5254),
    vec3(-0.5623, -1.0007, 0.2185), vec3(-1.1243, 0.2689, 0.4738), vec3(0.2318, -0.5978, -1.1549), vec3(0.8171, -0.0731, 1.1164));
const vec3 kMorePoints[16] = vec3[16](
    vec3(0.3542, 0.1612, 0.1947), vec3(-0.5267, 0.3412, -0.0064), vec3(-0.3729, -0.3426, -0.5452), vec3(0.3406, 0.3366, -0.6808),
    vec3(0.2299, -0.6199, 0.6182), vec3(0.2357, -0.9160, -0.2050), vec3(-0.5332, -0.2051, 0.8488), vec3(-0.6113, -0.8701, 0.1447),
    vec3(-0.0105, 1.1101, -0.1399), vec3(-0.3381, 0.7643, 0.8060), vec3(1.1010, -0.4776, 0.0315), vec3(0.5892, 0.1965, 1.0703),
    vec3(0.4835, -0.5126, -1.0594), vec3(1.1017, 0.6984, -0.0511), vec3(-0.6661, 0.4647, -1.0619), vec3(-1.3650, -0.0718, 0.0138));
const vec2 kFlatPoints[5] = vec2[5](
    vec2(-0.1968, 0.3653), vec2(0.6646, -0.2738), vec2(-0.1336, -0.9182), vec2(-1.0884, -0.1444), vec2(0.7542, 0.9905));

// The turn of the soft filter's points at this pixel, as (cosine, sine), and what it goes around.
// By Jorge Jimenez's interleaved gradient noise ("Next Generation Post Processing in Call of Duty: Advanced Warfare", SIGGRAPH 2014).
vec2 lamp_turn() {
    if (lamp_shadows.softness.w == 0.0) return vec2(1.0, 0.0);   // nothing puts several pictures together: no grain
    vec2 pixel = floor(gl_FragCoord.xy) + lamp_shadows.softness.z;
    float angle = 6.2831853 * fract(52.982918 * fract(dot(pixel, vec2(0.06711056, 0.00583715))));
    return vec2(cos(angle), sin(angle));
}
vec3 lamp_axis() {
    vec2 pixel = floor(gl_FragCoord.xy);
    return normalize(vec3(fract(43758.547 * sin(pixel.x)), fract(12345.679 * sin(pixel.y)), 0.5));
}
vec3 lamp_turned(vec3 p, vec3 axis, vec2 turn) { return p * turn.x - cross(axis, p) * turn.y + axis * (dot(axis, p) * (1.0 - turn.x)); }

float lamp_open(uint number, Lamp light, vec3 world) {
    if (!lamp_shadows_here || lamp_shadows.count == 0u) return 1.0;
    uint entry = (lamp_shadows.numbers[number >> 2u] >> (8u * (number & 3u))) & 255u;
    if (entry == 0u) return 1.0;
    LampView view = lamp_shadows.views[entry - 1u];
    vec3 ray = world - light.center.xyz;
    float far = length(ray);
    float behind = (far - 0.05) / light.center.w;       // 5 cm before a surface hides it
    // Nobody can be before it.
    if (behind <= view.maps.x || dot(ray, view.cone.xyz) < view.cone.w * far) return 1.0;
    float first = view.maps.y, points = OWN_LAMP_POINTS, away = lamp_shadows.softness.y, hidden = 0.0;
    if (light.kind == 2u) {
        vec4 p = vec4(world, 1.0);
        float ahead = dot(light.box[2], p);
        if (ahead <= 0.0) return 1.0;
        vec2 at = vec2(dot(light.box[0], p), -dot(light.box[1], p)) / ahead;
        if (points > 0.0) {
            vec2 turn = lamp_turn();
            for (int i = 0; i < 5; ++i) {
                vec2 q = kFlatPoints[i];
                hidden += float(behind > lamp_ahead(first, at + 2.0 * away * vec2(dot(turn, q), turn.y * q.x - turn.x * q.y)));
            }
        } else {
            vec2 texel = vec2(2.0 / 512.0, 0.0);
            hidden = float(behind > lamp_ahead(first, at)) + float(behind > lamp_ahead(first, at + texel.xy)) + float(behind > lamp_ahead(first, at - texel.xy)) +
                     float(behind > lamp_ahead(first, at + texel.yx)) + float(behind > lamp_ahead(first, at - texel.yx));
        }
        return 1.0 - 0.2 * hidden;
    }
    vec3 way = ray / far;
    if (points == 0.0) {
        for (int i = 0; i < 8; ++i)
            hidden += float(behind > lamp_around(first, way + (vec3(i & 1, (i >> 1) & 1, i >> 2) * 2.0 - 1.0) / 512.0));
        return 1.0 - 0.125 * hidden;
    }
    vec2 turn = lamp_turn();
    vec3 axis = lamp_axis();
    if (points > 8.0) {
        for (int i = 0; i < 16; ++i) hidden += float(behind > lamp_around(first, way + away * lamp_turned(kMorePoints[i], axis, turn)));
        return 1.0 - 0.0625 * hidden;
    }
    for (int i = 0; i < 8; ++i) hidden += float(behind > lamp_around(first, way + away * lamp_turned(kFewPoints[i], axis, turn)));
    return 1.0 - 0.125 * hidden;
}
#endif
