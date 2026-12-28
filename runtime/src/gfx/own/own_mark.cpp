// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_mark_key (own_mark.h): the steps of one mark, each at a present, and the text that goes with its pictures.
#include "own_mark.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/game.h"
#include "nxrt/gfx.h"
#include "nxrt/log.h"
#include "nxrt/mod_notice.h"
#include "nxrt/own_scene.h"
#include "nxrt/render_status.h"

namespace nxrt::own {
namespace detail {
std::atomic<bool> g_marking{false};
}
std::atomic<std::vector<std::string> (*)()> where{nullptr};
namespace {
constexpr const char* kTag = "own";
constexpr uint32_t kPatience = 120;       // presents that a step may wait: for another screenshot, or for the game's scene to be back
using Clock = std::chrono::steady_clock;

enum class Step : uint8_t { Pressed, Ours, Game, Later };
struct Moment {                           // the render thread's, but for what mark_pressed sets before g_marking
    Step step = Step::Pressed;
    uint32_t waited = 0, since = 0;       // presents: in this step without its picture, and since game.png
    std::filesystem::path folder;
    size_t number = 0;
    std::string when, pictures, camera, size, places;
    Clock::time_point first;
} g_mark;

std::mutex g_mutex;                       // for the next two
std::filesystem::path g_into;
std::vector<std::string> g_writing;

std::string utf8(const std::filesystem::path& p) {
    const std::u8string s = p.u8string();
    return {s.begin(), s.end()};
}

template <class... T>
std::string text(const char* format, T... values) {
    char b[400];
    std::snprintf(b, sizeof b, format, values...);
    return b;
}

void say(int level, const std::string& what) {
    modnotice::post(modnotice::kHostOwner, level, what.c_str());
    NXLOG_I(kTag, "mark: %s", what.c_str());
}

std::filesystem::path marks_folder() {
    {
        const std::lock_guard<std::mutex> lk(g_mutex);
        if (!g_into.empty()) return g_into;
    }
    wchar_t exe[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    return (n == 0 || n >= MAX_PATH ? std::filesystem::current_path() : std::filesystem::path(exe).parent_path()) / "marks";
}

bool make_folder(Moment& m) {
    std::error_code ec;
    const std::filesystem::path all = marks_folder();
    std::filesystem::create_directories(all, ec);
    if (ec) return false;
    m.number = 1;
    for (std::filesystem::directory_iterator i(all, ec), end; !ec && i != end; i.increment(ec)) m.number += i->is_directory(ec);
    SYSTEMTIME t;
    GetLocalTime(&t);
    m.when = text("%04u-%02u-%02u_%02u-%02u-%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    for (int i = 1; i < 100; ++i) {      // two in one second
        m.folder = all / (i == 1 ? m.when : m.when + "_" + std::to_string(i));
        if (std::filesystem::create_directory(m.folder, ec)) return true;
        if (ec) return false;
    }
    return false;
}

// This present's picture. False: somebody else's screenshot comes first.
bool shoot(gfx::Renderer& r, const char* name, const std::string& what) {
    const std::string path = utf8(g_mark.folder / name);
    {
        const std::lock_guard<std::mutex> lk(g_mutex);
        g_writing.push_back(path);       // before the request: the answer can come at once
    }
    if (!r.request_screenshot_if_idle(path, false)) {
        const std::lock_guard<std::mutex> lk(g_mutex);
        std::erase(g_writing, path);
        return false;
    }
    if (g_mark.pictures.empty()) {
        g_mark.first = Clock::now();
        if (const auto ask = where.load(std::memory_order_acquire))
            for (const std::string& p : ask()) g_mark.places += "  " + p + "\n";
    }
    const double ms = std::chrono::duration<double, std::milli>(Clock::now() - g_mark.first).count();
    g_mark.pictures += text("%-15s %5.0f ms  ", name, ms) + what + "\n";
    g_mark.size = text("%u x %u", r.extent().width, r.extent().height);
    return true;
}

// What the game's picture is, by what was said of its frame. later: it is the settled one.
const char* the_games(Shown shown, bool later) {
    if (shown == Shown::Held) return "the game's, as it kept it: it draws no scene now";   // it keeps its own scene, from before the place for ours
    if (shown <= Shown::No3D) return "the game's, but it has no 3D scene: a load, a film or a page came up";
    return later ? "the game's, settled. What moves has moved on" : "the game's";
}

std::string setting(const char* section, const char* key) {
    const std::string v = config_get_str(section, key, "");
    return std::string("  [") + section + "] " + key + " = " + (v.empty() ? "(default)" : v) + "\n";
}

std::string facts() {
    const Moment& m = g_mark;
    std::string s = text("mark %zu, ", m.number) + m.when + "\n\npictures, from the first one on\n" + m.pictures + "\npicture " + m.size + "\n";
    const render_status::Snapshot u = render_status::snapshot();
    if (u.seen)
        s += text("the game's upscaler %s, %d x %d to %d x %d%s%s\n", render_status::backend_name(u.actual), u.render_w, u.render_h, u.output_w, u.output_h,
                  u.fallback ? ", in place of the one asked for: " : "", u.fallback ? u.reason : "");
    s += m.camera.empty() ? "camera not known: no scene of ours was drawn\n" : m.camera;
    s += "\nplace, by the lists in use of what stands there\n" + (m.places.empty() ? "  not known\n" : m.places) + "\nsettings\n";
    constexpr const char* kKeys[][2] = {{"fefw", "save_slot"}, {"fefw", "quality"}, {"fefw", "render"}, {"fefw", "render_ratio"}, {"am", "operation_mode"},
                                        {"am", "graphics_scale"}, {"dlss", "upscaler"}, {"dlss", "frame_gen"}, {"hdr", "mode"}, {"gfx", "own_renderer_only"},
                                        {"gfx", "own_renderer_uncalled"}, {"gfx", "own_renderer_parts"}};
    for (const auto& k : kKeys) s += setting(k[0], k[1]);
#ifdef NXRT_BUILD_COMMIT
    s += "our program " NXRT_BUILD_COMMIT "\n";
#else
    s += "our program: its commit is not known\n";
#endif
    s += "game build " + game::main_build_id() + "\n\nfiles that the game opened or read for the first time, the newest last\n";
    for (const std::string& f : diag_recent_files()) s += "  " + f + "\n";
    return s;
}

// The last step. why: what there is to know besides the pictures.
void finish(const std::string& why, bool good = true) {
    Moment& m = g_mark;
    if (!why.empty()) m.pictures += why + "\n";
    if (!m.folder.empty()) {
        const std::string s = facts();
        FILE* f = _wfopen((m.folder / "mark.txt").c_str(), L"wb");
        const bool written = f && std::fwrite(s.data(), 1, s.size(), f) == s.size();
        if (f) good &= std::fclose(f) == 0;
        good &= written;
    }
    if (good) say(modnotice::kLevelSuccess, text("marked %zu", m.number));
    else say(modnotice::kLevelWarning, "the mark is not whole: " + (why.empty() ? std::string("its text could not be written") : why));
    detail::g_marking.store(false, std::memory_order_release);
}

// The eye is the point that all three of x, y and w leave at zero, whatever the jitter. w grows by one each meter ahead.
std::string camera_of(const Scene& s) {
    const float* v = s.view_projection;
    const float *x = v, *y = v + 4, *w = v + 12;
    const auto cross = [](const float* a, const float* b, double* o) {
        for (int i = 0; i < 3; ++i) o[i] = double(a[(i + 1) % 3]) * b[(i + 2) % 3] - double(a[(i + 2) % 3]) * b[(i + 1) % 3];
    };
    double yw[3], wx[3], xy[3];
    cross(y, w, yw);
    cross(w, x, wx);
    cross(x, y, xy);
    const double d = x[0] * yw[0] + x[1] * yw[1] + x[2] * yw[2], ahead = std::hypot(double(w[0]), double(w[1]), double(w[2]));
    std::string t = text("our scene %u x %u, view %016llx\n", s.width, s.height, static_cast<unsigned long long>(s.view_id));
    if (d != 0 && ahead > 0) {
        double eye[3], up[3];
        for (int i = 0; i < 3; ++i) {
            eye[i] = -(x[3] * yw[i] + y[3] * wx[i] + w[3] * xy[i]) / d;
            up[i] = y[i] - w[i] * (y[0] * w[0] + y[1] * w[1] + y[2] * w[2]) / (ahead * ahead);   // without the jitter
        }
        t += text("camera at %.3f %.3f %.3f, looks to %.4f %.4f %.4f, %.2f degrees from top to bottom\n", eye[0], eye[1], eye[2], w[0] / ahead, w[1] / ahead,
                  w[2] / ahead, 2 * std::atan(ahead / std::hypot(up[0], up[1], up[2])) * 57.29577951308232);
    }
    t += "its rows";
    for (int i = 0; i < 16; ++i) t += text(i % 4 ? " %.7g" : ", %.7g", v[i]);
    return t + "\n";
}
}  // namespace

void marks_into(std::filesystem::path folder) {
    const std::lock_guard<std::mutex> lk(g_mutex);
    g_into = std::move(folder);
}

void mark_pressed() {
    if (!enabled() || marking()) return;
    if (view() != View::Own) {
        say(modnotice::kLevelWarning, "a mark begins with our picture: show it first");
        return;
    }
    g_mark = {};
    detail::g_marking.store(true, std::memory_order_release);
}

void mark_scene(const Scene& scene) {
    if (g_mark.step <= Step::Ours) g_mark.camera = camera_of(scene);
}

void mark_present(gfx::Renderer& r, const MarkPresent& now) {
    Moment& m = g_mark;
    const bool changed = view() != (m.step <= Step::Ours ? View::Own : View::Game);
    if (changed) return finish("the view was changed meanwhile", false);
    if (++m.waited > kPatience) {
        if (m.step >= Step::Game) set_view(View::Own);
        return finish(m.step == Step::Game ? "the game's scene did not come back" : "another screenshot was always first", false);
    }
    switch (m.step) {
        case Step::Pressed:               // the next one is the first whose scene mark_scene sees from the start
            if (!make_folder(m)) {
                m.folder.clear();
                return finish("the folder could not be made", false);
            }
            m.step = Step::Ours;
            break;
        case Step::Ours:
            if (!now.ours) {
                if (shoot(r, "game.png", std::string("ours was not shown: ") + shown_name(now.shown))) finish("");
                return;
            }
            if (!shoot(r, "ours.png", shown_name(now.shown))) return;
            m.step = Step::Game;
            set_view(View::Game);
            break;
        case Step::Game:
            if (now.ours || !shoot(r, "game.png", the_games(now.shown, false))) return;   // ours: the frame was begun before the view changed
            m.step = Step::Later;
            break;
        case Step::Later:
            if (++m.since < kMarkSettles) {
                m.waited = 0;
                return;
            }
            if (!shoot(r, "game_later.png", the_games(now.shown, true))) return;
            set_view(View::Own);
            return finish("");
    }
    m.waited = 0;
}

bool mark_written(bool ok, const std::string& path) {
    {
        const std::lock_guard<std::mutex> lk(g_mutex);
        if (!std::erase(g_writing, path)) return false;
    }
    if (!ok) say(modnotice::kLevelWarning, "a picture of the mark could not be saved");
    return true;
}

}  // namespace nxrt::own
