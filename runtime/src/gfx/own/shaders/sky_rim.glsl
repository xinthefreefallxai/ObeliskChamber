// The smooth sky where nothing solid is, at half size, and how much of a pixel it covers (own_sky_rim.cpp). With OWN_PRESSED it has the picture's local
// contrast, as the sky in the picture has: laid over what is around it, it would else be brighter than the sky itself.
#include "frame.glsl"
#include "sky.glsl"
#include "sky_smooth.glsl"
#include "clean.glsl"
layout(location = 0) in vec3 v_ray;
layout(location = 0) out vec4 o_color;
layout(set = 1, binding = 0) uniform sampler2D u_depth;
#ifdef OWN_PRESSED
layout(set = 2, binding = 0) uniform sampler3D u_grid;
layout(std430, set = 2, binding = 1) readonly buffer Exposure { float exposure; } measured;
layout(push_constant) uniform Push {
    vec4 look;       // of contrast_factor, as cells
    vec2 cells;
    float exposure;  // 0: the measured one
} pc;
#define OWN_GRID
#include "final_contrast.glsl"
#endif
void main() {
    ivec2 at = ivec2(gl_FragCoord.xy) * 2;
    if (texelFetch(u_depth, at, 0).r > 0.0) discard;
    vec3 c = clean(smooth_sky(sky_way(v_ray)));
#ifdef OWN_PRESSED
    c *= contrast_factor(c, (vec2(at) + 0.5) / vec2(textureSize(u_depth, 0)), pc.exposure > 0.0 ? pc.exposure : measured.exposure, pc.look, pc.cells);
#endif
    o_color = vec4(c, 1.0);
}
