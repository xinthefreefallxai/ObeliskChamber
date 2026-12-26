// SPDX-License-Identifier: GPL-3.0-or-later
// The machine the runtime runs on (include/nxrt/host_device.h). Based on the Steam Deck detection in tinfoil-chewer's Linux fork
// (tinfoil-chewer/pokopia-recomp-linux 8b150a4), widened to the Legion Go S and to Windows handhelds.
#include "nxrt/host_device.h"

#include "nxrt/config.h"
#include "nxrt/log.h"

#include "nxrt/os/proc.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <algorithm>
#include <cctype>
#include <fstream>
#include <string>

namespace nxrt {

namespace {

std::string lower_trimmed(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    size_t i = 0;
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    s.erase(0, i);
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

// An SMBIOS string: HKLM\HARDWARE\DESCRIPTION\System\BIOS (Windows; Wine's wineboot fills it from SMBIOS), else the Linux DMI file
// through Wine's Z: drive (on Windows that path does not exist). Native Linux reads /sys/class/dmi/id/<file> directly.
std::string smbios(const char* value, const char* dmi_file) {
#ifndef _WIN32
    (void)value;
    std::ifstream f(std::string("/sys/class/dmi/id/") + dmi_file);
    std::string s;
    if (f && std::getline(f, s)) return lower_trimmed(s);
    return {};
#else
    char buf[128] = {};
    DWORD n = sizeof buf;
    if (RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\BIOS", value, RRF_RT_REG_SZ, nullptr, buf, &n) == ERROR_SUCCESS)
        return lower_trimmed(buf);
    std::ifstream f(std::string("Z:\\sys\\class\\dmi\\id\\") + dmi_file);
    std::string s;
    if (f && std::getline(f, s)) return lower_trimmed(s);
    return {};
#endif
}

bool detect(std::string* why) {
    const std::string forced = lower_trimmed(config_get_str("host", "handheld", "auto"));
    if (forced == "1" || forced == "on" || forced == "true" || forced == "yes") return *why = "[host] handheld = on", true;
    if (forced == "0" || forced == "off" || forced == "false" || forced == "no") return *why = "[host] handheld = off", false;
    std::string env;
    if (os::getenv_utf8("SteamDeck", &env) && env.size() < 16 && lower_trimmed(env) == "1") return *why = "Steam's SteamDeck=1", true;
    const std::string product = smbios("SystemProductName", "product_name"), family = smbios("SystemFamily", "product_family"),
                      version = smbios("SystemVersion", "product_version");
    if (host_board_is_handheld(product.c_str(), family.c_str(), version.c_str())) return *why = "board " + product + " / " + family + " / " + version, true;
    *why = "not a known handheld (board '" + product + "' / '" + family + "' / '" + version + "')";
    return false;
}

}  // namespace

// Steam Deck LCD / OLED; Lenovo Legion Go S (its product names are SKU codes such as 83N6, its family names the model: "Legion Go S
// 8APU1"); the Legion Go (version "Legion Go 8APU1", the Linux kernel's panel orientation quirk) and Go 2 (8ASP2, 8AHP2: assumed to be named
// the same way); ASUS ROG Ally / Ally X (product "ROG Ally X RC72LA_RC72LA", family "ROG Ally"; from fefw-recomp #325, metrist38) and ROG Xbox
// Ally (product "ROG Xbox Ally X RC73XA_RC73XA"); MSI Claw (product "Claw 8 AI+ A2VM", "Claw A8 BZ2EM").
bool host_board_is_handheld(const char* product_in, const char* family_in, const char* version_in) {
    const std::string product = lower_trimmed(product_in ? product_in : "");
    const std::string family = lower_trimmed(family_in ? family_in : "");
    const std::string version = lower_trimmed(version_in ? version_in : "");
    const auto starts = [](const std::string& s, const char* with) { return s.rfind(with, 0) == 0; };
    return product == "jupiter" || product == "galileo" || starts(family, "legion go") || starts(version, "legion go") || starts(product, "rog ally") ||
           starts(family, "rog ally") || starts(product, "rog xbox ally") || starts(family, "rog xbox ally") || starts(product, "claw ");
}

bool host_is_wine() {
    static const bool wine = os::host_kind() == os::Host::Wine;
    return wine;
}

bool host_is_handheld() {
    static const bool handheld = [] {
        std::string why;
        const bool h = detect(&why);
        NXLOG_I("host", "handheld: %s (%s)", h ? "yes" : "no", why.c_str());
        return h;
    }();
    return handheld;
}

}  // namespace nxrt
