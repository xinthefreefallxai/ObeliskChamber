// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_renderer: small textures of the game's that our readers read from its memory, not from the graphics card's (update 131072).
#pragma once
#include <bit>
#include <cstring>

#include "ObeliskChamber_own_reader.h"

namespace nxrt::games::ObeliskChamber::own_read {
struct Texels {                                        // a small texture's first level
    Addr at = 0;
    uint32_t width = 0, height = 0, format = 0, block = 1;   // block: rows of eight lines in a block
    Addr texel(uint32_t x, uint32_t y, uint32_t bytes) const {   // Switch 2's order (tools/tiling, gob_switch2)
        const uint32_t b = x * bytes, pitch = (width * bytes + 63) / 64;
        const uint32_t gob = (y / (8 * block) * pitch + b / 64) * block + y % (8 * block) / 8;
        return at + uint64_t{gob} * 512 + ((b % 64 / 32) << 8 | (y % 8 / 4) << 7 | (b % 32 / 16) << 6 | (y % 4) << 4 | b % 16);
    }
};
inline constexpr uint32_t kRgba8Srgb = 0xb06, kRgba16Float = 0x1505, kR8 = 0x201;
// The texture behind an NVN texture object that is part of a texture resource. The resource's header lies right before the object.
inline Texels texels(Reader& r, Addr texture, uint32_t format, uint32_t bytes) {
    const Addr h = texture - 0xb0;
    Texels t;
    r.ok = r.ok && texture > 0x10000 && r.get<uint32_t>(h, 0) == 0x49545242;   // "BRTI"
    t.format = r.get<uint32_t>(h, 0x1c);
    t.width = r.get<uint32_t>(h, 0x24);
    t.height = r.get<uint32_t>(h, 0x28);
    const uint32_t log = r.get<uint32_t>(h, 0x34) & 7, size = r.get<uint32_t>(h, 0x50);
    t.at = r.ptr(r.ptr(h, 0x70), 0);
    r.ok = r.ok && t.format == format && t.width && t.height && t.width <= 1024 && t.height <= 1024 && log <= 5;
    if (!r.ok) return t;
    t.block = 1u << log;
    const uint64_t rows = (t.height + 8 * t.block - 1) / (8 * t.block), need = rows * ((t.width * bytes + 63) / 64) * t.block * 512;
    r.ok = r.ok && need <= size && r.span(t.at, need);
    return t;
}
// Tells whether these are still the same texels, from 32 bytes of each `step`.
inline uint64_t sum_of(Addr at, uint64_t bytes, uint64_t sum, uint32_t step = 512) {
    uint64_t lane[4] = {sum, sum + 1, sum + 2, sum + 3};
    for (const auto* p = reinterpret_cast<const uint8_t*>(at), *end = p + bytes; p < end; p += step) {
        uint64_t v[4];
        std::memcpy(v, p, 32);
        for (int i = 0; i < 4; ++i) lane[i] = (std::rotl(lane[i], 29) ^ v[i]) * 0x9e3779b97f4a7c15;
    }
    for (int i = 1; i < 4; ++i) lane[0] = (std::rotl(lane[0], 31) ^ lane[i]) * 0x9e3779b97f4a7c15;
    return lane[0];
}
}  // namespace nxrt::games::ObeliskChamber::own_read
