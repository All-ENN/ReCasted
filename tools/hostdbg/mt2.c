// Minimal malloc interposer: redzones + double-free detection + backtraces.
// Uses __libc_* directly (no dlsym -> no init-order recursion).
// Unknown (foreign) pointers pass through to real free.
// Log: $MT_LOG (default /tmp/opencode/mt/free.log).
#define _GNU_SOURCE
#include <execinfo.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern void* __libc_malloc(size_t);
extern void* __libc_calloc(size_t, size_t);
extern void* __libc_realloc(void*, size_t);
extern void __libc_free(void*);

#define MAGIC 0x4d5432434c4c5942ull
#define CANARY 0x9e3779b97f4a7c15ull
#define MAXLIVE (1 << 20)
#define NRING 4096

static FILE* logf = 0;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
typedef struct { void* user; size_t size; } Live;
static Live* live = 0;
static void* ring[NRING];
static size_t ring_at = 0;
static int log_opened = 0;

typedef struct { uint64_t magic; size_t size; } Head;

static void ensure_log(void) {
    if (log_opened) return;
    log_opened = 1;
    const char* p = getenv("MT_LOG");
    logf = fopen(p && p[0] ? p : "/tmp/opencode/mt/free.log", "w");
    live = __libc_malloc(sizeof(Live) * MAXLIVE);
    if (live) memset(live, 0, sizeof(Live) * MAXLIVE);
}
static void track_add(void* u, size_t s) {
    if (!live) return;
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < MAXLIVE; i++) {
        if (!live[i].user) { live[i].user = u; live[i].size = s; break; }
    }
    pthread_mutex_unlock(&lock);
}
// 1 tracked (fills *s), 0 unknown, -1 recently freed (double free)
static int track_lookup(void* u, size_t* s) {
    int r = 0;
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < MAXLIVE; i++) {
        if (live[i].user == u) {
            live[i].user = 0; if (s) *s = live[i].size; r = 1; break;
        }
    }
    if (!r) {
        for (size_t i = 0; i < NRING; i++) {
            if (ring[i] == u) { r = -1; break; }
        }
    }
    pthread_mutex_unlock(&lock);
    return r;
}
static void track_ring_add(void* u) {
    pthread_mutex_lock(&lock);
    ring[ring_at % NRING] = u;
    ring_at++;
    pthread_mutex_unlock(&lock);
}
static void bt(const char* what, void* p) {
    void* frames[14];
    int n = backtrace(frames, 14);
    char** syms = backtrace_symbols(frames, n);
    if (logf) {
        fprintf(logf, "VIOLATION %s ptr=%p\n", what, p);
        for (int i = 0; i < n; i++) fprintf(logf, "  #%d %s\n", i, syms[i]);
        fflush(logf);
    }
}

void* malloc(size_t s) {
    ensure_log();
    char* b = __libc_malloc(sizeof(Head) + s + 8);
    if (!b) return 0;
    ((Head*)b)->magic = MAGIC;
    ((Head*)b)->size = s;
    *(uint64_t*)(b + sizeof(Head) + s) = CANARY;
    void* u = b + sizeof(Head);
    track_add(u, s);
    return u;
}
void* calloc(size_t n, size_t s) {
    ensure_log();
    size_t t = n * s;
    void* u = malloc(t);
    if (u) memset(u, 0, t);
    return u;
}
void free(void* u) {
    if (!u) return;
    ensure_log();
    size_t s = 0;
    int st = track_lookup(u, &s);
    char* b = (char*)u - sizeof(Head);
    if (st == -1) { bt("double-free", u); abort(); }
    if (st == 0) { __libc_free(u); return; }  // foreign: pass through
    if (((Head*)b)->magic != MAGIC) { bt("bad-header", u); abort(); }
    if (*(uint64_t*)(b + sizeof(Head) + s) != CANARY) { bt("tail-overrun", u); abort(); }
    ((Head*)b)->magic = 0;
    track_ring_add(u);
    __libc_free(b);
}
void* realloc(void* u, size_t s) {
    ensure_log();
    if (!u) return malloc(s);
    if (!s) { free(u); return 0; }
    size_t old = 0;
    int st = track_lookup(u, &old);
    char* b = (char*)u - sizeof(Head);
    if (st != 1) return __libc_realloc(u, s);  // foreign (or double): real one
    char* nb = __libc_malloc(sizeof(Head) + s + 8);
    if (!nb) { track_add(u, old); return 0; }
    memcpy(nb + sizeof(Head), b + sizeof(Head), old < s ? old : s);
    ((Head*)nb)->magic = MAGIC;
    ((Head*)nb)->size = s;
    *(uint64_t*)(nb + sizeof(Head) + s) = CANARY;
    ((Head*)b)->magic = 0;
    track_ring_add(u);
    __libc_free(b);
    void* nu = nb + sizeof(Head);
    track_add(nu, s);
    return nu;
}
