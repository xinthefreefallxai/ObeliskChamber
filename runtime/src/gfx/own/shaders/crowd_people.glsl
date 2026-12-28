// The people of a crowd: crowd.frag, and crowd_surfaces.frag, which writes what the dark corners need as well.
#include "frame.glsl"
#define OWN_NO_TEXTURES    // only for the surface: a crowd has pictures of its own
#include "lighting.glsl"
#include "material.glsl"
#include "scenery_light.glsl"
layout(set = 3, binding = 1) uniform sampler2DArray u_color;
layout(set = 3, binding = 2) uniform sampler2DArray u_normal;
layout(location = 0) in vec3 v_world;
layout(location = 1) in vec3 v_uv;
layout(location = 2) flat in vec3 v_right;
layout(location = 3) flat in vec3 v_back;
layout(location = 4) flat in vec3 v_first;
layout(location = 5) flat in vec3 v_second;
layout(location = 6) flat in vec3 v_third;
layout(location = 0) out vec4 o_color;

void main() {
    vec4 color = texture(u_color, v_uv, frame.jitter.z), bump = texture(u_normal, v_uv, frame.jitter.z);
    if (color.a < 0.5) discard;
    if (bump.w <= 0.8) color.rgb = v_first;
    if (bump.w <= 0.6) color.rgb = v_second;
    if (bump.w <= 0.3) color.rgb = v_third;
    vec3 b = bump.xyz * 2.0 - 1.0, n = v_right * b.x + cross(v_back, v_right) * b.y + v_back * b.z;
    n = dot(n, n) > 1e-12 ? normalize(n) : normalize(v_back);
    Surface s = Surface(to_working(color.rgb), 1.0, n, n, 0.996, 0.0, vec3(0.0), 0.5, 0.5, 0.0, false, false);
#ifdef OWN_SURFACES
    vec3 around;
    vec4 sun;
    o_color = vec4(scenery_light(v_world, s, around, sun, 1.0, false), 1.0);
    write_surface(s, kNoMaterial, false, around, sun, o_color.rgb, o_color.rgb, 1.0);
#else
    o_color = vec4(scenery_light(v_world, s), 1.0);
#endif
}
