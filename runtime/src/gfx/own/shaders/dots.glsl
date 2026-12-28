// The game's pattern for what fades out in dots: squares of two of its pixels, in sixteen steps. In a larger picture they are as large as in the
// game's, in a smaller one never less than a pixel, or most of the steps would be missing. Needs frame.glsl.
float dot_step() {                              // what is there to a smaller share has a hole here
    const uint order[16] = uint[](0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5);
    uvec2 p = uvec2(gl_FragCoord.xy / max(2.0 * frame.eye.w, 1.0)) & 3u;
    return 0.06 * float(order[4u * p.y + p.x] + 1u);
}
// A thing that changes its level of detail is there twice: the new level has the dots that the old one lost (own::dots). whole: how much of the thing
// is left for other reasons.
bool lost_dot(uint dots, float whole) {
    bool is_new = false;
    if (dots != 0u) {
        float left = float(dots - 1u >> 1u) / 65535.0;
        is_new = (dots - 1u & 1u) != 0u;
        precise float now = is_new ? 1.0 - whole * (1.0 - left) : whole * left;   // as in left_near
        whole = now;
    } else if (whole >= 1.0) return false;
    return whole < dot_step() != is_new;
}
