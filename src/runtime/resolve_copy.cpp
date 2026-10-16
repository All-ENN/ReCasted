#include "resolve_copy.h"

#include <cstring>
#include <sched.h>

#include "posix_file.h"
#include "rcps4_resolve.h" // kImports table for NID -> name
#include "sync_extra.h"

namespace rcps4::runtime {

namespace {

// --- signature adapters (guest SysV == host SysV, only repacking) ---

int sched_yield_guest() {
    return sched_yield();
}

int setschedparam_adapter(void* thread, int policy, const sched_param* param) {
    if (!param) {
        return 22;
    }
    return thread_setschedparam(thread, policy, param->sched_priority);
}

int getschedparam_adapter(void* thread, int* policy, sched_param* param) {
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

int attrgetschedparam_adapter(void* slot, int* policy, sched_param* param) {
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

struct Route {
    const char* name;
    void* func;
};

// Stateless COPY bodies. Four more COPY names need bbport's static state
// (sceAjmBatchJobRunSplitBufferRa, sceAudioOutOutputs, sceSaveDataInitialize3,
// sceSaveDataMount2) and stay unresolved here: loader stage either adds their
// NID spellings to import_names.inc upstream (one line each, implementations
// exist but are static-unreachable today) or they get local mirrors.
const Route kRoutes[] = {
    {"open", (void*)&file_open},
    {"read", (void*)&file_read},
    {"write", (void*)&file_write},
    {"close", (void*)&file_close},
    {"lseek", (void*)&file_lseek},
    {"fsync", (void*)&file_fsync},
    {"ftruncate", (void*)&file_ftruncate},
    {"unlink", (void*)&file_unlink},
    {"select", (void*)&file_select},
    {"pthread_attr_setinheritsched", (void*)&attr_setinheritsched},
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
    for (const auto& r : kRoutes) {
        if (std::strcmp(r.name, name) == 0) {
            return r.func;
        }
    }
    return nullptr; // COPY-verdict but body pending (stateful, see above)
}

} // namespace rcps4::runtime
