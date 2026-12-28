// How much of each pixel of the scene is light that runs over it (running.glsl), for DLSS, FSR 3 and XeSS, which then trust the new picture there. The
// motion leads to what stands behind such light, so where it was in the last picture they would keep it as a trail: that counts as well.
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform sampler2D u_scene;
layout(set = 0, binding = 1) uniform sampler2D u_motion;
layout(set = 0, binding = 2) uniform sampler2D u_last;     // this image of the last picture
layout(set = 0, binding = 3, rg16f) uniform writeonly image2D u_to;   // what they are given, and this picture's own share
layout(set = 0, binding = 4) readonly buffer Exposure { float measured; };
layout(push_constant) uniform Push {
    vec2 size;
    vec2 middle;         // of a pixel, moved by as much as the jitter of the last picture was another one: the motion knows of neither
    float exposure;      // 0: it is in the buffer
    uint goes_on;        // u_last is there
} pc;
#ifdef WITH_COLOR
// The colour for them as well, as extras/taau.h's record_prep_color makes it: no wrong numbers, and no light that runs in its alpha.
layout(set = 0, binding = 5, rgba16f) uniform writeonly image2D u_color;
#endif
const float kMostRuns = 15.0;                              // running.glsl's: of brighter light only so much is written down
void main() {
    ivec2 t = ivec2(gl_GlobalInvocationID.xy);
    if (t.x >= int(pc.size.x) || t.y >= int(pc.size.y)) return;
    float exposure = pc.exposure > 0.0 ? pc.exposure : measured, now = 0.0, before = 0.0;
    vec4 c = texelFetch(u_scene, t, 0);
    float light = dot(c.rgb, vec3(0.25, 0.5, 0.25)) * exposure;
    if (c.a > 1.0 && light > 0.0) now = clamp((c.a - 1.0) / 1024.0 / clamp(light, 1e-9, kMostRuns), 0.0, 1.0);   // numbers that are none count as 0
    vec2 uv = (vec2(t) + pc.middle) / pc.size + texelFetch(u_motion, t, 0).rg;
    if (pc.goes_on != 0u && all(greaterThanEqual(uv, vec2(0.0))) && all(lessThanEqual(uv, vec2(1.0)))) {
        vec4 near = textureGather(u_last, uv, 1);
        before = max(max(near.x, near.y), max(near.z, near.w));
    }
    imageStore(u_to, t, vec4(max(now, before), now, 0.0, 0.0));
#ifdef WITH_COLOR
    imageStore(u_color, t, vec4(clamp(mix(c.rgb, vec3(0.0), isnan(c.rgb)), vec3(0.0), vec3(65000.0)), 1.0));
#endif
}
