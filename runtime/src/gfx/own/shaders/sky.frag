#version 450
#extension GL_GOOGLE_include_directive : require
#include "frame.glsl"
#include "sky.glsl"
#include "grain.glsl"
#include "sky_smooth.glsl"
#include "clean.glsl"
layout(location = 0) in vec3 v_ray;
layout(location = 0) out vec4 o_color;
layout(set = 3, binding = 1) uniform sampler2D u_clouds;   // light and density (sky_clouds.comp)
layout(set = 3, binding = 5) uniform sampler2D u_moon;
// The light around the moon, from 1 at its middle to 0. The clouds get some of it too.
float moon_halo(vec3 d) {
    float x = clamp(1.0 - (1.0 - dot(d, sky.moon_direction.xyz)) * sky.moon_halo.w, 0.0, 1.0) * 31.0;
    int i = clamp(int(x), 0, 30);
    return sky.moon_halo.w > 0.0 && x > 0.0 ? mix(sky.halo[i >> 2][i & 3], sky.halo[(i + 1) >> 2][(i + 1) & 3], x - float(i)) : 0.0;
}
// A ball far away with a picture on the side that faces us. Its middle is at distance 1.
vec3 moon(vec3 d, float halo) {
    vec3 m = sky.moon_direction.xyz, add = sky.moon_halo.rgb * halo;
    float inside = 1.0 - (1.0 - dot(d, m)) * sky.moon_halo.w;
    if (sky.moon_halo.w > 0.0 && inside > 0.0 && sky.cloud_moon.w > 0.0) {   // so wide and dim that it would show steps without a fine grain
        // Keep the grain on the sky as the camera moves and the cells smaller than a pixel even in a narrow view.
        // Use the same integer mixer as the water.
        ivec2 cell = ivec2(floor((d.xy + d.z * vec2(0.2, 0.8)) * 131072.0));
        float grain = float(grain_bits(cell) >> 8) / 16777215.0;
        add = max(add + sky.moon_halo.rgb * ((grain * 2.0 - 1.0) * sky.cloud_moon.w * max(inside, 0.01)), vec3(0.0));
    }
    float s = dot(d, m), edge = max(fwidth(s), 1e-7), angle = max(length(fwidth(d)), 1e-7);
    if (s <= 0.0) return add;
    float cover = clamp((s - sqrt(clamp(sky.moon_direction.w, 0.0, 1.0))) / edge + 0.5, 0.0, 1.0);
    if (sky.moon_direction.w > 1.0 || cover <= 0.0) return add;
    vec3 n = (m - d * (s - sqrt(max(s * s - sky.moon_direction.w, 0.0)))) * sky.moon_light.w;   // from its surface to its middle
    vec2 uv = vec2(n.x * m.z - n.z * m.x, n.y * (m.x * m.x + m.z * m.z) - n.x * m.x * m.y - n.z * m.y * m.z) * 0.5 + 0.5;
    vec4 t = textureLod(u_moon, uv, max(log2(float(textureSize(u_moon, 0).x) * 0.5 * angle * sky.moon_light.w), 0.0));
    return add + to_working(t.rgb) * t.a * clamp(dot(n, sky.moon_light.xyz), 0.0, 1.0) * cover * sky.moon_color.rgb;
}
// The clouds drift along the wind and start again. Two copies do that, half a turn apart, and the one that starts again is not seen then.
vec3 clouds(vec3 c, vec3 d, float halo) {
    vec2 way = sin(d.y * 0.5 * kPi) * sky.cloud_flow.xy;
    vec3 a = vec3(d.x - way.x * sky.cloud_flow.z, d.y, d.z - way.y * sky.cloud_flow.z), b = vec3(d.x - way.x * sky.cloud_flow.w, d.y, d.z - way.y * sky.cloud_flow.w);
    vec2 cloud = mix(textureLod(u_clouds, cloud_uv(normalize(b)), 0.0).rg, textureLod(u_clouds, cloud_uv(normalize(a)), 0.0).rg,
                     0.5 - 0.5 * cos(2.0 * kPi * sky.cloud_flow.z));
    float open = 1.0 - clamp(cloud.y * sky.cloud_light_direction.w, 0.0, 1.0);
    float cover = (1.0 - pow(max(open, 1e-6), sky.cloud_cover.x)) * (sky.cloud_cover.y + sky.cloud_cover.z * clamp((d.y - sky.cloud_height.x) * sky.cloud_height.y, 0.0, 1.0));
    // More than all of it is right: a place can ask for up to six times. Bright clouds get brighter then, and dark ones end at black.
    vec3 to = mix(c, c * sky.cloud_light_color.w + cloud.x * (sky.cloud_light_color.rgb + sky.cloud_moon.rgb * halo), max(cover, 0.0));
    return cover > 1.0 ? max(to, vec3(0.0)) : to;
}
void main() {
    vec3 d = sky_way(v_ray), c = smooth_sky(d);
    float halo = moon_halo(d);
    c += moon(d, halo);
    float s = dot(d, sky.sun_direction.xyz), edge = max(fwidth(s), 1e-7);
    c += sky.sun_color.rgb * clamp((s - sky.sun_direction.w) / edge + 0.5, 0.0, 1.0);
    if (d.y > 0.0 && sky.cloud_light_direction.w > 0.0) c = clouds(c, d, halo);
    o_color = vec4(clean(c), 1.0);
}
