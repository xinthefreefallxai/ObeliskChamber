// What smooth surfaces mirror. Needs lighting.glsl.

vec3 unit(vec3 v) { return v * inversesqrt(max(dot(v, v), 1e-20)); }   // zero stays zero

// How much of the light from all around a surface mirrors: `straight` times x, plus y, where `straight` is what it mirrors looked at straight on.
// From the table of own_mirror.h, between its four nearest steps.
vec2 mirror_step(ivec2 at) {
    int i = at.y * 16 + at.x;
    return unpackUnorm2x16(lighting.mirror_table[i >> 2][i & 3]);
}
vec2 mirror_share(float roughness, float seen) {
    vec2 at = sqrt(clamp(vec2(seen, roughness), 0.0, 1.0)) * 15.0;
    ivec2 low = min(ivec2(at), ivec2(14));
    vec2 part = at - vec2(low);
    vec2 k = mix(mix(mirror_step(low), mirror_step(low + ivec2(1, 0)), part.x), mix(mirror_step(low + ivec2(0, 1)), mirror_step(low + 1), part.x), part.y);
    return vec2(k.y - k.x, k.x);
}
// Where the light comes from that a surface mirrors: a rough one sees more of what lies around its normal (the dominant direction in "Moving
// Frostbite to Physically Based Rendering", Lagarde and de Rousiers 2014).
vec3 mirror_way(vec3 n, vec3 to_eye, float roughness) {
    float a = roughness * roughness, s = 1.0 - a;
    return mix(n, reflect(-to_eye, n), s * (sqrt(s) + a));
}
// How much of that light it mirrors. straight: when looked at straight on. What light loses by bouncing between the bumps of a rough surface is
// given back ("Practical multiple scattering compensation for microfacet models", Turquin 2019), and hardly anything is mirrored where it is little.
vec3 mirrored_share(vec3 straight, float roughness, float seen, out vec3 bounces) {
    vec2 k = mirror_share(roughness, seen);
    bounces = 1.0 + straight * (1.0 / max(k.x + k.y, 0.01) - 1.0);
    vec3 once = straight * k.x + clamp(16.5 * (straight.r + straight.g + straight.b), 0.0, 1.0) * k.y;
    return once * bounces * min(12.5 * once.g, 1.0);
}
// The sun in a surface. Multiplied with the sun's colour. The surface does not have to be a mirror for the sun to be brighter in it than on it.
vec3 sun_in(vec3 n, vec3 to_eye, float roughness, vec3 straight) {
    float cosine = clamp(dot(n, lighting.sun_direction.xyz), 0.0, 1.0);
    return cosine > 0.0 ? lighting.mirror.x * shine_from(shine_of(n, to_eye, roughness, straight), n, lighting.sun_direction.xyz, cosine) : vec3(0.0);
}
