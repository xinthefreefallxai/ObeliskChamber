// Random bits for a point on a lattice. Fold the two axes together, then mix the high
// bits back down on each multiply. Odd multipliers from the first eight hex digits of
// the fractional parts of pi, sqrt(2) and sqrt(3), with the last bit set.
uint grain_bits(ivec2 cell) {
    uint h = uint(cell.x) * 0x243f6a89u + uint(cell.y) * 0x6a09e667u + 1u;
    h = (h ^ (h >> 16)) * 0xbb67ae85u;
    h = (h ^ (h >> 13)) * 0x243f6a89u;
    return h ^ (h >> 16);
}
