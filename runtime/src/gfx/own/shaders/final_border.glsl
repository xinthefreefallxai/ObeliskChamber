// The bloom's small pictures are read as if all around the whole picture were black, as in the game: a sun at the picture's edge has less light around it there.
// How much of a smooth read lies inside. Where only a part of the picture is ours (the split view) its inner edge is none: the last points go on there.
float inside(vec2 uv, vec2 size) {
    vec2 at = uv * size, part = clamp(at + 0.5, 0.0, 1.0) * clamp(size - at + 0.5, 0.0, 1.0);
    return part.x * part.y;
}
