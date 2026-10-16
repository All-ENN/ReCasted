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
int64_t runtime_file_close(int fd) {
    if (fd >= 100) {
        ::close(fd - 100);
    }
    return 0;
}
int64_t runtime_file_read(int fd, void* b, uint64_t n) {
    if (fd < 100) {
        return -2;
    }
    ssize_t r = ::read(fd - 100, b, (size_t)n);
    return r < 0 ? -2 : r;
}
int64_t runtime_file_write(int fd, const void* b, uint64_t n) {
    if (fd < 100) {
        return -2;
    }
    ssize_t r = ::write(fd - 100, b, (size_t)n);
    return r < 0 ? -2 : r;
}
int64_t runtime_file_lseek(int fd, int64_t o, int w) {
    if (fd < 100) {
        return -2;
    }
    return (int64_t)::lseek(fd - 100, (off_t)o, w);
}
void runtime_file_configure(const char*, const char*) {}
} // extern "C"

using namespace rcps4::runtime;

// resolve_copy is declared in resolve_copy.h; pull it in for the routing check.
#include "resolve_copy.h"
#include "resolve_stub.h"
#include "resolve_adapt.h"
#include "resolve_chain.h"
#include "forward.h"
#include "playgo.h"
#include "rcps4_resolve.h"
#include "stub_extra.h"

// Fakes for the stock runtimes (test-only): sentinel addresses, arg recording.
namespace {
const char* g_last_rt_name = nullptr;
int g_last_rt_data = -1;
const char* g_last_gpu_name = nullptr;
}
extern "C" {
uintptr_t runtime_resolve(const char* name, int is_data) {
    g_last_rt_name = name;
    g_last_rt_data = is_data;
    return (name && strstr(name, "BOGUS")) ? 0 : 0x1000;
}
uintptr_t bbgpu_resolve(const char* name) {
    g_last_gpu_name = name;
    return (name && strstr(name, "BOGUS")) ? 0 : 0x2000;
}
}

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
    // roundtrip through our wrappers + fake layer
    {
        assert(system("mkdir -p /tmp/opencode/data") == 0);
        int fd = file_open("/data/rt.bin", 0101, 0644); // O_WRONLY|O_CREAT
        assert(fd >= 0);
        assert(file_write(fd, "hello", 5) == 5);
        assert(file_close(fd) == 0);
        fd = file_open("/data/rt.bin", 0);
        assert(fd >= 0);
        assert(file_lseek(fd, 1, 0) == 1);
        char buf[8] = {0};
        assert(file_read(fd, buf, 4) == 4 && !strcmp(buf, "ello"));
        assert(file_close(fd) == 0);
    }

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

    // ADAPT/Research: 5 PlayGo names resolve with real fully-installed semantics.    // Synthetic chunk.dat (count=5) stands in for the game file (test fake roots
    // /app0 at /tmp/opencode/app0).
    {
        char cmd[256];
        snprintf(cmd, sizeof(cmd),
                 "mkdir -p /tmp/opencode/app0/sce_sys && python3 -c "
                 "\"open('/tmp/opencode/app0/sce_sys/playgo-chunk.dat','wb').write(bytes(10)+bytes([5,0]))\"");
        assert(system(cmd) == 0);
    }
    {
        unsigned pres = 0;
        for (unsigned i = 0; i < kImportCount; ++i) {
            if (kImports[i].verdict == Verdict::Research) {
                assert(resolve_adapt(kImports[i].nid) && "playgo unresolved");
                ++pres;
            }
        }
        assert(pres == 5);
        uint16_t ok_ids[2] = {0, 4};
        uint16_t bad_ids[1] = {5};
        PlayGoProgress pg = {0, 0};
        int64_t eta = -1;
        assert(playgo_get_progress(1, ok_ids, 2, &pg) == 0 && pg.progress_size == 1 && pg.total_size == 1);
        assert(playgo_get_progress(1, bad_ids, 1, &pg) == (int32_t)0x80B2000C);
        assert(playgo_get_progress(1, nullptr, 1, &pg) == (int32_t)0x80B2000A);
        assert(playgo_get_progress(1, ok_ids, 0, &pg) == (int32_t)0x80B2000B);
        assert(playgo_get_progress(1, ok_ids, 2, nullptr) == (int32_t)0x80B2000A);
        assert(playgo_get_eta(7, ok_ids, 1, &eta) == 0 && eta == 0);
        assert(playgo_prefetch(1, ok_ids, 2, 3) == 0);
        assert(playgo_prefetch(1, ok_ids, 2, 9) == (int32_t)0x80B20010);
        assert(playgo_close(1) == 0 && playgo_terminate() == 0);
    }

    // Loader chain order: ours -> stock(runtime_resolve, translated key) ->
    // bbgpu (key as-is) -> 0.
    {
        const char* copy_nid = nullptr;    // routed COPY body
        const char* fwd_nid = nullptr;     // Forward WITH bbkey
        const char* direct_nid = nullptr;  // Forward WITHOUT bbkey (GPU registry)
        for (unsigned i = 0; i < kImportCount; ++i) {
            if (!copy_nid && kImports[i].verdict == Verdict::Copy &&
                resolve_copy(kImports[i].nid)) {
                copy_nid = kImports[i].nid;
            }
            if (!fwd_nid && kImports[i].verdict == Verdict::Forward &&
                rcps4_forward_key(kImports[i].nid)) {
                fwd_nid = kImports[i].nid;
            }
            if (!direct_nid && kImports[i].verdict == Verdict::Forward &&
                !rcps4_forward_key(kImports[i].nid)) {
                direct_nid = kImports[i].nid;
            }
        }
        assert(copy_nid && fwd_nid && direct_nid);
        g_last_rt_name = g_last_gpu_name = nullptr;
        assert(::rcps4_loader_resolve(copy_nid, 0) != 0);
        assert(!g_last_rt_name && !g_last_gpu_name); // ours first, stocks untouched
        g_last_rt_name = g_last_gpu_name = nullptr;
        g_last_rt_data = -1;
        assert(::rcps4_loader_resolve(fwd_nid, 1) == 0x1000);
        assert(g_last_rt_name && !strcmp(g_last_rt_name, rcps4_forward_key(fwd_nid)));
        assert(g_last_rt_data == 1 && !g_last_gpu_name);
        g_last_rt_name = g_last_gpu_name = nullptr;
        assert(::rcps4_loader_resolve(direct_nid, 0) == 0x2000);
        assert(!g_last_rt_name && g_last_gpu_name && !strcmp(g_last_gpu_name, direct_nid));
        g_last_rt_name = g_last_gpu_name = nullptr;
        assert(::rcps4_loader_resolve("BOGUS#x#y", 0) == 0);
        assert(g_last_gpu_name); // fell through to the end
    }

    printf("test_copy: ALL OK\n");
    return 0;
}
