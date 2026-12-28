#version 450
#extension GL_GOOGLE_include_directive : require
// A mesh that bends with its bones, or hangs on one: as characters.vert places it, with this frame's matrices and the last one's.
#include "motion_vertex.glsl"
#include "characters_hull.glsl"
layout(location = 0) in vec4 a_position;
layout(location = 1) in uvec4 a_joints;
layout(location = 2) in vec4 a_weights;
layout(location = 3) in vec3 a_normal;
layout(location = 4) in vec4 a_edge;
struct Bone { vec4 row[3]; };
struct Pose {
    uvec4 bones;                      // first matrix now, palette size, influences, first matrix before (kNew: it was not there, kAsNow: the same matrices)
    float outline;                    // the width of the material's, for an outline: those of width 0 are left out. 0: the part itself
    uint edge;                        // the mesh has widths of its own
    float back;                       // see outline_position
    uint unused;
};
layout(std430, set = 1, binding = 0) readonly buffer Poses { Pose poses[]; };
layout(std430, set = 1, binding = 1) readonly buffer Now { Bone now[]; };
layout(std430, set = 1, binding = 2) readonly buffer Before { Bone before[]; };
const uint kNew = ~0u, kAsNow = ~0u - 1u;
// The last frame's eye is where its matrix gives 0 for x, y and w. The game takes this frame's width for the old place, in metres; with the old eye's the
// line is as wide there as it was seen: some tenth of a pixel for a camera that comes close fast. The lens is this frame's.
vec3 eye_before() {
    vec4 x = frame.previous[0], y = frame.previous[1], w = frame.previous[3];
    vec3 c = cross(y.xyz, w.xyz);
    float size = dot(x.xyz, c);
    if (abs(size) < 1e-12) return frame.eye.xyz;   // parallel rays have no eye
    return -(x.w * c + y.w * cross(w.xyz, x.xyz) + w.w * cross(x.xyz, y.xyz)) / size;
}
vec3 at(vec4 row[3], Pose pose, vec3 eye) {
    vec4 p = vec4(a_position.xyz, 1.0);
    vec3 position = vec3(dot(row[0], p), dot(row[1], p), dot(row[2], p));
    if (pose.outline <= 0.0) return position;
    vec3 normal = person_normal(row[0].xyz, row[1].xyz, row[2].xyz, a_normal, pose.bones.z);
    if (dot(normal, normal) <= 1e-12) return position;
    return outline_position(position, normal, pose.edge != 0u ? a_edge.ra : vec2(0.5, 1.0), pose.outline, pose.back, eye);
}
void main() {
    Pose whole = poses[gl_InstanceIndex];
    uvec4 pose = whole.bones;
    vec4 n[3] = vec4[3](vec4(0.0), vec4(0.0), vec4(0.0)), b[3] = n;
    for (uint i = 0; i < max(1u, pose.z); ++i) {
        uint joint = pose.z == 0 ? 0 : min(a_joints[i], pose.y - 1u);
        float weight = pose.z <= 1 ? 1.0 : a_weights[i];
        if (weight == 0.0) continue;
        for (int r = 0; r < 3; ++r) {
            n[r] += weight * now[pose.x + joint].row[r];
            if (pose.w < kAsNow) b[r] += weight * before[pose.w + joint].row[r];
        }
    }
    if (pose.w == kAsNow) b = n;
    if (pose.w == kNew) motion_new(at(n, whole, frame.eye.xyz));
    else motion_position(at(n, whole, frame.eye.xyz), at(b, whole, whole.outline > 0.0 ? eye_before() : vec3(0.0)));
}
