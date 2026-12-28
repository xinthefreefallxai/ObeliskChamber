// A 16-bit picture holds 65504 at most. More becomes endless there, and a point that is endless or no number at all would spread over everything
// that is made of it.
const float kBrightest = 65000.0;
vec3 clean(vec3 c) {
    c = mix(c, vec3(0.0), isnan(c));
    // A channel below 0 is a colour outside these primaries, as the sky's can be. It is never further below than the others are above.
    return clamp(c, vec3(-clamp(max(c.r, max(c.g, c.b)), 0.0, kBrightest)), vec3(kBrightest));
}
