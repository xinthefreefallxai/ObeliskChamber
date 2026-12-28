// SPDX-License-Identifier: GPL-3.0-or-later
// Read without the finer levels that solid things get before an upscaler (OWN_MIP_BIAS): the game's water stays soft there.
vec3 wave(uint number, vec2 uv) {
    vec2 xy = own_texture(number, uv).xy * 2.0 - 1.0;
    return vec3(xy, sqrt(clamp(1.0 - dot(xy, xy), 0.0, 1.0)));
}
// The surface in tangent space. A texture that is pushed along the current gets torn after a while: two copies of it start again in turn, and
// the one that starts is not seen then.
vec3 waves(Look l) {
    if (l.waves == 0u) return vec3(0.0, 0.0, 1.0);
    vec2 current = l.current == 0u ? vec2(0.0) : (own_texture(l.current, v_uv2.xy).xy * 2.0 - 1.0) * vec2(-l.bend, l.bend);
    float a = fract(clear.time.x * l.drift), b = fract(a + 0.5);
    vec2 uv = v_uv * l.repeat[0];
    vec3 n = mix(wave(l.waves, uv + current * a), wave(l.waves, uv + current * b), 0.5 + 0.5 * cos(2.0 * kPi * a * l.turns));
    n = mix(n, wave(l.waves, v_uv * l.repeat[1] + fract(clear.time.x * l.way[0])), l.share.x);
    if (l.share.y > 0.0) n = mix(n, wave(l.waves, v_uv * l.repeat[2] + fract(clear.time.x * l.way[1])), l.share.y);
    return (dot(n, n) > 1e-12 ? normalize(n) : vec3(0.0, 0.0, 1.0)) * vec3(l.bump, l.bump, 1.0);
}
