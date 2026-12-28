// The fog of the scene, for everything that finds its own way to it: the last step, and see-through things that are drawn after the fog has been laid
// over the solid ones. Whoever is drawn before it must not call this, or is fogged twice.
// Before the include: OWN_FOG, a FogNumbers (Context::fog_buffer; no buffer: no fog), and OWN_FOG_PLACE, a samplerCube (Context::fog_place, or any cube
// when there is none: it is not read then).
#ifndef OWN_FOG_GLSL
#define OWN_FOG_GLSL
struct FogNumbers {                          // own::FogNumbers in own_part.h
    vec4 eye;                                // the camera
    uvec4 kind;                              // 1: there is height fog, 1: it is over the sky, OWN_FOG_PLACE gives the colours of 1: the fog by distance, 2: by height; 1: the fog by height goes to the ground under water (for the last step).
                                             // The third also: 4, 8, 16: the one colour of the fog by distance, by height and in the box is given as it is shown
    vec4 away;                               // -start, 1 / (end - start), power, 1: there is fog by distance
    vec4 far_look;                           // extra saturation and stops of the fog, saturation and brightness of the result
    vec4 far_origin;                         // what the fog's distance counts from; w: factor for the fog's colour over see-through cloth
    vec4 height;                             // height where it starts, 1 / (that - where it is complete), power, the largest share
    vec4 height_far;                         // -start, 1 / (end - start), extra saturation and stops
    vec4 height_look;                        // saturation and brightness of the result; saturation of the fog's own colour, still to be done
    vec4 box_middle, box_half;               // a box with fog of its own by distance; w: 1: there is one, and -start
    vec4 box_slope, box_color;               // 1 / the width of its soft edge; w: 1 / (end - start), and power
    vec4 shown;                              // 100 x 2^EV of what the eye goes to: such a colour counts with a hundredth of it. While the eye is on its way it is right for the end.
                                             // y: saturation of the own colours of the fog by distance, still to be done; z: 0.0001 of the game's unit of light
    vec4 far_ramp[64], far_curve[64], height_ramp[64], height_curve[8];
};
#endif
#ifdef OWN_FOG
const float kFogLeast = 1e-12;               // where the 0.0001 of fog_saturate is nothing
float fog_level(uint as_shown) { return (OWN_FOG.kind.z & as_shown) != 0u ? OWN_FOG.shown.x * 0.01 : 1.0; }
// Multiplies the saturation (as HSV has it: what the smallest channel lacks to the largest, as a share of it), up to a pure colour.
// The game goes to HSV and back with 0.0001 added to what it divides by, also where the factor is 1. That is less than any light but for the fog of
// dark caves: such a colour turns nearly grey, and what is left of its hue goes to the largest channel's. least: the 0.0001 in the unit of c.
vec3 fog_saturate(vec3 c, float k, float least) {
    float top = max(c.r, max(c.g, c.b)), low = min(c.r, min(c.g, c.b)), room = top - low;
    vec3 most = c.r >= max(c.g, c.b) ? vec3(1.0, 0.0, 0.0) : c.g >= c.b ? vec3(0.0, 1.0, 0.0) : vec3(0.0, 0.0, 1.0);
    vec3 up = max((c - low) * (6.0 / (6.0 * room + least)), most);
    return top - top * clamp(k * room / (top + least), 0.0, 1.0) * (1.0 - up);
}
// The colour under a share of fog, whose finished mix has a saturation and a brightness of its own.
// With OWN_FOG_KEPT it has a fourth part, which goes in as 1 and comes out as what is left of the light behind the fog, where both saturations are 1.
#ifdef OWN_FOG_KEPT
#define FOG_LIGHT vec4
vec4 fog_under(vec4 c, vec3 mist, float share, vec2 look, float least) {
    c = mix(c, vec4(mist, 0.0), share);
    return mix(c, vec4(fog_saturate(c.rgb, look.x, least), c.a) * look.y, share);
}
#else
#define FOG_LIGHT vec3
vec3 fog_under(vec3 c, vec3 mist, float share, vec2 look, float least) {
    c = mix(c, mist, share);
    return mix(c, fog_saturate(c, look.x, least) * look.y, share);
}
#endif
// The game's curve has 256 points, and is read from the middle of the first to the middle of the last: thin fog has a little less than the way says.
float fog_height_curve(float x) {
    x = clamp((x * 256.0 - 0.5) / 255.0, 0.0, 1.0) * 31.0;
    int i = clamp(int(x), 0, 30);
    return clamp(mix(OWN_FOG.height_curve[i >> 2][i & 3], OWN_FOG.height_curve[(i + 1) >> 2][(i + 1) & 3], x - float(i)), 0.0, 1.0);
}
// What the colours of the fog are read with: the row of the ramps for a direction (length 1), and the light of the place from there.
struct FogWay { vec3 way; float far, row; vec3 place; };
FogWay fog_way(vec3 direction, float far) {
    vec3 place = (OWN_FOG.kind.z & 3u) != 0u ? textureLod(OWN_FOG_PLACE, vec3(direction.xy, -direction.z), 0.0).rgb * 3.14159265 : vec3(0.0);   // light_scale (own_sky.h)
    return FogWay(direction * far, far, clamp((0.5 - 0.5 * direction.y) * 64.0 - 0.5, 0.0, 62.999), place);
}
// range: -start, 1 / (end - start), power. The curve is steep where the fog begins, after half a row of the game's 256: far_curve has its first row there and the
// others by the square root of the way (kFogCorner in own_part.h). With even rows near things had fog that is not there.
// saturation: of mist. As in the game it is multiplied with the extra one first: one after the other, each would stop at a pure colour.
// least: fog_saturate's for mist. The game does that to a given colour before it is light, where the 0.0001 is nothing, and to the light of the place as it is.
FOG_LIGHT fog_far_layer(FOG_LIGHT c, vec3 mist, float saturation, float least, float far, vec3 range) {
    const float kCorner = 0.5 / 256.0;
    float way = pow(clamp((far + range.x) * range.y, 0.0, 1.0), range.z), x = min(sqrt(max(way - kCorner, 0.0) / (1.0 - kCorner)) * 63.0, 62.999);
    int i = clamp(int(x), 0, 62);                                          // whatever the numbers were
    vec3 share = clamp(mix(OWN_FOG.far_curve[i].rgb, OWN_FOG.far_curve[i + 1].rgb, x - float(i)), 0.0, 1.0);
    return fog_under(c, fog_saturate(mist, saturation * (1.0 + share.y * OWN_FOG.far_look.x), least) * exp2(share.z * OWN_FOG.far_look.y), share.x, OWN_FOG.far_look.zw, OWN_FOG.shown.z);
}
FOG_LIGHT fog_by_distance_of(FOG_LIGHT c, FogWay w, float level) {
    if (OWN_FOG.away.w == 0.0) return c;
    int j = clamp(int(w.row), 0, 62);
    bool of_place = (OWN_FOG.kind.z & 1u) != 0u;
    vec3 mist = of_place ? w.place : mix(OWN_FOG.far_ramp[j].rgb, OWN_FOG.far_ramp[j + 1].rgb, w.row - float(j)) * fog_level(4u);
    return fog_far_layer(c, mist * level, OWN_FOG.shown.y, of_place ? OWN_FOG.shown.z : kFogLeast, length(OWN_FOG.eye.xyz + w.way - OWN_FOG.far_origin.xyz), OWN_FOG.away.xyz);
}
FOG_LIGHT fog_by_distance(FOG_LIGHT c, FogWay w) { return fog_by_distance_of(c, w, 1.0); }
// The same with the box, in which its own fog takes the place of the other.
FOG_LIGHT fog_by_distance_in_box(FOG_LIGHT c, FogWay w) {
    FOG_LIGHT other = fog_by_distance(c, w);
    if (OWN_FOG.box_middle.w == 0.0 || OWN_FOG.away.w == 0.0) return other;
    vec3 inside = 1.0 - clamp((abs(OWN_FOG.eye.xyz + w.way - OWN_FOG.box_middle.xyz) - OWN_FOG.box_half.xyz) * OWN_FOG.box_slope.xyz, 0.0, 1.0);
    float share = inside.x * inside.y * inside.z;
    if (share <= 0.0) return other;
    return mix(other, fog_far_layer(c, OWN_FOG.box_color.rgb * fog_level(16u), 1.0, kFogLeast, w.far, vec3(OWN_FOG.box_half.w, OWN_FOG.box_slope.w, OWN_FOG.box_color.w)), share);
}
FOG_LIGHT fog_by_height(FOG_LIGHT c, FogWay w) {
    if (OWN_FOG.kind.x == 0u) return c;
    int j = clamp(int(w.row), 0, 62);
    float near = 1.0 - clamp((w.far + OWN_FOG.height_far.x) * OWN_FOG.height_far.y, 0.0, 1.0), by_distance = 1.0 - near * near, extra = fog_height_curve(by_distance);
    float deep = pow(clamp((OWN_FOG.height.x - (OWN_FOG.eye.y + w.way.y)) * OWN_FOG.height.y, 0.0, 1.0), OWN_FOG.height.z);
    bool of_place = (OWN_FOG.kind.z & 2u) != 0u;
    vec3 mist = of_place ? w.place : mix(OWN_FOG.height_ramp[j].rgb, OWN_FOG.height_ramp[j + 1].rgb, w.row - float(j)) * fog_level(8u);
    mist = fog_saturate(mist, OWN_FOG.height_look.z * (1.0 + extra * OWN_FOG.height_far.z), of_place ? OWN_FOG.shown.z : kFogLeast) * exp2(extra * OWN_FOG.height_far.w);
    return fog_under(c, mist, min(by_distance * fog_height_curve(deep), OWN_FOG.height.w), OWN_FOG.height_look.xy, kFogLeast);   // the game lays it over the exposed picture: its 0.0001 can not be seen there
}
#ifndef OWN_FOG_KEPT
// c: the light of something, as the scene has it, before the exposure. way: from the camera to it, in metres. The same comes back with the fog between them.
vec3 fogged_between(vec3 c, vec3 way, bool box) {
    if (OWN_FOG.away.w == 0.0 && OWN_FOG.kind.x == 0u) return c;
    float far = length(way);
    if (!(far > 1e-4) || isinf(far)) return c;
    FogWay w = fog_way(way / far, far);
    return fog_by_height(box ? fog_by_distance_in_box(c, w) : fog_by_distance(c, w), w);
}
// One of the two alone, for what is drawn between them.
vec3 fogged_far_at(vec3 c, vec3 way) {
    float far = length(way);
    if (!(far > 1e-4) || isinf(far)) return c;
    return fog_by_distance(c, fog_way(way / far, far));
}
// The far one over people's see-through cloth. In the game it has the sky's colours times a level of the place there: black where that has no sky.
vec3 fogged_cloth_at(vec3 c, vec3 way) {
    float far = length(way);
    if (!(far > 1e-4) || isinf(far)) return c;
    return fog_by_distance_of(c, fog_way(way / far, far), OWN_FOG.far_origin.w);
}
vec3 fogged_low_at(vec3 c, vec3 way) {
    float far = length(way);
    if (!(far > 1e-4) || isinf(far)) return c;
    return fog_by_height(c, fog_way(way / far, far));
}
// As the solid things of the picture have it.
vec3 fogged_at(vec3 c, vec3 way) { return fogged_between(c, way, true); }
// As the game's own programs give it to lit particles, which know both fogs but not the box.
vec3 fogged_lit_at(vec3 c, vec3 way) { return fogged_between(c, way, false); }
#endif
#endif
