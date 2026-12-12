// SPDX-License-Identifier: GPL-3.0-or-later
// Experimental features (nxrt/experimental.h): the table from docs/experimental.json, what is on now, the start-up log line, the freeze
// dump and crash report lines, and <exe>_gpu.json for the launcher's Experimental tab. Turning a feature on or off is the menus' job
// (the launcher writes the key or removes it; the F1 menu uses config_write / config_remove).
#include "nxrt/experimental.h"


#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <system_error>

#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/log.h"
#include "nxrt/os/proc.h"

namespace nxrt {
namespace {

constexpr const char* kTag = "experimental";
std::atomic<unsigned> g_gpu_vendor{0};
// What was on when the game started (experimental_start). Every feature takes effect at start, so the freeze dump and the crash report
// name these, not what F1 has changed since; and the crash path reads a fixed string (no config lookups, no locks).
std::string g_start_on;
std::atomic<const char*> g_start_report{nullptr};

const ExperimentalFeature kFeatures[] = {
#include "experimental.inc"
    {},   // an end mark, so an empty manifest still compiles; never counted (kCount)
};
constexpr size_t kCount = std::size(kFeatures) - 1;

std::string lower_trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    std::string out = s.substr(b, e - b);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// as config_get_bool reads a value: an unknown word is false
bool truthy(const std::string& v) {
    const std::string l = lower_trim(v);
    return l == "1" || l == "true" || l == "yes" || l == "on";
}

std::string json_str(const std::string& t) {
    std::string out = "\"";
    for (const unsigned char ch : t) {
        if (ch == '"' || ch == '\\') {
            out += '\\';
            out += static_cast<char>(ch);
        } else if (ch < 0x20) {
            char b[8];
            std::snprintf(b, sizeof b, "\\u%04x", ch);
            out += b;
        } else {
            out += static_cast<char>(ch);
        }
    }
    return out + "\"";
}

std::string freeze_text() {
    const char* on = g_start_report.load(std::memory_order_acquire);
    return on && *on ? std::string("\n") + on : std::string();
}

}  // namespace

const ExperimentalFeature* experimental_features(size_t* count) {
    if (count) *count = kCount;
    return kFeatures;
}

bool experimental_value_on(const ExperimentalFeature& f, const std::string& value) {
    const std::string c = f.compare ? f.compare : "text";
    if (c == "bool") return truthy(value) != truthy(f.def);
    if (c == "number") {
        char* end = nullptr;
        const std::string v = lower_trim(value);
        const double x = std::strtod(v.c_str(), &end);
        if (v.empty()) return false;                                   // empty: config_get_double reads the default, so it is off
        if (end && *end) return v != lower_trim(f.def);                // a word (split_submit_ms = auto): on unless it is the default
        return x != std::strtod(f.def, nullptr);
    }
    return lower_trim(value) != lower_trim(f.def);
}

bool experimental_on(const ExperimentalFeature& f) {
    if (!config_has(f.section, f.key)) return false;
    return experimental_value_on(f, config_get_str(f.section, f.key, f.def));
}

std::string experimental_on_text() {
    std::string out;
    for (size_t i = 0; i < kCount; ++i) {
        const ExperimentalFeature& f = kFeatures[i];
        if (!experimental_on(f)) continue;
        if (!out.empty()) out += ", ";
        out += std::string("[") + f.section + "] " + f.key + " = " + config_get_str(f.section, f.key, f.def);
    }
    return out;
}

unsigned experimental_vendor_bit(uint32_t v) {
    if (v == 0x10de) return kExpNvidia;
    if (v == 0x1002 || v == 0x1022) return kExpAmd;
    if (v == 0x8086) return kExpIntel;
    return 0;
}

void experimental_start() {
    static bool done = false;
    if (done) return;
    done = true;
    const std::string on = experimental_on_text();
    if (on.empty()) {
        NXLOG_I(kTag, "experimental features: none on");
    } else {
        NXLOG_W(kTag, "experimental features on: %s (launcher Settings > Experimental, or F1 > Experimental, turns them off)", on.c_str());
    }
    g_start_on = on.empty() ? std::string() : "experimental features on: " + on + "\n";
    g_start_report.store(g_start_on.c_str(), std::memory_order_release);
    diag_add_report(freeze_text);   // the freeze dump names them too
}

std::string experimental_report_text() {
    const char* on = g_start_report.load(std::memory_order_acquire);
    return on ? std::string(on) : std::string();
}

unsigned experimental_gpu_vendor() { return g_gpu_vendor.load(std::memory_order_relaxed); }

void experimental_gpu(uint32_t pci_vendor, const std::string& name) {
    g_gpu_vendor.store(experimental_vendor_bit(pci_vendor), std::memory_order_relaxed);
    static const bool on = config_get_bool("fs", "gpu_status", true);
    if (!on) return;
    const std::string exe = os::exe_path();
    if (exe.empty()) return;
    std::filesystem::path file(std::u8string(exe.begin(), exe.end()));
    file.replace_extension();
    file += "_gpu.json";
    const unsigned bit = experimental_vendor_bit(pci_vendor);
    const char* vendor = bit == kExpNvidia ? "nvidia" : bit == kExpAmd ? "amd" : bit == kExpIntel ? "intel" : "other";
    char id[16];
    std::snprintf(id, sizeof id, "0x%04x", pci_vendor);
    const std::string j = std::string("{\n  \"version\": 1,\n  \"vendor\": \"") + vendor + "\",\n  \"vendor_id\": \"" + id +
                          "\",\n  \"name\": " + json_str(name) + "\n}\n";
    std::filesystem::path tmp = file;
    tmp += ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return;
        f << j;
        f.flush();
        if (!f) {
            f.close();
            std::error_code ec;
            std::filesystem::remove(tmp, ec);
            return;
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmp, file, ec);   // replaces an existing file (MoveFileExW with REPLACE_EXISTING on Windows, rename(2)), as mods_dll.cpp
    if (ec) {                                 // writes <exe>_mods.json
        std::error_code rm;
        std::filesystem::remove(tmp, rm);
        NXLOG_W(kTag, "cannot write the GPU status file (%s)", ec.message().c_str());
    }
}

}  // namespace nxrt
