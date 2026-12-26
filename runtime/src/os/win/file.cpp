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
File* file_create(const std::string& path) {
    std::wstring w = win::widen(path);
    HANDLE h = CreateFileW(w.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    return h == INVALID_HANDLE_VALUE ? nullptr : new File{h};
}
bool file_sync(File* f) { return FlushFileBuffers(f->h) != 0; }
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
bool file_try_read_at(File* f, uint64_t off, void* buf, size_t size, size_t* got) {
    *got = 0;
    uint8_t* d = static_cast<uint8_t*>(buf);
    while (size) {
        const DWORD chunk = static_cast<DWORD>(std::min<uint64_t>(size, 0x40000000));
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(off & 0xFFFFFFFFu);
        ov.OffsetHigh = static_cast<DWORD>(off >> 32);
        DWORD n = 0;
        if (!ReadFile(f->h, d, chunk, &n, &ov)) {
            if (GetLastError() == ERROR_HANDLE_EOF) break;
            return false;
        }
        if (n == 0) break;
        *got += n;
        d += n;
        off += n;
        size -= n;
        if (n < chunk) break;
    }
    return true;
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

// The disposition is the only difference between the three read/write opens (what services/fs_volume.cpp's open_host did).
static File* open_rw(const std::string& path, DWORD disposition) {
    std::wstring w = win::widen(path);
    HANDLE h = CreateFileW(w.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
    return h == INVALID_HANDLE_VALUE ? nullptr : new File{h};
}
File* file_open_rw_existing(const std::string& path) { return open_rw(path, OPEN_EXISTING); }
File* file_open_rw_new(const std::string& path) { return open_rw(path, CREATE_NEW); }
OpenError file_open_error(unsigned long* code) {
    const DWORD err = GetLastError();
    if (code) *code = err;
    if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) return OpenError::NotFound;
    if (err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION) return OpenError::Busy;
    return OpenError::Other;
}
bool file_flush(File* f) { return FlushFileBuffers(f->h) != 0; }
SyncResult file_sync_path(const std::string& path, unsigned long* code) {
    const std::wstring w = win::widen(path);
    HANDLE h = CreateFileW(w.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        *code = GetLastError();
        return SyncResult::NotOpened;
    }
    bool ok = FlushFileBuffers(h) != 0;
    const DWORD err = ok ? 0 : GetLastError();
    if (!ok && (err == ERROR_INVALID_FUNCTION || err == ERROR_NOT_SUPPORTED)) ok = true;
    CloseHandle(h);
    *code = err;
    return ok ? SyncResult::Ok : SyncResult::Failed;
}
bool file_replace(const std::string& from, const std::string& to) {
    const std::wstring a = win::widen(from), b = win::widen(to);
    return MoveFileExW(a.c_str(), b.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}
bool file_times(const std::string& path, int64_t* created, int64_t* modified, int64_t* accessed) {
    const std::wstring w = win::widen(path);
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(w.c_str(), GetFileExInfoStandard, &d)) return false;
    auto posix = [](const FILETIME& ft) {
        const uint64_t t = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
        return static_cast<int64_t>(t / 10000000ull) - 11644473600ll;
    };
    *created = posix(d.ftCreationTime);
    *modified = posix(d.ftLastWriteTime);
    *accessed = posix(d.ftLastAccessTime);
    return true;
}

}  // namespace nxrt::os
