#version 450
#extension GL_GOOGLE_include_directive : require
// A mark on an opening (own::Scene::openings).
#include "frame.glsl"
layout(location = 0) in vec4 a_position;
layout(location = 0) out vec3 v_way;                      // from the camera
layout(location = 1) out float v_high;                    // above its foot: SkyRim::foot is 1
layout(push_constant) uniform Push { vec4 row[3]; uint fogged; float foot; } push; // to the world
void main() {
    vec4 p = vec4(a_position.xyz, 1.0);
    vec3 w = vec3(dot(push.row[0], p), dot(push.row[1], p), dot(push.row[2], p));
    v_way = w - frame.eye.xyz;
    v_high = push.foot > 0.0 ? p.y * length(vec3(push.row[0].y, push.row[1].y, push.row[2].y)) / push.foot : 1.0;
    gl_Position = to_clip(w);
}
