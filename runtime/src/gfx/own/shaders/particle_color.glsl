// A particle's colour out of its textures, for fragment shaders that have the textures (material.glsl), particle_life.glsl and LOOK, the look of what is
// drawn.
vec4 picture(uint k, vec2 uv) {
    vec4 t = own_texture(LOOK.picture[k].number, uv);
    if ((LOOK.picture[k].flags & kSquare) != 0u) t.rgb *= t.rgb;
    return t;
}
vec3 color_input(uint k, vec4 t) {
    uint from = LOOK.color_input[k];
    return from == 0u ? t.rgb : from == 1u ? vec3(1.0) : from == 2u ? 1.0 - t.rgb : from == 3u ? t.aaa : 1.0 - t.aaa;
}
float alpha_input(uint k, vec4 t) {
    uint from = LOOK.alpha_input[k];
    return from == 0u ? t.a : from == 1u ? 1.0 : from == 2u ? 1.0 - t.a : from == 3u ? t.r : 1.0 - t.r;
}
vec4 joined(vec4 a, vec4 b, uint k) {
    uint color = LOOK.color_mix[k], alpha = LOOK.alpha_mix[k];
    return vec4(color == 0u ? a.rgb * b.rgb : color == 1u ? a.rgb + b.rgb : a.rgb - b.rgb, alpha == 0u ? a.a * b.a : alpha == 1u ? a.a + b.a : a.a - b.a);
}
// The textures' alpha with the particle's two.
float alpha_of(float t, float a, float b) {
    uint from = LOOK.alpha_from;
    return clamp(from == 0u ? t * a : from == 1u ? t * a * b : from == 2u ? 2.0 * (t + a - 1.0) : from == 3u ? (t - a) * b : clamp(4.0 * (t - a), 0.0, 1.0) * b, 0.0, 1.0);
}
// And its colour, of the textures' and the shape's own.
vec3 color_of(vec3 t, vec3 a, vec3 b, vec3 shape) {
    uint from = LOOK.color_from, join = LOOK.color_mix[2];
    vec3 c = from == 0u ? a : from == 1u ? a * t : from == 2u ? mix(b, a, t) : a * t + b;
    return join == 0u ? c * shape : join == 1u ? c + shape : c - shape;
}
bool passes(uint op, float a, float b) {   // as VkCompareOp
    return op == 0u ? false : op == 1u ? a < b : op == 2u ? a == b : op == 3u ? a <= b : op == 4u ? a > b : op == 5u ? a != b : op == 6u ? a >= b : true;
}

// The game turns an effect's colour one channel after the other, and each uses those that are done.
vec3 turned(vec3 c) {
    c.r = dot(frame.working[0].xyz, c);
    c.g = dot(frame.working[1].xyz, c);
    c.b = dot(frame.working[2].xyz, c);
    return c;
}
