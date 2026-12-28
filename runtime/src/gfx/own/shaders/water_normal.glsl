// SPDX-License-Identifier: GPL-3.0-or-later
// The same tangent basis and wave samples in the ray and colour passes. Included inside main.
    vec3 to_eye = unit(frame.eye.xyz - v_world), flat_normal = v_normal, n;
    if (dot(flat_normal, flat_normal) < 1e-12) flat_normal = vec3(0.0, 1.0, 0.0);
    flat_normal = normalize(flat_normal);
    vec3 w = waves(l);
    n = flat_normal;
    if (dot(v_tangent.xyz, v_tangent.xyz) > 1e-12) {
        vec3 t = normalize(v_tangent.xyz);
        n = flat_normal * w.z + t * w.x + cross(flat_normal, t) * (v_tangent.w * w.y);
        n = dot(n, n) > 1e-12 ? normalize(n) : flat_normal;
    }
