// The squares of the half-size picture that the focus blur works on (focus_tiles.comp makes the list), 8 points each way. Define OWN_LIST, the binding.
layout(std430, set = 0, binding = OWN_LIST) readonly buffer List {
    uvec4 groups;                                          // of the indirect dispatch; w: how many squares there are
    uint squares[];                                        // x, and y in the upper half
} list;
const uint kAcross = 64;                                   // groups.x: one row of groups for each 64 squares
bool square(out ivec2 first) {
    uint i = gl_WorkGroupID.y * kAcross + gl_WorkGroupID.x;
    if (i >= list.groups.w) return false;
    uint at = list.squares[i];
    first = ivec2(at & 0xffffu, at >> 16);
    return true;
}
