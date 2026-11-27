// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os files on Windows: CreateFileW with shared read/write/delete, positional ReadFile/WriteFile through an OVERLAPPED that carries
// only the offset (synchronous handles complete in place), chunked to 1 GiB per call.
#include <windows.h>

#include <algorithm>

#include "nxrt/os/file.h"
#include "win_util.h"

namespace nxrt::os {

struct File {
    HANDLE h;
};

File* file_open_read(const std::string& path) {
    std::wstring w = win::widen(path);
    HANDLE h = CreateFileW(w.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    return h == INVALID_HANDLE_VALUE ? nullptr : new File{h};
}
File* file_open_rw_create(const std::string& path) {
    std::wstring w = win::widen(path);
    HANDLE h = CreateFileW(w.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    return h == INVALID_HANDLE_VALUE ? nullptr : new File{h};
}
void file_close(File* f) {
    if (!f) return;
    CloseHandle(f->h);
    delete f;
}
size_t file_read_at(File* f, uint64_t off, void* buf, size_t size) {
    size_t done = 0;
    while (done < size) {
        OVERLAPPED ov{};
        uint64_t o = off + done;
        ov.Offset = static_cast<DWORD>(o & 0xFFFFFFFFu);
        ov.OffsetHigh = static_cast<DWORD>(o >> 32);
        DWORD want = static_cast<DWORD>(std::min<size_t>(size - done, 1u << 30)), got = 0;
        if (!ReadFile(f->h, static_cast<char*>(buf) + done, want, &got, &ov) || got == 0) break;
        done += got;
    }
    return done;
}
size_t file_write_at(File* f, uint64_t off, const void* buf, size_t size) {
    size_t done = 0;
    while (done < size) {
        OVERLAPPED ov{};
        uint64_t o = off + done;
        ov.Offset = static_cast<DWORD>(o & 0xFFFFFFFFu);
        ov.OffsetHigh = static_cast<DWORD>(o >> 32);
        DWORD want = static_cast<DWORD>(std::min<size_t>(size - done, 1u << 30)), got = 0;
        if (!WriteFile(f->h, static_cast<const char*>(buf) + done, want, &got, &ov) || got == 0) break;
        done += got;
    }
    return done;
}
bool file_size(File* f, uint64_t* out) {
    LARGE_INTEGER l;
    if (!GetFileSizeEx(f->h, &l)) return false;
    *out = static_cast<uint64_t>(l.QuadPart);
    return true;
}
bool file_resize(File* f, uint64_t size) {
    LARGE_INTEGER l;
    l.QuadPart = static_cast<LONGLONG>(size);
    return SetFilePointerEx(f->h, l, nullptr, FILE_BEGIN) && SetEndOfFile(f->h);
}

}  // namespace nxrt::os
