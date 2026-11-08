#include "stub_extra.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <filesystem>
#include <mutex>
#include "../common/trophy_db.h"

extern "C" {
int32_t* runtime_errno();
const char* runtime_file_user_dir();
void rcgpu_trophy_unlock(int trophy_id);
unsigned char* rcps4_get_guest_image(void);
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

static std::mutex s_trophy_mutex;
static bool s_trophies_unlocked[rc::trophy::TOTAL_TROPHIES] = {false};
static bool s_trophies_loaded = false;

static void get_trophy_log_path(char* out, size_t size, const char* user_dir) {
    std::error_code ec;
    std::filesystem::create_directories("trophies", ec);
    if (!ec && std::filesystem::exists("trophies", ec)) {
        snprintf(out, size, "trophies/trophies.log");
        return;
    }
    char user_trophies[600];
    snprintf(user_trophies, sizeof(user_trophies), "%s/trophies", user_dir);
    std::filesystem::create_directories(user_trophies, ec);
    if (!ec && std::filesystem::exists(user_trophies, ec)) {
        snprintf(out, size, "%s/trophies.log", user_trophies);
        return;
    }
    snprintf(out, size, "%s/trophies.log", user_dir);
}

static void load_unlocked_trophies(const char* user_dir) {
    if (s_trophies_loaded) return;

    auto parse_log = [](const char* filepath) {
        FILE* f = fopen(filepath, "r");
        if (f) {
            int id;
            long long ts;
            while (fscanf(f, "%d %lld", &id, &ts) == 2) {
                if (id >= 0 && id < rc::trophy::TOTAL_TROPHIES) {
                    s_trophies_unlocked[id] = true;
                }
            }
            fclose(f);
        }
    };

    char path[600];
    get_trophy_log_path(path, sizeof(path), user_dir);
    parse_log(path);

    char legacy_path[600];
    snprintf(legacy_path, sizeof(legacy_path), "%s/trophies.log", user_dir);
    if (strcmp(path, legacy_path) != 0) {
        parse_log(legacy_path);
    }

    s_trophies_loaded = true;
}

static void do_trophy_unlock(int32_t trophy_id) {
    std::scoped_lock lock(s_trophy_mutex);
    const char* user_dir = runtime_file_user_dir();
    load_unlocked_trophies(user_dir);

    if (!s_trophies_unlocked[trophy_id]) {
        s_trophies_unlocked[trophy_id] = true;
        char path[600];
        get_trophy_log_path(path, sizeof(path), user_dir);
        FILE* f = fopen(path, "a");
        if (f) {
            fprintf(f, "%d %lld\n", trophy_id, (long long)time(NULL));
            fclose(f);
        }
        printf("Runtime: trophy %d unlocked\n", trophy_id);
        rcgpu_trophy_unlock(trophy_id);

        // Check if all 46 base trophies are unlocked to award Platinum (ID 0)
        if (rc::trophy::IsPlatinumDue(s_trophies_unlocked) && !s_trophies_unlocked[0]) {
            s_trophies_unlocked[0] = true;
            f = fopen(path, "a");
            if (f) {
                fprintf(f, "%d %lld\n", 0, (long long)time(NULL));
                fclose(f);
            }
            printf("Runtime: trophy 0 (Platinum) unlocked!\n");
            rcgpu_trophy_unlock(0);
        }
    }
}

static void* s_toolkit_event_callback = nullptr;

void ABI rcps4_toolkit_parameters_ctor(void* self, void* callback, void* title_id, void* p1, uint64_t p2, void* alloc_impl) {
    (void)title_id; (void)p1; (void)p2; (void)alloc_impl;
    if (self) {
        memset(self, 0, 0x100);
        *(void**)self = callback;
    }
    s_toolkit_event_callback = callback;
    printf("Runtime: NpToolkit Parameters ctor (callback=%p)\n", callback);
}

int32_t ABI rcps4_toolkit_init(const void* params, bool async) {
    (void)async;
    if (params) {
        void* cb = *(void* const*)params;
        if (cb) {
            s_toolkit_event_callback = cb;
        }
    }
    printf("Runtime: NpToolkit Interface::init (callback=%p)\n", s_toolkit_event_callback);
    return 0;
}

int32_t ABI rcps4_toolkit_trophy_register_set(const void* req, bool async) {
    (void)req;
    (void)async;
    printf("Runtime: NpToolkit trophyRegisterSet called (req=%p, async=%d)\n", req, (int)async);

    // 1. Direct memory poke into TrophyManager (0x48a78c0 in guest image for CUSA01073 v1.09):
    // +0x18: registered flag
    // +0x1a: ready/unlocked flag checked by unlock_trophy() at 0x176894e
    unsigned char* img = rcps4_get_guest_image();
    if (img) {
        img[0x48a78c0 + 0x18] = 1;
        img[0x48a78c0 + 0x1a] = 1;
        printf("Runtime: TrophyManager flags set: [0x48a78c0+0x18]=1, [0x48a78c0+0x1a]=1\n");
    }

    // 2. Also poke via caller's r14 register if valid (r14 is callee-saved and holds TrophyManager this-pointer)
    uintptr_t r14_val = 0;
#if defined(__x86_64__) || defined(_M_X64)
#if defined(__GNUC__) || defined(__clang__)
    asm volatile("mov %%r14, %0" : "=r"(r14_val));
#endif
    if (r14_val > 0x10000 && (!img || r14_val != (uintptr_t)img)) {
        *(uint8_t*)(r14_val + 0x18) = 1;
        *(uint8_t*)(r14_val + 0x1a) = 1;
        printf("Runtime: TrophyManager flags poked via r14=%p\n", (void*)r14_val);
    }
#endif

    // 3. Dispatch Event 172 (SCE_TOOLKIT_NP_TROPHY_EVENT_REGISTER_SET_SUCCESS) to engine event router
    if (s_toolkit_event_callback) {
        struct Event {
            uint32_t service_type; // 12 = Trophy
            uint32_t event_id;     // 172 = RegisterSet success
            uint32_t user_id;
            uint32_t error_code;
            uint64_t pad[8];
        } ev = {};
        ev.service_type = 12;
        ev.event_id = 172;
        ev.user_id = 1;
        ev.error_code = 0;
        using CallbackFn = void ABI (*)(const Event*);
        ((CallbackFn)s_toolkit_event_callback)(&ev);
        printf("Runtime: Dispatched trophyRegisterSet success event (172) to callback %p\n", s_toolkit_event_callback);
    }

    return 0; // Success
}

int32_t ABI rcps4_toolkit_trophy_unlock(const void* req, bool async) {
    (void)async;
    printf("Runtime: rcps4_toolkit_trophy_unlock called (req=%p, async=%d)\n", req, (int)async);
    if (!req) return 0;
    // Disassembly analysis confirms trophy_id is at offset +0x30
    int32_t trophy_id = *(const int32_t*)((const char*)req + 0x30);
    printf("Runtime: trophy_id from req (+0x30) = %d\n", trophy_id);
    if (trophy_id > 0 && trophy_id < rc::trophy::TOTAL_TROPHIES) {
        do_trophy_unlock(trophy_id);
    } else {
        printf("Runtime: WARNING - unexpected trophy_id %d\n", trophy_id);
    }
    return 0; // ORBIS_OK (jns branch taken in game binary)
}

} // namespace rcps4::runtime
