// What the motion target holds: where a point was in the last frame's picture minus where it is, as a share of the picture's size, rows down.
// now and before are places in clip space without the jitter.
vec2 motion_of(vec2 now, vec3 before) {
    if (before.z <= 0.0) return vec2(2.0);   // it was behind the camera: nowhere in the last picture
    return clamp((before.xy / before.z - now) * vec2(0.5, 0.5 * frame.jitter.w), -2.0, 2.0);
}
