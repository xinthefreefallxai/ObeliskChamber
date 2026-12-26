// SPDX-License-Identifier: GPL-3.0-or-later
// The machine the runtime runs on, where it changes a default (src/host_device.cpp).
#pragma once

namespace nxrt {

// A gaming handheld played with its own controls: a Steam Deck (LCD or OLED), a Lenovo Legion Go / Go S / Go 2, an ASUS ROG Ally or ROG Xbox Ally, or
// an MSI Claw, under SteamOS/Proton or Windows. Detected from Steam's SteamDeck=1 in the environment or the board (SMBIOS product name Jupiter or Galileo,
// family or version "Legion Go ...", product or family "ROG Ally ..." or "ROG Xbox Ally ...", product "Claw ..."), read from the registry's BIOS key (Windows, and Wine fills it from SMBIOS),
// Wine's Z:\sys\class\dmi, or /sys/class/dmi/id on native Linux.
// [host] handheld = auto (default) | on | off overrides it. What it changes: Restore Defaults picks the Handheld graphics
// preset (the launcher's first Set up does too), and [prompts] style auto keeps controller prompts when the trackpad,
// touchscreen or on-screen keyboard send mouse or keyboard input.
bool host_is_handheld();
// The board test of host_is_handheld (SMBIOS product name, family and version, any case; null reads as empty), for tests. The launcher has the
// same test for its first Set up (launcher/src-tauri/src/handheld.rs): keep the two in step.
bool host_board_is_handheld(const char* product, const char* family, const char* version = nullptr);
// Running under Wine or Proton (ntdll exports wine_get_version). Read once.
bool host_is_wine();

}  // namespace nxrt
