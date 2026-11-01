#include "sync_extra.h"

#ifndef _GNU_SOURCE
#define _GNU_SOURCE // pthread_getattr_np
#endif
#ifdef _WIN32
#include <windows.h>
#endif
#include <errno.h>
#include <new>
#include <pthread.h>
#include <semaphore.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <vector>
#include <x86intrin.h>

extern "C" {
int32_t* runtime_errno();
int32_t runtime_guest_errno(int host_errno);
#ifdef _WIN32
void compat_sleep_ns(uint64_t ns);
#endif
}

namespace rcps4::runtime {

namespace {

// --- event flags ---

struct Waiter {
    uint64_t bits;
    uint32_t mode;
    uint64_t* result;
    bool done = false;
    pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
    Waiter* next = nullptr;
};

struct Flag {
    uint64_t bits;
    bool single;
    bool fifo;
    pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    Waiter* waiters = nullptr; // FIFO list; PRIO attr accepted but served FIFO
};

bool satisfied(uint64_t have, uint64_t want, uint32_t mode) {
    if (mode & 0x01) { // AND
        return (have & want) == want;
    }
    return (have & want) != 0; // OR
}

void apply_clear(Flag* f, uint64_t want, uint32_t mode) {
    if (mode & 0x10) {
        f->bits = 0;
    } else if (mode & 0x20) {
        f->bits &= ~want;
    }
}

void wake_all(Flag* f) {
    for (Waiter* w = f->waiters; w; w = w->next) {
        if (!w->done && satisfied(f->bits, w->bits, w->mode)) {
            if (w->result) {
                *w->result = f->bits;
            }
            apply_clear(f, w->bits, w->mode);
            w->done = true;
            pthread_cond_signal(&w->cond);
            if (f->single) {
                break;
            }
        }
    }
}

int32_t wait_locked(Flag* f, uint64_t bits, uint32_t mode, uint64_t* result,
                    const uint32_t* timeout_us) {
    if (satisfied(f->bits, bits, mode)) {
        if (result) {
            *result = f->bits;
        }
        apply_clear(f, bits, mode);
        return 0;
    }
    Waiter w;
    w.bits = bits;
    w.mode = mode;
    w.result = result;
    w.next = nullptr;
    Waiter** tail = &f->waiters;
    while (*tail) {
        tail = &(*tail)->next;
    }
    *tail = &w;
    int r = 0;
    if (!timeout_us) {
        while (!w.done) {
            pthread_cond_wait(&w.cond, &f->lock);
        }
    } else {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        uint64_t ns = (uint64_t)*timeout_us * 1000u + (uint64_t)ts.tv_nsec;
        ts.tv_sec += (time_t)(ns / 1000000000u);
        ts.tv_nsec = (long)(ns % 1000000000u);
        while (!w.done && r == 0) {
            r = pthread_cond_timedwait(&w.cond, &f->lock, &ts);
        }
        if (!w.done) { // unlink on timeout
            Waiter** link = &f->waiters;
            while (*link && *link != &w) {
                link = &(*link)->next;
            }
            if (*link) {
                *link = w.next;
            }
            if (result) {
                *result = f->bits;
            }
            pthread_cond_destroy(&w.cond);
            // rcps4: FreeBSD ETIMEDOUT is 60 (not Linux 110/62); the game
            // reads it back via __error() after timeouts, so set it too.
            *runtime_errno() = runtime_guest_errno(ETIMEDOUT);
            return runtime_guest_errno(ETIMEDOUT);
        }
    }
    // unlink self
    Waiter** link = &f->waiters;
    while (*link && *link != &w) {
        link = &(*link)->next;
    }
    if (*link) {
        *link = w.next;
    }
    pthread_cond_destroy(&w.cond);
    return 0;
}

} // namespace

int32_t ABI evf_create(void** out, const char* name, uint32_t attr, uint64_t init,
                   const void* opt) {
    (void)opt; // reserved, always NULL in practice
    (void)name;
    if (!out) {
        return 22;
    }
    Flag* f = new (std::nothrow) Flag();
    if (!f) {
        return 12;
    }
    f->bits = init;
    f->single = (attr & 0x10) != 0;
    f->fifo = (attr & 0x01) != 0;
    *out = f;
    return 0;
}

int32_t ABI evf_delete(void* h) {
    delete static_cast<Flag*>(h);
    return 0;
}

int32_t ABI evf_set(void* h, uint64_t bits) {
    Flag* f = static_cast<Flag*>(h);
    if (!f) {
        return 22;
    }
    pthread_mutex_lock(&f->lock);
    f->bits |= bits;
    wake_all(f);
    pthread_mutex_unlock(&f->lock);
    return 0;
}

int32_t ABI evf_wait(void* h, uint64_t bits, uint32_t mode, uint64_t* result,
                 const uint32_t* timeout_us) {
    Flag* f = static_cast<Flag*>(h);
    if (!f || bits == 0) {
        return 22;
    }
    pthread_mutex_lock(&f->lock);
    int32_t r = wait_locked(f, bits, mode, result, timeout_us);
    pthread_mutex_unlock(&f->lock);
    return r;
}

int32_t ABI evf_poll(void* h, uint64_t bits, uint32_t mode, uint64_t* result) {
    Flag* f = static_cast<Flag*>(h);
    if (!f || bits == 0) {
        return 22;
    }
    pthread_mutex_lock(&f->lock);
    int32_t r;
    if (result) {
        *result = f->bits;
    }
    if (satisfied(f->bits, bits, mode)) {
        apply_clear(f, bits, mode);
        r = 0;
    } else {
        r = 35; // EAGAIN
    }
    pthread_mutex_unlock(&f->lock);
    return r;
}

// --- process semaphore facility (side table, Sony-magic-compatible) ---
//
// The game passes semaphores two ways: slots (&obj, to init/destroy) and
// handles (loaded obj contents, to wait/post). Sony objects carry magic
// 0x231d at +0x10 (checked by game wrappers: wait-fn 0x1fa65e0, post-fn
// 0x1fa66d0) plus an atomic counter at +0x14 (0x1fab950 xadd); Sony-native
// inits bypass us, so FOREIGN handles are the common case (Bink!). Rules:
//   - never interpret game memory as a host sem_t (it isn't one: treating it
//     as such wedges waiters forever — the new-game black-screen hang);
//   - never free game memory (teardown must not abort: "free(): invalid
//     pointer" from guest 0x1fa65c0);
//   - real state (count/cond) lives here, keyed by handle. OUR handles are
//     32-byte mimic blocks (zeroed + magic at +0x10) so game-side checks pass.
//     FOREIGN handles get lazy state (count 0): exactly the observed Bink
//     shape (wait first, posts later).
//   - state is never freed (destroy marks dead + wakes; the leak is teardown-
//     trivial, use-after-free is not).
struct SemState {
    pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
    unsigned count = 0;
    bool dead = false;
};

namespace {
// RC_TRACE_STUB=1: sem-op log with handles + guest return addresses (Bink
// stall diagnosis: who creates/waits/posts which semaphore). Capped.
int sem_trace_on() {
    static int v = -1;
    if (v < 0) {
        const char* e = getenv("RC_TRACE_STUB");
        v = (e && e[0] == '1') ? 1 : 0;
    }
    return v;
}
#define SEM_LOG(fmt, ...)                                                      \
    do {                                                                       \
        if (sem_trace_on()) {                                                  \
            static unsigned n = 0;                                             \
            if (n++ < 500) {                                                   \
                fprintf(stderr, "RC sem " fmt " from guest %p\n",              \
                        __VA_ARGS__, __builtin_return_address(0));             \
            }                                                                  \
        }                                                                      \
    } while (0)
pthread_mutex_t g_sem_map_lock = PTHREAD_MUTEX_INITIALIZER;
// (handle, state) pairs; linear scan is fine (a handful of live semaphores).
std::vector<std::pair<void*, SemState*>> g_sem_map;
// Game-side magic for semaphore objects (checked at handle+0x10).
constexpr uint32_t kSemMagic = 0x231d;
constexpr size_t kMimicSize = 32;
constexpr size_t kMagicOff = 0x10;

SemState* sem_lookup_locked(void* handle) {
    for (auto& e : g_sem_map) {
        if (e.first == handle) {
            return e.second;
        }
    }
    return nullptr;
}

// Find state for handle, lazily creating (count 0). Map lock held on entry
// and exit; returned state is alive (never freed, only marked dead).
SemState* sem_state_locked(void* handle) {
    SemState* st = sem_lookup_locked(handle);
    if (!st) {
        st = new (std::nothrow) SemState();
        if (st) {
            g_sem_map.emplace_back(handle, st);
        }
    }
    return st;
}
} // namespace

int ABI sem_create(void** slot, int shared, unsigned value) {
    (void)shared; // process-private, like the game uses them
    if (!slot) {
        return 22;
    }
    unsigned char* mimic =
        static_cast<unsigned char*>(calloc(1, kMimicSize));
    SemState* st = new (std::nothrow) SemState();
    if (!mimic || !st) {
        free(mimic);
        delete st;
        return 12;
    }
    st->count = value;
    memcpy(mimic + kMagicOff, &kSemMagic, sizeof(kSemMagic));
    pthread_mutex_lock(&g_sem_map_lock);
    if (*slot) {
        // Re-init over anything (ours or foreign): retire the old mapping.
        if (SemState* old = sem_lookup_locked(*slot)) {
            pthread_mutex_lock(&old->lock);
            old->dead = true;
            pthread_cond_broadcast(&old->cond);
            pthread_mutex_unlock(&old->lock);
            for (auto it = g_sem_map.begin(); it != g_sem_map.end(); ++it) {
                if (it->first == *slot) {
                    g_sem_map.erase(it);
                    break;
                }
            }
        }
    }
    g_sem_map.emplace_back(mimic, st);
    *slot = mimic;
    pthread_mutex_unlock(&g_sem_map_lock);
    SEM_LOG("create slot=%p handle=%p value=%u", (void*)slot, (void*)mimic,
            value);
    return 0;
}

int ABI sem_destroy(void** slot) {
    if (!slot || !*slot) {
        return 22;
    }
    SEM_LOG("destroy handle=%p", *slot);
    pthread_mutex_lock(&g_sem_map_lock);
    for (auto it = g_sem_map.begin(); it != g_sem_map.end(); ++it) {
        if (it->first == *slot) {
            pthread_mutex_lock(&it->second->lock);
            it->second->dead = true;
            pthread_cond_broadcast(&it->second->cond);
            pthread_mutex_unlock(&it->second->lock);
            g_sem_map.erase(it);
            break;
        }
    }
    // Never free *slot: foreign (Sony-native/static) objects must survive,
    // and our mimic blocks are teardown-trivial. Just clear the slot.
    *slot = nullptr;
    pthread_mutex_unlock(&g_sem_map_lock);
    return 0;
}

int ABI sem_wait_slot(void* slot) {
    if (!slot) {
        *runtime_errno() = 22;
        return 22;
    }
    SEM_LOG("wait handle=%p", slot);
    pthread_mutex_lock(&g_sem_map_lock);
    SemState* st = sem_state_locked(slot);
    if (!st) {
        pthread_mutex_unlock(&g_sem_map_lock);
        return 12;
    }
    pthread_mutex_lock(&st->lock);
    pthread_mutex_unlock(&g_sem_map_lock);
    while (!st->dead && st->count == 0) {
        pthread_cond_wait(&st->cond, &st->lock);
    }
    int r = 0;
    if (st->dead) {
        r = 22;
        *runtime_errno() = 22;
    } else {
        --st->count;
    }
    pthread_mutex_unlock(&st->lock);
    return r;
}

int ABI sem_timedwait_slot(void* slot, const struct timespec* abs_timeout) {
    if (!slot || !abs_timeout) {
        *runtime_errno() = 22;
        return 22;
    }
    // FreeBSD and Linux timespecs are layout-identical here: pass through.
    pthread_mutex_lock(&g_sem_map_lock);
    SemState* st = sem_state_locked(slot);
    if (!st) {
        pthread_mutex_unlock(&g_sem_map_lock);
        return 12;
    }
    pthread_mutex_lock(&st->lock);
    pthread_mutex_unlock(&g_sem_map_lock);
    int r = 0;
    while (!st->dead && st->count == 0) {
        if (pthread_cond_timedwait(&st->cond, &st->lock, abs_timeout) != 0) {
            // rcps4: FreeBSD ETIMEDOUT is 60; the game reads it back via
            // __error() after timeouts (stale values hit ud2 traps), so the
            // value must be both returned and stored.
            r = runtime_guest_errno(ETIMEDOUT);
            *runtime_errno() = r;
            break;
        }
    }
    if (!r) {
        if (st->dead) {
            r = 22;
            *runtime_errno() = 22;
        } else {
            --st->count;
        }
    }
    pthread_mutex_unlock(&st->lock);
    return r;
}

int ABI sem_post_slot(void* slot) {
    if (!slot) {
        return 22;
    }
    SEM_LOG("post handle=%p", slot);
    pthread_mutex_lock(&g_sem_map_lock);
    SemState* st = sem_state_locked(slot);
    if (!st) {
        pthread_mutex_unlock(&g_sem_map_lock);
        return 12;
    }
    pthread_mutex_lock(&st->lock);
    pthread_mutex_unlock(&g_sem_map_lock);
    if (!st->dead) {
        ++st->count;
        pthread_cond_signal(&st->cond);
    }
    pthread_mutex_unlock(&st->lock);
    return 0;
}

int ABI condattr_create(void** slot) {
    if (!slot) {
        return 22;
    }
    pthread_condattr_t* a =
        static_cast<pthread_condattr_t*>(malloc(sizeof(pthread_condattr_t)));
    if (!a) {
        return 12;
    }
    pthread_condattr_init(a);
    *slot = a;
    return 0;
}

int ABI condattr_destroy(void** slot) {
    if (!slot || !*slot) {
        return 22;
    }
    pthread_condattr_destroy(static_cast<pthread_condattr_t*>(*slot));
    free(*slot);
    *slot = nullptr;
    return 0;
}

// --- best-effort priorities on opaque handles ---

namespace {

struct PrioRec {
    void* thread;
    int prio;
};
PrioRec g_prios[64];
pthread_mutex_t g_prio_lock = PTHREAD_MUTEX_INITIALIZER;

} // namespace

int ABI thread_setprio(void* thread, int prio) {
    if (!thread) {
        return 0;
    }
    pthread_mutex_lock(&g_prio_lock);
    for (auto& r : g_prios) {
        if (!r.thread || r.thread == thread) {
            r.thread = thread;
            r.prio = prio;
            break;
        }
    }
    pthread_mutex_unlock(&g_prio_lock);
    return 0; // recorded; host scheduling untouched (audio still works, just unprioritized)
}

int ABI thread_getschedparam(void* thread, int* policy, int* param) {
    if (!policy || !param) {
        return 22;
    }
    *policy = 1; // bbport default, SCHED_FIFO numbering shared with FreeBSD
    *param = 700; // DEFAULT_PRIO in bbport's thread layer
    pthread_mutex_lock(&g_prio_lock);
    for (const auto& r : g_prios) {
        if (r.thread && r.thread == thread) {
            *param = r.prio;
            break;
        }
    }
    pthread_mutex_unlock(&g_prio_lock);
    return 0;
}

int ABI thread_setschedparam(void* thread, int policy, int param) {
    (void)policy;
    return thread_setprio(thread, param);
}

int ABI attr_setinheritsched(void* slot, int inherit) {
    // Mirrors bbport ThreadAttr.inherit at the same slot convention; the attr
    // slots themselves stay bbport-owned, we only record the field.
    (void)slot;
    (void)inherit;
    return 0;
}

int ABI attr_getschedparam_mirrored(void* slot, int* policy, int* param) {
    // Same convention: policy/prio live in the bbport-owned slot; defaults match.
    (void)slot;
    if (!policy || !param) {
        return 22;
    }
    *policy = 1;
    *param = 700;
    return 0;
}

int ABI attr_setschedparam_mirrored(void* slot, int prio) {
    if (slot && *(void**)slot) {
        struct RawThreadAttr {
            uint32_t magic;
            int policy, prio;
        };
        auto* a = *(RawThreadAttr**)slot;
        if (a && a->magic == 0x41545452) {
            a->prio = prio;
        }
    }
    return 0;
}

// --- machine answers ---

uint64_t ABI tsc_frequency() {
    static uint64_t cached = 0;
    if (!cached) {
        struct timespec a, b;
        clock_gettime(CLOCK_MONOTONIC, &a);
        unsigned long long t0 = __rdtsc();
#ifdef _WIN32
        compat_sleep_ns(50000000ULL);
#else
        struct timespec req = {.tv_sec = 0, .tv_nsec = 50000000L};
        nanosleep(&req, nullptr);
#endif
        unsigned long long t1 = __rdtsc();
        clock_gettime(CLOCK_MONOTONIC, &b);
        uint64_t ns = (uint64_t)(b.tv_sec - a.tv_sec) * 1000000000u +
                      (uint64_t)(b.tv_nsec - a.tv_nsec);
        cached = (t1 - t0) * 1000000000u / (ns ? ns : 1u);
    }
    return cached;
}

int32_t ABI is_neo_mode() {
    static int cached = -1;
    if (cached < 0) {
        const char* e = getenv("RC_NEO_MODE");
        cached = (e && e[0] != '0') ? 1 : 0;
        printf("[RC Runtime] sceKernelIsNeoMode -> %d\n", cached);
        fflush(stdout);
    }
    return cached;
}

int32_t ABI has_neo_mode() {
    return is_neo_mode();
}

extern "C" int rcps4_is_neo_mode() {
    return is_neo_mode();
}

int32_t ABI is_prospero() {
    return 0; // Orbis, stays at 30hz per eboot strings
}

int32_t ABI is_stack(void* addr, void** start, void** end) {
#ifdef _WIN32
    ULONG_PTR lo_w = 0, hi_w = 0;
    GetCurrentThreadStackLimits(&lo_w, &hi_w);
    void* base = (void*)lo_w;
    size_t size = (size_t)(hi_w - lo_w);
#else
    pthread_attr_t a;
    if (pthread_getattr_np(pthread_self(), &a) != 0) {
        return 22;
    }
    void* base;
    size_t size;
    pthread_attr_getstack(&a, &base, &size);
    pthread_attr_destroy(&a);
#endif
    uintptr_t lo = (uintptr_t)base, hi = lo + size, p = (uintptr_t)addr;
    if (p < lo || p >= hi) {
        return 22;
    }
    if (start) {
        *start = base;
    }
    if (end) {
        *end = (void*)hi;
    }
    return 0;
}

int32_t ABI set_prt_aperture(int32_t id, uint64_t address, uint64_t size) {    // Mirrors ShadPS4's validation; no GPU VM in the translation model yet.
    fprintf(stderr, "Runtime: set_prt_aperture(id=%d, address=0x%llx, size=0x%llx)\n",
            id, (unsigned long long)address, (unsigned long long)size);
    fflush(stderr);
    static const uint64_t kStart = 0x1000000000u;
    static const uint64_t kSize = 0xec00000000u;
    if (id < 0 || id >= 3) {
        return 22;
    }
    if (address < kStart || address + size > kStart + kSize) {
        return 22;
    }
    return 0;
}

int ABI time_utc_to_local(int64_t utc, void* out_tm) {
    // Argument order is unverified, so memory is never touched: any arity and
    // order is crash-free; lobby timestamps stay as the caller left them.
    (void)utc;
    (void)out_tm;
    return 0;
}

int ABI time_local_to_utc(const void* in_tm, int64_t* utc) {
    (void)in_tm;
    (void)utc;
    return 0;
}

void ABI cxa_finalize_nop(void* dso) {
    // PRX teardown finalizers: leaking is safe, running them is not our job.
    (void)dso;
}

int32_t ABI heap_trace_nop(void* info) {
    // sceLibcHeapGetTraceInfo fills a small struct during libc init and the
    // caller dereferences field +16 unconditionally: it must be a real
    // writable buffer. Layout (read off the init worker): +0 pointer (kept),
    // +8 size-ish, +16 zeroed scratch. Buffers intentionally leak (init-once).
    if (!info) {
        return 22;
    }
    char* a = static_cast<char*>(calloc(1, 65536));
    char* b = static_cast<char*>(calloc(1, 65536));
    if (!a || !b) {
        free(a);
        free(b);
        return 12;
    }
    uintptr_t* o = static_cast<uintptr_t*>(info);
    o[0] = (uintptr_t)a;
    o[1] = 65536;
    o[2] = (uintptr_t)b;
    return 0;
}

} // namespace rcps4::runtime
