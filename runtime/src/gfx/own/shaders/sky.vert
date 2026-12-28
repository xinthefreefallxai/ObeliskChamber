#version 450
#extension GL_GOOGLE_include_directive : require
#include "sky.glsl"
// One triangle over the whole picture, at the far end of the depth range (0): it is seen where nothing solid was drawn.
layout(location = 0) out vec3 v_ray;
void main() {
    vec2 p = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2)) * 2.0 - 1.0;
    v_ray = sky.middle.xyz + sky.right.xyz * p.x + sky.up.xyz * p.y;
    gl_Position = vec4(p, 0.0, 1.0);
}
