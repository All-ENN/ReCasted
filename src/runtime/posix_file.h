#pragma once

// COPY tier, files: POSIX fd calls routed into bbport's guest-path file layer
// (runtime_file_* take PS4 flags and return negative errno, like the layer).
// Guest fds are the layer's virtual ints; never touch host fds here.
// select(): sockets always fail at creation (STUB tier), so non-empty sets
// mean untranslatable fds -> EBADF; empty sets just sleep out the timeout.

#ifdef _WIN32
#include <winsock2.h>
#else
#include <sys/select.h> // fd_set layout matches FreeBSD here (1024 bits)
#endif
#include <stdint.h>
#include <sys/types.h>

#ifndef ABI
#define ABI __attribute__((sysv_abi))
#endif

namespace rcps4::runtime {

int ABI file_open(const char* path, int flags, int mode = 0);
int64_t ABI file_read(int fd, void* buf, size_t n);
int64_t ABI file_write(int fd, const void* buf, size_t n);
int ABI file_close(int fd);
int64_t ABI file_lseek(int fd, int64_t off, int whence);
int ABI file_fsync(int fd);
int ABI file_ftruncate(int fd, int64_t len);
int ABI file_unlink(const char* path);
int ABI file_select(int nfds, void* readfds, void* writefds, void* exceptfds,
                    struct timeval* timeout);

} // namespace rcps4::runtime
