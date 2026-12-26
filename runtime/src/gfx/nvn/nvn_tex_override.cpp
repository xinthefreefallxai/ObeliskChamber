// SPDX-License-Identifier: GPL-3.0-or-later
// Texture content override hook (nxrt/tex_override.h): storage of the hook, the call from the upload path, the re-upload request. Also the
// texture block edit hooks (nxrt/tex_block_edit.h).
#include <atomic>
#include <mutex>
#include <vector>

#include <nxrt/tex_block_edit.h>
#include <nxrt/tex_override.h>

#include "astc2bc7.h"
#include "nvn_gpu.h"
#include "nvn_texdata.h"

namespace nxrt::gfx {
namespace {
std::mutex g_mu;
TexOverrideFn g_fn = nullptr;
void* g_user = nullptr;
std::atomic<bool> g_set{false};
std::atomic<const TexBlockEditHooks*> g_block{nullptr};   // the host's own (static) hooks: read without a lock on the upload paths
}  // namespace

void set_texture_block_edit(const TexBlockEditHooks* hooks) {
    g_block.store(hooks && hooks->match && hooks->edit ? hooks : nullptr, std::memory_order_release);
}

void set_texture_override(TexOverrideFn fn, void* user) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_fn = fn;
        g_user = user;
        g_set.store(fn != nullptr);
    }
    texture_override_changed();
}

void texture_override_changed() { nvn::be::textures_mark_override_candidates_dirty(); }

}  // namespace nxrt::gfx

namespace nxrt::nvn::be {

bool texture_override_active() { return gfx::g_set.load(); }

bool texture_override_apply(const Texture& t, uint32_t w, uint32_t h, std::vector<uint8_t>& bc7) {
    gfx::TexOverrideFn fn;
    void* user;
    {
        std::lock_guard<std::mutex> lk(gfx::g_mu);
        fn = gfx::g_fn;
        user = gfx::g_user;
    }
    if (!fn || !t.mem) return false;
    gfx::TexOverrideReq req;
    req.width = w;
    req.height = h;
    req.tiled = t.mem;
    req.tiled_size = static_cast<size_t>(t.storage_size);
    std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4);
    if (!fn(req, rgba.data(), user)) return false;
    a2b_options opt{};
    opt.quality = A2B_DEFAULT_QUALITY;
    opt.threads = 1;
    opt.allow_opaque_mode6 = 0;
    return a2b_encode_bc7(w, h, rgba.data(), &opt, bc7.data(), bc7.size(), nullptr) == A2B_OK;
}

bool texture_block_edit_active() { return gfx::g_block.load(std::memory_order_relaxed) != nullptr; }

bool texture_block_edit_match(VkFormat format, uint32_t w, uint32_t h) {
    const gfx::TexBlockEditHooks* hk = gfx::g_block.load(std::memory_order_acquire);
    if (!hk) return false;
    gfx::TexBlockReq req;
    req.width = w, req.height = h, req.vk_format = static_cast<int>(format);
    return hk->match(req, hk->user);
}

bool texture_block_edit_apply(VkFormat format, uint32_t w, uint32_t h, std::vector<uint8_t>& blocks) {
    const gfx::TexBlockEditHooks* hk = gfx::g_block.load(std::memory_order_acquire);
    if (!hk) return false;
    gfx::TexBlockReq req;
    req.width = w, req.height = h, req.vk_format = static_cast<int>(format);
    return hk->match(req, hk->user) && hk->edit(req, blocks.data(), blocks.size(), hk->user);
}

}  // namespace nxrt::nvn::be
