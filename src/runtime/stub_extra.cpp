#include "stub_extra.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern "C" {
int32_t* runtime_errno();
}

namespace rcps4::runtime {

namespace {

// RC_TRACE_STUB=1: log every stub call with the GUEST return address, so the
// calling init site can be attributed offline (addr - 0x800000000 = eboot RVA).
// Temporary init-path diagnosis; all logging is env-gated (zero cost otherwise).
int stub_trace_on() {
    static int v = -1;
    if (v < 0) {
        const char* e = getenv("RC_TRACE_STUB");
        v = (e && e[0] == '1') ? 1 : 0;
    }
    return v;
}
#define STUB_HIT()                                                                          \
    do {                                                                                    \
        if (stub_trace_on()) {                                                              \
            static unsigned n = 0;                                                          \
            if (n++ < 2000) {                                                               \
                fprintf(stderr, "RC stub %s from guest %p\n", __func__,                    \
                        __builtin_return_address(0));                                       \
            }                                                                               \
        }                                                                                   \
    } while (0)

} // namespace

void ABI stub_void() { STUB_HIT(); }

int ABI stub_zero() {
    STUB_HIT();
    return 0;
}

void* ABI stub_null() {
    STUB_HIT();
    return nullptr;
}

int ABI stub_minus_one() {
    STUB_HIT();
    return -1;
}

void ABI stub_free(void* p) {
    // rcps4: deliberately a no-op, NEVER host free(). Our paired allocate stub
    // returns NULL (no host memory is ever handed out), while the game also
    // passes pointers from ITS OWN heap here (NpToolkit lobby containers on the
    // offline path). free()ing those with the host allocator corrupts the host
    // heap (observed: "double free or corruption" abort from guest 0x1765d38
    // via this stub). Worst case is a tiny game-heap leak of dead lobby state.
    (void)p;
}

int32_t ABI stub_offline_net() {
    STUB_HIT();
    *runtime_errno() = 101; // ENETUNREACH, same both OSs
    return -1;
}

int32_t ABI stub_no_socket() {
    STUB_HIT();
    *runtime_errno() = 97; // EAFNOSUPPORT
    return -1;
}

int32_t ABI stub_signed_out() {
    STUB_HIT();
    return (int32_t)0x80550006; // NP signed-out, games branch to offline path
}

void* ABI stub_null_ntop() {
    STUB_HIT();
    *runtime_errno() = 97;
    return nullptr;
}

int ABI stub_zero_pton() {
    STUB_HIT();
    *runtime_errno() = 22;
    return 0;
}

int32_t ABI errdlg_update() {
    STUB_HIT();
    return 3; // CommonDialog::Status::FINISHED
}

int32_t ABI savedlg_getresult(void* result) {
    STUB_HIT();
    // OrbisSaveDataDialogResult: {mode, result, buttonId, :32, dirName, param,
    // userData, reserved[32]} — 72 bytes total. USER_CANCELED is the safe answer:
    // the game dismisses without dereferencing dirName/param.
    if (!result) {
        return (int32_t)0x80B8000D; // ARG_NULL
    }
    memset(result, 0, 72);
    static_cast<uint32_t*>(result)[1] = 1; // Result::USER_CANCELED
    return 0; // Error::OK
}

} // namespace rcps4::runtime
