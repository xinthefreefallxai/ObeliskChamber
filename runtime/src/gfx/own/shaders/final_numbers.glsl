// The numbers of the last step and of the early one, and the fog by distance as both the early step and the grid of the local contrast lay it on.
// Before the include: fog.glsl for FogNumbers, FINAL_NUMBERS, the binding of the block, OWN_FOG_PLACE, and OWN_FOG as u.air.
layout(set = 0, binding = FINAL_NUMBERS) uniform Final {              // FinalUniforms in own_final.cpp
    vec4 curve;      // contrast, start and length of the straight part, power of the dark part
    vec4 range;      // brightest value the curve reaches, factor after it, exposure, strength of the bloom
    vec4 light;      // nits of 1.0 (PQ only), limit of the bloom's texture, 1: the scene and the curve are in BT.2020, else in BT.709
    uvec4 mode;      // 1: apply the curve; encoding: 0 sRGB, 1 linear, 2 PQ, 3 a plain 2.2 power, 4 linear in BT.2020, 5 the square root, for final_sharpen.frag; 1: times the measured exposure; 1: grade, 2: old photograph, 4: painting
    vec4 balance[3];                         // rows of the matrix for the white balance
    vec4 filter_color;                       // a factor after the split by brightness; w: turn of the hue, 1 is once around
    vec4 grey;                               // each channel's share of the brightness; w: saturation
    vec4 old_photo, old_photo_color;         // its two colour differences, share of it, share of the tint; the tint
    vec4 negative;                           // power, 1 / power, share of it, white after the curve
    vec4 contrast, contrast_cells;           // for contrast_factor, in the early step or, where that had no memory, in the last; contrast.w: 1 when there is any, 2 with people
    vec4 haze, haze_far;                     // how far its noise has risen, cells across and down, largest shift; depths where it starts and is full, last texel's middle
    vec4 paint;                              // share of wrong grains, amount of their colour, grains across and down
    vec4 paint_ground, paint_light;          // colour under the paint, amount of the cracks; way to the light, its softness
    vec4 paint_relief;                       // strength of the relief, where the cracks start, factor of the light, size of a step for the cracks' slope
    vec4 shadows, midtones, highlights;      // factors
    vec4 bands;                              // brightness where the shadows start to end and end, and the highlights start and are complete
    vec4 ray_middle, ray_right, ray_up;      // the picture's rays (own_sky.h); w: depth_scale, depth_offset, 1: the first row is the top
    FogNumbers air;
    vec4 rim;                                // the sky's light over far things: amount, -start, 1 / (end - start) along the camera's axis, factor. A factor below 0: it stands for its amount, and u_rim_marks counts
    vec4 rim_weights;                        // of u_rim
    vec4 wash;                               // colour that comes in from one side, amount
    vec4 wash_shape;                         // its middle, how near it comes, softness
    vec4 wash_turn;                          // cosine and sine of its angle; power of the dark edges, 0: none; 1: the first row is the bottom
    vec4 edges;                              // colour of the edges, factor across
    vec4 edges_shape;                        // their middle, distance where they are complete, -1 / width
    vec4 kept, kept_after;                   // what the game's pictures keep of a colour, stored on the way to the curve and after it
} u;
#include "fog.glsl"
const float kSight = 20000.0;                // metres along the view: every camera's far plane. The game takes no smaller depth than near / far, so the near plane makes no difference
// The way from the camera through this place of the picture. size: metres along it for each metre of depth. False: there is none.
bool final_ray(vec2 uv, out vec3 ray, out float size) {
    vec2 p = uv * 2.0 - 1.0;
    if (u.ray_up.w != 0.0) p.y = -p.y;
    ray = u.ray_middle.xyz + u.ray_right.xyz * p.x + u.ray_up.xyz * p.y;
    size = length(ray);
    if (!(size > 0.0) || isinf(size)) return false;
    ray /= size;
    return true;
}
float final_far(float size, float depth) { return size * min(u.ray_middle.w / max(depth - u.ray_right.w, 1e-9), kSight); }   // the sky is where the sight ends
