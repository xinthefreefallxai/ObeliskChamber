#version 450
// SPDX-License-Identifier: GPL-3.0-or-later
#extension GL_GOOGLE_include_directive : require
// The spacing is one destination texel, including at odd dimensions.
layout(set = 0, binding = 0) uniform sampler2D source;
layout(push_constant) uniform Step { vec2 step_uv; } p;
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 result;
void main() {
    vec4 sum = vec4(0);
    for (int y = -1; y <= 1; ++y)
        for (int x = -1; x <= 1; ++x) {
            float weight = float((2 - abs(x)) * (2 - abs(y))) / 16.0;
            sum += weight * textureLod(source, v_uv + vec2(x, y) * p.step_uv, 0.0);
        }
    result = sum;
}
