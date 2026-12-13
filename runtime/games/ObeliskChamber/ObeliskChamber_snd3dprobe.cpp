// SPDX-License-Identifier: GPL-3.0-or-later
// Fire Emblem: Fortune's Weave, LOCAL debug probe for positional audio research ([fefw] snd3d_trace, off by default; not for a PR).
// Question: where is the game's sound listener (camera or character), and how much height do 3D sounds have relative to it?
// Entry hooks (each needs `entryhook 0x71<addr>` in the test build's main.sites; each logs its first call):
//   0x100770 snd listener position (s0 s1 s2 = x y z)          0x100790 snd listener angle (s0 = degrees)
//   0x101600 snd listener pose (s0..s3 = x y z angle)          0x100510 snd voice position (x1 = Vec3*), 0x100570 (s0 s1 s2)
//   0x277280 atk 3D engine ambient update per actor (x3 = actor position, float x y z)
//   0x7c5f90 render camera GetViewMatrix (x0 = the camera; yaw/pitch degrees at +0x54/+0x58, view matrix at +0xa0, layout from the local
//            decomp's camera header, checked at run time: the matrix must be a rotation plus translation or the camera is skipped)
// Every 500 ms one summary line: listener, camera (from the temporal upscaler's G-buffer camera, when a temporal mode is on), then up to
// 12 actors seen in the window: position, offset from the listener (horizontal distance, height, elevation in degrees, world azimuth),
// and elevation as seen from the busiest render camera ("cel"); each render camera called in the window with its eye, forward, yaw, pitch
// and distance from the listener (d). The hooks never change what the game does.
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <mutex>

#include "nxrt/abi.h"
#include "nxrt/config.h"
#include "nxrt/hooks.h"
#include "nxrt/log.h"

namespace nxrt::extras {
bool temporal_debug_camera(float pos[3], float fwd[3]);   // temporal.cpp (local probe addition)
}

namespace nxrt::games::ObeliskChamber {

namespace {

constexpr const char* kTag = "fefw.snd3d";
constexpr uint64_t kListenerPos = 0x100770, kListenerAngle = 0x100790, kListenerPose = 0x101600;
constexpr uint64_t kVoicePosVec = 0x100510, kVoicePosXYZ = 0x100570, kAmbient = 0x277280, kCamView = 0x7c5f90;
constexpr int kMaxLines = 20000, kMaxActors = 12;

bool peek(uint64_t addr, void* out, size_t n) {
    SIZE_T got = 0;
    return addr && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(addr)), out, n, &got) && got == n;
}

struct Actor { uint64_t key; float p[3]; };
struct State {
    std::mutex mu;
    float lis[3] = {}, angle = 0;
    bool have_lis = false;
    uint64_t ambient = 0, voice_pos = 0, listener_sets = 0;
    Actor actors[kMaxActors];
    int n_actors = 0;
    int64_t window_start = 0;
    int lines = 0;
};

// Render cameras seen through GetViewMatrix (several exist: scene, UI, ...); the summary lists each one called in the window.
struct Cam { uint64_t key; float eye[3], fwd[3], yaw, pitch; uint64_t calls; int bad; };
constexpr int kMaxCams = 6;
std::mutex g_cam_mu;
Cam g_cams[kMaxCams];
int g_ncams = 0;
std::atomic<uint64_t> g_cam_bad{0};

// m = 16 floats as stored; the last row is 0 0 0 1 or 0 0 0 0. Tries both layouts: rotation rows R and translation t with eye = -R^T t; forward = -R row 2 (looking down -z).
bool decode_view(const float* m, float eye[3], float fwd[3]) {
    for (int layout = 0; layout < 2; ++layout) {
        auto at = [&](int r, int c) { return layout == 0 ? m[r * 4 + c] : m[c * 4 + r]; };
        if (std::fabs(at(3, 0)) > 1e-3f || std::fabs(at(3, 1)) > 1e-3f || std::fabs(at(3, 2)) > 1e-3f || (std::fabs(at(3, 3) - 1.0f) > 1e-3f && std::fabs(at(3, 3)) > 1e-3f)) continue;   // the game stores 0 there (a 3x4 in a 4x4)
        bool ortho = true;
        for (int r = 0; r < 3 && ortho; ++r) {
            const float len = at(r, 0) * at(r, 0) + at(r, 1) * at(r, 1) + at(r, 2) * at(r, 2);
            if (std::fabs(len - 1.0f) > 0.02f) ortho = false;
        }
        if (!ortho) continue;
        for (int i = 0; i < 3; ++i) {
            eye[i] = -(at(0, i) * at(0, 3) + at(1, i) * at(1, 3) + at(2, i) * at(2, 3));
            fwd[i] = -at(2, i);
        }
        return true;
    }
    return false;
}

State& st() { static State s; return s; }

std::atomic<bool> g_first[7];
void first_call(int i, const char* what) {
    if (!g_first[i].exchange(true, std::memory_order_relaxed)) NXLOG_I(kTag, "first call of the %s hook", what);
}

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

constexpr float kDeg = 57.29578f;

// Called with the lock held.
void maybe_flush(State& s) {
    const int64_t t = now_ms();
    if (s.window_start == 0) { s.window_start = t; return; }
    if (t - s.window_start < 500) return;
    s.window_start = t;
    if (s.lines >= kMaxLines) return;
    // the busiest valid camera of the window is the reference for "cel"; every called camera is listed
    float cp[3] = {}, cf[3] = {};
    bool cam = false;
    char cams[1024];
    int cn = 0;
    cams[0] = 0;
    {
        std::lock_guard<std::mutex> lk(g_cam_mu);
        uint64_t best = 0;
        for (int i = 0; i < g_ncams; ++i) {
            Cam& k = g_cams[i];
            if (k.calls == 0) continue;
            if (cn < static_cast<int>(sizeof cams) - 200)
                cn += std::snprintf(cams + cn, sizeof cams - cn, " {%llx n%llu eye(%.1f %.1f %.1f) fwd(%.2f %.2f %.2f) yaw %.1f pitch %.1f d%.1f}",
                                    static_cast<unsigned long long>(k.key & 0xffffff), static_cast<unsigned long long>(k.calls), k.eye[0], k.eye[1], k.eye[2],
                                    k.fwd[0], k.fwd[1], k.fwd[2], k.yaw, k.pitch,
                                    std::sqrt((k.eye[0] - s.lis[0]) * (k.eye[0] - s.lis[0]) + (k.eye[1] - s.lis[1]) * (k.eye[1] - s.lis[1]) +
                                              (k.eye[2] - s.lis[2]) * (k.eye[2] - s.lis[2])));
            if (k.calls > best) { best = k.calls; cam = true; for (int j = 0; j < 3; ++j) { cp[j] = k.eye[j]; cf[j] = k.fwd[j]; } }
            k.calls = 0;
        }
    }
    char buf[4096];
    int n = std::snprintf(buf, sizeof buf, "lis %s(%.1f %.1f %.1f) ang %.1f | cam %s(%.1f %.1f %.1f) fwd(%.2f %.2f %.2f) | cams%s | sets %llu amb %llu vpos %llu | %d actors:",
                          s.have_lis ? "" : "?", s.lis[0], s.lis[1], s.lis[2], s.angle, cam ? "" : "?", cp[0], cp[1], cp[2], cf[0], cf[1], cf[2], cams,
                          static_cast<unsigned long long>(s.listener_sets), static_cast<unsigned long long>(s.ambient),
                          static_cast<unsigned long long>(s.voice_pos), s.n_actors);
    for (int i = 0; i < s.n_actors && n > 0 && n < static_cast<int>(sizeof buf) - 160; ++i) {
        const float* p = s.actors[i].p;
        const float dx = p[0] - s.lis[0], dy = p[1] - s.lis[1], dz = p[2] - s.lis[2];
        const float h = std::sqrt(dx * dx + dz * dz);
        float ce = 0;
        if (cam) {
            const float ex = p[0] - cp[0], ey = p[1] - cp[1], ez = p[2] - cp[2];
            ce = std::atan2(ey, std::sqrt(ex * ex + ez * ez)) * kDeg;
        }
        n += std::snprintf(buf + n, sizeof buf - n, " [(%.1f %.1f %.1f) h%.1f dy%+.1f el%+.0f az%+.0f cel%+.0f]", p[0], p[1], p[2], h, dy,
                           std::atan2(dy, h) * kDeg, std::atan2(dx, dz) * kDeg, ce);
    }
    NXLOG_I(kTag, "%s", buf);
    ++s.lines;
    s.ambient = s.voice_pos = s.listener_sets = 0;
    s.n_actors = 0;
}

void set_listener(const float* p, const float* angle) {
    State& s = st();
    std::lock_guard<std::mutex> lk(s.mu);
    if (p) { for (int i = 0; i < 3; ++i) s.lis[i] = p[i]; s.have_lis = true; }
    if (angle) s.angle = *angle;
    ++s.listener_sets;
    maybe_flush(s);
}

int hook_lis_pos(::Ctx* c, uint64_t, void*) {
    first_call(0, "listener position");
    const float p[3] = {c->v[0].f[0], c->v[1].f[0], c->v[2].f[0]};
    set_listener(p, nullptr);
    return 0;
}
int hook_lis_angle(::Ctx* c, uint64_t, void*) {
    first_call(1, "listener angle");
    const float a = c->v[0].f[0];
    set_listener(nullptr, &a);
    return 0;
}
int hook_lis_pose(::Ctx* c, uint64_t, void*) {
    first_call(2, "listener pose");
    const float p[3] = {c->v[0].f[0], c->v[1].f[0], c->v[2].f[0]};
    const float a = c->v[3].f[0];
    set_listener(p, &a);
    return 0;
}
int hook_voice_pos(::Ctx*, uint64_t, void*) {
    first_call(3, "voice position");
    State& s = st();
    std::lock_guard<std::mutex> lk(s.mu);
    ++s.voice_pos;
    return 0;
}
int hook_voice_pos_xyz(::Ctx*, uint64_t, void*) {
    first_call(4, "voice position xyz");
    State& s = st();
    std::lock_guard<std::mutex> lk(s.mu);
    ++s.voice_pos;
    return 0;
}
int hook_ambient(::Ctx* c, uint64_t, void*) {
    first_call(5, "atk ambient update");
    float p[3];
    if (!peek(c->x[3], p, sizeof p)) return 0;
    State& s = st();
    std::lock_guard<std::mutex> lk(s.mu);
    ++s.ambient;
    int i = 0;
    for (; i < s.n_actors; ++i) if (s.actors[i].key == c->x[3]) break;
    if (i == s.n_actors && s.n_actors < kMaxActors) ++s.n_actors;
    if (i < s.n_actors) { s.actors[i].key = c->x[3]; for (int k = 0; k < 3; ++k) s.actors[i].p[k] = p[k]; }
    maybe_flush(s);
    return 0;
}

int hook_cam_view(::Ctx* c, uint64_t, void*) {
    first_call(6, "render camera view matrix");
    const uint64_t cam = c->x[0];
    float hdr[2], m[16], eye[3], fwd[3];
    if (!peek(cam + 0x54, hdr, sizeof hdr) || !peek(cam + 0xa0, m, sizeof m)) return 0;
    const bool ok = decode_view(m, eye, fwd);
    if (!ok) {
        const uint64_t b = g_cam_bad.fetch_add(1, std::memory_order_relaxed) + 1;
        if ((b & (b - 1)) == 0)
            NXLOG_I(kTag, "camera 0x%llx: view matrix at +0xa0 is not rotation+translation (%llu so far): %.3f %.3f %.3f %.3f / %.3f %.3f %.3f %.3f / "
                    "%.3f %.3f %.3f %.3f / %.3f %.3f %.3f %.3f", static_cast<unsigned long long>(cam), static_cast<unsigned long long>(b), m[0], m[1],
                    m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15]);
        return 0;
    }
    std::lock_guard<std::mutex> lk(g_cam_mu);
    int i = 0;
    for (; i < g_ncams; ++i) if (g_cams[i].key == cam) break;
    if (i == g_ncams) {
        if (g_ncams == kMaxCams) return 0;
        ++g_ncams;
        g_cams[i] = Cam{};
        g_cams[i].key = cam;
        NXLOG_I(kTag, "new render camera 0x%llx: eye %.1f %.1f %.1f, forward %.2f %.2f %.2f, yaw %.1f pitch %.1f", static_cast<unsigned long long>(cam),
                eye[0], eye[1], eye[2], fwd[0], fwd[1], fwd[2], hdr[0], hdr[1]);
    }
    Cam& k = g_cams[i];
    for (int j = 0; j < 3; ++j) { k.eye[j] = eye[j]; k.fwd[j] = fwd[j]; }
    k.yaw = hdr[0];
    k.pitch = hdr[1];
    ++k.calls;
    return 0;
}

}  // namespace

void snd3dprobe_start(uint64_t base) {
    if (!config_get_bool("fefw", "snd3d_trace", false)) return;
    hook_add_entry(base + kListenerPos, &hook_lis_pos);
    hook_add_entry(base + kListenerAngle, &hook_lis_angle);
    hook_add_entry(base + kListenerPose, &hook_lis_pose);
    hook_add_entry(base + kVoicePosVec, &hook_voice_pos);
    hook_add_entry(base + kVoicePosXYZ, &hook_voice_pos_xyz);
    hook_add_entry(base + kAmbient, &hook_ambient);
    hook_add_entry(base + kCamView, &hook_cam_view);
    NXLOG_I(kTag, "[fefw] snd3d_trace on: listener and 3D sound positions logged every 500 ms (needs the test build's entry hook sites)");
}

}  // namespace nxrt::games::ObeliskChamber
