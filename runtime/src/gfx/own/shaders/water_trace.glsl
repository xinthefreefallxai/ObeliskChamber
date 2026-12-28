// SPDX-License-Identifier: GPL-3.0-or-later
// Only fragments of the water layer run the ray search. The ordinary water shader supplies its own miss colour.
layout(set = 3, binding = 8) uniform sampler2D earlier_water;
layout(set = 3, binding = 10) uniform sampler2D earlier_depth;
layout(std430, set = 3, binding = 9) readonly buffer Rays {
    vec4 middle, right, up;
    vec4 size;             // last UV of the visible area, visible fraction of the target
    vec4 shape;            // limit, comparison bias, weight of the flat normal, attenuation power
    vec4 history;          // minimum retained share, speed reaching it, brightness, valid history
    vec4 shift;            // previous jitter in texture coordinates, reflection pixels per unit UV
    uvec4 steps;           // march, refine, fill gaps, correct normals below the surface
    uvec4 search;          // advanced intersection, random step
} rays;

vec2 ray_uv(vec4 clip) {
    return 0.5 + 0.5 * vec2(1, frame.jitter.w) * clip.xy / clip.w;
}
bool in_frame(vec2 uv) {
    return all(greaterThanEqual(uv, vec2(0))) && all(lessThanEqual(uv, rays.size.zw));
}

// March in the unshifted picture. Only texture lookups see the offset used to draw that picture.
// The third coordinate is reciprocal clip W, linear here just like the projected depth.
vec2 water_shift() { return frame.jitter.xy * vec2(0.5, 0.5 * frame.jitter.w); }
bool same_pixel(vec2 a, vec2 b) {
    return all(equal(floor(a * rays.shift.zw), floor(b * rays.shift.zw)));
}
// Binding 5 holds motion in the ray pass. It is measured between unjittered pictures.
vec2 moved(vec2 uv) {
    vec2 at = clamp(uv + water_shift(), 0.5 * frame.screen.zw, rays.size.xy);
    return uv + textureLod(people, at, 0.0).xy + rays.shift.xy;
}
// The inverse of the camera's projected depth at 1-d.
float compare_depth(float d) { return clear.depth.x / max(1.0 - d - clear.depth.y, 1e-9); }
vec2 visible_uv(vec2 uv) { return clamp(uv, 0.5 * frame.screen.zw, rays.size.xy); }
float solid_depth(vec3 q) {
    return textureLod(behind_depth, visible_uv(q.xy + water_shift()), 0.0).x;
}
float gap(vec3 q, float depth) {
    if (rays.history.w != 0.0) {
        float prior = textureLod(earlier_depth, visible_uv(moved(q.xy)), 0.0).x;
        if (abs(compare_depth(depth) - compare_depth(prior)) > 0.0005) depth = prior;
    }
    return depth - (clear.depth.x * q.z + clear.depth.y);
}

// A sign change at a silhouette alone would stretch posts across the whole pond. A hit needs
// a sample inside the surface's depth interval, even when the search starts from a crossing.
bool intersection(vec3 start, vec3 step_along, out vec3 hit) {
    float bias = 0.01 * rays.shape.y;
    vec3 previous = start, left = start, right = start;
    float nearest = 1e30;
    bool front = true, found = false, crossing = false;
    for (uint i = 1; i <= rays.steps.x; ++i) {
        float offset = 0.0;
        if (rays.search.y != 0u) {
            vec2 xy = (previous.xy * 2.0 - 1.0) * vec2(1, frame.jitter.w) + clear.time.x;
            offset = fract(sin(dot(xy, vec2(6.4949, -39.1165)) + 45.6114) * 43758.547) - 0.5;
        }
        vec3 p = start + (float(i) + offset) * step_along;
        if (!in_frame(p.xy) || p.z <= 0.0) break;
        if (same_pixel(p.xy, previous.xy)) continue;
        // A crossing belongs to the current scene. A contact contradicted by the old
        // picture leaves both ends of the search where they were.
        float depth = solid_depth(p);
        float diff = depth - (clear.depth.x * p.z + clear.depth.y);
        if (diff > 0.0 && diff < bias && !same_pixel(p.xy, start.xy)) {
            float prior = gap(p, depth);
            if (!(prior > 0.0 && prior < bias)) continue;
            left = previous;
            right = p;
            found = true;
            break;
        }
        if (front && diff >= bias && diff < nearest) {
            left = previous;
            right = p;
            nearest = diff;
            crossing = true;
        }
        front = diff <= 0.0;
        previous = p;
    }
    if (!found && (!crossing || rays.search.x == 0u)) return false;
    bool proved = found;
    hit = right;
    for (uint j = 0; j < rays.steps.y; ++j) {
        vec3 middle = (left + right) * 0.5;
        if (same_pixel(middle.xy, start.xy)) {
            right = hit = middle;
            continue;
        }
        float diff = gap(middle, solid_depth(middle));
        bool touches = diff > 0.0 && diff < bias;
        if (!found && touches && diff < nearest) proved = true;
        if (found ? touches : diff > 0.0) right = hit = middle;
        else left = middle;
    }
    return proved;
}

vec4 trace_water(vec3 origin, vec3 normal, vec3 direction, vec2 uv) {
    vec4 a = to_clip(origin);
    vec4 b = to_clip(origin + direction * rays.shape.x);
    if (b.w <= 0.0 || a.w <= 0.0 || a.z <= 0.0) return vec4(0);
    vec3 start = vec3(uv, 1.0 / a.w);
    vec3 end = vec3(ray_uv(b) - water_shift(), 1.0 / b.w);
    if (same_pixel(start.xy, end.xy)) return vec4(0);
    vec3 line = end - start;
    if (rays.steps.z != 0u && abs(2.0 * uv.x - 1.0) > 0.25) {
        float side = smoothstep(0.25, 1.0, abs(2.0 * uv.x - 1.0));
        float m = min(side, 1.0 - side);
        float bend = 2.0 * m * m;
        if (side >= 0.5) bend = 1.0 - bend;
        float projected = length(line.xy);
        line.x *= 1.0 - bend * smoothstep(0.9, 1.0, normal.y);
        if (dot(line.xy, line.xy) <= 0.0) return vec4(0);
        line.xy = normalize(line.xy) * projected;
    }
    vec3 sample_point;
    if (!intersection(start, line / float(rays.steps.x), sample_point)) return vec4(0);
    vec2 delta = (sample_point.xy - uv) * vec2(2.0, 2.0 * frame.jitter.w);
    vec3 hit = frame.eye.xyz + ((origin - frame.eye.xyz) / a.w + rays.right.xyz * delta.x + rays.up.xyz * delta.y) / sample_point.z;
    // The solid picture and its depth were copied together, before water wrote either one.
    vec2 colour_uv = clamp(sample_point.xy + water_shift(), 0.5 * frame.screen.zw, rays.size.xy);
    vec2 border = clamp(abs(2.0 * sample_point.xy - 1.0) * (5.0 / 1.16) - 4.0, 0.0, 1.0);
    float fade = pow(max(1.0 - distance(hit, origin) / rays.shape.x, 0.0), rays.shape.w) * max(1.0 - dot(border, border), 0.0);
    if (rays.history.w != 0.0) {
        vec2 old = visible_uv(moved(sample_point.xy));
        // The forward capture already has its own distance fog and has had its exposure removed.
        return vec4(clean(textureLod(behind_color, old, 0.0).rgb * rays.history.z), fade);
    }
    vec3 colour = textureLod(behind_color, colour_uv, 0.0).rgb / max(lighting.scale.x, 1e-8);
    if (push.fog != 0u) {
        // The shore already has distance fog when it is reflected. Height fog comes later.
        float surface = behind_reach(colour_uv);
        vec3 delta_eye = (hit - frame.eye.xyz) * (sample_point.z * surface);
        float far = length(delta_eye);
        if (far > 1e-4) colour = fog_by_distance_in_box(colour, fog_way(delta_eye / far, far));
    }
    colour *= rays.history.z;
    return vec4(clean(colour), fade);
}

vec4 reflect_water(vec3 world, vec3 wave, vec3 flat_normal, vec3 to_eye) {
    if (rays.steps.w != 0u && dot(reflect(-to_eye, wave), flat_normal) < 0.0) {
        wave = 2.0 * dot(flat_normal, wave) * flat_normal - wave;
    }
    vec3 n = unit(mix(wave, flat_normal, rays.shape.z));
    vec2 uv = ray_uv(to_clip(world)) - water_shift();
    if (!in_frame(uv)) return vec4(0);
    vec4 result = trace_water(world, n, reflect(-to_eye, n), uv);
    if (result.a <= 0.0 || rays.history.w == 0.0) return result;
    // Water that was outside the last picture takes that one's edge, as in the game. Its lone rays would stand out as bright specks else.
    vec2 old = moved(uv);
    float motion = length(uv - (old - rays.shift.xy));
    float weight = mix(0.8, rays.history.x, min(motion / max(rays.history.y, 1e-8), 1.0));
    vec4 last = textureLod(earlier_water, old / rays.size.zw, 0.0);
    // Retain colour only. The current hit alone decides how much of each cube is replaced.
    result.rgb = mix(result.rgb, clean(last.rgb), weight);
    return result;
}
