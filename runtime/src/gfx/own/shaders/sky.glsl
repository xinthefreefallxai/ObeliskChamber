// What the sky's shaders share. The settings (SkyUniforms in own_effects.cpp).
const int kSkyRows = 256;
const float kPi = 3.14159265;
layout(std140, set = 3, binding = 0) uniform Sky {
    vec4 middle, right, up;      // the picture's rays (own_sky.h)
    vec4 sun_direction;          // towards the sun; w: cosine of half its size
    vec4 sun_color;
    vec4 cloud_weights;
    vec4 cloud_light_direction;  // w: amount, 0: no clouds
    vec4 cloud_light_color;      // w: the part of the sky's light that a cloud lets through
    vec4 cloud_moon;             // more light where the moon's halo is 1; grain of that halo, a share of it
    vec4 cloud_cover;            // density, factor low down, what is added to it high up, unused
    vec4 cloud_height;           // where the change starts, 1 / its length, both in the direction's y; unused
    vec4 cloud_flow;             // way along x and z; how much of it is done, for the clouds' two copies
    vec4 glow;                   // gains of the two cube maps; stops low down, and what is added to them high up
    vec4 glow_height;            // where the change starts, 1 / its length; saturation of the ramp and the glow together, 1: done already
    vec4 moon_direction;         // towards it; w: squared cosine of half its size, above 1: none
    vec4 moon_light;             // the way its light goes; w: 1 / sine of half its size
    vec4 moon_color;
    vec4 moon_halo;              // w: 1 / (1 - cosine of its end), 0: none
    vec4 halo[8];                // the light around the moon, from its end to the middle
    vec4 ramp[kSkyRows];         // from straight up to straight down, even steps of the direction's height
} sky;
// Where a direction of the sky's upper half lies in a picture of it.
vec2 cloud_uv(vec3 d) {
    float around = d.x == 0.0 && d.z == 0.0 ? 0.0 : atan(d.z, d.x) / (2.0 * kPi);
    return vec2(around < 0.0 ? around + 1.0 : around, acos(clamp(d.y, 0.0, 1.0)) * 2.0 / kPi);
}
