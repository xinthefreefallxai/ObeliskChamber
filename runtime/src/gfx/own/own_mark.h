// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_mark_key: one press while our picture is shown keeps the moment for somebody who compares the two looks. A folder marks/<time> gets ours.png, game.png
// (the game's next picture of the same scene), game_later.png (the game's half a second on, when what its upscaler and its exposure carry from picture to
// picture has settled) and mark.txt: when, where, the camera, the settings. Then our picture is back. Where ours was not the one shown there is game.png alone, and
// mark.txt says why. The pictures are the game's, so the folder never goes anywhere by itself.
#pragma once
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>

#include "nxrt/own_takeover.h"

namespace nxrt::gfx {
class Renderer;
}

namespace nxrt::own {

struct Scene;

void mark_pressed();                      // the key. Any thread
void mark_scene(const Scene& scene);      // while marking: the scene that ours is drawn of. The render thread
struct MarkPresent {
    bool ours = false;                    // this picture has ours in all of it, and nothing of the game's scene over it
    Shown shown = Shown::Nothing;         // what was said of the frame
};
void mark_present(gfx::Renderer& renderer, const MarkPresent& now);   // while marking: once the renderer has begun this picture of the game's. The render thread
// The renderer has written a screenshot, or could not. True: it was one of a mark. Any thread
bool mark_written(bool ok, const std::string& path);
void marks_into(std::filesystem::path folder);   // for the tests. Empty: marks beside the program
constexpr uint32_t kMarkSettles = 30;     // presents from game.png to game_later.png

}  // namespace nxrt::own
