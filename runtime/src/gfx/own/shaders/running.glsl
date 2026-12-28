// How much of an effect's light runs over the picture while the smoothing goes on from the last one: a drop in a fall's texture, a spark. Our own smoothing
// (extras/taau.h) then trusts the new picture there. It has the motion of what stands behind, so that is what the effect's own way is measured against.
// The scene's alpha is 1 plus that light, in 1024ths of what the picture shows as white: 1 is what everything solid writes, and laying something over it
// (ONE, ONE_MINUS_SRC_ALPHA) lets it sink again. Of light above kMostRuns only so much counts, on both sides of the comparison: 16 bits hold 64 times white.
// Needs frame.glsl and particles.glsl.
const float kMostRuns = 15.0;                              // the smoothing has the same (scripts/gen_taau_shaders.py)
layout(constant_id = 0) const bool kRuns = false;          // the pipeline that writes it

vec2 pixel_before(vec3 world) {
    vec4 h = vec4(world, 1.0);
    float w = dot(frame.previous[3], h);
    return w > 1e-6 ? 0.5 * vec2(dot(frame.previous[0], h), frame.jitter.w * dot(frame.previous[1], h)) / w * frame.screen.xy : vec2(1e6);
}
// Which way a texture was before, in pixels: it slides by `shift` in its own unit. along, down: its place's derivatives.
vec2 slid(vec2 shift, vec2 along, vec2 down) {
    vec2 u = vec2(along.x, down.x), v = vec2(along.y, down.y);
    float over = u.x * v.y - u.y * v.x, uu = dot(u, u), vv = dot(v, v);
    if (abs(over) > 1e-3 * sqrt(uu * vv)) return -(shift.x * vec2(v.y, -v.x) + shift.y * vec2(-u.y, u.x)) / over;
    return -shift.x * u / max(uu, 1e-12) - shift.y * v / max(vv, 1e-12);   // both change along one line, or one of them not at all
}
// All of its light from a pixel in a frame on, and less of it below. went: its way in the world since the last picture, w: the time in the emitter's unit. slides: slid of its textures, the farthest. depth: of what stands there.
float runs(vec3 world, vec4 went, vec2 slides, float depth) {
    float behind = depth > push.up.w ? min(push.right.w / (depth - push.up.w), 1e6) : 1e6;
    vec2 way = pixel_before(world - went.xyz) + slides - pixel_before(frame.eye.xyz + (world - frame.eye.xyz) * (behind * gl_FragCoord.w));
    return min(length(way), 1.0);
}
