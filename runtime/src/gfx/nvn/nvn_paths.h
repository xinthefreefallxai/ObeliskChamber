// SPDX-License-Identifier: GPL-3.0-or-later
// File names of the NVN back end. Paths from the ini, the shader cache and the texture folders are UTF-8 std::strings; a
// std::filesystem::path made from one of them has to be told that (a narrow string is the ANSI code page on Windows). fs_path is that
// conversion, the same on both platforms.
#pragma once
#include <filesystem>
#include <string>

namespace nxrt::nvn::be {

inline std::filesystem::path fs_path(const std::string& utf8) { return std::filesystem::path(std::u8string(utf8.begin(), utf8.end())); }

inline std::string utf8_of(const std::filesystem::path& p) {
    const std::u8string u = p.u8string();
    return std::string(u.begin(), u.end());
}

}  // namespace nxrt::nvn::be
