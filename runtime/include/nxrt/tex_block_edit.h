// SPDX-License-Identifier: GPL-3.0-or-later
// Texture block edit: lets the host change the blocks of a block-compressed game texture that the PC uses as the game stores it (BC1..BC7
// uploaded as they are, no transcode), before they reach the GPU. Used by fefw's ultrawide option for the world map art's soft edge
// (games/ObeliskChamber/ObeliskChamber_wide.cpp): the alpha of its mask texture's outer columns is faded. Unlike tex_override.h (small BC7
// icons replaced as RGBA8) and tex_edit.h (ASTC textures, RGBA8 per level, re-encoded), the host sees the linear blocks themselves and edits
// them in place: no decode or encode by the runtime.
//
// How it runs (src/gfx/nvn/nvn_texdata.cpp, nvn_gpu_texture.cpp):
//   * prepare_texture asks `match` for every single-level, single-layer 2D texture it uploads as stored, and calls `edit` on its linear blocks
//     when the answer is yes. A texture `match` answers yes for is never untiled on the GPU (gpu_untile), so its blocks always pass the CPU.
//   * Set the hooks before the game loads the textures they are for: a texture uploaded before is not uploaded again.
// Both callbacks may run on any thread (render thread, background texture jobs) and must be quick and thread safe.
#pragma once
#include <cstddef>
#include <cstdint>

namespace nxrt::gfx {

struct TexBlockReq {
    uint32_t width = 0, height = 0;   // texels
    int vk_format = 0;                // the VkFormat the texture is uploaded in (e.g. 138 = VK_FORMAT_BC3_SRGB_BLOCK)
};

struct TexBlockEditHooks {
    // Cheap: true when the host wants to edit this texture's blocks.
    bool (*match)(const TexBlockReq& req, void* user) = nullptr;
    // Edits the texture's linear blocks in place: rows of ceil(width / 4) blocks, ceil(height / 4) rows, in the storage's row order (the game's UI
    // textures are stored upside down). Returns true when it changed them (logged once per texture).
    bool (*edit)(const TexBlockReq& req, uint8_t* blocks, size_t size, void* user) = nullptr;
    void* user = nullptr;
};

// The runtime keeps the pointer, not a copy: `hooks` must stay valid until removed (a static). nullptr removes the hooks.
void set_texture_block_edit(const TexBlockEditHooks* hooks);

}  // namespace nxrt::gfx
