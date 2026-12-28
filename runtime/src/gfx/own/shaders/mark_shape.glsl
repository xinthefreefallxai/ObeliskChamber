// SPDX-License-Identifier: GPL-3.0-or-later
// The projected cube has Y up and X,Z along the picture. The inverse rows are
// normalized here so the dimensions do not enter the normal or the relief.
vec3 lay_axis(vec3 v, vec3 from, vec3 onto) {
    vec3 k = cross(from, onto);
    float c = dot(from, onto);
    if (c <= -0.999999) return v * vec3(1, -1, -1);
    return c * v + cross(k, v) + k * (dot(k, v) / (1.0 + c));
}

vec3 mark_normal(vec3 n, vec3 x, vec3 y, vec3 z, vec2 signed_map, float strength, bool add) {
    float up = sqrt(max(0.0, 1.0 - dot(signed_map, signed_map)));
    vec3 tangent = x * signed_map.x + z * signed_map.y;
    vec3 m = unit(up * n + strength * lay_axis(tangent, y, n));
    // The additive mode combines the last component by multiplication in world coordinates.
    return add ? unit(vec3(n.xy + m.xy, n.z * m.z)) : m;
}

// Match the depth layers from the top down. Project from the eye to the near face
// of the particle's box. The iteration count uses distance, not a unit vector.
vec2 mark_relief(uint image, vec2 uv, vec2 dx, vec2 dy, vec3 view, float depth, vec2 layers) {
    // Limit the work on very distant marks. Interpolate between the last two layers.
    int count = int(clamp(layers.y + (layers.x - layers.y) * view.y, 0.0, 64.0));
    if (count < 1 || abs(view.y) < 1e-6) return uv;
    float step_height = 1.0 / float(count);
    vec2 step_uv = view.xz * (depth * step_height / view.y);
    float before = 0.0;
    for (int i = 0; i < count; ++i) {
        float h = textureGrad(textures[nonuniformEXT(image)], uv, dx, dy).r;
        float gap = h - (1.0 - float(i) * step_height);
        if (gap > 0.0) return uv + step_uv * (gap / (gap - before));
        before = gap;
        uv -= step_uv;
    }
    return uv;
}
