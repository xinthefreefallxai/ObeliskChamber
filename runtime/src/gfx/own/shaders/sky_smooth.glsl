// The sky without what is in it: its colours by height and the light around the sun. Needs frame.glsl and sky.glsl.
layout(set = 3, binding = 4) uniform samplerCube u_glow[2];
// Multiplies the saturation, as HSV has it, up to a pure colour.
vec3 saturate_by(vec3 c, float k) {
    float top = max(c.r, max(c.g, c.b)), low = min(c.r, min(c.g, c.b));
    return top - (top - c) * min(k, max(top / max(top - low, 1e-6 * top + 1e-20), 1.0));
}
vec3 sky_way(vec3 ray) {
    float size = length(ray);
    return size > 0.0 && !isinf(size) ? ray / size : vec3(0.0, 1.0, 0.0);
}
vec3 smooth_sky(vec3 d) {
    float row = clamp((0.5 - 0.5 * d.y) * float(kSkyRows) - 0.5, 0.0, float(kSkyRows) - 1.001);
    int i = clamp(int(row), 0, kSkyRows - 2);   // whatever the number was
    vec3 c = mix(sky.ramp[i].rgb, sky.ramp[i + 1].rgb, row - float(i));
    vec3 glow = vec3(0.0);
    if (sky.glow.x > 0.0) glow += textureLod(u_glow[0], vec3(d.xy, -d.z), 0.0).rgb * sky.glow.x;
    if (sky.glow.y > 0.0) glow += textureLod(u_glow[1], vec3(d.xy, -d.z), 0.0).rgb * sky.glow.y;
    c += to_working(glow) * exp2(sky.glow.z + sky.glow.w * clamp((d.y - sky.glow_height.x) * sky.glow_height.y, 0.0, 1.0));
    return sky.glow_height.z != 1.0 ? saturate_by(c, sky.glow_height.z) : c;   // the game changes it when both are together
}
