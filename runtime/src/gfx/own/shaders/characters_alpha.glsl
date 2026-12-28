// A figure made of light is full of fine holes, and so is its shadow in the sun: every other cell of every other row.
bool light_hole(uvec2 cell) { return (cell.x & 1u) == 0u && (cell.y & 1u) != 0u; }
// Whether somebody who fades has a hole here. The step is the pattern's at this pixel, 0 to 1 (dots.glsl).
bool character_faded(uint flags, float step) {
    uint fade = flags >> 24;
    return fade != 0u && float(255u - fade) < step * 255.0;
}
