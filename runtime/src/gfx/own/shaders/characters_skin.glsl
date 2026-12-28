// The colour and live shadow passes share the same pose records, palettes and vertex transform.
layout(location = 0) in vec4 a_position;
layout(location = 2) in uvec4 a_joints;
layout(location = 3) in vec4 a_weights;
layout(location = 7) in uvec4 a_pose;    // first matrix, palette size, influence count, material

struct Bone { vec4 row[3]; };
layout(std430, set = BONE_SET, binding = 0) readonly buffer Bones { Bone bones[]; };

vec3 skin_position(out vec4 r0, out vec4 r1, out vec4 r2) {
    r0 = r1 = r2 = vec4(0.0);    // the weighted matrix
    for (uint i = 0; i < max(1u, a_pose.z); ++i) {
        uint joint = a_pose.z == 0 ? 0 : min(a_joints[i], a_pose.y - 1u);    // never past the palette, which has at least one
        float weight = a_pose.z <= 1 ? 1.0 : a_weights[i];
        if (weight == 0.0) continue;
        Bone b = bones[a_pose.x + joint];
        r0 += weight * b.row[0];
        r1 += weight * b.row[1];
        r2 += weight * b.row[2];
    }
    vec4 p = vec4(a_position.xyz, 1.0);
    return vec3(dot(r0, p), dot(r1, p), dot(r2, p));
}
