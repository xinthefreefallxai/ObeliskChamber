// SPDX-License-Identifier: GPL-3.0-or-later
// What [nvn] compute_memo says: whose dispatches are skipped while their output holds what they would compute, and with which renderer.
#pragma once
#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>
#include <vector>

namespace nxrt::nvn::be {

struct MemoList {
    bool with_ours = false;              // only while the chosen view is our own renderer's, alone or beside the game's
    std::vector<std::string> prefixes;   // of shader hashes. None: off
    std::vector<std::string> ignored;    // words that are no beginning of a hash

    // `usual`: the shaders of `auto`.
    static MemoList read(std::string_view value, std::string_view usual) {
        MemoList l;
        std::vector<std::string> words = split(value);
        const auto one_of = [&](auto... w) { return words.size() == 1 && ((words[0] == w) || ...); };
        if (one_of("0", "off", "false", "no")) return l;
        if (words.empty() || one_of("auto", "1", "on", "true", "yes")) {
            l.with_ours = true;
            words = split(usual);
        }
        // Whoever lists a shader answers for it, so a word that would take in many of them by accident is left out.
        for (std::string& w : words)
            (w.size() >= 6 && w.size() <= 16 && std::all_of(w.begin(), w.end(), [](unsigned char c) { return std::isxdigit(c) != 0; }) ? l.prefixes : l.ignored).push_back(std::move(w));
        return l;
    }
    bool holds(std::string_view hash, bool ours) const {
        return (ours || !with_ours) && std::any_of(prefixes.begin(), prefixes.end(), [&](const std::string& p) { return hash.starts_with(p); });
    }

private:
    static std::vector<std::string> split(std::string_view s) {
        std::vector<std::string> out(1);
        for (const char c : s) {
            if (c == ',' || c == ';' || std::isspace(static_cast<unsigned char>(c))) { if (!out.back().empty()) out.emplace_back(); }
            else out.back() += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        if (out.back().empty()) out.pop_back();
        return out;
    }
};

}  // namespace nxrt::nvn::be
