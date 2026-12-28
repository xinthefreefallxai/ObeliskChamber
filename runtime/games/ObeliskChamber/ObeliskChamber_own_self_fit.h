// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include "ObeliskChamber_own_reader.h"

namespace nxrt::games::ObeliskChamber::own_read::self_fit {

using V = std::array<double, 3>;
inline V add(V a, V b, double rate) { return {a[0]+rate*b[0], a[1]+rate*b[1], a[2]+rate*b[2]}; }
inline double dot(V a, V b) { return a[0]*b[0] + a[1]*b[1] + a[2]*b[2]; }
inline V cross(V a, V b) { return {a[1]*b[2]-a[2]*b[1], a[2]*b[0]-a[0]*b[2], a[0]*b[1]-a[1]*b[0]}; }
struct Plane {
    V axis;
    double shift;
    double distance(V p) const { return dot(axis, p) + shift; }
};
struct View {
    Plane sides[5];  // no far plane
    V forward;       // horizontal
    double eye;
    Plane horizontal, vertical, depth;
};

inline bool camera(const own::Scene& scene, View& out) {
    const auto* clip = scene.view_projection;
    for (float v : scene.view_projection) if (!std::isfinite(v)) return false;
    const auto row = [&](int off) -> V { return {clip[off], clip[off+1], clip[off+2]}; };
    const V x = row(0), y = row(4), w = row(12);
    const double det = dot(x, cross(y, w)), length = std::hypot(w[0], w[2]);
    if (!(std::abs(det) > 1e-9 && length > 1e-6)) return false;
    V eye = add(add(add({}, cross(y,w), -clip[3]/det), cross(w,x), -clip[7]/det), cross(x,y), -clip[15]/det);
    out.forward = {w[0]/length, 0, w[2]/length};
    out.eye = dot(out.forward, eye);
    // Unjittered homogeneous side planes and the near plane at reversed Z = W.
    for (int i = 0; i < 4; ++i) {
        const double sign = i % 2 ? -1 : 1;
        const double j = scene.jitter[i / 2];
        if (!std::isfinite(j)) return false;
        V a = add(i < 2 ? x : y, w, -j);
        out.sides[i] = {add(w, a, sign), clip[15] + sign * (clip[i < 2 ? 3 : 7] - j * clip[15])};
    }
    out.horizontal = {add(x, w, -scene.jitter[0]), clip[3] - scene.jitter[0] * clip[15]};
    out.vertical = {add(y, w, -scene.jitter[1]), clip[7] - scene.jitter[1] * clip[15]};
    out.depth = {w, clip[15]};
    out.sides[4] = {add(w, row(8), -1), double(clip[15]) - clip[11]};
    return std::isfinite(out.eye);
}

enum class Result { Invalid, Empty, Visible };

// Fit the near portion of the posed bounds after clipping to
// the picture. Measure in the actual axes of the projection. Measuring
// with the inverse turn, as the game does, cuts cheeks and shoulders off.
inline Result fit(const View& view, const std::array<float,3>& lower, const std::array<float,3>& upper, own::SelfShadow& map) {
    V lo{}, hi{}, axis[3];
    for (int i = 0; i < 3; ++i) {
        if (!(std::abs(lower[i]) < 1e7f && std::abs(upper[i]) < 1e7f && upper[i] >= lower[i])) return Result::Invalid;
        lo[i] = std::floor(double(lower[i])*1000) / 1000;
        hi[i] = std::ceil(double(upper[i])*1000) / 1000;
        const auto* r = map.clip + i*4;
        const V a = {r[0],r[1],r[2]};
        const double len = std::sqrt(dot(a,a));
        if (!(len > 0 && std::isfinite(len))) return Result::Invalid;
        axis[i] = add({}, a, 1/len);
    }
    const double middle = (dot(view.forward, lo) + dot(view.forward, hi)) * 0.5;
    const double relax = std::hypot(hi[0]-lo[0], hi[2]-lo[2]) * 0.25 * std::max(0.0, 1.5-(middle-view.eye));
    const Plane back{add({},view.forward,-1),middle+relax};
    constexpr int faces[6][4] = {{0,1,3,2},{4,5,7,6},{0,1,5,4},{2,3,7,6},{0,2,6,4},{1,3,7,5}};
    V low, high;
    low.fill(std::numeric_limits<double>::max());
    high.fill(-std::numeric_limits<double>::max());
    double left = 1, right = -1, bottom = 1, top = -1;
    bool any = false;
    const auto measure = [&](const V& p) {
        const double depth = view.depth.distance(p);
        if (!(depth > 0)) return false;
        const double x = view.horizontal.distance(p) / depth;
        const double y = view.vertical.distance(p) / depth;
        left = std::min(left, x);
        right = std::max(right, x);
        bottom = std::min(bottom, y);
        top = std::max(top, y);
        for (int k = 0; k < 3; ++k) {
            const double d = dot(axis[k], p);
            low[k] = std::min(low[k], d);
            high[k] = std::max(high[k], d);
        }
        any = true;
        return true;
    };
    for (const auto& face : faces) {
        // A convex polygon gains at most one vertex per clipping plane.
        std::array<V,10> a, b;
        for (int i = 0; i < 4; ++i)
            for (int k = 0; k < 3; ++k) a[i][k] = (face[i] & (1<<k)) ? hi[k] : lo[k];
        size_t n = 4;
        for (int i = 0; i < 6 && n >= 3; ++i) {
            const auto& plane = i == 5 ? back : view.sides[i];
            size_t next = 0;
            V start = a[n-1];
            double ds = plane.distance(start);
            for (size_t j = 0; j < n; ++j) {
                const V end = a[j];
                const double de = plane.distance(end);
                if (ds * de < 0) {
                    if (next == b.size()) return Result::Invalid;
                    b[next++] = add(start, add(end, start, -1), ds / (ds-de));
                }
                if (de >= 0) {
                    if (next == b.size()) return Result::Invalid;
                    b[next++] = end;
                }
                ds = de;
                start = end;
            }
            std::copy_n(b.begin(), next, a.begin());
            n = next;
        }
        if (n < 3) continue;
        for (size_t j = 0; j < n; ++j)
            if (!measure(a[j])) return Result::Invalid;
    }
    // A vertex off all six box faces must be the meeting point of
    // three clipping planes. These corners matter when a close-up
    // fills the frame, including when the eye is inside the box.
    const auto plane = [&](int i) -> const Plane& { return i == 5 ? back : view.sides[i]; };
    for (int i = 0; i < 4; ++i) for (int j = i + 1; j < 5; ++j) {
        const auto& a = plane(i);
        const auto& b = plane(j);
        const V ab = cross(a.axis, b.axis);
        for (int k = j + 1; k < 6; ++k) {
            const auto& c = plane(k);
            const double det = dot(ab, c.axis);
            if (std::abs(det) < 1e-12) continue;
            const V p = add(add(add({}, cross(b.axis,c.axis), -a.shift/det),
                                cross(c.axis,a.axis), -b.shift/det), ab, -c.shift/det);
            bool inside = true;
            for (int d = 0; d < 3; ++d) inside &= p[d] >= lo[d] && p[d] <= hi[d];
            if (!inside) continue;
            for (int d = 0; d < 6; ++d) inside &= plane(d).distance(p) >= -1e-8;
            if (inside && !measure(p)) return Result::Invalid;
        }
    }
    if (!any) return Result::Empty;
    // Keep the game's extra metre toward the lamp, with reversed depth.
    if (high[0]-low[0] < 1e-5 || high[1]-low[1] < 1e-5) return Result::Invalid;
    for (int k = 0; k < 3; ++k) {
        const double scale = (k == 2 ? 1.0 : 2.0) / (high[k]-low[k]+(k == 2 ? 1 : 0));
        for (int j = 0; j < 3; ++j) map.clip[k*4+j] = static_cast<float>(scale*axis[k][j]);
        map.clip[k*4+3] = static_cast<float>(-low[k]*scale - (k == 2 ? 0 : 1));
    }
    map.width = static_cast<float>(std::clamp((right-left)*0.5, 0.0, 1.0));
    map.height = static_cast<float>(std::clamp((top-bottom)*0.5, 0.0, 1.0));
    return Result::Visible;
}
}  // namespace nxrt::games::ObeliskChamber::own_read::self_fit
