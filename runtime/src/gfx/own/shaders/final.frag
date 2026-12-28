#version 450
#extension GL_GOOGLE_include_directive : require
#include "fog.glsl"
// The linear scene becomes the picture that is shown: exposure, bloom, tone curve, and the encoding the present pass expects.
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
layout(set = 0, binding = 0) uniform sampler2D u_scene;   // linear, in the primaries the light is reckoned in
layout(set = 0, binding = 1) uniform sampler2D u_game;    // the game's own picture, for the split view. It is encoded already
layout(set = 0, binding = 2) uniform sampler2D u_bloom;
layout(std430, set = 0, binding = 4) readonly buffer Exposure { float exposure; } measured;
layout(set = 0, binding = 5) uniform sampler2D u_depth;   // the scene again when there is no fog
layout(set = 0, binding = 6) uniform sampler2D u_rim[4];  // the smooth sky where nothing solid is, softened in four sizes; a: how much of the place it covers
layout(set = 0, binding = 7) uniform samplerCube u_place;  // the light from all around in the middle of the place, in the space the picture is made in. Bound when air.kind.z != 0
layout(set = 0, binding = 10) uniform sampler2D u_cracks;  // both bound with mode.w & 4
layout(set = 0, binding = 11) uniform sampler2D u_canvas;  // xy: its slope
layout(set = 0, binding = 13) uniform sampler2D u_rim_marks;   // 1: on openings that shine themselves, which get none of u_rim
layout(set = 0, binding = 12) uniform sampler2D u_ground;  // the depth without water, bound when air.kind.w != 0
layout(set = 0, binding = 9) uniform sampler3D u_grid;     // bound when contrast.w != 0
layout(set = 0, binding = 14) uniform sampler2D u_people;  // Context::surface_image, bound when contrast.w is 2
#define OWN_FOG_KEPT
#define OWN_FOG u.air
#define OWN_FOG_PLACE u_place
#define FINAL_NUMBERS 3
#include "final_numbers.glsl"
#define OWN_GRID
#define OWN_GRID_PEOPLE
#include "final_contrast.glsl"
#include "final_border.glsl"
layout(constant_id = 0) const bool kLaidOver = false;     // only the fog, as what is blended onto the scene: its light, and in alpha what it leaves of the scene's
// The last step of a scene without the looks that few scenes have, and with its fog, hot air and local contrast laid on before: their code makes every point
// dearer, also where the numbers ask for none of them. Final::record chooses.
layout(constant_id = 3) const bool kPlain = false;
layout(push_constant) uniform Push { uint show_game; } pc;   // 2: only the fog and the local contrast, on the linear scene (Final::fogged). 3: only u_rim (Final::openings).
                                                             // 4: only hot air, on the linear scene (Final::bent)

const mat3 kTo2020 = mat3(0.6274039, 0.0690973, 0.0163914, 0.3292830, 0.9195404, 0.0880133, 0.0433131, 0.0113623, 0.8955953);
const mat3 kTo709 = mat3(1.6604910, -0.1245505, -0.0181508, -0.5876411, 1.1328999, -0.1005789, -0.0728499, -0.0083494, 1.1187297);

// The curve of Hajime Uchimura's talk "HDR theory and practice" (CEDEC 2017): a power for the dark part, a straight middle and a shoulder
// that nears `top`.
vec3 curve(vec3 x) {
    float a = u.curve.x, m = u.curve.y, c = u.curve.w, top = u.range.x;
    float len = (top - m) * u.curve.z / a, join = m + len, left = max(top - (m + a * len), 1e-4);
    // Each branch gets only numbers from its own part. Outside of it, it can become so large that mix leaves nothing of the other one, or infinite.
    vec3 dark = m * pow(clamp(x, 1e-9, m) / m, vec3(c)), middle = m + a * (min(x, join) - m), high = top - left * exp(-a / left * (max(x, join) - join));
    vec3 w = smoothstep(0.0, m, x);
    return mix(mix(dark, middle, w), high, step(join, x));
}
// One value for each corner of the noise's cells.
float corner(ivec2 cell) {
    uint h = uint(cell.x) * 2654435769u + uint(cell.y) * 1597334677u;
    h = (h ^ h >> 15) * 2246822519u;
    h = (h ^ h >> 13) * 3266489917u;
    return float((h ^ h >> 16) >> 8) / 16777215.0;
}
// Hot air: where the picture is read for this pixel. The shift is the same both ways, none at the left and right border, and none nearer than its start.
vec2 shivered(vec2 uv) {
    float depth = texelFetch(u_depth, ivec2(gl_FragCoord.xy), 0).r, side = uv.x * 2.0 - 1.0;
    float near = smoothstep(0.0, 1.0, clamp((depth * (2.0 - depth) - u.haze_far.y) / max(u.haze_far.x - u.haze_far.y, 1e-12), 0.0, 1.0));
    if (near >= 1.0) return uv;
    vec2 at = vec2(uv.x, u.ray_up.w != 0.0 ? uv.y : 1.0 - uv.y) * u.haze.yz + vec2(0.0, u.haze.x), low = floor(at), part = at - low;
    part = part * part * (3.0 - 2.0 * part);
    ivec2 cell = ivec2(low);
    float noise = mix(mix(corner(cell), corner(cell + ivec2(1, 0)), part.x), mix(corner(cell + ivec2(0, 1)), corner(cell + ivec2(1, 1)), part.x), part.y);
    float way = (noise * 2.0 - 1.0) * u.haze.w * (1.0 - side * side) * (1.0 - near);
    // One point, not between points, as in the game: its colour goes with its own depth. Else a far edge gets a rim, with half the light of a bright sky and
    // the thin fog of the tower before it.
    vec2 size = vec2(textureSize(u_depth, 0));
    ivec2 to = ivec2(clamp(uv + vec2(way, u.ray_up.w != 0.0 ? way : -way), vec2(0.0), u.haze_far.zw) * size);
    return texelFetch(u_depth, to, 0).r > u.haze_far.x ? uv : (vec2(to) + 0.5) / size;
}
float exposure() { return u.range.z * (u.mode.z != 0u ? measured.exposure : 1.0); }
// The place of the local contrast: over the fog by distance and what is see-through in the world, under all that is drawn after that.
vec3 pressed(vec3 c, vec2 uv) { return u.contrast.w != 0.0 ? c * contrast_factor(c, uv, exposure(), u.contrast, u.contrast_cells.xy) : c; }
vec4 pressed(vec4 c, vec2 uv) { return kLaidOver ? c : vec4(pressed(c.rgb, uv), c.a); }
vec4 fogged(vec4 c, vec2 uv) {
    float depth = texelFetch(u_depth, ivec2(uv * vec2(textureSize(u_depth, 0))), 0).r;
    float low = u.air.kind.w == 0u ? depth : texelFetch(u_ground, ivec2(uv * vec2(textureSize(u_ground, 0))), 0).r;   // where the fog by height ends
    bool is_sky = depth <= 0.0;
    vec3 ray;
    float size;
    if ((is_sky && u.air.kind.y == 0u) || !final_ray(uv, ray, size)) return pressed(c, uv);
    float far = final_far(size, depth);                      // fog by height hides the sky up to there
    FogWay w = fog_way(ray, far);
    bool alone = kLaidOver && pc.show_game == 3u;
    if (!is_sky && !alone) c = fog_by_distance_in_box(c, w);
    c = pressed(c, uv);
    float open = u.rim.x > 0.0 && u.rim.w <= 0.0 ? textureLod(u_rim_marks, uv, 0.0).r : 0.0;   // what an opening shows gets none of the light that comes through it
    if (u.rim.x > 0.0 && !is_sky && open < 1.0) {
        float share = clamp((far / size + u.rim.y) * u.rim.z, 0.0, 1.0) * u.rim.x;
        if (share > 0.0) {
            vec4 light = vec4(0.0);
            for (int i = 0; i < 4; ++i) if (u.rim_weights[i] != 0.0) light += textureLod(u_rim[i], uv, 0.0) * u.rim_weights[i];
            c = mix(c, c * clamp(1.0 - light.a, 0.0, 1.0) + vec4(light.rgb * abs(u.rim.w), 0.0), min(share, 1.0) * (1.0 - open));
        }
    }
    if (low <= 0.0 && u.air.kind.y == 0u) return c;
    if (low != depth) w = fog_way(ray, final_far(size, low));
    if (alone) {                                             // the picture under it has this fog already: the light gets its share of it, and what the light covers takes its own along
        vec4 mist = u.air.kind.x != 0u ? fog_by_height(vec4(0.0, 0.0, 0.0, 1.0), w) : vec4(0.0, 0.0, 0.0, 1.0);
        return vec4(c.rgb * mist.a + mist.rgb * (1.0 - c.a), c.a);
    }
    return fog_by_height(c, w);
}
// The picture's edges sink into a colour, and another colour flows in from one side.
vec3 washed(vec3 c) {
    vec2 at = vec2(v_uv.x, u.wash_turn.w != 0.0 ? 1.0 - v_uv.y : v_uv.y);
    if (u.wash_turn.z > 0.0) {
        float far = length((u.edges_shape.xy - at) * vec2(u.edges.w, 1.0)) * 0.707;
        c *= mix(u.edges.rgb, vec3(1.0), pow(clamp((far - u.edges_shape.z) * u.edges_shape.w, 0.0, 1.0), u.wash_turn.z));
    }
    if (u.wash.w > 0.0) {
        vec2 p = vec2(at.x - u.wash_shape.x, u.wash_shape.y - at.y);
        p = vec2(p.x * u.wash_turn.x - p.y * u.wash_turn.y, p.x * u.wash_turn.y + p.y * u.wash_turn.x);
        float sideways = 1.0 - acos(min(abs(p.x) / max(length(p), 1e-9), 1.0)) * 0.63661977;   // 1 there, 0 straight on
        float away = 1.0 - (1.0 - sideways * sideways) * clamp(p.y * 2.0, 0.0, 1.0);
        float reach = 1.0 - pow(clamp(1.0 - dot(p, p) * u.wash_shape.z * u.wash_shape.z, 0.0, 1.0), u.wash_shape.w);
        c += u.wash.rgb * (u.wash.w * reach * (1.0 - away * away));
    }
    return c;
}
// Turns the hue on the colour circle of HSV. The strongest and the weakest channel keep their values, whichever they become.
vec3 turn_hue(vec3 c, float by) {
    float top = max(c.r, max(c.g, c.b)), low = min(c.r, min(c.g, c.b)), span = top - low;
    if (!(span > 0.0)) return c;
    float hue = top == c.r ? (c.g - c.b) / span : top == c.g ? 2.0 + (c.b - c.r) / span : 4.0 + (c.r - c.g) / span;
    return low + span * clamp(abs(fract(hue / 6.0 - by + vec3(0.0, 2.0, 1.0) / 3.0) * 6.0 - 3.0) - 1.0, 0.0, 1.0);
}
vec3 grade(vec3 c) {
    c = vec3(dot(u.balance[0].rgb, c), dot(u.balance[1].rgb, c), dot(u.balance[2].rgb, c));
    float y = dot(c, u.grey.rgb);
    float dark = 1.0 - smoothstep(u.bands.x, u.bands.y, y), light = smoothstep(u.bands.z, u.bands.w, y);
    c *= u.shadows.rgb * dark + u.midtones.rgb * (1.0 - dark - light) + u.highlights.rgb * light;
    c = max(c, 0.0) * u.filter_color.rgb;
    if (u.filter_color.w != 0.0) c = turn_hue(c, u.filter_color.w);
    return max(mix(vec3(dot(c, u.grey.rgb)), c, u.grey.w), 0.0);
}
// Its own brightness with one colour (as differences from it, ITU-R BT.601), then a share of a tint.
vec3 old_photo(vec3 c) {
    float y = dot(c, vec3(0.299, 0.587, 0.114));
    vec2 d = u.old_photo.xy;
    c = mix(c, y + vec3(1.402 * d.y, -0.344136 * d.x - 0.714136 * d.y, 1.772 * d.x), u.old_photo.z);
    return mix(c, c * u.old_photo_color.rgb, u.old_photo.w);
}
vec3 slope_to_normal(vec2 n) { return vec3(n, sqrt(clamp(1.0 - dot(n, n), 0.0, 1.0))); }
// The painting's pictures are read point by point, as the game does: mixed between their points, as they would be on a screen with more points than
// they have, the canvas loses a third of its relief and the picture grows lighter.
vec4 picture_point(sampler2D from, vec2 uv) {
    ivec2 size = textureSize(from, 0);
    return texelFetch(from, clamp(ivec2(floor(uv * vec2(size))), ivec2(0), size - 1), 0);
}
vec3 painted(vec3 c) {
    vec2 uv = vec2(v_uv.x, u.wash_turn.w != 0.0 ? 1.0 - v_uv.y : v_uv.y);
    uvec2 grain = uvec2(uv * u.paint.zw);
    if (corner(ivec2(grain)) < u.paint.x) {
        vec3 hue = clamp(abs(fract(corner(ivec2(grain) + ivec2(7919, 104729)) + vec3(1.0, 2.0 / 3.0, 1.0 / 3.0)) * 6.0 - 3.0) - 1.0, 0.0, 1.0);
        c = mix(c, hue * (1.0 - exp2(-7.2134752 * max(c.r, max(c.g, c.b)))), u.paint.y);
    }
    // The cracks' slope, over a square of four points, and the canvas on top of it.
    vec2 next = vec2(u.paint_relief.w * u.paint.w / u.paint.z, u.paint_relief.w);
    float a = picture_point(u_cracks, uv).r, right = picture_point(u_cracks, uv + vec2(next.x, 0.0)).r;
    float below = picture_point(u_cracks, uv + vec2(0.0, next.y)).r, both = picture_point(u_cracks, uv + next).r;
    vec3 cracks = slope_to_normal(vec2(a - right + below - both, below - a + both - right) * 0.5 * u.paint_ground.w);
    vec3 canvas = slope_to_normal(picture_point(u_canvas, uv).rg * 2.0 - 1.0);
    vec3 normal = normalize(mix(vec3(0.0, 0.0, 1.0), normalize(mix(cracks, canvas, cracks.z)), u.paint_relief.x));
    float lit = clamp(mix(dot(normal, u.paint_light.xyz), 1.0, u.paint_light.w), 0.0, 1.0) * u.paint_relief.z;
    float bare = a * u.paint_ground.w * smoothstep(0.0, 1.0, clamp((length(v_uv * 2.0 - 1.0) - u.paint_relief.y) * 5.0, 0.0, 1.0));
    return mix(c, u.paint_ground.rgb, bare) * lit;
}
vec3 srgb(vec3 c) {
    c = clamp(c, 0.0, 1.0);
    return mix(c * 12.92, 1.055 * pow(max(c, 1e-6), vec3(1.0 / 2.4)) - 0.055, step(0.0031308, c));
}
vec3 pq(vec3 nits) {   // SMPTE ST 2084
    vec3 y = pow(clamp(nits / 10000.0, 0.0, 1.0), vec3(0.1593017578125));
    return pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), vec3(78.84375));
}
void main() {
    if (kLaidOver) {
        o_color = fogged(vec4(0.0, 0.0, 0.0, 1.0), v_uv);   // hot air bends the picture after this, or there is none
        if (o_color == vec4(0.0, 0.0, 0.0, 1.0)) discard;   // before the fog's start, and the sky: nothing to write
        return;
    }
    if (!kPlain && pc.show_game == 1u) {
        o_color = vec4(textureLod(u_game, v_uv, 0.0).rgb, 1.0);
        return;
    }
    vec2 uv = !kPlain && u.haze.w != 0.0 ? shivered(v_uv) : v_uv;
    vec4 scene = textureLod(u_scene, uv, 0.0);
    vec3 c = scene.rgb;                          // the sky's can be a little below 0: outside these primaries
    c = clamp(mix(c, vec3(0.0), isnan(c)), -65000.0, 65000.0);
    if (!kPlain && pc.show_game == 4u) {
        o_color = vec4(c, scene.a);              // which light runs over the picture (running.glsl) goes with it
        return;
    }
    if (!kPlain) {
        if (u.air.away.w != 0.0 || u.air.kind.x != 0u || u.rim.x > 0.0) c = fogged(vec4(c, 1.0), uv).rgb;
        else c = pressed(c, uv);
    }
    if (!kPlain && pc.show_game == 2u) {
        o_color = vec4(c, 1.0);
        return;
    }
    c *= exposure();
    if (u.range.w > 0.0) c += textureLod(u_bloom, min(v_uv, u.light.yz), 0.0).rgb * (u.range.w * inside(v_uv, vec2(textureSize(u_bloom, 0))));
    c *= u.kept.rgb;
    c = washed(c);
    bool wide = u.light.w != 0.0;
    if (!kPlain && (u.mode.w & 1u) != 0u) c = grade(c);
    if (!kPlain && (u.mode.w & 2u) != 0u) c = old_photo(c);
    c = max(c, 0.0);
    if (!kPlain && (u.mode.w & 4u) != 0u) c = painted(c);
    if (u.mode.x != 0u) c = curve(c) * u.range.y;
    else if (u.mode.y == 1u || u.mode.y == 4u) c *= u.light.x;
    if (!kPlain && u.negative.z > 0.0) {
        vec3 dark = pow(max(c / u.negative.w, 0.0), vec3(u.negative.y));
        c = mix(c, pow(clamp(1.0 - dark, 0.0, 1.0), vec3(u.negative.x)) * u.negative.w, u.negative.z);
    }
    if (u.mode.y == 2u) {
        o_color = vec4(pq((wide ? c : kTo2020 * c) * u.light.x), 1.0);
        return;
    }
    if (u.mode.y == 4u) c = wide ? c : kTo2020 * c;   // a wide display shows what BT.709 cannot hold
    else if (wide) c = max(kTo709 * c, 0.0);
    c *= u.kept_after.rgb;
    if (u.mode.y == 0u) c = srgb(c);
    else if (u.mode.y == 3u) c = pow(clamp(c, 0.0, 1.0), vec3(1.0 / 2.2));
    else if (u.mode.y == 5u) c = sqrt(clamp(c, 0.0, 1.0));
    o_color = vec4(c, 1.0);
}
