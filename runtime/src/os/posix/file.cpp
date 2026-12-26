// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os files on Linux: open(2) with O_CLOEXEC, pread/pwrite looped over short transfers and EINTR, fsync, statx for the times.
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <string>

#include "nxrt/os/file.h"

namespace nxrt::os {

struct File {
    int fd;
};

File* file_open_read(const std::string& path) {
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    return fd < 0 ? nullptr : new File{fd};
}
File* file_open_rw_create(const std::string& path) {
    int fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    return fd < 0 ? nullptr : new File{fd};
}
File* file_create(const std::string& path) {
    int fd = open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    return fd < 0 ? nullptr : new File{fd};
}
bool file_sync(File* f) { return fsync(f->fd) == 0; }
void file_close(File* f) {
    if (!f) return;
    close(f->fd);
    delete f;
}
size_t file_read_at(File* f, uint64_t off, void* buf, size_t size) {
    size_t done = 0;
    while (done < size) {
        ssize_t n = pread(f->fd, static_cast<char*>(buf) + done, size - done, static_cast<off_t>(off + done));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        done += static_cast<size_t>(n);
    }
    return done;
}
bool file_try_read_at(File* f, uint64_t off, void* buf, size_t size, size_t* got) {
    *got = 0;
    while (*got < size) {
        ssize_t n = pread(f->fd, static_cast<char*>(buf) + *got, size - *got, static_cast<off_t>(off + *got));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return false;
        if (n == 0) break;   // end of the file
        *got += static_cast<size_t>(n);
    }
    return true;
}
size_t file_write_at(File* f, uint64_t off, const void* buf, size_t size) {
    size_t done = 0;
    while (done < size) {
        ssize_t n = pwrite(f->fd, static_cast<const char*>(buf) + done, size - done, static_cast<off_t>(off + done));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        done += static_cast<size_t>(n);
    }
    return done;
}
bool file_size(File* f, uint64_t* out) {
    struct stat st;
    if (fstat(f->fd, &st) != 0) return false;
    *out = static_cast<uint64_t>(st.st_size);
    return true;
}
bool file_resize(File* f, uint64_t size) { return ftruncate(f->fd, static_cast<off_t>(size)) == 0; }

File* file_open_rw_existing(const std::string& path) {
    int fd = open(path.c_str(), O_RDWR | O_CLOEXEC);
    return fd < 0 ? nullptr : new File{fd};
}
File* file_open_rw_new(const std::string& path) {
    int fd = open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    return fd < 0 ? nullptr : new File{fd};
}
OpenError file_open_error(unsigned long* code) {
    const int err = errno;
    if (code) *code = static_cast<unsigned long>(err);
    return err == ENOENT || err == ENOTDIR ? OpenError::NotFound : OpenError::Other;
}
bool file_flush(File* f) {
    while (fsync(f->fd) != 0)
        if (errno != EINTR) return false;
    return true;
}
SyncResult file_sync_path(const std::string& path, unsigned long* code) {
    *code = 0;
    const int fd = open(path.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        *code = static_cast<unsigned long>(errno);
        return SyncResult::NotOpened;
    }
    int r;
    do r = fsync(fd); while (r != 0 && errno == EINTR);
    const int err = r == 0 ? 0 : errno;
    close(fd);
    *code = static_cast<unsigned long>(err);
    return r == 0 || err == EINVAL || err == ENOTSUP || err == ENOSYS || err == EROFS ? SyncResult::Ok : SyncResult::Failed;
}
bool file_replace(const std::string& from, const std::string& to) {
    if (rename(from.c_str(), to.c_str()) != 0) return false;
    // the rename is in the folder's data: sync the folder so that it survives a power loss (the WRITE_THROUGH of Windows)
    const size_t slash = to.rfind('/');
    const std::string dir = slash == std::string::npos ? "." : (slash == 0 ? "/" : to.substr(0, slash));
    int fd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) {
        fsync(fd);
        close(fd);
    }
    return true;
}
bool file_times(const std::string& path, int64_t* created, int64_t* modified, int64_t* accessed) {
    struct statx sx;
    if (statx(AT_FDCWD, path.c_str(), 0, STATX_BASIC_STATS | STATX_BTIME, &sx) != 0) return false;
    *modified = sx.stx_mtime.tv_sec;
    *accessed = sx.stx_atime.tv_sec;
    *created = (sx.stx_mask & STATX_BTIME) ? sx.stx_btime.tv_sec : sx.stx_mtime.tv_sec;
    return true;
}

}  // namespace nxrt::os
