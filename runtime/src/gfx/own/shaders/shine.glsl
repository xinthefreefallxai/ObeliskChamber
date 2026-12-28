// The highlight of the sun or of a lamp in a surface: the usual model with a GGX distribution and Smith's shadowing. What does not depend on the light is
// calculated once for all of them.
struct Shine {
    vec3 to_eye, straight;     // straight: what the surface mirrors looked at straight on
    float a2, seen, smith, most;
};
Shine shine_of(vec3 n, vec3 to_eye, float roughness, vec3 straight) {
    roughness = max(roughness, 0.045);   // kMinRoughness of material.glsl, whoever asks: a point of light without a width would divide by nothing
    float a = roughness * roughness, a2 = a * a, seen = clamp(dot(n, to_eye), 1e-5, 1.0);
    return Shine(to_eye, straight, a2, seen, sqrt(seen * seen * (1.0 - a2) + a2), clamp(16.5 * (straight.r + straight.g + straight.b), 0.0, 1.0));
}
// To be multiplied with the light's colour, which is as bright as white paper shows it: hence times pi (own_sky.h, light_scale). from: where the light
// comes from. cosine: of its angle to n, above 0. The game caps the highlight at 16 before the cosine, or far waves would sparkle.
vec3 shine_from(Shine s, vec3 n, vec3 from, float cosine) {
    vec3 h = s.to_eye + from;
    h *= inversesqrt(max(dot(h, h), 1e-20));
    float nh = clamp(dot(n, h), 0.0, 1.0), d = nh * nh * (s.a2 - 1.0) + 1.0;
    float shape = s.a2 / (3.14159265 * d * d) * 0.5 / max(cosine * s.smith + s.seen * sqrt(cosine * cosine * (1.0 - s.a2) + s.a2), 1e-6);
    float edge = pow(1.0 - clamp(dot(s.to_eye, h), 0.0, 1.0), 5.0);
    return min((s.straight + (s.most - s.straight) * edge) * shape, 16.0) * (3.14159265 * cosine);
}
