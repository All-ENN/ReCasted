// Host-side unit test for the COPY tier (no guest, no bbport objects).
// File-layer tests link the REAL runtime_file.c with tiny fakes for the
// GPU/memory hooks; everything else is exercised directly.
// Build: g++ -std=c++20 -I<bbport>/src test_copy.cpp posix_file.cpp
//   sync_extra.cpp <bbport>/src/runtime_file.c -o /tmp/opencode/test_copy && run it.

#include <cassert>
#include <cstdio>
#include <cstring>
#include <pthread.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#include "posix_file.h"
#include "sync_extra.h"

// --- fakes for bbport file-layer hooks (test-only; real link provides them) ---
#include <fcntl.h>

namespace {
std::string g_root;
}

extern "C" {
void runtime_memory_note_write(uintptr_t, uint64_t) {}
int32_t* runtime_errno() {
    thread_local int32_t e = 0;
    return &e;
}
int32_t runtime_guest_errno(int e) {
    return e; // common numbers coincide Linux/FreeBSD; test uses ENOENT=2
}
int64_t runtime_file_open(const char* p, int f, int m) {
    (void)m;
    std::string h = g_root + "/" + (p[0] == '/' ? p + 1 : p);
    int fd = ::open(h.c_str(), f, 0644);
    return fd < 0 ? -2 : fd + 100; // guest-style virtual fd
}
int64_t runtime_file_close(int) { return 0; }
int64_t runtime_file_read(int, void*, uint64_t) { return -2; }
int64_t runtime_file_write(int, const void*, uint64_t) { return -2; }
int64_t runtime_file_lseek(int, int64_t, int) { return -2; }
void runtime_file_configure(const char*, const char*) {}
} // extern "C"

using namespace rcps4::runtime;

// resolve_copy is declared in resolve_copy.h; pull it in for the routing check.
#include "resolve_copy.h"
#include "resolve_stub.h"
#include "rcps4_resolve.h"
#include "stub_extra.h"

static void* setter(void* h) {
    usleep(20000);
    evf_set(h, 0x03);
    return nullptr;
}

int main() {
    // eventflag AND + OR + timeout + poll
    void* f = nullptr;
    assert(evf_create(&f, "t", 0x21, 0, nullptr) == 0); // MULTI, FIFO-ish
    uint64_t res = 0;
    assert(evf_poll(f, 0x01, 0x02, &res) == 35);
    pthread_t th;
    pthread_create(&th, nullptr, setter, f);
    assert(evf_wait(f, 0x03, 0x01, &res, nullptr) == 0 && res == 0x03);
    pthread_join(th, nullptr);
    uint32_t to = 10000;
    assert(evf_wait(f, 0x04, 0x02, &res, &to) == 62); // cleared on take
    assert(evf_delete(f) == 0);

    // semaphores
    void* s = nullptr;
    assert(sem_create(&s, 0, 0) == 0);
    assert(sem_post_slot(s) == 0);
    assert(sem_wait_slot(s) == 0);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 20000000L;
    assert(sem_timedwait_slot(s, &ts) == 62);
    assert(sem_destroy(&s) == 0 && s == nullptr);

    // misc machine answers
    assert(is_neo_mode() == 0 && is_prospero() == 0);
    assert(tsc_frequency() > 1000000u);
    int policy = 0, param = 0;
    assert(thread_getschedparam(nullptr, &policy, &param) == 0 && policy == 1 && param == 700);
    void* c = nullptr;
    assert(condattr_create(&c) == 0 && condattr_destroy(&c) == 0);
    assert(set_prt_aperture(0, 0x1000000000u, 0x1000u) == 0);
    assert(set_prt_aperture(9, 0, 0) == 22);
    char local;
    void *st = nullptr, *en = nullptr;
    assert(is_stack(&local, &st, &en) == 0 && st <= (void*)&local && (void*)&local < en);
    assert(is_stack(nullptr, nullptr, nullptr) == 22);

    // file wrapper error plumbing (fake layer returns -2 => ENOENT)
    g_root = "/tmp/opencode";
    assert(file_open("/nope", 0) == -1 && *runtime_errno() == 2);

    // select: empty set sleeps ~correctly
    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 50000;
    assert(file_select(0, nullptr, nullptr, nullptr, &tv) == 0);
    assert(file_select(3, (void*)1, nullptr, nullptr, nullptr) == -1);

    // dispatcher routing: every routed COPY name resolves, pending stay null
    unsigned routed = 0, pending = 0;
    for (unsigned i = 0; i < kImportCount; ++i) {
        if (kImports[i].verdict != Verdict::Copy) {
            continue;
        }
        if (resolve_copy(kImports[i].nid)) {
            ++routed;
        } else {
            ++pending;
        }
    }
    printf("copy routing: routed=%u pending=%u\n", routed, pending);

    // STUB tier: all 119 resolve; spot-check behaviors
    unsigned srouted = 0, spending = 0;
    for (unsigned i = 0; i < kImportCount; ++i) {
        if (kImports[i].verdict != Verdict::Stub) {
            continue;
        }
        if (resolve_stub(kImports[i].nid)) {
            ++srouted;
        } else {
            ++spending;
            printf("  UNROUTED STUB: %s\n", kImports[i].name);
        }
    }
    printf("stub routing: routed=%u pending=%u\n", srouted, spending);
    assert(spending == 0);

    // find one socket + one toolkit-init NID from the table and exercise them
    const char* sock_nid = nullptr;
    const char* init_nid = nullptr;
    const char* ctor_nid = nullptr;
    for (unsigned i = 0; i < kImportCount; ++i) {
        if (kImports[i].verdict != Verdict::Stub) {
            continue;
        }
        if (!sock_nid && !strcmp(kImports[i].name, "socket")) {
            sock_nid = kImports[i].nid;
        }
        if (!init_nid && strstr(kImports[i].name, "9Interface4initE")) {
            init_nid = kImports[i].nid;
        }
        if (!ctor_nid && strstr(kImports[i].name, "C1Ev")) {
            ctor_nid = kImports[i].nid;
        }
    }
    assert(sock_nid && init_nid && ctor_nid);
    assert(((int (*)())resolve_stub(sock_nid))() == -1 && *runtime_errno() == 97);
    assert(((int (*)())resolve_stub(init_nid))() == -1);
    ((void (*)())resolve_stub(ctor_nid))(); // must not crash
    // dialogs
    for (unsigned i = 0; i < kImportCount; ++i) {
        if (!strcmp(kImports[i].name, "sceErrorDialogUpdateStatus")) {
            assert(((int32_t (*)())resolve_stub(kImports[i].nid))() == 3);
        }
        if (!strcmp(kImports[i].name, "sceSaveDataDialogGetResult")) {
            uint32_t res[18] = {0};
            using GetRes = int32_t (*)(void*);
            assert(((GetRes)resolve_stub(kImports[i].nid))(res) == 0);
            assert(res[1] == 1); // USER_CANCELED
        }
        if (!strcmp(kImports[i].name, "sceNpTusCreateRequest")) {
            assert(((int32_t(*)())resolve_stub(kImports[i].nid))() == (int32_t)0x80550006);
        }
    }

    printf("test_copy: ALL OK\n");
    return 0;
}
