// SPDX-License-Identifier: GPL-3.0-or-later
// Binds nxp.capture (nxrt/mod_nxp.h) to the renderer's presented-frame PNG path.
//
// request_screenshot() writes the frame that ends after the call and has a single
// path slot, so this sink keeps one request in the renderer at a time; the
// service queues the rest. The completion hook carries the path, which is how a
// capture the game itself requested (album, photo mode) is told apart from ours.
// Ported from EmblemWeave (github.com/XiONDiGiTaL/EmblemWeave, commit 2edf96c, GPL-3.0-or-later) by XiØN; adapted to this runtime.
#include <mutex>
#include <string>
#include <utility>

#include "nxrt/gfx.h"
#include "nxrt/mod_nxp.h"

namespace nxrt::gfx {
namespace {

std::mutex g_mu;
Renderer* g_renderer = nullptr;
std::string g_expected;     // the path this sink asked for, empty when nothing is in flight
nxrt::nxmod::nxp::CaptureDone g_done;
bool g_in_flight = false;

}  // namespace

void nxp_capture_bind_renderer(Renderer* renderer) {
    if (!renderer) return;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_renderer = renderer;
    }
    renderer->set_capture_done_hook([](bool ok, const std::string& path) {
        nxrt::nxmod::nxp::CaptureDone done;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            // A path we did not ask for belongs to the game or the album: its
            // completion must not resolve a plugin's request.
            if (!g_in_flight || path != g_expected) return;
            done = std::move(g_done);
            g_done = nullptr;
            g_expected.clear();
            g_in_flight = false;
        }
        if (done) done(ok);
    });
    nxrt::nxmod::nxp::capture_bind([](const std::string& path, nxrt::nxmod::nxp::CaptureDone done) {
        Renderer* r = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            r = g_renderer;
        }
        // The renderer holds one screenshot at a time. A screenshot already
        // requested or in progress makes this request fail now rather than
        // overwrite its path (checked and set under the renderer's slot lock).
        if (!r) return false;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_expected = path;
            g_done = std::move(done);
            g_in_flight = true;
        }
        if (r->request_screenshot_if_idle(path)) return true;
        std::lock_guard<std::mutex> lk(g_mu);
        g_expected.clear();
        g_done = nullptr;
        g_in_flight = false;
        return false;
    });
}

void nxp_capture_unbind_renderer(Renderer* renderer) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_renderer || g_renderer != renderer) return;
        g_renderer = nullptr;
        g_in_flight = false;
        g_expected.clear();
        g_done = nullptr;
    }
    renderer->set_capture_done_hook(nullptr);
    nxrt::nxmod::nxp::capture_unbind();
}

}  // namespace nxrt::gfx
