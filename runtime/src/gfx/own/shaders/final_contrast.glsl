// Local contrast: where the neighbourhood is brighter than the middle of the exposure, its distance from that middle is made smaller, and what
// is drawn in it stays as it was. The neighbourhood is the mean of the pixels near by that are about as bright (J. Chen, S. Paris and
// F. Durand, "Real-time edge-aware image processing with the bilateral grid", 2007): a window's frame gets none of the window's light.
const float kGridFirst = -14.643856, kGridStops = 25.4;   // log2 of the game's light at the grid's lower end, and its height
const vec3 kGridWeights = vec3(0.2627, 0.6780, 0.0593);
const float kGridFew = 1.0 / 1024.0, kGridReach = 1.7;      // less of a cell than this is next to nothing; the mean of what is about as bright is at most so many stops brighter
float grid_height(float stops) { return clamp((stops - kGridFirst) / kGridStops, 0.0, 1.0); }
// The curve is s or k middle + lowered(s), whichever is less: s the light in stops, k = 1 - scale, and sums what the grid has there, whose quotient is the mean.
float lowered(vec2 sums, float stops, float k) { return (1.0 - 0.05 * k) * stops - 0.95 * k * (sums.r / sums.g * kGridStops + kGridFirst); }
float for_few(float weight) { return 3.0 * max(1.0 - weight / kGridFew, 0.0); }
// The lowest place of the curve from one height of the grid, or from between two, to the next. Both sums are straight lines there, so it has a formula.
float lowest_between(vec2 low, vec2 high, float from, float to, float k) {
    float more = high.g - low.g, turn = max(high.r * low.g - low.r * high.g, 0.0) * 0.95 * k / ((1.0 - 0.05 * k) * max(to - from, 1e-6));
    float at = abs(more) > 1e-9 ? clamp(((more > 0.0 ? max(sqrt(turn), kGridFew) : kGridFew) - low.g) / more, 0.0, 1.0) : 1.0, least = 1e9;
    vec2 there = mix(low, high, at);
    if (there.g > 1e-6) least = lowered(there, mix(from, to, at) * kGridStops + kGridFirst, k) + for_few(there.g);
    if (high.g > 1e-6) least = min(least, lowered(high, to * kGridStops + kGridFirst, k) + for_few(high.g));
    return least;
}
#ifdef OWN_GRID
// c: linear light in BT.2020. look: scale of that distance, offset of the exposure, log2 of what the scene has where the game's light has 1, and with
// OWN_GRID_PEOPLE 2 when u_people, as large as the scene, is there: people stay as they are. cells: from the picture's texture coordinate to the grid's.
float contrast_factor(vec3 c, vec2 uv, float exposure, vec4 look, vec2 cells) {
#ifdef OWN_GRID_PEOPLE
    if (look.w > 1.5 && texelFetch(u_people, ivec2(uv * vec2(textureSize(u_people, 0))), 0).a >= 0.5) return 1.0;
#endif
    float light = dot(c, kGridWeights);
    if (!(light > 1e-4 * exp2(look.z)) || !(exposure > 0.0)) return 1.0;
    float stops = log2(light) - look.z, middle = log2(0.18 / exposure) - look.y - look.z, h = grid_height(stops);
    vec2 sums = textureLod(u_grid, vec3(uv * cells, h), 0.0).rg;
    float k = 1.0 - look.x;
    if (k <= 0.0) return sums.g > 1e-6 ? exp2(-k * max(mix(stops, sums.r / sums.g * kGridStops + kGridFirst, 0.95) - middle, 0.0)) : 1.0;
    float least = sums.g > 1e-6 ? lowered(sums, stops, k) : 1e9;
    // Between two groups of light far apart the mean jumps from one to the other, and there the curve would fall back: on its way from the frame to
    // the bright glass a smoothed edge would grow light, dark and light again, a ring. So nothing becomes brighter than what brighter light
    // becomes here: up to the grid's next height it is looked for, and that height knows the lowest place above it (final_grid_fall.comp).
    // Light that next to no point near by has (kGridFew) counts less and less, or the picture would jump where the first such point comes in.
    // In the dark no light from here on can become less than this one, and nothing is asked.
    if (h < 31.5 / 32.0 && look.x * stops + k * middle - 0.95 * k * kGridReach < min(stops, k * middle + least)) {
        float to = (floor(h * 32.0 - 0.5) + 1.5) / 32.0;
        vec4 there = textureLod(u_grid, vec3(uv * cells, to), 0.0);
        least = min(least, lowest_between(sums, there.rg, h, to, k));
        if (there.a > 1e-6) least = min(least, there.b / there.a + look.x * (to * kGridStops + kGridFirst) + for_few(there.a));
    }
    return exp2(-max(stops - k * middle - least, 0.0));
}
#endif
