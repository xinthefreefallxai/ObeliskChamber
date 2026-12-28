// Lays the picture of the late effects over the finished one (own_overlay.h). Its colour is light, its alpha the part of what is behind that stays.
#version 450
layout(set = 0, binding = 0) uniform sampler2D u_over;
layout(set = 0, binding = 1) uniform sampler2D u_picture;
layout(push_constant) uniform Push { vec4 to_scene, limit; } push;
layout(location = 0) out vec4 o_color;
void main() {
    vec2 uv = min(gl_FragCoord.xy * push.to_scene.xy, push.limit.xy);
    vec4 over = textureLod(u_over, min(uv, push.limit.zw), 0.0);
    o_color = vec4(clamp(textureLod(u_picture, uv, 0.0).rgb * over.a + over.rgb, 0.0, 65000.0), 1.0);
}
