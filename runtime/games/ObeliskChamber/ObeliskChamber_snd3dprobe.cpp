// SPDX-License-Identifier: GPL-3.0-or-later
// Fire Emblem: Fortune's Weave, LOCAL debug probe for positional audio research ([fefw] snd3d_trace, off by default; not for a PR).
// Question: where is the game's sound listener (camera or character), and how much height do 3D sounds have relative to it?
// Entry hooks (each needs `entryhook 0x71<addr>` in the test build's main.sites; each logs its first call):
//   0x100770 snd listener position (s0 s1 s2 = x y z)          0x100790 snd listener angle (s0 = degrees)
//   0x101600 snd listener pose (s0..s3 = x y z angle)          0x100510 snd voice position (x1 = Vec3*), 0x100570 (s0 s1 s2)
//   0x277280 atk 3D engine ambient update per actor (x3 = actor position, float x y z)
// Every 500 ms one summary line: listener, camera (from the temporal upscaler's G-buffer camera, when a temporal mode is on), then up to
// 12 actors seen in the window: position, offset from the listener (horizontal distance, height, elevation in degrees, world azimuth),
// and elevation as seen from the camera. The hooks never change what the game does.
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
constexpr uint64_t kVoicePosVec = 0x100510, kVoicePosXYZ = 0x100570, kAmbient = 0x277280;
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
State& st() { static State s; return s; }

std::atomic<bool> g_first[6];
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
    float cp[3] = {}, cf[3] = {};
    const bool cam = nxrt::extras::temporal_debug_camera(cp, cf);
    char buf[4096];
    int n = std::snprintf(buf, sizeof buf, "lis %s(%.1f %.1f %.1f) ang %.1f | cam %s(%.1f %.1f %.1f) fwd(%.2f %.2f %.2f) | sets %llu amb %llu vpos %llu | %d actors:",
                          s.have_lis ? "" : "?", s.lis[0], s.lis[1], s.lis[2], s.angle, cam ? "" : "?", cp[0], cp[1], cp[2], cf[0], cf[1], cf[2],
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

}  // namespace

void snd3dprobe_start(uint64_t base) {
    if (!config_get_bool("fefw", "snd3d_trace", false)) return;
    hook_add_entry(base + kListenerPos, &hook_lis_pos);
    hook_add_entry(base + kListenerAngle, &hook_lis_angle);
    hook_add_entry(base + kListenerPose, &hook_lis_pose);
    hook_add_entry(base + kVoicePosVec, &hook_voice_pos);
    hook_add_entry(base + kVoicePosXYZ, &hook_voice_pos_xyz);
    hook_add_entry(base + kAmbient, &hook_ambient);
    NXLOG_I(kTag, "[fefw] snd3d_trace on: listener and 3D sound positions logged every 500 ms (needs the test build's entry hook sites)");
}

}  // namespace nxrt::games::ObeliskChamber
