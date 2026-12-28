// What the two ways to measure the exposure have in common (final_meter.comp by the picture, final_spot.comp by the light at one place). The
// place and the people in it have an exposure each, from one measure: a curve, limits and a shift of their own, and an eye that gets used to each.
layout(std430, set = 0, binding = 1) buffer Exposure {
    float exposure, ev, valid;
    float people;    // what people are multiplied with on top of the exposure. Until something was measured it is 0 or 1
    float ev_people;
    float relative;  // 100 x 2^EV of what the eye goes to, for light that is given as it is shown. 0: never measured
    float seen, around, measured;   // for the log, by the light at one place only: how much of the sun gets there, the rest of its light, its EV100
} state;
layout(push_constant) uniform Push {
    vec2 area;       // the part of the texture that holds a picture
    float low, high;
    float slope, bias, offset;
    float above;     // stops from the brightness the game goes by to the picture's mean
    float min_ev, max_ev;
    float unit;      // log2 of what the scene's picture has where the game's has 1: the values above are for the game's
    float up, down;  // how much of the way to a brighter and to a darker place's exposure is gone in this frame
    float least;     // stops that are gone in this frame at least, when a share of that size would not go further
    vec2 limit;      // the last texel's middle that holds a picture
    float anew;      // 1: what was measured before does not count. -1: the eye is held, because the light that is measured now is not all there yet
    float people_slope, people_bias, people_offset, people_min_ev, people_max_ev;
} pc;

void begin() {       // also when nothing can be measured in this frame: the next one starts anew then
    if (pc.anew <= 0.0) return;
    state.valid = 0.0;
    state.people = 1.0;
}
float towards(float before, float ev) {
    if (state.valid == 0.0 || isnan(before) || isinf(before)) return ev;
    float way = ev - before, share = way > 0.0 ? pc.up : pc.down;
    return before + sign(way) * min(abs(way), max(abs(way) * share, min(share, pc.least)));
}
void settle(float ev, float ev_people) {   // EV100, a mean of 1/8 is 0
    state.ev = towards(state.ev, ev);
    state.ev_people = towards(state.ev_people, ev_people);
    state.valid = 1.0;
    // As stops_of and from_ev in own_final.cpp.
    float place = clamp(state.ev * pc.slope + pc.bias, pc.min_ev, pc.max_ev) + pc.offset;
    float people = clamp(state.ev_people * pc.people_slope + pc.people_bias, pc.people_min_ev, pc.people_max_ev) + pc.people_offset;
    state.exposure = 0.18 * 8.0 * exp2(-(place + pc.unit));
    if (pc.anew < 0.0) ev = state.ev;   // nor does it go anywhere then
    state.relative = 100.0 * exp2(clamp(ev * pc.slope + pc.bias, pc.min_ev, pc.max_ev) + pc.offset);
    state.people = exp2(place - people);
}
