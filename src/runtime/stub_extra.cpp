#include "stub_extra.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

extern "C" {
int32_t* runtime_errno();
}

namespace rcps4::runtime {

void stub_void() {}

int stub_zero() {
    return 0;
}

void* stub_null() {
    return nullptr;
}

int stub_minus_one() {
    return -1;
}

void stub_free(void* p) {
    free(p);
}

int32_t stub_offline_net() {
    *runtime_errno() = 101; // ENETUNREACH, same both OSs
    return -1;
}

int32_t stub_no_socket() {
    *runtime_errno() = 97; // EAFNOSUPPORT
    return -1;
}

int32_t stub_signed_out() {
    return (int32_t)0x80550006; // NP signed-out, games branch to offline path
}

void* stub_null_ntop() {
    *runtime_errno() = 97;
    return nullptr;
}

int stub_zero_pton() {
    *runtime_errno() = 22;
    return 0;
}

int32_t errdlg_update() {
    return 3; // CommonDialog::Status::FINISHED
}

int32_t savedlg_getresult(void* result) {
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
