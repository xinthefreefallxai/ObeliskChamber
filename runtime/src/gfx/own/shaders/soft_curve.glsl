// What a soft glow takes from light as it is shown: by a film curve, and a contrast around its middle, so that only what is bright is left.
vec3 soft_curve(vec3 c, float contrast) {
    c = sqrt(clamp(c * (2.37 * c + 0.24) / (c * (2.12 * c + 1.21) + 0.48), 0.0, 1.0));
    vec3 high = step(0.5, c), end = mix(c, 1.0 - c, high);       // the way to the nearer end, 0 to a half
    c = exp2(contrast - 1.0) * pow(max(end, 1e-6), vec3(contrast));
    c = mix(c, 1.0 - c, high);
    return c * c;
}
