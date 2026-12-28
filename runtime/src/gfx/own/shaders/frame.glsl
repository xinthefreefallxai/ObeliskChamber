// Set 0, for every part: the camera and the picture's size (FrameUniforms in own_part.h).
layout(std140, set = 0, binding = 0) uniform Frame {
    vec4 clip[4];     // rows of the world-to-clip matrix. Depth is 1 at the camera and 0 far away
    vec4 eye;         // the camera's place in the world. w: how many of our pixels one of the game's is wide
    vec4 screen;      // width, height, 1 / width, 1 / height
    vec4 previous[4]; // clip of the last frame, without its jitter
    vec4 jitter;      // xy: how far clip moves the picture, in clip space; z: added to the mip level; w: 1 when clip y goes up with the rows, else -1
    vec4 working[3];  // rows: a colour as it was stored to the primaries the light is reckoned in
} frame;

// For the colour of a surface, a person, a dye, a glow, an effect or a sky ramp, before it is lit and once only: a mark on the ground alone is
// turned twice, as in the game (ground_marks.glsl). Not for masks, normals and amounts, and not for the sun, the lamps and the cube maps, which
// the game keeps in these primaries already.
vec3 to_working(vec3 c) { return vec3(dot(frame.working[0].xyz, c), dot(frame.working[1].xyz, c), dot(frame.working[2].xyz, c)); }

vec4 to_clip(vec3 world) {
    vec4 h = vec4(world, 1.0);
    return vec4(dot(frame.clip[0], h), dot(frame.clip[1], h), dot(frame.clip[2], h), dot(frame.clip[3], h));
}

// A normal through the 3x3 part (its rows) of an object-to-world matrix, up to length. The cofactors keep it right under uneven scale, their
// determinant's sign when the matrix mirrors.
vec3 to_world_normal(vec3 r0, vec3 r1, vec3 r2, vec3 n) {
    vec3 c0 = cross(r1, r2);
    vec3 w = vec3(dot(c0, n), dot(cross(r2, r0), n), dot(cross(r0, r1), n));
    return dot(r0, c0) < 0.0 ? -w : w;
}

// A tangent likewise. It lies in the surface, so it goes through the matrix itself. A matrix that mirrors changes the third axis' side.
vec4 to_world_tangent(vec3 r0, vec3 r1, vec3 r2, vec4 t) {
    return vec4(dot(r0, t.xyz), dot(r1, t.xyz), dot(r2, t.xyz), dot(r0, cross(r1, r2)) < 0.0 ? -t.w : t.w);
}

// What the game turns the normals and the tangents of a thing of the world with, both with the same (own::Draw::sizes, in an instance's dots). kEven: its
// matrix as it is. kUneven: that one inverted and turned over, here times its volume. With neither it is not known: like kUneven, for the way is the same
// when all sizes are. So bumps lie on a stretched thing as they do in the game. Use: v * rows_for_normals(...).
const uint kEven = 0x40000000u, kUneven = 0x80000000u;
mat3 rows_for_normals(vec3 r0, vec3 r1, vec3 r2, uint marks) {
    if ((marks & kEven) != 0u) return mat3(r0, r1, r2);
    mat3 c = mat3(cross(r1, r2), cross(r2, r0), cross(r0, r1));
    return dot(r0, c[0]) < 0.0 ? -c : c;
}
