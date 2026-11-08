#pragma once

// STUB tier bodies (see resolve_stub.cpp for routing).
// Offline console: lobby/card paths are dead, so stubs must fail fast and loud
// (never hang on a never-completing Future): request-likes return -1,
// state queries return idle-zero, allocators return NULL, ctors/dtors are void.

#include <stdint.h>

#ifndef ABI
#define ABI __attribute__((sysv_abi))
#endif

namespace rcps4::runtime {

// Generic shapes (SysV: ignored register/stack args are safe).
void ABI stub_void();
int ABI stub_zero();
void* ABI stub_null();
int ABI stub_minus_one();
void ABI stub_free(void* p);

// Offline network: -1 + errno. Signed-out PSN code for Np* families.
int32_t ABI stub_offline_net();   // -1, ENETUNREACH
int32_t ABI stub_no_socket();     // -1, EAFNOSUPPORT
int32_t ABI stub_signed_out();    // 0x80550006
void* ABI stub_null_ntop();       // inet_ntop failure
int ABI stub_zero_pton();         // inet_pton failure

// Dialogs: auto-finish. ErrorDialog UpdateStatus -> FINISHED(3);
// SaveDataDialog GetResult fills USER_CANCELED(1), returns Error OK(0).
int32_t ABI errdlg_update();
int32_t ABI savedlg_getresult(void* result);

// NpToolkit hooks: parameter ctor, interface init, trophy register set, trophy unlock
void ABI rcps4_toolkit_parameters_ctor(void* self, void* callback, void* title_id, void* p1, uint64_t p2, void* alloc_impl);
int32_t ABI rcps4_toolkit_init(const void* params, bool async);
int32_t ABI rcps4_toolkit_trophy_register_set(const void* req, bool async);
int32_t ABI rcps4_toolkit_trophy_unlock(const void* req, bool async);

} // namespace rcps4::runtime
