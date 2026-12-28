// SPDX-License-Identifier: GPL-3.0-or-later
// Posed, rounded boxes. The three lists of bits use CapsuleGrid's columns, rows and two-metre slices.
struct BodyBox {
    vec4 center;    // w is the local fade distance beyond the surface
    vec4 core;      // w is the radius
    vec4 local[3];
    vec4 reach;     // w is the strength at contact
};
layout(std430, set = 2, binding = 8) readonly buffer Bodies {
    BodyBox boxes[256];
    uint mask[82][8];
    uint words[82];
} bodies;

float capsule_visibility(vec3 world, vec3 normal) {
    uvec2 tile = min(uvec2(gl_FragCoord.xy * frame.screen.zw * vec2(32, 18)), uvec2(31, 17));
    vec4 point = vec4(world, 1.0);
    uvec3 cell = uvec3(tile.x, 32u + tile.y, 50u + uint(clamp(dot(frame.clip[3], point) * 0.5, 0.0, 31.0)));
    uint groups = bodies.words[cell.x] & bodies.words[cell.y] & bodies.words[cell.z];
    float open = 1.0;
    while (groups != 0u) {
        uint word = uint(findLSB(groups));
        groups &= groups - 1u;
        uint bits = bodies.mask[cell.x][word] & bodies.mask[cell.y][word] & bodies.mask[cell.z][word];
        while (bits != 0u) {
            uint i = 32u * word + uint(findLSB(bits));
            bits &= bits - 1u;
            vec4 middle = bodies.boxes[i].center;
            vec3 delta = middle.xyz - world;
            vec4 reach = bodies.boxes[i].reach;
            float facing = dot(delta, normal);
            if (facing <= 0.0 || any(greaterThan(abs(delta), reach.xyz))) continue;
            vec3 local = vec3(dot(bodies.boxes[i].local[0], point), dot(bodies.boxes[i].local[1], point),
                              dot(bodies.boxes[i].local[2], point));
            vec4 core = bodies.boxes[i].core;
            float outside = length(max(abs(local) - core.xyz, vec3(0.0))) - core.w;
            float weight = middle.w > 0.0 ? clamp(1.0 - outside / middle.w, 0.0, 1.0) : float(outside <= 0.0);
            float cosine = min(1.0, facing * inversesqrt(dot(delta, delta)));
            open *= max(0.0, 1.0 - reach.w * weight * cosine);
            if (open == 0.0) return 0.0;
        }
    }
    return open;
}
