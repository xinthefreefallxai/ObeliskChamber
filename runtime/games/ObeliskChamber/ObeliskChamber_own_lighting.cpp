// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_renderer: read direct and ambient light from slot 1 at the depth list, and exposure from the same view's graph arguments.
#include "ObeliskChamber_own_sun.h"
#include "ObeliskChamber_own_land.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <memory>

#include "nxrt/log.h"
#include "nxrt/own_color.h"

namespace nxrt::games::ObeliskChamber::own_read {
namespace {
float luminance(const float* rgb) { return 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2]; }

// Two masks slide over the ground. The same holder owns both registered textures and the
// uniform ring containing their sampler ids, offsets and fade distances.
void clouds(Addr ring, Addr block, own::Light& l) {
    Reader r;
    const auto p = r.get<std::array<std::array<float, 4>, 4>>(block, 176);
    for (auto& row : p) for (float x : row) if (!(std::abs(x) < 1e7f)) return;
    if (!r.ok || p[1][2] <= 0 || p[1][0] < 0.1f || p[3][0] < 0.1f || p[3][1] < 0.1f ||
        p[2][1] - p[2][0] < 0.001f || p[2][2] <= 0) return;
    for (unsigned i = 0; i < 2; ++i) {
        const auto handle = r.get<uint32_t>(block, 280 + 8 * i);
        const Addr texture = r.ptr(ring, 352 + 16 * i);
        if (r.get<uint32_t>(ring, 360 + 16 * i) != (handle & 0xfffff)) return;
        const auto h = r.get<nvn::be::GuestHeader>(texture, 0);
        if (!r.ok || h.magic != nvn::be::kGuestMagic || h.kind != static_cast<uint32_t>(nvn::be::Texture::kKind) || !h.host) return;
        l.cloud_mask[i] = (uint64_t{own::texture_tag(reinterpret_cast<uint64_t>(h.host))} << 32) | handle;
        if (own_texture_seen) own_texture_seen(l.cloud_mask[i], texture);
    }
    const float angle = std::atan2(p[0][2], p[0][0]) + p[1][3];
    l.wind[0] = std::cos(angle);
    l.wind[1] = std::sin(angle);
    l.cloud_rotation[0] = std::cos(p[3][2]);
    l.cloud_rotation[1] = std::sin(p[3][2]);
    l.cloud_period[0] = p[3][1];
    l.cloud_period[1] = p[3][0];
    l.cloud_offset = p[3][0] * p[2][3];
    l.cloud_inverse_size = 1 / p[1][0];
    l.cloud_amount = std::min(1.0f, p[1][2]);
    l.cloud_start = p[2][0];
    l.cloud_inverse_range = 1 / (p[2][1] - p[2][0]);
    l.cloud_power = p[2][2];
}

// The environment holds the registered two-channel cube. Check the handle
// against this view's block so a load never reuses another place's lookup.
bool dome(Addr inputs, Addr block, own::Light& light) {
    Reader r;
    const Addr scene = r.ptr(r.ptr(inputs, 96), 8);
    const Addr sky = r.ptr(scene, 288), texture = r.ptr(sky, 1008);
    if (!r.ok || texture < 0xb0 || r.get<uint32_t>(sky, 1016) != (r.get<uint32_t>(block, 256) & 0xfffff)) return false;
    const Addr h = texture - 0xb0;
    constexpr uint32_t edge = own::Dome::edge;
    if (r.get<uint32_t>(h, 0) != 0x49545242 || r.get<uint32_t>(h, 0x1c) != 0x901 || r.get<uint32_t>(h, 0x30) != 6 ||
        r.get<uint32_t>(h, 0x24) != edge || r.get<uint32_t>(h, 0x28) != edge || (r.get<uint32_t>(h, 0x34) & 7) != 1) return false;
    const uint32_t bytes = r.get<uint32_t>(h, 0x50);
    const Addr start = r.ptr(r.ptr(h, 0x70), 0);
    if (!r.ok || bytes % 6 || bytes / 6 < 1024 || !r.span(start, bytes)) return false;

    // Mip zero is two block-linear groups of eight rows per face. Copy a
    // half-row at a time, ignoring pitch padding and the smaller levels.
    own::Dome current;
    static_assert(edge == 16);
    for (uint32_t face = 0; face < 6; ++face) {
        const Addr src = start + face * (bytes / 6);
        for (uint32_t y = 0; y < edge; ++y) {
            const uint32_t offset = (y / 8) * 512 + (y % 8 / 4) * 128 + y % 4 * 16;
            auto* row = current.rg.data() + (face * edge + y) * edge * 2;
            std::memcpy(row, reinterpret_cast<const void*>(src + offset), 16);
            std::memcpy(row + 16, reinterpret_cast<const void*>(src + offset + 64), 16);
        }
    }
    // This comparison also catches replacement at the same address.
    static thread_local std::shared_ptr<const own::Dome> cached;
    if (!cached || cached->rg != current.rg) cached = std::make_shared<const own::Dome>(current);
    light.dome = cached;
    for (unsigned channel = 0; channel < 2; ++channel) {
        unsigned sum = 0;
        for (unsigned i = 0; i < 4; ++i) {
            const uint32_t x = (edge - 1 + (i & 1)) / 2, y = (edge - 1 + (i >> 1)) / 2;
            sum += current.rg[((2 * edge + y) * edge + x) * 2 + channel];
        }
        light.up_weights[channel] = static_cast<float>(sum) / (4 * 255);
    }
    return true;
}

bool light_block(Addr inputs, own::Light& light) {
    Reader r;
    const Addr holder = r.ptr(inputs, 8);
    if (r.ptr(holder, 0) != kMain + own_addresses().kBufferHolder) return false;
    const Addr ring = r.ptr(holder, 40);
    const auto side = r.get<uint32_t>(ring, 16);
    if (!r.ok || side > 1) return false;
    const auto block = r.get<std::array<uint64_t, 2>>(ring, 24 + 16 * side);
    if (block[1] != 0x130 || !r.span(block[0], block[1])) return false;

    // Direction of travel, direct RGB, viewport/time, upper and lower ambient RGB.
    const auto rows = r.get<std::array<std::array<float, 4>, 7>>(block[0], 0);
    if (!r.ok) return false;
    float length2 = 0;
    for (int i = 0; i < 3; ++i) {
        length2 += rows[0][i] * rows[0][i];
        for (int j : {1, 3, 4})
            if (!(rows[j][i] >= 0 && rows[j][i] <= 1e8f)) return false;
        light.sun_color[i] = rows[1][i];
        // These two rows add to probe radiance. Light stores irradiance, like the sun.
        light.sky_color[i] = rows[3][i] * own::kDomePi;
        light.ground_color[i] = rows[4][i] * own::kDomePi;
    }
    if (rows[1][3] >= 0 && rows[1][3] <= 16) light.sun_mirror = rows[1][3];
    // The last of the sixth row and all of the seventh: the sun through cloth and leaves.
    const auto within = [](float v, float most) { return v >= 0 && v <= most; };
    if (within(rows[5][3], 64) && within(rows[6][0], 16) && within(rows[6][1], 16) && within(rows[6][2], 1) && within(rows[6][3], 16)) {
        light.through_power = rows[5][3];
        light.through_turned = rows[6][0];
        light.through_always = rows[6][1];
        light.through_shade = rows[6][2];
        light.through_bend = rows[6][3];
    }
    if ((luminance(light.sky_color) > 0 || luminance(light.ground_color) > 0) && !dome(inputs, block[0], light)) {
        static std::atomic_flag logged{};
        if (!logged.test_and_set()) NXLOG_W("own", "missing or unsupported dome lookup, using a linear blend of upper and lower light");
    }
    if (length2 > 0) clouds(ring, block[0], light);
    if (length2 == 0 && luminance(light.sun_color) == 0) return true;
    if (!(length2 >= 0.9f && length2 <= 1.1f)) return false;
    const float inverse = -1.0f / std::sqrt(length2);
    for (int i = 0; i < 3; ++i) light.sun_direction[i] = rows[0][i] * inverse;
    return true;
}

// The depth task occupies bytes 8..31 of its caller's 64-byte stack frame. The graph wrapper above it holds
// {inputs, outputs, node data, argument}. Check the links before using optional sky or exposure settings.
Addr argument(Addr task, Addr inputs) {
    Reader r;
    if (r.ptr(task, 56) != inputs || r.ptr(task, 64) != inputs + 24) return 0;
    return r.ptr(task, 80);
}

// The picture of that land comes without the number of a sampler. The one of the dome's lookup, in this view's block, is smooth.
bool land(Addr inputs, Addr arg, own::Light& light) {
    Reader r;
    const Addr ring = r.ptr(r.ptr(inputs, 8), 40), block = r.ptr(ring, 24 + 16 * (r.get<uint32_t>(ring, 16) & 1));
    const auto sampler = r.get<uint32_t>(block, 256) >> 20, mode = r.get<uint32_t>(r.ptr(r.ptr(inputs, 96), 0), 0x33b8);
    Addr texture = 0;
    if (!r.ok || !read_land(arg, mode, sampler, light.shadow_tint, light.land, texture)) return false;
    if (light.land.mask && own_texture_seen) own_texture_seen(light.land.mask, texture);
    return true;
}

float setting(Reader& r, Addr group, unsigned flag) {
    const auto local = r.get<uint8_t>(group, flag);
    return r.get<float>(group, local ? flag - 4 : flag + 32);
}

// The graph supplies the default world probe separately from area-specific probes. It is
// GPU-written. Keep its identity, never a pointer to host texture storage.
uint64_t irradiance(Addr arg) {
    Reader r;
    const Addr object = r.ptr(arg, 48);
    const auto texture = r.get<uint32_t>(arg, 56);
    const auto h = r.get<nvn::be::GuestHeader>(object, 0);
    if (!r.ok || texture > 0xfffff || h.magic != nvn::be::kGuestMagic ||
        h.kind != static_cast<uint32_t>(nvn::be::Texture::kKind) || !h.host) return 0;
    return (uint64_t{own::texture_tag(reinterpret_cast<uint64_t>(h.host))} << 32) | texture;
}

// The deferred pass may be switched off. Read its source settings in this view, not its previous upload.
bool shadow_color(Addr inputs, Addr arg, own::Light& light) {
    Reader r;
    const Addr group = r.ptr(r.ptr(r.ptr(arg, 0), 8), 16);
    if (r.ptr(group, 0) != kMain + own_addresses().kShadowColor) return false;
    const auto enabled = [&](unsigned flag) {
        return r.get<uint8_t>(group, r.get<uint8_t>(group, flag) ? flag - 1 : flag + 30) & 1;
    };
    if (!enabled(90)) return r.ok;
    const auto mode = r.get<uint32_t>(r.ptr(r.ptr(inputs, 96), 0), 0x33b8);
    const auto tint = [&](unsigned flag, unsigned strength, unsigned rate, float* dest, float& rate_out) {
        auto rgb = r.get<std::array<float, 3>>(group, r.get<uint8_t>(group, flag) ? flag - 16 : flag + 48);
        const float intensity = setting(r, group, strength), amount = setting(r, group, rate);
        if (!r.ok || !(intensity >= 0 && intensity <= 16 && amount >= 0 && amount <= 16 && intensity * amount <= 16)) return false;
        for (float x : rgb) if (!(x >= 0 && x <= 1e5f)) return false;
        shade_endpoint(mode, rgb, intensity, amount, dest, rate_out);
        return true;
    };
    own::Light l;
    l.shade_area = setting(r, group, 168);
    if (!r.ok || mode > 16 || !(l.shade_area >= 0 && l.shade_area <= 4) || !tint(352, 248, 456, l.shadow_tint, l.shadow_gain)) return false;
    if (enabled(530)) {
        const float start = setting(r, group, 904), end = setting(r, group, 984), power = setting(r, group, 1064);
        if (!r.ok || !(std::abs(start) < 1e7f && std::abs(end) < 1e7f && power > 0 && power <= 64) ||
            !tint(720, 608, 824, l.distant_tint, l.distant_gain)) return false;
        l.shade_start = start;
        l.shade_inverse_range = 1 / std::max(end - start, 0.001f);
        l.shade_power = power;
    }
    if (!r.ok) return false;
    std::copy_n(l.shadow_tint, 3, light.shadow_tint);
    std::copy_n(l.distant_tint, 3, light.distant_tint);
    light.shade_area = std::max(l.shade_area, 0.01f);
    light.shadow_gain = l.shadow_gain;
    light.distant_gain = l.distant_gain;
    light.shade_start = l.shade_start;
    light.shade_inverse_range = l.shade_inverse_range;
    light.shade_power = l.shade_power;
    return true;
}

// The camera's owner shares this double-buffered storage with light culling and the deferred pass.
// Read the shading records, not the smaller bounding spheres. The last two words name optional local shadows.
struct LocalStats {
    uint32_t counts[4]{}, skipped = 0, unknown = 0, shadows[2]{}, missing = 0, relative = 0;
};
bool local_lights(Addr task, Addr inputs, own::Light& light, LocalStats& stats) {
    Reader r;
    if (r.ptr(inputs, 120) != inputs + 88 || r.ptr(inputs, 88) != kMain + own_addresses().kDepthClosure) return false;
    const Addr owner = r.ptr(inputs, 96);
    if (!owner || r.ptr(owner, 40) != r.ptr(task, 8)) return false;
    const Addr list = r.ptr(owner, 72);
    if (!list || r.ptr(list, 0) != r.ptr(owner, 0)) return false;
    const auto count = r.get<uint32_t>(list, 176), side = r.get<uint32_t>(list, 24);
    if (!r.ok || count > own::kMaxLocalLights || side > 1) return false;
    if (!count) return true;
    const auto block = r.get<std::array<Addr, 2>>(list, 32 + side * 16);
    constexpr unsigned stride = 160;
    if (block[1] < count * stride || !r.span(block[0], count * stride)) return false;

    // Only publish a fully checked list. A guarded read may be abandoned.
    auto& scratch = lamp_scratch().checked;
    unsigned used = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const Addr row = block[0] + stride * i;
        const auto type = r.get<uint32_t>(row, 144);
        const auto v = r.get<std::array<float, 20>>(row, 0);
        if (!r.ok) return false;
        if (type < 1 || type > 4) {
            auto& kinds = lamp_scratch().unknown;
            if (kinds.size() < 32) kinds.insert(type);
            ++stats.unknown;
            continue;
        }
        if (type <= 2 && r.get<uint32_t>(row, 152)) ++stats.shadows[type - 1];
        if (!r.ok) return false;
        const auto sane = [](float x) { return std::abs(x) <= 1e8f; };
        if (!std::all_of(v.begin(), v.end(), sane) || v[3] <= 0 ||
            v[7] < 0 || v[7] > 1 || std::any_of(v.begin() + 16, v.begin() + 20, [](float x) { return x < 0; })) { ++stats.skipped; continue; }
        own::LocalLight l;
        l.kind = static_cast<own::LocalKind>(type);
        l.radius = v[3];
        l.relative = v[7];
        if (type <= 2) {
            l.distance_scale = v[14];
            l.distance_bias = v[15];
        }
        std::copy_n(v.data() + 4, 3, l.position);
        // A lamp can give only a highlight, or only soft light, and to people another share than to the world. The shader puts them together.
        std::copy_n(v.data(), 3, l.color);
        std::copy_n(v.data() + 16, 4, l.gains);
        const float most = std::max(v[16], v[17]) * std::max({1.0f, v[18], v[19]});
        if (!std::all_of(std::begin(l.color), std::end(l.color), [&](float x) { return x >= 0 && x * most <= 1e8f; })) { ++stats.skipped; continue; }
        if (type != 1) {
            const float d = v[8]*v[8] + v[9]*v[9] + v[10]*v[10];
            if (!(d >= 0.9f && d <= 1.1f && (type != 2 || v[12] > 0))) { ++stats.skipped; continue; }
            std::copy_n(v.data() + 8, 3, l.direction);
            if (type == 2) {
                l.cone_scale = v[12];
                l.cone_offset = v[13];
                if (r.get<uint32_t>(row, 152)) {                         // it can throw shadows: the camera that its map is seen with, x, y and w
                    const auto view = r.get<std::array<float, 16>>(row, 80);
                    if (!r.ok) return false;
                    if (std::all_of(view.begin(), view.end(), sane)) {
                        std::copy_n(view.data(), 8, l.box);
                        std::copy_n(view.data() + 12, 4, l.box + 8);
                    }
                }
            } else {
                if (!(v[11] > 0 && v[15] > 0)) { ++stats.skipped; continue; }
                l.half_width = v[11];
                l.half_height = v[15];
                if (type == 3) {
                    const float norm = v[12]*v[12] + v[13]*v[13] + v[14]*v[14];
                    if (!(norm >= 0.9f && norm <= 1.1f)) { ++stats.skipped; continue; }
                    std::copy_n(v.data() + 12, 3, l.right);
                    // Its corners lie along that side and along the front crossed with it. In a few places the front leans towards the side: then we take the
                    // way that the pane itself looks, so that its size and the angles to it are those of its corners.
                    const float lean = v[8]*v[12] + v[9]*v[13] + v[10]*v[14];
                    if (std::abs(lean) > 1e-4f * std::sqrt(d * norm)) {
                        const float high = std::sqrt(std::max(d * norm - lean * lean, 0.0f)), side = std::sqrt(norm);
                        if (!(high > 0.1f)) { ++stats.skipped; continue; }
                        for (int k = 0; k < 3; ++k) {
                            l.direction[k] = (v[8 + k] * norm - v[12 + k] * lean) / (side * high);
                            l.right[k] = v[12 + k] / side;
                        }
                        l.half_width *= side;
                        l.half_height *= high;
                    }
                } else {
                    const auto volume = r.get<std::array<float, 15>>(row, 80);
                    if (!r.ok || !std::all_of(volume.begin(), volume.end(), sane)) { ++stats.skipped; continue; }
                    std::copy_n(volume.data(), 12, l.box);
                    std::copy_n(volume.data() + 12, 3, l.edge);
                }
            }
        }
        // The light list writer sets the relative flag only for intensity unit 5.
        if (l.relative > 0) ++stats.relative;
        ++stats.counts[type - 1];
        scratch[used++] = l;
    }
    light.local.assign(scratch.begin(), scratch.begin() + used);
    return true;
}

// Adapted luminance lives on the GPU. Meter the light instead of reading that image back. Use the view's
// slope, offset, EV limits and compensation from the adaptation pass.
bool exposure(Addr arg, float meter, float& scale) {
    Reader r;
    const Addr settings = r.ptr(arg, 8);
    const auto mode = r.get<uint32_t>(settings, 0);
    const float slope = r.get<float>(settings, 8), offset = r.get<float>(settings, 20);
    const float low = r.get<float>(settings, 32), high = r.get<float>(settings, 44), compensation = r.get<float>(settings, 56);
    if (!r.ok || mode > 5 || !(std::abs(offset) <= 32 && std::abs(compensation) <= 32)) return false;
    float ev = offset;
    if (mode != 1) {
        if (!(slope >= 0 && slope <= 8 && low >= -32 && low <= high && high <= 32)) return false;
        ev = std::clamp(slope * std::log2(meter) + offset, low, high);
    }
    scale = std::exp2(-std::clamp(ev + compensation, -16.0f, 32.0f));
    return true;
}

}  // namespace

bool own_read_light(const ::Ctx& c, own::Light& light) {
    const Addr task = c.x[20], inputs = c.x[21];
    static std::atomic<uint32_t> reads{}, invalid{}, tint_missing{}, exposure_missing{}, land_missing{}, lands{};
    own::Light* const l = &light;
    LocalStats local;
    const bool ok = light_block(inputs, *l);
    if (ok) {
        const Addr arg = argument(task, inputs);
        const float direct = luminance(l->sun_color);
        l->irradiance = irradiance(arg);
        l->environment = true;
        if (!shadow_color(inputs, arg, *l)) ++tint_missing;
        if (arg && !land(inputs, arg, *l)) ++land_missing;
        if (l->land.mask) ++lands;
        const float meter = std::max({1.0f, direct, luminance(l->sky_color), luminance(l->ground_color)});
        if (!exposure(arg, meter, l->exposure)) {
            ++exposure_missing;
            l->exposure = 1 / meter;
        }
        if (!local_lights(task, inputs, *l, local)) ++local.missing;
        static thread_local LocalStats report;
        for (int i = 0; i < 4; ++i) report.counts[i] += local.counts[i];
        for (int i = 0; i < 2; ++i) report.shadows[i] += local.shadows[i];
        report.skipped += local.skipped;
        report.missing += local.missing;
        report.relative += local.relative;
        report.unknown += local.unknown;
        static thread_local unsigned frames;
        if (++frames == 1 || frames % 300 == 0) {
            auto& kinds = lamp_scratch().unknown;
            char names[384]{};
            size_t length = 0;
            for (const uint32_t type : kinds) {
                if (length + 12 > sizeof names) break;
                length += static_cast<size_t>(std::snprintf(names + length, sizeof names - length, " 0x%x", type));
            }
            NXLOG_I("own", "local lights since last report: point %u, spot %u, rectangle %u, box %u, bad values %u, unknown type %u (up to 32 kinds, %zu listed%s), missing list %u, "
                    "without requested local shadows: point %u spot %u, unit 5 relative to exposure %u", report.counts[0], report.counts[1], report.counts[2], report.counts[3],
                    report.skipped, report.unknown, kinds.size(), names, report.missing, report.shadows[0], report.shadows[1], report.relative);
            kinds.clear();
            report = {};
        }
    } else ++invalid;
    if (const auto n = ++reads; n == 1 || n % 300 == 0)
        NXLOG_I("own", "light %u: valid %d, sun (%.3f %.3f %.3f) RGB (%.2f %.2f %.2f), sky %.2f, ground %.2f, exposure if no picture settings %.6g, missing block/tint/EV %u/%u/%u, land in a light of its own %u, not read %u, local lights %zu skipped %u",
                n, int(ok), l->sun_direction[0], l->sun_direction[1], l->sun_direction[2], l->sun_color[0], l->sun_color[1], l->sun_color[2],
                luminance(l->sky_color), luminance(l->ground_color), l->exposure, invalid.load(), tint_missing.load(), exposure_missing.load(), lands.load(), land_missing.load(), l->local.size(), local.skipped + local.unknown);
    return ok;
}

}  // namespace nxrt::games::ObeliskChamber::own_read
