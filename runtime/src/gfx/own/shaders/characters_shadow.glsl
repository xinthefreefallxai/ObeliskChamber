#define BONE_SET 0
#include "characters_skin.glsl"

// With OWN_LAMP: a side of the space around a lamp, seen from it, and the rows give x, y and w. The rest of what is pushed is for the fragment shader.
layout(push_constant) uniform Shadow { vec4 clip[3]; } shadow;
#if defined(OWN_CUT_OUT) || defined(OWN_LAMP)
layout(location = 4) out vec3 v_world;
#endif
#ifdef OWN_CUT_OUT
layout(location = 1) in vec3 a_normal;
layout(location = 4) in vec2 a_uv;
layout(location = 8) in uvec4 a_surface;
layout(location = 0) out vec2 v_uv;
layout(location = 1) flat out uint v_material;
layout(location = 2) flat out uint v_flags;
layout(location = 3) flat out uint v_extra;
layout(location = 5) out vec3 v_position_raw;
layout(location = 6) out vec3 v_normal_raw;
#endif

void main() {
    vec4 r0, r1, r2;
    vec4 p = vec4(skin_position(r0, r1, r2), 1.0);
#ifdef OWN_LAMP
    float ahead = dot(shadow.clip[2], p);
    gl_Position = vec4(dot(shadow.clip[0], p), dot(shadow.clip[1], p), ahead - 0.01, ahead);   // from 1 cm on
    v_world = p.xyz;
#else
    gl_Position = vec4(dot(shadow.clip[0], p), dot(shadow.clip[1], p), dot(shadow.clip[2], p), 1.0);
#endif
#ifdef OWN_CUT_OUT
    // A batch may also contain solid instances. They have no alpha test in the shadow pass.
    v_uv = a_uv;
    v_position_raw = a_position.xyz;
    v_normal_raw = a_normal;
    v_flags = a_surface.w;
    v_extra = a_surface.x == 0xffffffffu ? 0u : a_pose.w;
    v_world = p.xyz;
    v_material = (a_surface.w & 1u) != 0u ? a_surface.x : 0xffffffffu;
#endif
}
