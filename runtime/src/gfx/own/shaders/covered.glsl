// The mean of the pixels that a point of a smaller picture covers, each by how much of it. No pixel is left out or counts more than another: a small bright
// one would flicker. reads: to a point, in each direction; part: pixels to a read. A read lies between two pixels, where they have their share of it, so it
// must not touch a third: own_covered.h chooses both.
vec4 covered(sampler2D from, ivec2 point, ivec2 reads, vec2 part, vec2 limit) {
    vec4 sum = vec4(0.0);
    for (int y = 0; y < reads.y; ++y)
        for (int x = 0; x < reads.x; ++x) {
            vec2 start = vec2(point * reads + ivec2(x, y)) * part, first = floor(start + 1e-3), share = clamp((start + part - first - 1.0) / part, 0.0, 1.0);
            sum += textureLod(from, min((first + 0.5 + share) / vec2(textureSize(from, 0)), limit), 0.0);
        }
    return sum / float(reads.x * reads.y);
}
