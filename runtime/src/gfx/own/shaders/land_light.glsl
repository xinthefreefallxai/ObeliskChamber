// Land that lies in a light of its own (own::LandLight): warm from high up, violet in the shade, and on the screen as bright at any hour. It takes the place
// of the ordinary light, by a picture of the whole map with a soft border. Needs lighting.glsl, material.glsl and mirror.glsl.
//
// Without such land land_share is one comparison of a number that is the same for the whole picture.
float land_share(vec3 world) {
#ifdef OWN_NO_TEXTURES
    return 0.0;
#else
#ifdef OWN_LOOKS
    if (kCommon) return 0.0;
#endif
    uint mask = uint(lighting.land_way.w);
    if (mask == 0u) return 0.0;
    vec2 margin = 0.5 / vec2(textureSize(textures[mask], 0));     // its sampler may repeat
    vec2 uv = clamp((world.xz + lighting.land_place.zw) * lighting.land_place.xy, margin, 1.0 - margin);
    vec4 free = 1.0 - lighting.land_strength * textureLod(textures[mask], uv, 0.0);
    float share = min(min(free.x, free.y), min(free.z, free.w));
    return share > 0.0 ? min(share, 1.0) : 0.0;                   // no number: the ordinary light
#endif
}
// From the light's units to the scene's. It cancels the exposure.
float land_gain() { return relative_gain(1.0) * lighting.scale.x; }

// Solid things. straight: what it mirrors looked at straight on. visibility: of the ordinary sun, whose shadow this light keeps.
vec3 land_light(vec3 albedo, vec3 normal, vec3 to_eye, float roughness, vec3 straight, bool mirrors, float visibility) {
    float cosine = clamp(dot(normal, lighting.land_way.xyz), 0.0, 1.0), direct = cosine * visibility;
    float shade = (1.0 - direct) * (1.0 - min(visibility, clamp(cosine * lighting.land_key.w, 0.0, 1.0)));
    vec3 light = albedo * ((direct + shade * lighting.land_tint.rgb) * lighting.land_key.rgb + lighting.land_around.rgb);
    if (mirrors && direct > 0.0) {
        vec3 bounces;
        mirrored_share(straight, roughness, clamp(dot(normal, to_eye), 1e-5, 1.0), bounces);
        light += bounces * shine_from(shine_of(normal, to_eye, roughness, straight), normal, lighting.land_way.xyz, cosine) * visibility * lighting.land_key.rgb;
    }
    return light * land_gain();
}

// Lit effects. Their shade is the ordinary one, which has the shadow in it already, and nothing comes from around.
vec3 land_effect(vec3 world, vec3 color, vec3 normal, float visibility) {
    float cosine = clamp(dot(normal, lighting.land_way.xyz), 0.0, 1.0);
    if (max(lighting.tint.r, max(lighting.tint.g, lighting.tint.b)) > 0.0) visibility = 1.0;
    vec3 light = lighting.land_tint.w > 0.0 ? sun_and_shade(shade_at(world), cosine, visibility) : vec3(cosine * visibility);
    return color * light * lighting.land_key.rgb * land_gain();
}

// People have numbers of their own for the same light, a little redder. response: their ramp for this light. highlight: what they mirror of it.
vec3 land_figure(vec3 albedo, vec3 response, vec3 highlight) {
    const float kUnit = 4.02682e-5;                               // two to the power of -14.6
    const vec3 kKey = vec3(1736.60, 978.95, 928.71) * kUnit, kAround = vec3(10.75, 18.25, 88.0) * (3.14159265 * kUnit);
    return ((albedo * response + highlight) * kKey + albedo * kAround) * land_gain();
}
