#include "rcgpu.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <filesystem>
#include <fstream>
#include <boost/asio/io_context.hpp>
#include <SDL3/SDL.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
extern "C" int XInitThreads(void);
#endif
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
#include "video_core/amdgpu/liverpool.h"
#include "video_core/renderdoc.h"
#include "video_core/veh_tracker.h"
#include "imgui/trophy_ui.h"
#include "common/trophy_db.h"

extern "C" {
int runtime_memory_is_mapped(uintptr_t address, uint64_t size);
int runtime_memory_write_backing(uintptr_t address, const void* data, uint64_t size);
void runtime_memory_read_backing(uintptr_t address, void* data, uint64_t size);
uint64_t runtime_memory_clamp(uintptr_t address, uint64_t size);
int runtime_memory_region(uintptr_t address, uintptr_t* start, uintptr_t* end, int* mapped);
int runtime_memory_backing_region(uintptr_t address, uintptr_t* start, uintptr_t* end,
                                  const unsigned char** backing_start, int* mapped);
int runtime_memory_region_ext(uintptr_t address, uintptr_t* start, uintptr_t* end,
                              uintptr_t* contig_end, const unsigned char** backing_start,
                              int* mapped);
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

namespace Libraries::GnmDriver {
void RegisterLib(Core::Loader::SymbolsResolver* sym);
void DisableAsyncLinearReadbacks();
}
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

struct RegionLookupCache {
    static constexpr size_t kCap = 16;
    static constexpr uintptr_t kNoBacking = UINTPTR_MAX;
    struct Span {
        u64 generation = 1;
        uintptr_t start = 0;
        uintptr_t end = 0;
        uintptr_t contig_end = 0; // 0 if unmapped
    };
    std::array<Span, kCap> spans{};
    std::array<uintptr_t, kCap> backing_delta{};
    u32 next_evict = 0;
    u32 last_hit = 0;
};
RegionLookupCache g_gpu_region_cache;
RegionLookupCache g_cache_region_cache;
thread_local RegionLookupCache tls_region_cache;
const uint64_t* const g_generation_ptr = runtime_memory_generation();

enum class RegionCacheTarget : u8 { Gpu, Cache, Tls };

[[gnu::noinline]] RegionLookupCache& GetTlsRegionCacheSlow() noexcept {
    return tls_region_cache;
}

inline RegionCacheTarget CurrentRegionCacheTarget() noexcept {
    // Check GPU thread first so M1 (same thread for GPU & cache) uses g_gpu_region_cache.
    if (Core::MemoryManager::OnGpuThreadFast()) [[likely]] {
        return RegionCacheTarget::Gpu;
    }
    if (Core::MemoryManager::OnCacheThreadFast()) [[likely]] {
        return RegionCacheTarget::Cache;
    }
    return RegionCacheTarget::Tls;
}

inline RegionLookupCache& GetRegionCache(RegionCacheTarget target) noexcept {
    if (target == RegionCacheTarget::Gpu) [[likely]] {
        return g_gpu_region_cache;
    }
    if (target == RegionCacheTarget::Cache) [[likely]] {
        return g_cache_region_cache;
    }
    return GetTlsRegionCacheSlow();
}

inline int FindRegionHit(RegionLookupCache& cache, VAddr address, u64 generation) noexcept {
    const u32 last = cache.last_hit;
    const auto& sl = cache.spans[last];
    if (sl.generation == generation && address >= sl.start && address < sl.end) {
        return static_cast<int>(last);
    }
    for (u32 i = 0; i < RegionLookupCache::kCap; ++i) {
        const auto& s = cache.spans[i];
        if (s.generation == generation && address >= s.start && address < s.end) {
            cache.last_hit = i;
            return static_cast<int>(i);
        }
    }
    return -1;
}

[[gnu::noinline]] int PopulateRegionMiss(RegionLookupCache& cache, VAddr address,
                                          u64 generation) noexcept {
    uintptr_t start = 0, end = 0, contig_end = 0;
    const unsigned char* backing_start = nullptr;
    int mapped = 0;
    if (!runtime_memory_region_ext(address, &start, &end, &contig_end, &backing_start, &mapped) ||
        end <= start) {
        return -1;
    }
    const u64 post_gen = __atomic_load_n(g_generation_ptr, __ATOMIC_ACQUIRE);
    if (post_gen != generation) {
        return -1;
    }
    const u32 idx = cache.next_evict++ & (RegionLookupCache::kCap - 1u);
    cache.spans[idx] = RegionLookupCache::Span{
        .generation = generation,
        .start = start,
        .end = end,
        .contig_end = mapped ? contig_end : 0,
    };
    cache.backing_delta[idx] =
        (mapped && backing_start)
            ? (reinterpret_cast<uintptr_t>(backing_start) - static_cast<uintptr_t>(start))
            : RegionLookupCache::kNoBacking;
    cache.last_hit = idx;
    return static_cast<int>(idx);
}

inline u64 ResolveSpanClamp(const RegionLookupCache& cache, int idx, VAddr virtual_addr,
                            u64 size, const void*& out_backing) noexcept {
    const auto& s = cache.spans[idx];
    const u64 clamped = s.contig_end == 0 ? 0 : std::min<u64>(size, s.contig_end - virtual_addr);
    if (clamped > 0 && virtual_addr >= 0x10'0000'0000ULL && clamped <= s.end - virtual_addr)
        [[likely]] {
        const uintptr_t delta = cache.backing_delta[idx];
        if (delta != RegionLookupCache::kNoBacking) [[likely]] {
            out_backing =
                reinterpret_cast<const void*>(static_cast<uintptr_t>(virtual_addr) + delta);
        }
    }
    return clamped;
}

[[gnu::noinline]] u64 ClampRangeSlow(VAddr virtual_addr, u64 size, const void** out_backing,
                                      RegionCacheTarget target) {
    auto& cache = GetRegionCache(target);
    const u64 generation = __atomic_load_n(g_generation_ptr, __ATOMIC_ACQUIRE);
    if (!(generation & 1)) {
        int idx = FindRegionHit(cache, virtual_addr, generation);
        if (idx < 0) {
            idx = PopulateRegionMiss(cache, virtual_addr, generation);
        }
        if (idx >= 0) {
            if (out_backing) {
                return ResolveSpanClamp(cache, idx, virtual_addr, size, *out_backing);
            }
            const uintptr_t ce = cache.spans[idx].contig_end;
            return ce == 0 ? 0 : std::min<u64>(size, ce - virtual_addr);
        }
    }
    if (out_backing) {
        *out_backing = nullptr;
    }
    return runtime_memory_clamp(virtual_addr, size);
}

[[gnu::noinline]] void CopySparseMemorySlow(VAddr source, u8* dest, u64 size,
                                            RegionCacheTarget target) {
    auto& cache = GetRegionCache(target);
    while (size > 0) {
        const u64 generation = __atomic_load_n(g_generation_ptr, __ATOMIC_ACQUIRE);
        if (generation & 1) {
            runtime_memory_read_backing(source, dest, size);
            return;
        }
        int idx = FindRegionHit(cache, source, generation);
        if (idx < 0) {
            idx = PopulateRegionMiss(cache, source, generation);
        }
        if (idx < 0) {
            runtime_memory_read_backing(source, dest, size);
            return;
        }
        const auto& s = cache.spans[idx];
        const uintptr_t delta = cache.backing_delta[idx];
        if (s.contig_end != 0 && delta == RegionLookupCache::kNoBacking) {
            runtime_memory_read_backing(source, dest, size);
            return;
        }
        const u64 n = std::min<u64>(size, s.end - source);
        if (s.contig_end != 0) {
            std::memcpy(dest, reinterpret_cast<const void*>(static_cast<uintptr_t>(source) + delta),
                        n);
        } else {
            std::memset(dest, 0, n);
        }
        source += n;
        dest += n;
        size -= n;
    }
}

bool CachedMapped(VAddr address, u64 size) {
    const u64 generation = __atomic_load_n(g_generation_ptr, __ATOMIC_ACQUIRE);
    if (generation & 1) return false;
    auto& cache = GetRegionCache(CurrentRegionCacheTarget());
    int idx = FindRegionHit(cache, address, generation);
    if (idx < 0) {
        idx = PopulateRegionMiss(cache, address, generation);
        if (idx < 0) return false;
    }
    const auto& s = cache.spans[idx];
    return s.contig_end != 0 && size <= s.end - address;
}
} // namespace

namespace Core::Loader {
void SymbolsResolver::AddSymbol(const char* nid, const char* library, const char* module, SymbolType,
                                u64 address) {
    g_symbols.push_back({nid, library, module, address});
}
} // namespace Core::Loader

extern std::unique_ptr<AmdGpu::Liverpool> liverpool;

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

extern "C" void rcgpu_drain_stream_copies() {
    Core::MemoryManager::DrainUnmap();
}

extern "C" void rcgpu_wait_idle() {
    if (::liverpool && !::liverpool->OnGpuThread()) {
        ::liverpool->WaitGpuIdle();
    }
}

extern "C" void rcgpu_disable_async_linear_readbacks() {
    EmulatorSettings.DisableReadbackLinearImagesAsync();
    Libraries::GnmDriver::DisableAsyncLinearReadbacks();
}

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
            Core::MemoryManager::DrainUnmap();
            auto* r = Memory::Instance()->GetRasterizer();
            if (r) r->UnmapMemory(address, size);
        },
        [](uintptr_t address, uint64_t size) {
            auto* r = Memory::Instance()->GetRasterizer();
            if (r) r->InvalidateMemory(address, size);
        });
}

template <bool kResolve>
inline u64 ClampRangeFastImpl(VAddr virtual_addr, u64 size, const void*& out_backing) noexcept {
    if constexpr (kResolve) {
        out_backing = nullptr;
    }
    if (!size) return 0;
    const void** const out_ptr = kResolve ? &out_backing : nullptr;
    const auto target = CurrentRegionCacheTarget();
    if (target == RegionCacheTarget::Tls) [[unlikely]] {
        return ClampRangeSlow(virtual_addr, size, out_ptr, target);
    }
    const u64 generation = __atomic_load_n(g_generation_ptr, __ATOMIC_ACQUIRE);
    if (generation & 1) [[unlikely]] {
        return ClampRangeSlow(virtual_addr, size, out_ptr, target);
    }
    auto& cache = target == RegionCacheTarget::Gpu ? g_gpu_region_cache : g_cache_region_cache;
    const int idx = FindRegionHit(cache, virtual_addr, generation);
    if (idx >= 0) [[likely]] {
        if constexpr (kResolve) {
            return ResolveSpanClamp(cache, idx, virtual_addr, size, out_backing);
        }
        const uintptr_t ce = cache.spans[idx].contig_end;
        return ce == 0 ? 0 : std::min<u64>(size, ce - virtual_addr);
    }
    return ClampRangeSlow(virtual_addr, size, out_ptr, target);
}

u64 MemoryManager::ClampRangeSize(VAddr virtual_addr, u64 size) {
    const void* unused = nullptr;
    return ClampRangeFastImpl<false>(virtual_addr, size, unused);
}

u64 MemoryManager::ClampRangeAndResolve(VAddr virtual_addr, u64 size,
                                        const void*& out_backing) noexcept {
    return ClampRangeFastImpl<true>(virtual_addr, size, out_backing);
}

void MemoryManager::CopySparseMemory(VAddr source, u8* dest, u64 size) {
    if (!size) return;
    // GPU direct and flexible memory (>= 0x10'0000'0000ULL) must be read through the backing view.
    // Reading guest virtual addresses directly risks faults against GPU page tracking (PROT_NONE)
    // or race conditions with concurrent munmap during scene transitions.
    if (source >= 0x10'0000'0000ULL) {
        std::optional<GuestCopyScope> copy_scope;
        if (!MemoryManager::InGuestCopyScope()) {
            copy_scope.emplace(this);
        }
        const auto target = CurrentRegionCacheTarget();
        if (target == RegionCacheTarget::Tls) [[unlikely]] {
            CopySparseMemorySlow(source, dest, size, target);
            return;
        }
        const u64 generation = __atomic_load_n(g_generation_ptr, __ATOMIC_ACQUIRE);
        if (!(generation & 1)) [[likely]] {
            auto& cache =
                target == RegionCacheTarget::Gpu ? g_gpu_region_cache : g_cache_region_cache;
            const int idx = FindRegionHit(cache, source, generation);
            if (idx >= 0) [[likely]] {
                const auto& s = cache.spans[idx];
                if (size <= s.end - source) [[likely]] {
                    if (s.contig_end == 0) {
                        std::memset(dest, 0, size);
                        return;
                    }
                    const uintptr_t delta = cache.backing_delta[idx];
                    if (delta != RegionLookupCache::kNoBacking) [[likely]] {
                        std::memcpy(
                            dest,
                            reinterpret_cast<const void*>(static_cast<uintptr_t>(source) + delta),
                            size);
                        return;
                    }
                }
            }
        }
        CopySparseMemorySlow(source, dest, size, target);
        return;
    }
    if (CachedMapped(source, size)) {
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
s32 PS4_SYSV_ABI sceKernelIsNeoMode() {
    static s32 cached = -1;
    if (cached < 0) {
        const char* e = getenv("RC_NEO_MODE");
        cached = (e && e[0] != '0') ? 1 : 0;
        printf("[RC GPU] sceKernelIsNeoMode -> %d\n", cached);
        fflush(stdout);
    }
    return cached;
}
s32 PS4_SYSV_ABI sceKernelHasNeoMode() { return sceKernelIsNeoMode(); }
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
#ifndef _WIN32
    XInitThreads();
#endif
    g_sdk_version = config->sdk_version;
#ifdef _WIN32
    if (config->user_dir) _putenv_s("RC_GPU_USER_DIR", config->user_dir);
#else
    if (config->user_dir) setenv("RC_GPU_USER_DIR", config->user_dir, 0);
#endif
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
        std::fflush(stderr);
#ifdef _WIN32
        TerminateProcess(GetCurrentProcess(), 0);
#else
        _exit(0);
#endif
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
    bool handled = Core::Signals::Instance()->DispatchAccessViolation(ucontext, address);
    if (!handled) {
        static int unhandled_count = 0;
        if (unhandled_count++ < 10) {
            fprintf(stderr, "rcgpu_handle_fault: unhandled fault at %p\n", address);
            fflush(stderr);
        }
    }
    return handled ? 1 : 0;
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
    const bool want_motion = (dx != nullptr || dy != nullptr);
    const bool want_wheel = (wheel_up != nullptr || wheel_down != nullptr);
    if (g_window) {
        if (want_motion && want_wheel) {
            g_window->TakeMouse(x, y, up, down);
        } else if (want_motion) {
            g_window->TakeMouseMotion(x, y);
        } else if (want_wheel) {
            g_window->TakeMouseWheel(up, down);
        }
    }
    if (dx) *dx = x;
    if (dy) *dy = y;
    if (wheel_up) *wheel_up = up;
    if (wheel_down) *wheel_down = down;
}

int rcgpu_mouse_captured(void) {
    return g_window && g_window->MouseCaptured() ? 1 : 0;
}

void rcgpu_mouse_look_enable(int enabled) {
    Frontend::WindowSDL::EnableMouseLook(enabled != 0);
}

void rcgpu_patch_image(unsigned char* img, uint64_t sz) {
    VideoCore::g_guest_image_base = reinterpret_cast<uintptr_t>(img);
    VideoCore::g_guest_image_size = sz;
}

unsigned rcgpu_symbol_count(void) {
    return unsigned(g_symbols.size());
}

static std::filesystem::path FindTrophyIconPath(int trophy_id) {
    static std::mutex s_icon_dir_mtx;
    static std::filesystem::path s_cached_icon_dir;
    static bool s_no_dir_exists = false;

    char icon_name[32];
    std::snprintf(icon_name, sizeof(icon_name), "TROP%03d.PNG", trophy_id);

    std::scoped_lock lock(s_icon_dir_mtx);
    std::error_code ec;

    if (!s_cached_icon_dir.empty()) {
        auto p = s_cached_icon_dir / icon_name;
        if (std::filesystem::is_regular_file(p, ec)) {
            return p;
        }
        return {};
    }

    if (s_no_dir_exists) {
        return {};
    }

    // Candidate directories where icons are prepared
    std::vector<std::filesystem::path> candidate_dirs = {
        "trophies/icons",
        "user/trophies/icons",
        "icons",
        "external/rc-trophy/Icons",
    };

    const char* user_env = std::getenv("RC_GPU_USER_DIR");
    if (!user_env) user_env = std::getenv("RC_USER_DIR");
    if (user_env && *user_env) {
        candidate_dirs.push_back(std::filesystem::path(user_env) / "trophies" / "icons");
        candidate_dirs.push_back(std::filesystem::path(user_env) / "icons");
    }

    const char* game_env = std::getenv("RC_GAME_DIR");
    if (!game_env) game_env = std::getenv("RC_APP0");
    if (game_env && *game_env) {
        candidate_dirs.push_back(std::filesystem::path(game_env) / "trophies" / "icons");
        candidate_dirs.push_back(std::filesystem::path(game_env) / "sce_sys" / "trophy" / "icons");
    }

    candidate_dirs.push_back("game/CUSA01073/trophies/icons");
    candidate_dirs.push_back("game/CUSA01047/trophies/icons");
    candidate_dirs.push_back("game/trophies/icons");

    bool any_dir_exists = false;
    for (const auto& dir : candidate_dirs) {
        ec.clear();
        if (!std::filesystem::is_directory(dir, ec)) {
            continue;
        }
        any_dir_exists = true;
        auto p = dir / icon_name;
        if (std::filesystem::is_regular_file(p, ec)) {
            s_cached_icon_dir = dir;
            return p;
        }
    }

    if (!any_dir_exists) {
        s_no_dir_exists = true;
    }

    return {};
}

void rcgpu_trophy_unlock(int trophy_id) {
    if (trophy_id < 0 || trophy_id >= rc::trophy::TOTAL_TROPHIES) {
        return;
    }
    if (EmulatorSettings.IsTrophyPopupDisabled()) {
        return;
    }
    int lang_id = 1;
    const char* env_lang = std::getenv("RC_LANGUAGE");
    if (!env_lang) env_lang = std::getenv("BB_LANGUAGE");
    if (env_lang) {
        lang_id = std::atoi(env_lang);
    }
    const auto* info = rc::trophy::GetTrophy(lang_id, trophy_id);
    if (!info) return;

    std::filesystem::path icon_path = FindTrophyIconPath(trophy_id);
    std::string grade_str(1, info->grade);
    Libraries::Np::NpTrophy::AddTrophyToQueue(icon_path, info->name, grade_str);
}

/* Backward compatibility bbgpu_* aliases */
void bbgpu_wait_idle(void) { rcgpu_wait_idle(); }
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
