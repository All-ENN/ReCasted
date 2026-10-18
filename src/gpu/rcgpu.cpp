#include "rcgpu.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <boost/asio/io_context.hpp>
#include <SDL3/SDL.h>

#include "common/elf_info.h"
#include "common/logging/log.h"
#include "common/rdtsc.h"
#include "common/thread.h"
#include "core/emulator_settings.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/libs.h"
#include "core/memory.h"
#include "core/signals.h"
#include "sdl_window.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderdoc.h"

extern "C" {
int runtime_memory_is_mapped(uintptr_t address, uint64_t size);
int runtime_memory_write_backing(uintptr_t address, const void* data, uint64_t size);
void runtime_memory_read_backing(uintptr_t address, void* data, uint64_t size);
uint64_t runtime_memory_clamp(uintptr_t address, uint64_t size);
int runtime_memory_region(uintptr_t address, uintptr_t* start, uintptr_t* end, int* mapped);
const uint64_t* runtime_memory_generation(void);
void runtime_memory_gpu_protect(uintptr_t address, uint64_t size, int read, int write);
typedef void (*RuntimeGpuRange)(uintptr_t address, uint64_t size);
uint64_t runtime_process_time_us(void);
uint64_t runtime_process_time_counter(void);
uint64_t runtime_tsc_frequency(void);
int32_t* runtime_errno(void);
void runtime_memory_set_gpu_hooks(RuntimeGpuRange map, RuntimeGpuRange unmap, RuntimeGpuRange invalidate);
}

Frontend::WindowSDL* g_window = nullptr;

namespace Libraries::GnmDriver { void RegisterLib(Core::Loader::SymbolsResolver* sym); }
namespace Libraries::AvPlayer { void RegisterLib(Core::Loader::SymbolsResolver* sym); }
namespace Libraries::VideoOut { void RegisterLib(Core::Loader::SymbolsResolver* sym); }
namespace Libraries::Kernel { void RegisterEventQueue(Core::Loader::SymbolsResolver* sym); }

namespace {
struct Symbol {
    std::string nid, library, module;
    u64 address;
};
std::vector<Symbol> g_symbols;
u32 g_sdk_version = 0;

std::thread g_window_thread;
std::mutex g_window_mutex;
std::condition_variable g_window_cv;
bool g_window_ready = false;

struct RegionCache {
    u64 generation = 1;
    uintptr_t start = 0, end = 0;
};
thread_local RegionCache region_cache;

bool CachedMapped(VAddr address, u64 size) {
    static const uint64_t* const generation_ptr = runtime_memory_generation();
    if (!generation_ptr) return false;
    const u64 generation = __atomic_load_n(generation_ptr, __ATOMIC_ACQUIRE);
    if (generation & 1) return false;
    auto& cache = region_cache;
    if (cache.generation == generation && address >= cache.start && address + size <= cache.end) {
        return true;
    }
    uintptr_t start = 0, end = 0;
    int mapped = 0;
    if (!runtime_memory_region(address, &start, &end, &mapped) || !mapped) {
        return false;
    }
    cache = {generation, start, end};
    return address + size <= end;
}
} // namespace

namespace Core::Loader {
void SymbolsResolver::AddSymbol(const char* nid, const char* library, const char* module, SymbolType,
                                u64 address) {
    g_symbols.push_back({nid, library, module, address});
}
} // namespace Core::Loader

namespace Core {
class Emulator {
public:
    static void FillElfInfo(const RcGpuConfig& config) {
        auto& info = Common::ElfInfo::Instance();
        info.initialized = true;
        info.game_serial = config.serial ? config.serial : "CUSA01073";
        info.title = config.title ? config.title : "Ratchet & Clank";
        info.sdk_ver = config.sdk_version;
        info.psf_attributes.raw = config.psf_attributes;
    }
};

void MemoryManager::SetRasterizer(Vulkan::Rasterizer* rasterizer_) {
    rasterizer = rasterizer_;
    runtime_memory_set_gpu_hooks(
        [](uintptr_t address, uint64_t size) {
            auto* r = Memory::Instance()->GetRasterizer();
            if (r) {
                r->RegisterMemory(address, size);
                r->MapMemory(address, size);
            }
        },
        [](uintptr_t address, uint64_t size) {
            auto* r = Memory::Instance()->GetRasterizer();
            if (r) r->UnmapMemory(address, size);
        },
        [](uintptr_t address, uint64_t size) {
            auto* r = Memory::Instance()->GetRasterizer();
            if (r) r->InvalidateMemory(address, size);
        });
}

u64 MemoryManager::ClampRangeSize(VAddr virtual_addr, u64 size) {
    if (size && CachedMapped(virtual_addr, size)) {
        return size;
    }
    return runtime_memory_clamp(virtual_addr, size);
}

void MemoryManager::CopySparseMemory(VAddr source, u8* dest, u64 size) {
    static const bool precise = (EmulatorSettings.GetReadbacksMode() == GpuReadbacksMode::Precise);
    if (precise) {
        runtime_memory_read_backing(source, dest, size);
        return;
    }
    if (size && CachedMapped(source, size)) {
        std::memcpy(dest, reinterpret_cast<const void*>(source), size);
        return;
    }
    while (size) {
        uintptr_t start = 0, end = 0;
        int mapped = 0;
        if (!runtime_memory_region(source, &start, &end, &mapped)) {
            end = source + size;
        }
        const u64 n = std::min<u64>(size, end - source);
        if (mapped) std::memcpy(dest, reinterpret_cast<const void*>(source), n);
        else std::memset(dest, 0, n);
        source += n; dest += n; size -= n;
    }
}

void MemoryManager::ReadBacking(VAddr address, void* data, u64 size) {
    runtime_memory_read_backing(address, data, size);
}

bool MemoryManager::TryWriteBacking(void* address, const void* data, u64 size) {
    return runtime_memory_write_backing(reinterpret_cast<uintptr_t>(address), data, size) != 0;
}

void MemoryManager::InvalidateMemory(VAddr address, u64 size) {
    if (rasterizer) rasterizer->InvalidateMemory(address, size);
}

void AddressSpace::Protect(VAddr virtual_addr, u64 size, MemoryPermission perms) {
    runtime_memory_gpu_protect(virtual_addr, size, True(perms & MemoryPermission::Read),
                               True(perms & MemoryPermission::Write));
}

boost::icl::interval_set<VAddr> AddressSpace::GetUsableRegions() {
    boost::icl::interval_set<VAddr> set;
    set += boost::icl::interval<VAddr>::right_open(0x10'0000'0000ULL, 0xfc'0000'0000ULL);
    return set;
}
} // namespace Core

namespace Libraries::Kernel {
u64 PS4_SYSV_ABI sceKernelGetTscFrequency() { return runtime_tsc_frequency(); }
u64 PS4_SYSV_ABI sceKernelReadTsc() { return Common::FencedRDTSC(); }
u64 PS4_SYSV_ABI sceKernelGetProcessTime() { return runtime_process_time_us(); }
u64 PS4_SYSV_ABI sceKernelGetProcessTimeCounter() { return runtime_process_time_counter(); }
u64 PS4_SYSV_ABI sceKernelGetProcessTimeCounterFrequency() { return 1'000'000'000; }
s32 PS4_SYSV_ABI sceKernelIsNeoMode() { return 0; }
s32 PS4_SYSV_ABI sceKernelGetCompiledSdkVersion(s32* ver) {
    if (!ver) return ORBIS_KERNEL_ERROR_EINVAL;
    *ver = s32(g_sdk_version);
    return ORBIS_OK;
}
s32 PS4_SYSV_ABI sceKernelUsleep(u32 microseconds) {
    std::this_thread::sleep_for(std::chrono::microseconds(microseconds));
    return ORBIS_OK;
}

boost::asio::io_context io_context;
static std::mutex m_asio_req;
static std::condition_variable_any cv_asio_req;
static std::atomic<u32> asio_requests{0};
static std::jthread service_thread;

void KernelSignalRequest() {
    std::unique_lock lock{m_asio_req};
    ++asio_requests;
    cv_asio_req.notify_one();
}

static void KernelServiceThread(std::stop_token stoken) {
    Common::SetCurrentThreadName("rc:kernel_service");
    while (!stoken.stop_requested()) {
        {
            std::unique_lock lock{m_asio_req};
            cv_asio_req.wait(lock, stoken, [] { return asio_requests != 0; });
        }
        if (stoken.stop_requested()) break;
        io_context.run();
        io_context.restart();
        asio_requests = 0;
    }
}

void StartKernelService() {
    service_thread = std::jthread{KernelServiceThread};
}

int* PS4_SYSV_ABI __Error() {
    return runtime_errno();
}
} // namespace Libraries::Kernel

extern "C" {

int rcgpu_init(const RcGpuConfig* config) {
    g_sdk_version = config->sdk_version;
    if (config->user_dir) setenv("RC_GPU_USER_DIR", config->user_dir, 0);
    VideoCore::LoadRenderDoc();
    VideoCore::SetOutputDir(config->user_dir ? config->user_dir : "user/captures", "capture");
    Core::Emulator::FillElfInfo(*config);
    const std::string title = config->title ? config->title : "Ratchet & Clank";
    const s32 width = config->width ? config->width : 1280;
    const s32 height = config->height ? config->height : 720;

    g_window_thread = std::thread([title, width, height] {
        Common::SetCurrentThreadName("rc:window");
        auto* window = new Frontend::WindowSDL(width, height, title.c_str());
        {
            std::scoped_lock lock{g_window_mutex};
            g_window = window;
            g_window_ready = true;
        }
        g_window_cv.notify_all();
        while (window->PollEvents()) {
            SDL_Delay(2);
        }
        LOG_INFO(Frontend, "Window closed by user");
        std::fflush(stdout);
        std::_Exit(0);
    });
    g_window_thread.detach();
    {
        std::unique_lock lock{g_window_mutex};
        g_window_cv.wait(lock, [] { return g_window_ready; });
    }
    Core::Loader::SymbolsResolver resolver;
    Libraries::GnmDriver::RegisterLib(&resolver);
    Libraries::VideoOut::RegisterLib(&resolver);
    return 0;
}

void rcgpu_register_kernel(void) {
    Libraries::Kernel::StartKernelService();
    Core::Loader::SymbolsResolver resolver;
    Libraries::Kernel::RegisterEventQueue(&resolver);
    Libraries::AvPlayer::RegisterLib(&resolver);
}

uintptr_t rcgpu_resolve(const char* scoped_nid) {
    const char* hash = std::strchr(scoped_nid, '#');
    const size_t length = hash ? size_t(hash - scoped_nid) : std::strlen(scoped_nid);
    for (const auto& symbol : g_symbols) {
        if (symbol.nid.size() == length && !std::memcmp(symbol.nid.data(), scoped_nid, length)) {
            return uintptr_t(symbol.address);
        }
    }
    return 0;
}

int rcgpu_handle_fault(void* ucontext, void* address) {
    if (Core::Signals::Instance()->DispatchAccessViolation(ucontext, address)) {
        return 1;
    }
    return 0;
}

void rcgpu_dump_guest_writes(void*) {}

int rcgpu_text_input_begin(const char* initial, const char* prompt) {
    if (!g_window) return 0;
    g_window->BeginTextInput(initial ? initial : "", prompt ? prompt : "Text");
    return 1;
}

int rcgpu_text_input_poll(char* out, uint64_t size) {
    if (!g_window) return 2;
    std::string text;
    const int state = g_window->PollTextInput(text);
    if (size) {
        const size_t n = std::min<size_t>(text.size(), size - 1);
        std::memcpy(out, text.data(), n);
        out[n] = 0;
    }
    return state;
}

int rcgpu_overlay_captures_input(void) { return 0; }

void rcgpu_mouse_take(double* dx, double* dy, int* wheel_up, int* wheel_down) {
    double x = 0, y = 0;
    int up = 0, down = 0;
    if (g_window) {
        g_window->TakeMouse(x, y, up, down);
    }
    *dx = x;
    *dy = y;
    *wheel_up = up;
    *wheel_down = down;
}

int rcgpu_mouse_captured(void) {
    return g_window && g_window->MouseCaptured() ? 1 : 0;
}

void rcgpu_mouse_look_enable(int enabled) {
    Frontend::WindowSDL::EnableMouseLook(enabled != 0);
}

void rcgpu_patch_image(unsigned char* image, uint64_t size) {
    if (!image || size < 0x171ec30) return;

    const char* env_pause = getenv("RC_PATCH_PAUSE_YIELD");
    bool enable_pause = !env_pause || strcmp(env_pause, "0") != 0;

    const char* env_fence = getenv("RC_PATCH_FENCE_WAIT");
    bool enable_fence = !env_fence || strcmp(env_fence, "0") != 0;

    // Hack 4: 0xe977b0 Pause loop -> 16 pauses + sched_yield syscall
    if (enable_pause) {
        static const unsigned char orig_pause[8] = { 0xf3, 0x90, 0xf3, 0x90, 0xf3, 0x90, 0xf3, 0x90 };
        if (memcmp(image + 0xe977b0, orig_pause, sizeof(orig_pause)) == 0) {
            unsigned char* p = image + 0xe977b0;
            // 16 pauses (32 bytes)
            for (int i = 0; i < 16; ++i) {
                *p++ = 0xf3;
                *p++ = 0x90;
            }
            // mov eax, 24 (SYS_sched_yield)
            *p++ = 0xb8; *p++ = 0x18; *p++ = 0x00; *p++ = 0x00; *p++ = 0x00;
            // syscall
            *p++ = 0x0f; *p++ = 0x05;
            // ret
            *p++ = 0xc3;
            printf("rcps4-gpu: Applied Hack 4 (0xe977b0 spin-pause patched with 16x pause + sched_yield)\n");
        } else {
            printf("rcps4-gpu: Hack 4 signature mismatch at 0xe977b0, skipping\n");
        }
    }

    // Hack 1: 0x171ebb0 & 0x171ec10 fence-wait loops -> single flush + yield wait trampolines in 0xe977d8/0xe97820
    if (enable_fence && enable_pause) {
        static const unsigned char orig_buf_wait[10] = {
            0x48, 0x8b, 0x43, 0x40, // mov 0x40(%rbx), %rax
            0x48, 0x3b, 0x43, 0x48, // cmp 0x48(%rbx), %rax
            0x75, 0xe2             // jne 0x171ebb0
        };
        static const unsigned char orig_tex_wait[10] = {
            0x48, 0x8b, 0x43, 0x38, // mov 0x38(%rbx), %rax
            0x48, 0x3b, 0x43, 0x40, // cmp 0x40(%rbx), %rax
            0x75, 0xe2             // jne 0x171ec10
        };

        if (memcmp(image + 0x171ebc4, orig_buf_wait, 10) == 0 &&
            memcmp(image + 0x171ec24, orig_tex_wait, 10) == 0) {

            // Trampoline 1 at 0xe977d8 (Buffer fence wait)
            static const unsigned char tramp1[61] = {
                0x48, 0x8b, 0x43, 0x40,             // mov 0x40(%rbx), %rax
                0x48, 0x3b, 0x43, 0x48,             // cmp 0x48(%rbx), %rax
                0x74, 0x2e,                         // je .buf_done (0xe97810)
                0x49, 0x8b, 0x7c, 0x24, 0x68,       // mov 0x68(%r12), %rdi
                0xe8, 0xe4, 0x7c, 0x87, 0x00,       // call 0x170f4d0 (flush_compute)
                0x49, 0x8b, 0x7c, 0x24, 0x60,       // mov 0x60(%r12), %rdi
                0xe8, 0xba, 0x84, 0x87, 0x00,       // call 0x170fcb0 (flush_gfx)
                // .buf_wait_loop (0xe977f6):
                0x48, 0x8b, 0x43, 0x40,             // mov 0x40(%rbx), %rax
                0x48, 0x3b, 0x43, 0x48,             // cmp 0x48(%rbx), %rax
                0x74, 0x10,                         // je .buf_done (0xe97810)
                0xe8, 0xab, 0xff, 0xff, 0xff,       // call 0xe977b0 (pause + sched_yield)
                0xeb, 0xef,                         // jmp .buf_wait_loop (0xe977f6)
                0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, // nops
                // .buf_done (0xe97810):
                0xe9, 0xb9, 0x73, 0x88, 0x00        // jmp 0x171ebce
            };
            memcpy(image + 0xe977d8, tramp1, sizeof(tramp1));

            // Trampoline 2 at 0xe97820 (Texture fence wait)
            static const unsigned char tramp2[61] = {
                0x48, 0x8b, 0x43, 0x38,             // mov 0x38(%rbx), %rax
                0x48, 0x3b, 0x43, 0x40,             // cmp 0x40(%rbx), %rax
                0x74, 0x2e,                         // je .tex_done (0xe97858)
                0x49, 0x8b, 0x7c, 0x24, 0x68,       // mov 0x68(%r12), %rdi
                0xe8, 0x9c, 0x7c, 0x87, 0x00,       // call 0x170f4d0 (flush_compute)
                0x49, 0x8b, 0x7c, 0x24, 0x60,       // mov 0x60(%r12), %rdi
                0xe8, 0x72, 0x84, 0x87, 0x00,       // call 0x170fcb0 (flush_gfx)
                // .tex_wait_loop (0xe9783e):
                0x48, 0x8b, 0x43, 0x38,             // mov 0x38(%rbx), %rax
                0x48, 0x3b, 0x43, 0x40,             // cmp 0x40(%rbx), %rax
                0x74, 0x10,                         // je .tex_done (0xe97858)
                0xe8, 0x63, 0xff, 0xff, 0xff,       // call 0xe977b0 (pause + sched_yield)
                0xeb, 0xef,                         // jmp .tex_wait_loop (0xe9783e)
                0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, // nops
                // .tex_done (0xe97858):
                0xe9, 0xd1, 0x73, 0x88, 0x00        // jmp 0x171ec2e
            };
            memcpy(image + 0xe97820, tramp2, sizeof(tramp2));

            // Hook 1 at 0x171ebc4: jmp 0xe977d8 + 5 nops
            static const unsigned char hook1[10] = {
                0xe9, 0x0f, 0x8c, 0x77, 0xff, 0x90, 0x90, 0x90, 0x90, 0x90
            };
            memcpy(image + 0x171ebc4, hook1, sizeof(hook1));

            // Hook 2 at 0x171ec24: jmp 0xe97820 + 5 nops
            static const unsigned char hook2[10] = {
                0xe9, 0xf7, 0x8b, 0x77, 0xff, 0x90, 0x90, 0x90, 0x90, 0x90
            };
            memcpy(image + 0x171ec24, hook2, sizeof(hook2));

            printf("rcps4-gpu: Applied Hack 1 (fence-wait trampolines hooked at 0x171ebc4 & 0x171ec24)\n");
        } else {
            printf("rcps4-gpu: Hack 1 signature mismatch at 0x171ebc4/0x171ec24, skipping\n");
        }
    }
}

unsigned rcgpu_symbol_count(void) {
    return unsigned(g_symbols.size());
}

/* Backward compatibility bbgpu_* aliases */
void bbgpu_register_kernel(void) { rcgpu_register_kernel(); }
int bbgpu_init(const BbGpuConfig* config) { return rcgpu_init(config); }
uintptr_t bbgpu_resolve(const char* scoped_nid) { return rcgpu_resolve(scoped_nid); }
int bbgpu_handle_fault(void* ucontext, void* address) { return rcgpu_handle_fault(ucontext, address); }
void bbgpu_dump_guest_writes(void* ucontext) { rcgpu_dump_guest_writes(ucontext); }
int bbgpu_text_input_begin(const char* initial, const char* prompt) { return rcgpu_text_input_begin(initial, prompt); }
int bbgpu_text_input_poll(char* out, uint64_t size) { return rcgpu_text_input_poll(out, size); }
int bbgpu_overlay_captures_input(void) { return rcgpu_overlay_captures_input(); }
void bbgpu_mouse_take(double* dx, double* dy, int* wheel_up, int* wheel_down) { rcgpu_mouse_take(dx, dy, wheel_up, wheel_down); }
int bbgpu_mouse_captured(void) { return rcgpu_mouse_captured(); }
void bbgpu_mouse_look_enable(int enabled) { rcgpu_mouse_look_enable(enabled); }
void bbgpu_patch_image(unsigned char* image, uint64_t size) { rcgpu_patch_image(image, size); }
unsigned bbgpu_symbol_count(void) { return rcgpu_symbol_count(); }

} // extern "C"
