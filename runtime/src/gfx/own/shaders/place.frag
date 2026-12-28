#version 450
// Our finished picture (the same size) in the form the game keeps its own in.
layout(location = 0) out vec4 o_color;
layout(set = 0, binding = 0) uniform sampler2D u_picture;
layout(push_constant) uniform Push {
    float gain;
    uint encoded;   // the target holds sRGB values itself
    uint bt2020;
    uint linear;    // the picture has linear values, else sRGB
    uint wide;      // and BT.2020 primaries, else BT.709
} pc;
void main() {
    vec3 c = texelFetch(u_picture, ivec2(gl_FragCoord.xy), 0).rgb;
    if (pc.wide != 0u && pc.bt2020 == 0u)   // kept from before the display changed. ITU-R BT.2407
        c = max(vec3(dot(c, vec3(1.6605, -0.5876, -0.0728)), dot(c, vec3(-0.1246, 1.1329, -0.0083)), dot(c, vec3(-0.0182, -0.1006, 1.1187))), 0.0);
    if (pc.encoded != 0u) {
        if (pc.linear != 0u) {
            c = clamp(c, 0.0, 1.0);
            c = mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, greaterThan(c, vec3(0.0031308)));
        }
    } else {
        if (pc.linear == 0u) c = mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), greaterThan(c, vec3(0.04045)));
        if (pc.bt2020 != 0u && pc.wide == 0u)   // ITU-R BT.2087
            c = vec3(dot(c, vec3(0.6274, 0.3293, 0.0433)), dot(c, vec3(0.0691, 0.9195, 0.0114)), dot(c, vec3(0.0164, 0.0880, 0.8956)));
        c *= pc.gain;
    }
    o_color = vec4(c, 1.0);
}
