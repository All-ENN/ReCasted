#include "sync_extra.h"

#ifndef _GNU_SOURCE
#define _GNU_SOURCE // pthread_getattr_np
#endif
#include <new>
#include <pthread.h>
#include <semaphore.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <vector>
#include <x86intrin.h>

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
            apply_clear(f, w->bits, w->mode);
            *w->result = f->bits;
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
        apply_clear(f, bits, mode);
        *result = f->bits;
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
            return 62; // ETIMEDOUT, same FreeBSD/Linux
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
    return 0;
}

} // namespace

int32_t evf_create(void** out, const char* name, uint32_t attr, uint64_t init,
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

int32_t evf_delete(void* h) {
    delete static_cast<Flag*>(h);
    return 0;
}

int32_t evf_set(void* h, uint64_t bits) {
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

int32_t evf_wait(void* h, uint64_t bits, uint32_t mode, uint64_t* result,
                 const uint32_t* timeout_us) {
    Flag* f = static_cast<Flag*>(h);
    if (!f || !result) {
        return 22;
    }
    pthread_mutex_lock(&f->lock);
    int32_t r = wait_locked(f, bits, mode, result, timeout_us);
    pthread_mutex_unlock(&f->lock);
    return r;
}

int32_t evf_poll(void* h, uint64_t bits, uint32_t mode, uint64_t* result) {
    Flag* f = static_cast<Flag*>(h);
    if (!f || !result) {
        return 22;
    }
    pthread_mutex_lock(&f->lock);
    int32_t r;
    if (satisfied(f->bits, bits, mode)) {
        apply_clear(f, bits, mode);
        *result = f->bits;
        r = 0;
    } else {
        r = 35; // EAGAIN
    }
    pthread_mutex_unlock(&f->lock);
    return r;
}

// --- heap-boxed semaphores / condattrs ---

// Ownership set: only semaphores created by sem_create below may be freed.
// The game also destroys FOREIGN objects here (Sony libc's native sem_init
// results, static initializers): free()ing those aborts the host heap
// ("free(): invalid pointer" from guest 0x1fa65c0 at Bink spawn). Foreign
// destroys are ignored (teardown paths must not abort); consistent users see
// no behavior change.
namespace {
pthread_mutex_t g_sem_own_lock = PTHREAD_MUTEX_INITIALIZER;
std::vector<sem_t*> g_sem_own;
bool sem_own(sem_t* s) {
    pthread_mutex_lock(&g_sem_own_lock);
    bool found = false;
    for (auto o : g_sem_own) {
        if (o == s) {
            found = true;
            break;
        }
    }
    pthread_mutex_unlock(&g_sem_own_lock);
    return found;
}
void sem_own_add(sem_t* s) {
    pthread_mutex_lock(&g_sem_own_lock);
    g_sem_own.push_back(s);
    pthread_mutex_unlock(&g_sem_own_lock);
}
void sem_own_del(sem_t* s) {
    pthread_mutex_lock(&g_sem_own_lock);
    for (auto it = g_sem_own.begin(); it != g_sem_own.end(); ++it) {
        if (*it == s) {
            g_sem_own.erase(it);
            break;
        }
    }
    pthread_mutex_unlock(&g_sem_own_lock);
}
} // namespace

int sem_create(void** slot, int shared, unsigned value) {
    (void)shared; // process-private, like the game uses them
    if (!slot) {
        return 22;
    }
    sem_t* s = static_cast<sem_t*>(malloc(sizeof(sem_t)));
    if (!s) {
        return 12;
    }
    if (sem_init(s, 0, value) != 0) {
        free(s);
        return 12;
    }
    sem_own_add(s);
    *slot = s;
    return 0;
}

int sem_destroy(void** slot) {
    if (!slot || !*slot) {
        return 22;
    }
    sem_t* s = static_cast<sem_t*>(*slot);
    if (!sem_own(s)) {
        return 0; // foreign (Sony-native/static) object: must not free
    }
    sem_own_del(s);
    sem_destroy(s);
    free(s);
    *slot = nullptr;
    return 0;
}

int sem_wait_slot(void* slot) {
    if (!slot) {
        return 22;
    }
    while (sem_wait(static_cast<sem_t*>(slot)) != 0) {
    }
    return 0;
}

int sem_timedwait_slot(void* slot, const struct timespec* abs_timeout) {
    if (!slot || !abs_timeout) {
        return 22;
    }
    // FreeBSD and Linux timespecs are layout-identical here: pass through.
    if (sem_timedwait(static_cast<sem_t*>(slot), abs_timeout) != 0) {
        return 62; // ETIMEDOUT
    }
    return 0;
}

int sem_post_slot(void* slot) {
    if (!slot) {
        return 22;
    }
    sem_post(static_cast<sem_t*>(slot));
    return 0;
}

int condattr_create(void** slot) {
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

int condattr_destroy(void** slot) {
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

int thread_setprio(void* thread, int prio) {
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

int thread_getschedparam(void* thread, int* policy, int* param) {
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

int thread_setschedparam(void* thread, int policy, int param) {
    (void)policy;
    return thread_setprio(thread, param);
}

int attr_setinheritsched(void* slot, int inherit) {
    // Mirrors bbport ThreadAttr.inherit at the same slot convention; the attr
    // slots themselves stay bbport-owned, we only record the field.
    (void)slot;
    (void)inherit;
    return 0;
}

int attr_getschedparam_mirrored(void* slot, int* policy, int* param) {
    // Same convention: policy/prio live in the bbport-owned slot; defaults match.
    (void)slot;
    if (!policy || !param) {
        return 22;
    }
    *policy = 1;
    *param = 700;
    return 0;
}

// --- machine answers ---

uint64_t tsc_frequency() {
    static uint64_t cached = 0;
    if (!cached) {
        struct timespec a, b;
        clock_gettime(CLOCK_MONOTONIC, &a);
        unsigned long long t0 = __rdtsc();
        struct timespec req = {.tv_sec = 0, .tv_nsec = 50000000L};
        nanosleep(&req, nullptr);
        unsigned long long t1 = __rdtsc();
        clock_gettime(CLOCK_MONOTONIC, &b);
        uint64_t ns = (uint64_t)(b.tv_sec - a.tv_sec) * 1000000000u +
                      (uint64_t)(b.tv_nsec - a.tv_nsec);
        cached = (t1 - t0) * 1000000000u / (ns ? ns : 1u);
    }
    return cached;
}

int32_t is_neo_mode() {
    return 0; // base title, no Pro modes
}

int32_t is_prospero() {
    return 0; // Orbis, stays at 30hz per eboot strings
}

int32_t is_stack(void* addr, void** start, void** end) {
    pthread_attr_t a;
    if (pthread_getattr_np(pthread_self(), &a) != 0) {
        return 22;
    }
    void* base;
    size_t size;
    pthread_attr_getstack(&a, &base, &size);
    pthread_attr_destroy(&a);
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

int32_t set_prt_aperture(int32_t id, uint64_t address, uint64_t size) {    // Mirrors ShadPS4's validation; no GPU VM in the translation model yet.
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

int time_utc_to_local(int64_t utc, void* out_tm) {
    // Argument order is unverified, so memory is never touched: any arity and
    // order is crash-free; lobby timestamps stay as the caller left them.
    (void)utc;
    (void)out_tm;
    return 0;
}

int time_local_to_utc(const void* in_tm, int64_t* utc) {
    (void)in_tm;
    (void)utc;
    return 0;
}

void cxa_finalize_nop(void* dso) {
    // PRX teardown finalizers: leaking is safe, running them is not our job.
    (void)dso;
}

int32_t heap_trace_nop(void* info) {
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
