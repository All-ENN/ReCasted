#pragma once

// COPY tier, files: POSIX fd calls routed into bbport's guest-path file layer
// (runtime_file_* take PS4 flags and return negative errno, like the layer).
// Guest fds are the layer's virtual ints; never touch host fds here.
// select(): sockets always fail at creation (STUB tier), so non-empty sets
// mean untranslatable fds -> EBADF; empty sets just sleep out the timeout.

#include <sys/select.h> // fd_set layout matches FreeBSD here (1024 bits)
#include <sys/types.h>

namespace rcps4::runtime {

int file_open(const char* path, int flags, ...);
ssize_t file_read(int fd, void* buf, size_t n);
ssize_t file_write(int fd, const void* buf, size_t n);
int file_close(int fd);
off_t file_lseek(int fd, off_t off, int whence);
int file_fsync(int fd);
int file_ftruncate(int fd, off_t len);
int file_unlink(const char* path);
int file_select(int nfds, void* readfds, void* writefds, void* exceptfds,
                struct timeval* timeout);

} // namespace rcps4::runtime
