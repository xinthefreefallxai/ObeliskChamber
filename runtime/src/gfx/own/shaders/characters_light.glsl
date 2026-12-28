// Character ramps separate the visibility of the place from a shadow on
// the figure itself. One picks a row, the other shifts along that row.
struct FigureLight {
    vec3 direction;
    vec3 color;
    float visibility;     // lit share used to select the row of the ramp
    float raw;            // unmodified visibility from the place
    float fine;           // shadow cast by the figure itself
};
bool figure_settings() { return figure.shade.w > 0.0; }
// CharacterColors::special. The first and the third are lit like anybody and have a glow of their own at their edges. The second is made of
// light: its own key light, the same at any hour, nothing from around, and no exposure (kMadeOfLight).
uint special_kind() { return kCommon ? 0u : uint(extras[extra_index()].tattoo.w); }
bool made_of_light() { return special_kind() == 2u; }
const vec3 kMadeOfLight = vec3(3.2, 6.4, 16.0);
// The line round it has the light that follows the camera, like any other.
float follower_mode() { return made_of_light() && !is_line() ? 0.0 : figure.actor.w; }
vec3 saturation(vec3 c, float amount) {
    return mix(vec3(dot(c, vec3(0.33334, 0.33333, 0.33333))), c, amount);
}
FigureLight figure_light(vec3 normal) {
    float fine = is_line() ? 1.0 : own_self_visibility(v_world, v_person);   // the line round a figure does not look at it
    // On a figure made of light fall neither the place's shadows nor its clouds, only what it throws on itself. They only help to choose where its
    // light comes from, which is the same as for anybody. Its outline is a scene colour, and those hold pi.
    bool own_light = made_of_light();
    vec3 light_color = vec3(is_line() ? 3.14159265 : 1.0);
    bool chosen = figure_settings() && figure.key_color.w > 0.0 && figure.key.w < 1.0 && character_scene.y < 1.0;
    // The line round a figure knows no clouds: half in the shade of one it would take its colour from a row of the ramp between light and dark.
    float visibility = !own_light || chosen ? min(character_shadow(normal), is_line() ? 1.0 : character_cloud()) : 1.0;
    if (!figure_settings())
        return FigureLight(lighting.sun_direction.xyz, own_light ? light_color : lighting.sun_color.rgb, visibility, visibility, fine);
    float sun = character_scene.y;
    float forced = figure.key.w;
    float share = figure.key_color.w > 0.0 ? mix((1.0 - sun) * (1.0 - visibility * figure.offset.w), 1.0, forced) : 0.0;
    // Where a scene asks for it skin and cloth take the sun where it really stands. Faces, hair, eyes, brows and all outlines never do.
    bool body = (kind_of() == kSkin || kind_of() == kCloth) && !is_line();
    vec3 ray = figure.main_light.w > 0.0 && body ? lighting.sun_direction.xyz : figure.main_light.xyz;
    if (own_light) return FigureLight(mix(ray, figure.key.xyz, share), light_color, 1.0, 1.0, fine);
    // The sun's weight dims it on all but a face itself.
    bool face = kind_of() == kFace && !is_line();
    vec3 main_color = lighting.sun_color.rgb * (figure.scales.x * (face ? 1.0 : figure.offset.w));
    vec3 alternate = figure.key_color.rgb;
    if (figure.key_color.w == 1.0) alternate *= main_color;
    vec3 color = saturation(mix(main_color, alternate, share), figure.scales.y);
    float lit = mix(visibility, mix(1.0, visibility, sun * forced), share);
    return FigureLight(mix(ray, figure.key.xyz, share), color, lit, visibility, fine);
}

// Dome irradiance already includes pi in the lighting set. It illuminates
// the base without passing through a ramp or the character's GI controls.
// The saturated probe response alone contributes to the sky rim and sheen.
vec3 figure_ambient(vec3 incident, vec3 dome, out vec3 bounce) {
    if (!figure_settings()) { bounce = incident; return incident; }
    if (lighting.sun_color.w > 0.0) {
        // The diffuse cubes are combined and desaturated in logarithms.
        vec3 levels = log2(max((incident - dome) / lighting.sun_color.w, vec3(0.001)));
        bounce = (lighting.sun_color.w * figure.scales.w) * exp2(saturation(levels, figure.scales.z));
    } else bounce = vec3(0.0);
    return dome + bounce;
}

// The darkest part of each channel approaches a colour chosen for the
// place. Above its threshold the artist's ramp is left unchanged.
vec3 shaded_response(vec3 response, float visibility, bool actor, float dark) {
    vec3 base = response * mix(dark, 1.0, visibility);
    if (!actor && figure.shade.z == 0.0) return base;
    float t = clamp((distance(frame.eye.xyz, v_world) - figure.travel.x) * figure.travel.y, 0.0, 1.0);
    vec4 shade = mix(figure.near_color, figure.far_color, pow(t, figure.travel.z));
    vec3 area = clamp(response / max(figure.shade.x, 0.01), 0.0, 1.0);
    vec3 low = mix(shade.rgb * shade.w, base, area * (1.0 - figure.shade.y));
    return mix(low, base, clamp(base / max(figure.shade.x, 0.01), 0.0, 1.0));
}
vec3 shaded_response(vec3 response, float visibility, bool actor) {
    return shaded_response(response, visibility, actor, character_scene.x * character_scene.y);
}

// Neither the mirror cubes nor the figure's diffuse fallback include sky.
vec3 figure_reflection(vec3 incident, vec3 spec, float rough, float nv, bool eye) {
    if (!figure_settings()) return spec * incident;
    if (lighting.sun_color.w <= 0.0) return vec3(0.0);
    vec3 energy;
    vec3 share = eye ? vec3(0.02) : mirrored_share(spec, rough, clamp(nv, 1e-5, 1.0), energy);
    return saturation(incident, figure.scales.z) * share * figure.scales.w;
}

vec3 actor_direction(vec3 view) {
    // The small tilt of the up vector matches the view-aligned light
    // basis and avoids an undefined right axis when looking straight down.
    vec3 right = cross(view, vec3(0.0, 1.0, 0.0001));
    right *= inversesqrt(max(dot(right, right), 1e-20));
    vec3 up = cross(right, view);
    return normalize(view + right * figure.offset.x + up * figure.offset.y);
}

// A missing ramp has no artist-defined response. Use a wrapped cosine
// for the lit row and keep the figure shadow's horizontal shift.
vec3 plain_follower(vec3 n, vec3 view, float fine, bool cloth) {
    float mode = follower_mode();
    if (mode != 3.0 && (cloth || mode != 4.0)) return vec3(0.0);
    float h = 0.5 + 0.5 * dot(n, actor_direction(view));
    return figure.actor.rgb * clamp(h + fine - 1.0, 0.0, 1.0);
}

// The point mode travels with the camera. Mode two supplies neither a
// point nor a directional light. The view and half vector coincide here.
vec3 actor_point(vec3 paint, vec3 n, vec3 view, float occlusion, Shine shine, vec3 bounces) {
    if (follower_mode() != 1.0) return vec3(0.0);
    vec3 ray = frame.eye.xyz - v_world;
    float d2 = dot(ray, ray);
    if (d2 >= 100.0) return vec3(0.0);
    float q = d2 * 0.01;
    float window = 1.0 - q * q;
    float cosine = dot(n, view);
    float t = clamp((cosine - figure.lamps.y) / max(figure.lamps.z, 1e-6), 0.0, 1.0);
    float soft = mix(figure.lamps.x, 1.0, t * t * (3.0 - 2.0 * t));
    float falloff = window * window / max(d2, 0.0001);
    // It shines in what it lights like any lamp, by the roughness and the colour of the surface.
    vec3 lit = paint * soft;
    if (soft > 0.0 && bounces.x > 0.0) lit += bounces * shine_from(shine, n, view, soft);
    return figure.actor.rgb * lit * (falloff * mix(figure.lamps.x, 1.0, occlusion) / 3.14159265);
}

// Light on the upper silhouette from the sky and sun. Independent of the
// pulse that marks a unit, and in scene units before exposure.
float edge_amount(vec3 n, vec3 view, float scale, float up) {
    if (!figure_settings() || scale <= 0.0 || up <= 0.0) return 0.0;
    float seen = max(dot(view, n), 1e-5);    // one that looks away counts as the very edge, as in the game
    float width = max(0.0, figure.rim.w) * scale;
    float end = (max(0.0, figure.rim.y) + max(0.0, figure.rim.w)) * scale;
    if (seen >= end) return 0.0;
    float edge = width > 0.0 ? smoothstep(0.0, width, end - seen) : 1.0;
    return up * edge * figure.rim.x;
}

float edge_backlight(vec3 ray) {
    vec2 eye = frame.clip[3].xz;
    return clamp(dot(eye, ray.xz) * inversesqrt(max(dot(eye,eye) * dot(ray.xz,ray.xz), 1e-20)), 0.0, 1.0);
}
vec3 figure_rim(FigureLight key, vec3 n, vec3 view, vec3 ambient, float amount, float occlusion) {
    if (amount <= 0.0) return vec3(0.0);
    float facing = dot(key.direction, n);
    float shadow = min(key.raw, key.fine);
    float front = figure.rim.z;
    vec3 a = n - view * dot(n, view);
    vec3 b = key.direction - view * dot(key.direction, view);
    float along = clamp(dot(a,b) * inversesqrt(max(dot(a,a) * dot(b,b), 1e-20)), 0.0, 1.0);
    float band = (0.5 + 0.5 * along) * (0.5 + 0.5 * along);
    float back = edge_backlight(key.direction);
    float sky = mix(1.0, (1.0 - back) * mix(max(-facing, 0.0), 1.0, front), character_scene.y);
    sky *= mix(exp(-1.0), 1.0, shadow) * 8.0;
    float sun = max(facing, 0.0) * (1.0 - shadow * (1.0 - front));
    sun = mix(sun, 1.0, back) * mix(exp(-3.0) * character_scene.y, 1.0, shadow) * mix(band, 1.0, front);
    // Our target uses irradiance units. The game's sun rim, unlike diffuse, is radiance.
    return amount * (ambient * sky + key.color * (3.14159265 * sun * occlusion));
}

const vec3 working_luminance = vec3(0.2627, 0.6780, 0.0593);

// What the highlight of a lamp, or of the light at the camera, is multiplied with for the light that bounces between the bumps, see mirrored_share.
// An outline has no highlight.
vec3 lamp_bounces(vec3 spec, float rough, float nv) {
    if (is_line() || (uint(lighting.sun_direction.w) == 0u && follower_mode() != 1.0)) return vec3(0.0);
    vec3 bounces;
    mirrored_share(spec, rough, clamp(nv, 1e-5, 1.0), bounces);
    return bounces;
}

vec3 figure_lamps(vec3 paint, vec3 normal, vec3 bent, vec3 view, float edge, float occlusion, Shine shine, vec3 bounces) {
    if (!figure_settings())
        return figure_lamps(v_world, normal, bent, paint, view, vec3(0, 0, 1), vec3(0, 0, 1), shine, bounces);
    vec3 rim = vec3(edge * occlusion, figure.rim.z, occlusion);
    vec3 lamps = figure_lamps(v_world, normal, bent, paint, view, figure.lamps.xyz, rim, shine, bounces);
    // Limit only the lamp sum. A limit of zero stops means one exposed unit.
    float relative = dot(working_luminance, lamps) * exposure * people_factor() * exp2(-figure.lamps.w);
    // Already saturated in float at 20. Avoid overflow on sinh/cosh implementations.
    return relative > 0.0 ? lamps * (tanh(min(relative, 20.0)) / relative) : lamps;
}

// The highlight of the sun and of the following light on woven cloth. On rough cloth it is a band across the threads: half of the way between eye and
// light is laid nine tenths across them. threads: that share of their direction, 0 without one. Named people's metal has a hard rim to its shine: under
// a limit for each channel there is none. The cloth of a crowd has a second, narrow highlight on its metal instead, and shows the stronger one.
// To be multiplied with the light and the cosine, in units of shine_from.
float thread_lobe(float a, float toward, float seen, float cosine) {
    float a2 = a * a, d = toward * toward * (a2 - 1.0) + 1.0;
    float both = cosine * sqrt(seen * seen * (1.0 - a2) + a2) + seen * sqrt(cosine * cosine * (1.0 - a2) + a2);
    return a2 / (3.14159265 * d * d) * 0.5 / max(both, 1e-6);
}
vec3 thread_shine(vec3 n, vec3 view, vec3 ray, vec3 threads, float rough, vec3 spec, float metal, float open) {
    float cosine = clamp(dot(n, ray), 0.0, 1.0);
    if (cosine <= 0.0) return vec3(0.0);
    vec3 h = view + ray;
    h *= inversesqrt(max(dot(h, h), 1e-20));
    vec3 across = h - threads * dot(h, threads);
    across *= inversesqrt(max(dot(across, across), 1e-20));
    float a = max(rough, 0.045);
    a *= a;
    float toward = mix(clamp(dot(n, h), 0.0, 1.0), clamp(dot(n, across), 0.0, 1.0), a);
    float seen = clamp(dot(n, view), 1e-5, 1.0);
    vec3 edge = spec + (clamp(16.5 * (spec.r + spec.g + spec.b), 0.0, 1.0) - spec) * pow(1.0 - clamp(dot(ray, h), 0.0, 1.0), 5.0);
    open *= clamp(0.5 + 0.5 * dot(view, ray), 0.0, 1.0);
    vec3 wide = min(edge * thread_lobe(a, toward, seen, cosine), 16.0) * open;
    vec3 shown;
    if (extras[extra_index()].dyes[0].z > 0.0) {
        shown = max(wide, min(edge * thread_lobe(max(a - 0.5, 0.05), toward, seen, cosine), 16.0) * (0.25 * metal * open));
    } else {
        vec3 rest = 1.0 - spec;
        vec3 least = 0.25 * metal * max(rest - min(min(rest.r, rest.g), rest.b), 0.04);
        shown = mix(wide, vec3(0.0), lessThan(wide, least));
    }
    return shown * (3.14159265 * cosine);
}
// Along the mesh itself, whatever its normal picture says. The angle is the material's.
vec3 cloth_threads() {
    if (dot(v_tangent.xyz, v_tangent.xyz) <= 1e-12 || dot(v_normal, v_normal) <= 1e-12) return vec3(0.0);
    vec3 x = normalize(v_tangent.xyz), y = v_tangent.w * cross(normalize(v_normal), x);
    vec2 way = extras[extra_index()].dyes[1].xy;
    return x * way.x + y * way.y;
}

#ifndef OWN_NO_TEXTURES
vec3 tinted_ramp(vec3 response, float whole) {
    uint tint = uint(extras[extra_index()].edge.y);
    if (tint == 0u) return response;
    float bright = smoothstep(0.0, whole, dot(response, working_luminance));
    vec3 shade = textureLod(textures[nonuniformEXT(tint)], vec2(0.0), 0.0).rgb;
    return response * mix(shade, vec3(1.0), bright);
}

// A coarse world shadow picks the row. Only a shadow on the figure
// itself or occlusion painted on it can shift along the row.
vec3 painted_ramp(uint ramp, float half_sun, float visibility, float occlusion, bool skin, float fine) {
    float x = clamp(half_sun + occlusion - 1.0, 0.0, 1.0);
    float y = 1.0 - visibility;
    if (skin) y = (clamp(floor(v_colors[2].w + 0.5), 0.0, 7.0) + 0.25 + 0.5 * y) / 8.0;
    vec2 margin = 0.5 / vec2(textureSize(textures[nonuniformEXT(ramp)], 0));
    vec2 uv = clamp(vec2(x, y), margin, 1.0 - margin);
    vec3 response = textureLod(textures[nonuniformEXT(ramp)], uv, 0.0).rgb;
    occlusion = min(occlusion, fine);
    if (occlusion < 1.0) {
        uv.x = max(margin.x, x + occlusion - 1.0);
        vec3 dark = textureLod(textures[nonuniformEXT(ramp)], uv, 0.0).rgb;
        response = mix(response, dark, 0.7 + 0.3 * visibility * character_scene.y);
    }
    // The separate face ramp has no atlas rows but shares the skin threshold.
    return tinted_ramp(response, kind_of() == kFace || kind_of() == kSkin ? 0.7 : 0.5);
}

// A few costumes have a flat picture for their ramp (kFlatRamp in own_characters.cpp): one slice for light and shade alike, from the table of all pictures.
const uint kFlatRamp = 0x80000000u;
vec3 costume_margin(uint id) {
    return 0.5 / vec3((id & kFlatRamp) != 0u ? ivec3(textureSize(textures[nonuniformEXT(id & ~kFlatRamp)], 0), 1) : textureSize(costume_ramps[nonuniformEXT(id)], 0));
}
vec3 costume_color(uint id, vec3 uv) {
    if ((id & kFlatRamp) != 0u) return textureLod(textures[nonuniformEXT(id & ~kFlatRamp)], uv.xy, 0.0).rgb;
    return textureLod(costume_ramps[nonuniformEXT(id)], uv, 0.0).rgb;
}
vec3 costume_ramp(uint id, float half_sun, float visibility, vec3 control, float fine) {
    vec3 margin = costume_margin(id);
    float x = clamp(half_sun + control.b - 1.0, 0.0, 1.0);
    vec3 uv = clamp(vec3(x, control.r, 1.0 - visibility), margin, 1.0 - margin);
    vec3 response = costume_color(id, uv);
    control.b = min(control.b, fine);
    if (control.b < 1.0) {
        uv.x = max(margin.x, x + control.b - 1.0);
        vec3 dark = costume_color(id, uv);
        response = mix(response, dark, 0.7 + 0.3 * visibility * character_scene.y);
    }
    return tinted_ramp(response, 0.5) * min(1.0, 0.25 + 0.875 * half_sun * half_sun);
}
#endif
