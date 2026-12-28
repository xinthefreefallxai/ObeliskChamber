// SPDX-License-Identifier: GPL-3.0-or-later
// Runtime menu translation (F1 overlay). Load a key = value table once and translate strings through nxrt::gfx::tr().
// The table lives next to fefw_rt.dll in locales\<name>.ini, chosen by [gfx] ui_language ("auto"/empty: English, no table).
// Missing keys fall back to the input string, so a partial table is always safe.
#pragma once

namespace nxrt::gfx {

// Fill in the renderer name in an English label without loading or consulting a language pack.
const char* renderer_text(const char* s);

// Translate a UI string, falling back to English with the renderer name filled in.
const char* tr(const char* s);

// Load the table for [gfx] ui_language. Called once from the overlay's font setup; safe to call again (reloads).
void menu_i18n_init();

} // namespace nxrt::gfx
