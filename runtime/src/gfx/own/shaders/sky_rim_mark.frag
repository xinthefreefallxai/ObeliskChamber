#version 450
#extension GL_GOOGLE_include_directive : require
// What is seen at a mark on an opening, where nothing hides the mark: the finished picture, with the far fog in front of it (own_sky_rim.cpp).
#include "fog.glsl"
layout(location = 0) in vec3 v_way;
layout(location = 0) out vec4 o_color;
layout(set = 1, binding = 0) uniform sampler2D u_scene;
layout(set = 1, binding = 1) uniform sampler2D u_depth;
layout(set = 1, binding = 2) uniform Fog { FogNumbers fog; };
layout(set = 1, binding = 3) uniform samplerCube u_place;
layout(push_constant) uniform Push { layout(offset = 48) uint fogged; } push;   // 1: the picture has its fog already
#define OWN_FOG fog
#define OWN_FOG_PLACE u_place
#include "fog.glsl"
void main() {
    ivec2 at = ivec2(gl_FragCoord.xy) * 2;
    float depth = texelFetch(u_depth, at, 0).r;
    if (depth > gl_FragCoord.z) discard;
    vec3 c = texelFetch(u_scene, at, 0).rgb;
    if (depth > 0.0 && push.fogged == 0u) {                                    // the sky has no fog by distance
        vec3 way = v_way * (gl_FragCoord.z / depth);      // depth is one over the way along the view
        float far = length(way);
        if (far > 1e-4 && !isinf(far)) c = fog_by_distance_in_box(c, fog_way(way / far, far));
    }
    o_color = vec4(clamp(c, 0.0, 65000.0), 1.0);
}
