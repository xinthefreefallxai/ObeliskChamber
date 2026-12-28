// The normal of a corner, up to length, through its matrix (rows). What bends with joints gets it through the weighted matrix as it is, as in the game:
// where a joint stretches a sleeve the normals lean with the stretch. That goes for bending scenery as well. A part without joints keeps the right angle to its surface.
vec3 person_normal(vec3 r0, vec3 r1, vec3 r2, vec3 n, uint influences) {
    return influences != 0u ? vec3(dot(r0, n), dot(r1, n), dot(r2, n)) : to_world_normal(r0, r1, r2, n);
}

// Where a person's outline lies: the part again, a little larger. Used where it is drawn and where its motion is (motion_characters.vert).
// edge: width and push away from the eye, by the vertex, (0.5, 1) where the mesh has none. material_width: 1 is a common one. eye: of the frame that
// is asked for. Its distance makes the width, and the push goes along its line of sight, so in that frame's picture the push moves nothing.
// back: how far all lines of this view are pushed, in metres.
vec3 outline_position(vec3 position, vec3 normal, vec2 edge, float material_width, float back, vec3 eye) {
    float distance_to_eye = length(position - eye);
    float width = 2.0 * edge.x;
    if (edge.x >= 0.5) width = mix(width, 1.0, 1.0 / (1.0 + exp(2.0 - distance_to_eye)));
    float scale = distance_to_eye / max(0.001, length(frame.clip[1].xyz));
    position += normalize(normal) * width * scale * material_width * 0.0027655;
    return position + (position - eye) * ((clamp(1.0 - edge.y, 0.0, 1.0) + back) / max(distance_to_eye, 0.001));
}
