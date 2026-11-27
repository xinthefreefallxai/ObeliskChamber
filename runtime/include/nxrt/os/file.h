// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os files: handle-based I/O with UTF-8 paths and explicit offsets (ReadFile/WriteFile with OVERLAPPED offsets / pread, pwrite),
// so concurrent readers need no seek lock. Reads and writes loop until done or an error/EOF; the return is the bytes transferred.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

namespace nxrt::os {

struct File;
File* file_open_read(const std::string& utf8_path);     // existing file, shared with other readers; nullptr on failure
File* file_open_rw_create(const std::string& utf8_path); // read/write, created when absent, not truncated
void file_close(File*);
size_t file_read_at(File*, uint64_t offset, void* buf, size_t size);
size_t file_write_at(File*, uint64_t offset, const void* buf, size_t size);
bool file_size(File*, uint64_t* out);
bool file_resize(File*, uint64_t size);

}  // namespace nxrt::os
