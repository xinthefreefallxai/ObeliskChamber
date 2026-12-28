#version 450
layout(set = 0, binding = 0) uniform sampler2D mask_image;
layout(set = 0, binding = 1) uniform sampler2D scene_surface;
layout(std430, set = 0, binding = 2) readonly buffer Style {
    vec4 fill[5], line[5];
    float strength, scale;
    uint mode;
};
layout(std430, set = 0, binding = 3) readonly buffer Exposure { float exposure; };
layout(push_constant) uniform Step { uint tint; uint width; };
layout(location = 0) out vec4 result;

uint figure_at(vec2 uv, out bool visible) {
    visible = false;
    ivec2 full = textureSize(mask_image, 0);
    ivec2 at = ivec2(floor(uv * vec2(full)));
    if (any(lessThan(at, ivec2(0))) || at.x >= int(width) || at.y >= full.y) return 0u;
    uint mask = uint(round(texelFetch(mask_image, at, 0).r * 255.0));
    uint side = mask & 7u;
    if (mode == 2u) return (mask & 64u) != 0u ? max(side, 1u) : 0u;
    if (mask == 0u && mode == 0u) return 0u;
    vec4 surface = texelFetch(scene_surface, at, 0);
    visible = surface.a >= 0.5;
    bool high = (mask & 8u) != 0u;
    if (mode == 1u) {
        if (!visible) return high ? side : 0u;
        uvec2 tag = uvec2(round(surface.ba * 255.0));
        if (tag.y == 128u) return 0u;             // a line beside a figure: the rest is the wall's
        return (tag.x >> 6) | ((tag.y & 64u) >> 4);
    }
    bool wall = (uint(round(surface.r * 255.0)) & 1u) != 0u;
    return high && !visible && !wall ? side : 0u;
}

float clear_at(vec2 p) {
    bool visible;
    return figure_at(p, visible) == 0u ? 1.0 : 0.0;
}

// Both passes in the game use the same screen offsets at every resolution.
// Measure the edge of the combined shape, so two touching sides share no seam.
float stroke(vec2 p) {
    vec2 step_uv = scale / vec2(960.0, 540.0);
    vec2 x = vec2(step_uv.x, 0), y = vec2(0, step_uv.y);
    float a = clear_at(p - x - y), b = clear_at(p + x - y);
    float c = clear_at(p - x + y), d = clear_at(p + x + y);
    vec2 change = vec2(b + d - a - c, a + b - c - d);
    change += 2.0 * vec2(clear_at(p + x) - clear_at(p - x), clear_at(p - y) - clear_at(p + y));
    return min(length(change), 1.0);
}

void main() {
    vec2 uv = gl_FragCoord.xy / vec2(textureSize(scene_surface, 0));
    bool visible;
    uint side = figure_at(uv, visible);
    // `discard` alone does not end the program here: the pixel only turns into a
    // helper of its 2x2 block and the code after it still runs, also when just one
    // of the four is inside a shape. With side 0 the lists below were then read 64 GB
    // past their start, and nothing checks that, so the graphics driver was reset.
    // Therefore: return after every discard, and an index that is in range by itself.
    if (side == 0u || side > 5u) {
        discard;
        return;
    }
    uint which = min(side - 1u, 4u);
    vec4 color = fill[which];
    float share = min(strength, color.a);
    // In the dungeon, tint the visible body with a multiplicative blend.
    // The hidden part and the line can then use one premultiplied blend.
    if (tint != 0u) {
        if (!visible) {
            discard;
            return;
        }
        result = vec4(mix(vec3(1.0), color.rgb, pow(share, 0.45)), 1.0);
        return;
    }
    vec4 edge = line[which];
    float amount = edge.a > 0.0 ? min(edge.a, stroke(uv)) : 0.0;
    if (visible || mode == 2u) share = 0.0;
    float under = share * (1.0 - amount);
    if (amount + under <= 0.0 || exposure <= 0.0) {
        discard;
        return;
    }
    result = vec4(min((color.rgb * under + edge.rgb * amount) / exposure, vec3(65000.0)), under + amount);
}
