#include "posix_file.h"

#include <stdarg.h>
#include <stdint.h>
#include <time.h>

// bbport guest-path file layer, compiled verbatim from external/ and linked in.
// Declared manually (not via runtime.h) to keep C linkage from C++.
extern "C" {
int64_t runtime_file_open(const char* path, int flags, int mode);
int64_t runtime_file_close(int fd);
int64_t runtime_file_read(int fd, void* buffer, uint64_t size);
int64_t runtime_file_write(int fd, const void* buffer, uint64_t size);
int64_t runtime_file_lseek(int fd, int64_t offset, int whence);
int32_t* runtime_errno();
int32_t runtime_guest_errno(int host_errno);
#ifdef _WIN32
void compat_sleep_ns(uint64_t ns);
#endif
}

namespace rcps4::runtime {

namespace {

int fail(int64_t r) {
    // Layer returns >= 0 on success, negative errno otherwise (host numbering
    // for open-path failures, which coincides with FreeBSD for the common set;
    // runtime_guest_errno() maps the rest).
    *runtime_errno() = runtime_guest_errno((int)-r);
    return -1;
}

} // namespace

int ABI file_open(const char* path, int flags, ...) {
    int mode = 0644;
    if (flags & 0100 /* O_CREAT, same FreeBSD/Linux */) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
    }
    int64_t r = runtime_file_open(path, flags, mode);
    if (r < 0) {
        return fail(r);
    }
    return (int)r;
}

int64_t ABI file_read(int fd, void* buf, size_t n) {
    int64_t r = runtime_file_read(fd, buf, (uint64_t)n);
    if (r < 0) {
        fail(r);
        return -1;
    }
    return r;
}

int64_t ABI file_write(int fd, const void* buf, size_t n) {
    int64_t r = runtime_file_write(fd, buf, (uint64_t)n);
    if (r < 0) {
        fail(r);
        return -1;
    }
    return r;
}

int ABI file_close(int fd) {
    int64_t r = runtime_file_close(fd);
    if (r < 0) {
        return fail(r);
    }
    return 0;
}

int64_t ABI file_lseek(int fd, int64_t off, int whence) {
    int64_t r = runtime_file_lseek(fd, off, whence);
    if (r < 0) {
        fail(r);
        return -1;
    }
    return r;
}

int ABI file_fsync(int fd) {
    // The layer commits save files on close; host sync is best-effort here.
    (void)fd;
    return 0;
}

int ABI file_ftruncate(int fd, int64_t len) {
    // No truncate entry in the layer API; read-modify via write is loader work.
    (void)fd;
    (void)len;
    *runtime_errno() = runtime_guest_errno(38); // ENOSYS
    return -1;
}

int ABI file_unlink(const char* path) {
    // Same: no unlink entry in the layer API yet.
    (void)path;
    *runtime_errno() = runtime_guest_errno(38); // ENOSYS
    return -1;
}

int ABI file_select(int nfds, void* readfds, void* writefds, void* exceptfds,
                    struct timeval* timeout) {
    (void)nfds;
    (void)readfds;
    (void)writefds;
    (void)exceptfds;
    // Sockets never exist here (creation fails closed), so any real set
    // holds untranslatable fds. Empty select = sleep, per POSIX.
    if (timeout) {
#ifdef _WIN32
        compat_sleep_ns((uint64_t)timeout->tv_sec * 1000000000ULL + (uint64_t)timeout->tv_usec * 1000ULL);
#else
        struct timespec ts;
        ts.tv_sec = (time_t)timeout->tv_sec;
        ts.tv_nsec = (long)timeout->tv_usec * 1000L;
        nanosleep(&ts, nullptr);
#endif
        return 0;
    }
    *runtime_errno() = runtime_guest_errno(9); // EBADF
    return -1;
}

} // namespace rcps4::runtime
