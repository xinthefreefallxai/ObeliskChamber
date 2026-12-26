// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os files: handle-based I/O with UTF-8 paths and explicit offsets (ReadFile/WriteFile with OVERLAPPED offsets / pread, pwrite),
// so concurrent readers need no seek lock. Reads and writes loop until done or an error/EOF; the return is the bytes transferred.
// The nxrt::os layer (this folder, src/os/win, src/os/posix) is from the native Linux port by sigmabeta (PR 385).
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

namespace nxrt::os {

struct File;
// Opens. All share the file with other readers, writers and deleters on Windows. nullptr on failure (file_open_error says why).
File* file_open_read(const std::string& utf8_path);         // an existing file, read only
File* file_open_rw_existing(const std::string& utf8_path);  // read/write, an existing file only (OPEN_EXISTING)
File* file_open_rw_new(const std::string& utf8_path);       // read/write, created now, fails when it already exists (CREATE_NEW)
File* file_open_rw_create(const std::string& utf8_path);    // read/write, created when absent, not truncated
// For the shader pack writer: read/write, created or truncated, not shared for writing (Windows: CREATE_ALWAYS, no sharing; POSIX: O_TRUNC).
File* file_create(const std::string& utf8_path);
// Why the calling thread's last file_open_* returned nullptr. Busy: another program holds the file (a Windows sharing or lock violation:
// antivirus, a cloud sync), worth a retry; POSIX opens never report it. *code: GetLastError / errno.
enum class OpenError { NotFound, Busy, Other };
OpenError file_open_error(unsigned long* code = nullptr);
void file_close(File*);                                     // nullptr is allowed

size_t file_read_at(File*, uint64_t offset, void* buf, size_t size);
size_t file_write_at(File*, uint64_t offset, const void* buf, size_t size);
// Like file_read_at, but tells an I/O error from the end of the file: false on an error (*got: the bytes read before it), true otherwise
// (*got short at the end of the file). Windows: ReadFile per 1 GiB chunk, stopping at ERROR_HANDLE_EOF, a zero-byte or a short read.
bool file_try_read_at(File*, uint64_t offset, void* buf, size_t size, size_t* got);
bool file_size(File*, uint64_t* out);
bool file_resize(File*, uint64_t size);
bool file_sync(File*);                                      // as file_flush
bool file_flush(File*);                                     // writes the file's data to the device (FlushFileBuffers / fsync)

// Renames `from` over `to` (replacing it) and returns once the rename is durable (MoveFileExW with REPLACE_EXISTING | WRITE_THROUGH;
// rename(2) and fsync of the folder). False on failure.
bool file_replace(const std::string& from_utf8, const std::string& to_utf8);
// Writes an existing file's data to the device, by path (a save commit, before it is decided). Ok also when the file system has no such
// call (some network and virtual drives). NotOpened: it could not be opened for writing (held without write sharing, a read-only copy).
// Failed: the flush itself failed (a write error). *code: the system's error (GetLastError / errno), 0 when there was none.
enum class SyncResult { Ok, NotOpened, Failed };
SyncResult file_sync_path(const std::string& utf8_path, unsigned long* code);
// Creation, modification and access time of a file or folder, in seconds since 1970. On Linux the creation time is the birth time when the
// file system reports it (statx), else the modification time.
bool file_times(const std::string& utf8_path, int64_t* created, int64_t* modified, int64_t* accessed);

}  // namespace nxrt::os
