// The dots of what fades (dots.glsl) in a map of the sun, where the game draws them two texels wide.
float texel_step() {                            // what is there to a smaller share has a hole here
    const uint order[16] = uint[](0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5);
    uvec2 p = (uvec2(gl_FragCoord.xy) >> 1u) & 3u;
    return 0.06 * float(1u + order[4u * p.y + p.x]);
}
