// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_renderer: land that lies in a light of its own on the map of the world. The pass that lights solid things has it in its arguments.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>

#include "ObeliskChamber_own_reader.h"
#include "nxrt/own_color.h"

namespace nxrt::games::ObeliskChamber::own_read {

// arg: the arguments of that pass. mode: of the colours, as for shade_tint. sampler: the number of any smooth one, the shader stays inside of the
// picture by itself. shade: the ordinary near shade colour, black where that is switched off. False: there is something, but it cannot be used.
inline bool read_land(Addr arg, uint32_t mode, uint32_t sampler, const float* shade, own::LandLight& out, Addr& object) {
    Reader r;
    const Addr block = r.ptr(arg, 40);
    if (!r.ok) return false;
    if (!block) return true;
    object = r.ptr(block, 0);
    const auto id = r.get<uint32_t>(block, 8);
    const auto place = r.get<std::array<float, 4>>(block, 16), strength = r.get<std::array<float, 4>>(block, 32);
    const auto way = r.get<std::array<float, 3>>(block, 48), color = r.get<std::array<float, 3>>(block, 64), around = r.get<std::array<float, 3>>(block, 80);
    const auto stops = r.get<float>(block, 96), width = r.get<float>(block, 104), amount = r.get<float>(block, 108);
    const bool tinted = r.get<uint8_t>(block, 100) != 0;
    const auto h = r.get<nvn::be::GuestHeader>(object, 0);
    if (!r.ok || id > 0xfffff || sampler > 0xfff || mode > 16 || h.magic != nvn::be::kGuestMagic ||
        h.kind != static_cast<uint32_t>(nvn::be::Texture::kKind) || !h.host) return false;
    const auto within = [](float v, float low, float high) { return v >= low && v <= high; };   // false for no number
    for (float s : strength) if (!within(s, 0, 1)) return false;
    const float length = std::hypot(way[0], way[1], way[2]);
    if (!within(place[0], 1e-6f, 1e3f) || !within(place[1], 1e-6f, 1e3f) || !(std::abs(place[2]) < 1e7f && std::abs(place[3]) < 1e7f) ||
        !within(length, 0.5f, 2) || !within(stops, -16, 32) || !within(width, 0, 16) || !within(amount, 0, 16)) return false;
    for (int i = 0; i < 3; ++i) if (!within(color[i], 0, 1e8f) || !within(around[i], 0, 1e8f)) return false;

    own::LandLight l;
    l.mask = nvn::be::make_texture_handle(id, sampler) | uint64_t{own::texture_tag(reinterpret_cast<uint64_t>(h.host))} << 32;
    const auto& matrix = mode == 5 || mode == 6 ? own::kP3ToBt2020 : mode == 3 || mode == 4 ? own::kBt709ToBt2020 : own::kNoChange;
    const auto key = own::turned(matrix, color), rest = own::turned(matrix, around);
    const bool shaded = shade[0] > 0 || shade[1] > 0 || shade[2] > 0;
    for (int i = 0; i < 3; ++i) {
        l.way[i] = -way[i] / length;
        l.color[i] = 0.01f * key[i];
        l.around[i] = 0.01f * rest[i];
        l.tint[i] = shaded ? shade[i] : 1.0f;
    }
    std::copy(strength.begin(), strength.end(), l.strength);
    for (int i = 0; i < 2; ++i) l.scale[i] = place[i], l.shift[i] = place[i + 2];
    l.stops = stops;
    l.tint_width = width;
    l.tint_strength = tinted ? amount : 0.0f;
    out = l;
    return true;
}

}  // namespace nxrt::games::ObeliskChamber::own_read
