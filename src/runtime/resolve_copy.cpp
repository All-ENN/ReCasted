#include "resolve_copy.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sched.h>
#include <time.h>

#include "posix_file.h"
#include "rcps4_resolve.h" // kImports table for NID -> name
#include "sync_extra.h"

extern "C" {
uintptr_t runtime_resolve(const char* name, int is_data);
}

namespace rcps4::runtime {

namespace {

// --- rcps4: thread-create must not return before the child attached its TCB.
//
// bbport publishes the GuestThread handle and returns from create() while the
// child still has to run attach() (which stores t->tcb, the FIRST word of the
// handle). Ratchet's render-pool create (eboot 0xe9bd00) reads handle[0]
// synchronously right after creating and treats NULL as failure, which fails
// render-init check #1 (0x16f3f50) -> B (0x16f8fb0) calls A (0x16f8ec0) ->
// nil-struct SEGV at 0x16ee3aa. On the PS4 the TCB is valid at create-return;
// wait for it here (bounded: attach is the child's first act, and on timeout
// we fall back to stock behavior, never a regression).
int32_t create_await_attach(int32_t r, void** out) {
    if (r != 0 || !out || !*out) {
        return r;
    }
    void* const* tcb = (void* const*)*out; // GuestThread.tcb, first word
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    while (__atomic_load_n(tcb, __ATOMIC_ACQUIRE) == nullptr) {
        struct timespec t1;
        clock_gettime(CLOCK_MONOTONIC, &t1);
        uint64_t ms = (uint64_t)(t1.tv_sec - t0.tv_sec) * 1000 +
                      (uint64_t)(t1.tv_nsec - t0.tv_nsec) / 1000000;
        if (ms > 2000) {
            break;
        }
        sched_yield(); // let the child run attach()
    }
    return r;
}

#ifndef ABI
#define ABI __attribute__((sysv_abi))
#endif

using GuestThreadEntry = void* (ABI *)(void*);
using SceCreateFn = int32_t ABI (void**, void**, GuestThreadEntry, void*, const char*);
using PosixCreateFn = int32_t ABI (void**, void**, GuestThreadEntry, void*);

static void log_spawn(const char* name, GuestThreadEntry entry, void* arg) {
    // Temporary hang diagnosis (Bink IO vanishes): which guest function each
    // thread starts at. Env-gated via RC_TRACE_STUB (same gate as stub logs).
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("RC_TRACE_STUB");
        on = (e && e[0] == '1') ? 1 : 0;
    }
    if (on && entry) {
        fprintf(stderr, "RC thread '%s' entry=%p arg=%p\n", name ? name : "(posix)",
                (void*)entry, arg);
    }
}

int32_t ABI create_sce_wrap(void** out, void** attr, GuestThreadEntry entry,
                            void* arg, const char* name) {
    static SceCreateFn* f = nullptr;
    if (!f) {
        f = (SceCreateFn*)runtime_resolve("6UgtwV+0zb4#p#J", 0); // stock spelling
    }
    if (!f) {
        return (int32_t)0x80020016; // INVALID (unreachable: stock implements it)
    }
    log_spawn(name, entry, arg);
    return create_await_attach(f(out, attr, entry, arg, name), out);
}

int32_t ABI create_posix_wrap(void** out, void** attr, GuestThreadEntry entry,
                              void* arg) {
    static PosixCreateFn* f = nullptr;
    if (!f) {
        f = (PosixCreateFn*)runtime_resolve("OxhIB8LB-PQ#I#J", 0);
    }
    if (!f) {
        return 22;
    }
    log_spawn(NULL, entry, arg);
    return create_await_attach(f(out, attr, entry, arg), out);
}

int32_t ABI create_posix_name_wrap(void** out, void** attr, GuestThreadEntry entry,
                                   void* arg, const char* name) {
    static SceCreateFn* f = nullptr; // same arity as the sce create
    if (!f) {
        f = (SceCreateFn*)runtime_resolve("Jmi+9w9u0E4#I#J", 0);
    }
    if (!f) {
        return 22;
    }
    log_spawn(name, entry, arg);
    return create_await_attach(f(out, attr, entry, arg, name), out);
}

// Retail PS4 ignores DebugRaiseExceptionOnReleaseMode (Sony libc's abort path);
// bbport stops on both variants. Keep the plain one loud, nop only release-mode.
int32_t ABI debug_raise_nop(int code, uint64_t argument) {
    (void)code;
    (void)argument;
    return 0;
}

// --- signature adapters (guest SysV == host SysV, only repacking) ---

int ABI sched_yield_guest() {
#ifdef _WIN32
    if (!SwitchToThread()) Sleep(0);
    return 0;
#else
    return sched_yield();
#endif
}

int ABI setschedparam_adapter(void* thread, int policy, const sched_param* param) {
    if (!param) {
        return 22;
    }
    return thread_setschedparam(thread, policy, param->sched_priority);
}

int ABI getschedparam_adapter(void* thread, int* policy, sched_param* param) {
    if (!param) {
        return 22;
    }
    int prio = 0;
    int r = thread_getschedparam(thread, policy, &prio);
    if (r == 0) {
        param->sched_priority = prio;
    }
    return r;
}

int ABI attrgetschedparam_adapter(void* slot, int* policy, sched_param* param) {
    if (!param) {
        return 22;
    }
    int prio = 0;
    int r = attr_getschedparam_mirrored(slot, policy, &prio);
    if (r == 0) {
        param->sched_priority = prio;
    }
    return r;
}

int ABI attrsetschedparam_adapter(void* slot, const sched_param* param) {
    if (!param) {
        return 22;
    }
    return attr_setschedparam_mirrored(slot, param->sched_priority);
}

struct Route {
    const char* name;
    void* func;
};

// Stateless COPY bodies. Four more COPY names live in bbport but Bloodborne
// never imports them (no Bloodborne NID spelling to forward): sceAjmBatchJob-
// RunSplitBufferRa, sceAudioOutOutputs, sceSaveDataInitialize3,
// sceSaveDataMount2. They resolve by plain symbol through the stock dispatcher
// (symbol_forward below) — no vendored changes, no duplicated state.
const Route kRoutes[] = {
    {"open", (void*)&file_open},    {"read", (void*)&file_read},
    {"write", (void*)&file_write},
    {"close", (void*)&file_close},
    {"lseek", (void*)&file_lseek},
    {"fsync", (void*)&file_fsync},
    {"ftruncate", (void*)&file_ftruncate},
    {"unlink", (void*)&file_unlink},
    {"select", (void*)&file_select},
    {"pthread_attr_setinheritsched", (void*)&attr_setinheritsched},
    {"scePthreadAttrSetinheritsched", (void*)&attr_setinheritsched},
    {"pthread_attr_setschedparam", (void*)&attrsetschedparam_adapter},
    {"scePthreadAttrSetschedparam", (void*)&attrsetschedparam_adapter},
    {"pthread_create", (void*)&create_posix_wrap},
    {"pthread_create_name_np", (void*)&create_posix_name_wrap},
    {"scePthreadCreate", (void*)&create_sce_wrap},
    {"sceKernelDebugRaiseExceptionOnReleaseMode", (void*)&debug_raise_nop},
    {"pthread_setprio", (void*)&thread_setprio},
    {"pthread_setschedparam", (void*)&setschedparam_adapter},
    {"pthread_yield", (void*)&sched_yield_guest},
    {"scePthreadAttrGetschedparam", (void*)&attrgetschedparam_adapter},
    {"scePthreadGetschedparam", (void*)&getschedparam_adapter},
    {"scePthreadSetschedparam", (void*)&setschedparam_adapter},
    {"scePthreadCondattrInit", (void*)&condattr_create},
    {"scePthreadCondattrDestroy", (void*)&condattr_destroy},
    {"sem_init", (void*)&sem_create},
    {"sem_destroy", (void*)&sem_destroy},
    {"sem_wait", (void*)&sem_wait_slot},
    {"sem_timedwait", (void*)&sem_timedwait_slot},
    {"sem_post", (void*)&sem_post_slot},
    {"sceKernelCreateEventFlag", (void*)&evf_create},
    {"sceKernelDeleteEventFlag", (void*)&evf_delete},
    {"sceKernelSetEventFlag", (void*)&evf_set},
    {"sceKernelWaitEventFlag", (void*)&evf_wait},
    {"sceKernelGetTscFrequency", (void*)&tsc_frequency},
    {"sceKernelIsNeoMode", (void*)&is_neo_mode},
    {"sceKernelIsProspero", (void*)&is_prospero},
    {"sceKernelIsStack", (void*)&is_stack},
    {"sceKernelSetPrtAperture", (void*)&set_prt_aperture},
    {"sceKernelConvertUtcToLocaltime", (void*)&time_utc_to_local},
    {"sceKernelConvertLocaltimeToUtc", (void*)&time_local_to_utc},
    {"__cxa_finalize", (void*)&cxa_finalize_nop},
    {"sceLibcHeapGetTraceInfo", (void*)&heap_trace_nop},
};

const char* name_of(const char* nid) {
    for (unsigned i = 0; i < kImportCount; ++i) {
        if (std::strcmp(kImports[i].nid, nid) == 0) {
            return kImports[i].name;
        }
    }
    return nullptr;
}

} // namespace

void* resolve_copy(const char* nid) {
    const char* name = name_of(nid);
    if (!name) {
        return nullptr;
    }
    // Stock-by-symbol: implemented by bbport, no Bloodborne spelling exists.
    // The Ratchet NID spellings live in bbport's import_names.inc (4 added
    // rows), so the stock dispatcher matches them to the plain symbol.
    static const char* kSymbolForward[] = {
        "sceAjmBatchJobRunSplitBufferRa", "sceAudioOutOutputs",
        "sceSaveDataInitialize3", "sceSaveDataMount2",
    };
    for (const char* s : kSymbolForward) {
        if (!std::strcmp(s, name)) {
            return (void*)runtime_resolve(nid, 0);
        }
    }
    for (const auto& r : kRoutes) {
        if (std::strcmp(r.name, name) == 0) {
            return r.func;
        }
    }
    return nullptr; // COPY-verdict but body pending (stateful, see above)
}

} // namespace rcps4::runtime
