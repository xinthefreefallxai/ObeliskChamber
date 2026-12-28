// What the shaders share that make the light cubes ([gfx] own_light_cubes). The faces are +x, -x, +y, -y, the world's -z and its +z.
vec3 cube_way(ivec3 texel, float edge) {   // the world's direction through a texel's middle, not normalised
    vec2 p = (vec2(texel.xy) + 0.5) * 2.0 / edge - 1.0;
    switch (texel.z) {
    case 0: return vec3(1.0, -p.y, p.x);
    case 1: return vec3(-1.0, -p.y, -p.x);
    case 2: return vec3(p.x, 1.0, -p.y);
    case 3: return vec3(p.x, -1.0, p.y);
    case 4: return vec3(p.x, -p.y, -1.0);
    }
    return vec3(-p.x, -p.y, 1.0);
}
vec3 cube_read(vec3 way) { return vec3(way.xy, -way.z); }   // how every cube is looked up

// The game's cubes have small floats: 6 bits after the point for red and green, 5 for blue. What is beyond is cut off, not rounded. Our cubes have more, as not
// every card can write the small ones, so it is cut off here: the filters add up many texels, and it would show as a little more light.
vec3 small_floats(vec3 v) {
    v = clamp(v, vec3(0.0), vec3(65024.0, 65024.0, 64512.0));
    vec3 usual = uintBitsToFloat(floatBitsToUint(v) & uvec3(0xfffe0000u, 0xfffe0000u, 0xfffc0000u)), steps = vec3(1048576.0, 1048576.0, 524288.0);
    return mix(usual, floor(v * steps) / steps, lessThan(v, vec3(6.103515625e-5)));
}

// More or less colourful with the same brightest channel, but never so that one falls below 0.
vec3 colourful(vec3 c, float by) {
    float top = max(c.r, max(c.g, c.b)), low = min(c.r, min(c.g, c.b));
    return top - (top - c) * min(by, (top + 1e-4) / max(top - low, 1e-30));
}
