#version 450
void main() {
    gl_Position = vec4(vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2)) * 2.0 - 1.0, 0.0, 1.0);
}
