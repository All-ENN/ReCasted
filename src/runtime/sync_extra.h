#pragma once

// COPY tier, sync/misc: event flags (local impl, Orbis bit protocol from
// ShadPS4 event_flag.cpp), heap-boxed host sem_t/condattr (PS4 sem_t is a
// pointer slot; attrs are opaque to us), best-effort pthread priorities
// (guest thread handles are bbport-opaque, so Set only records), and
// constant machine answers (Neo/Prospero/tsc/aperture/stack probe).

#include <stdint.h>
#include <time.h>

#ifndef ABI
#define ABI __attribute__((sysv_abi))
#endif

namespace rcps4::runtime {

// Event flag: attribute bits 0x01 FIFO / 0x02 PRIO / 0x10 SINGLE / 0x20 MULTI;
// wait mode 0x01 AND / 0x02 OR with clear 0x10 ALL / 0x20 PATTERN. Timeout is
// microseconds, NULL = infinite. Handle is an opaque heap pointer.
int32_t ABI evf_create(void** out, const char* name, uint32_t attr, uint64_t init,
                       const void* opt);
int32_t ABI evf_delete(void* h);
int32_t ABI evf_set(void* h, uint64_t bits);
int32_t ABI evf_wait(void* h, uint64_t bits, uint32_t mode, uint64_t* result,
                     const uint32_t* timeout_us);
int32_t ABI evf_poll(void* h, uint64_t bits, uint32_t mode, uint64_t* result);

// POSIX sem_t/condattr in guest pointer slots (each holds a malloc'd host object).
int ABI sem_create(void** slot, int shared, unsigned value);
int ABI sem_destroy(void** slot);
int ABI sem_wait_slot(void* slot);
int ABI sem_timedwait_slot(void* slot, const struct timespec* abs_timeout);
int ABI sem_post_slot(void* slot);
int ABI condattr_create(void** slot);
int ABI condattr_destroy(void** slot);

// Best-effort priorities: recorded per opaque handle, applied never.
int ABI thread_setprio(void* thread, int prio);
int ABI thread_getschedparam(void* thread, int* policy, int* param);
int ABI thread_setschedparam(void* thread, int policy, int param);
int ABI attr_setinheritsched(void* slot, int inherit);
int ABI attr_getschedparam_mirrored(void* slot, int* policy, int* param);
int ABI attr_setschedparam_mirrored(void* slot, int prio);

uint64_t ABI tsc_frequency();
int32_t ABI is_neo_mode();
int32_t ABI has_neo_mode();
int32_t ABI is_prospero();
int32_t ABI is_stack(void* addr, void** start, void** end);
int32_t ABI set_prt_aperture(int32_t id, uint64_t address, uint64_t size);
// PRX-internal cosmetics (lobby timestamps etc.): zero-fill, never crash.
int ABI time_utc_to_local(int64_t utc, void* out_tm);
int ABI time_local_to_utc(const void* in_tm, int64_t* utc);
void ABI cxa_finalize_nop(void* dso);
int32_t ABI heap_trace_nop(void* info);

} // namespace rcps4::runtime
