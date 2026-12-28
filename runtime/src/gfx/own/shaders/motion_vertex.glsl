// The end of a vertex shader for motion.frag.
#include "frame.glsl"
layout(location = 0) out vec3 v_now;
layout(location = 1) out vec3 v_before;
layout(location = 2) flat out uint v_dots;   // own::dots. 0, unless it is set after these
void motion_position(vec3 now, vec3 before) {
    gl_Position = to_clip(now);
    v_now = gl_Position.xyw;
    v_dots = 0u;
    vec4 h = vec4(before, 1.0);
    v_before = vec3(dot(frame.previous[0], h), dot(frame.previous[1], h), dot(frame.previous[3], h));
}
// The same for a thing that was not there in the last frame: motion_of finds it nowhere in that picture.
void motion_new(vec3 now) {
    gl_Position = to_clip(now);
    v_now = gl_Position.xyw;
    v_dots = 0u;
    v_before = vec3(0.0);
}
bool was_there(vec4 r0, vec4 r1, vec4 r2) { return any(notEqual(abs(r0) + abs(r1) + abs(r2), vec4(0.0))); }   // else the rows are left empty
