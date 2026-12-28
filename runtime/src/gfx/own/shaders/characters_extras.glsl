// Slot-local data shared by colour, transparent depth, outlines and live shadows.
struct Extra {
    uvec4 maps;    // volume ramp, marking mask, second iris image, dissolve noise
    vec4 dyes[3];  // of hair the first holds grains per metre and share of its noise, of cloth the range of its grain and whether it is a crowd's, then the way of its threads and how
                   // much denser see-through cloth is at its edge and where it mirrors
    vec4 dissolve;
    vec4 edge;
    vec4 sphere;
    vec4 pulse;
    vec4 head;
    uvec4 art;     // scar, its normal (0: the scar's picture holds it too), tattoo, grain of cloth
    vec4 scar, tattoo;   // colours. scar.w: how grey the acted unit is, below 0 if only in its see-through parts. tattoo.w: own::CharacterColors::special
};
// CharacterLight, in scene units. Zero-initialised if the scene has no settings.
struct FigureSettings {
    vec4 main_light, key, key_color, scales;
    vec4 actor, offset, rim;
    vec4 near_color, far_color, travel, shade, lamps;
};
layout(std430, set = CHARACTER_SET, binding = 1) readonly buffer CharacterExtras {
    vec4 character_scene;      // shadow strength, sun weight, scene time, rim gain
    vec4 character_staged;     // x: a scene can make its people darker or brighter by this factor
    FigureSettings figure;
    Extra extras[];
};

#ifndef OWN_NO_TEXTURES
// The dress, outline and shadow programs use the edge range to shift
// coverage. None adds the stored edge colour to the light.
void dissolve_cut(uint index, vec3 position, vec3 normal, vec3 world) {
    uint noise = extras[index].maps.w;
    if (noise == 0u) return;
    vec4 fade = extras[index].dissolve;
    float threshold = fade.x;
    float radial = extras[index].edge.z;
    if (radial > 0.0) {
        vec4 sphere = extras[index].sphere;
        float front = sphere.w * (1.0 + fade.w) * fade.x;
        float width = min(front, sphere.w * fade.w);
        float delta = front - distance(world, sphere.xyz);
        float amount = width > 0.0 ? clamp(delta / width, 0.0, 1.0) : float(delta > 0.0);
        threshold = mix(threshold, amount, radial);
    }
    // Project in the original pose so the pattern follows the garment.
    // Only the radial front is in world space.
    vec3 w = abs(normal);
    float sum = w.x + w.y + w.z;
    // With no normal give each plane the same weight. Do not apply the
    // view's extra mip bias here. The shadow uses these same three samples.
    if (sum <= 0.0) { w = vec3(1.0); sum = 3.0; }
    vec3 samples = vec3(texture(textures[nonuniformEXT(noise)], position.zy * fade.yz).r,
                        texture(textures[nonuniformEXT(noise)], position.xz * fade.yz).r,
                        texture(textures[nonuniformEXT(noise)], position.xy * fade.yz).r);
    float pattern = dot(w, samples) / sum;
    float range = extras[index].edge.w;
    if (pattern + range <= threshold * (1.0 + range)) discard;
}
#endif
