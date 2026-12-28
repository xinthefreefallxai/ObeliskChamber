#version 450
// SPDX-License-Identifier: GPL-3.0-or-later
#extension GL_GOOGLE_include_directive : require
// Fog in a mesh: it gets thicker with the way to what lies behind its surface. In a box it goes by the height in the box instead, also for a camera
// that is in the box: the fog is then over the whole picture.
// It is drawn between the two fogs of the scene, without a depth attachment.
#include "frame.glsl"
#include "clear.glsl"
#include "fog.glsl"
layout(location = 0) in vec3 v_world;
layout(location = 0) out vec4 o_color;
layout(set = 3, binding = 6) uniform Fog { FogNumbers fog; };
layout(set = 3, binding = 7) uniform samplerCube u_place;
layout(set = 3, binding = 8) uniform sampler2D ground;   // the depth where the low fog ends
#define OWN_FOG fog
#define OWN_FOG_PLACE u_place
#include "fog.glsl"
const float kSight = 20000.0;                            // as in final.frag
void main() {
    Look l = clear.looks[push.look];
    ivec2 at = ivec2(gl_FragCoord.xy);
    float solid = texelFetch(behind_depth, at, 0).x;
    if (solid > gl_FragCoord.z) discard;
    vec3 way = v_world - frame.eye.xyz;
    bool within = (push.fog & 4u) != 0u;
    float here = within ? dot(frame.clip[3].xyz, way) : reach_of(gl_FragCoord.z), far = reach_of(solid);
    float thick;
    if (l.kind == 3u) {
        vec3 behind = frame.eye.xyz + way * (far / here);
        thick = dot(vec4(behind, 1.0), push.height);
    } else {
        thick = (far - here) / l.fog.x;
    }
    thick = clamp(thick, 0.0, 1.0);
    float amount = thick > 0.0 ? pow(thick, pow(max(mix(l.fog.y, l.fog.z, thick), 1e-5), l.fog.w)) : 0.0;     // a small power makes much of next to nothing
    vec3 color = to_working(l.shallow.rgb) * shown();
    if ((push.fog & 1u) != 0u) color = within ? fog_by_distance(color, fog_way(normalize(way), 0.0)) : fogged_far_at(color, way);   // within: as far as the camera is itself
    if ((push.fog & 2u) != 0u) {                         // it lies over the finished picture, and goes by what is seen behind the mesh
        float low = texelFetch(ground, at, 0).x;
        if (low > 0.0 || fog.kind.y != 0u) color = fogged_low_at(color, way * (min(reach_of(low), kSight) / here));
    }
    o_color = vec4(color, amount * l.shallow.a);
}
