/* rcps4 loader: native x86-64 probe for Ratchet & Clank PS4 (RCPS4, CUSA01073).
 * Copied verbatim from external/bloodborne_pc/src/probe.c (a Bloodborne port's
 * loader by deadinside28, itself reusing shadPS4's video core) and adapted.
 * rcps4 deltas are marked `rcps4:` — everything else stays byte-identical so
 * upstream fixes still apply cleanly. BB_* env names are kept on purpose
 * (the linked bbport objects read them); the rebrand comes last, as cosmetics.
 *
 * Deltas so far:
 *  rcps4: import resolution goes through rcps4_loader_resolve() (delta ->
 *    stock runtime_resolve via Bloodborne spellings -> bbgpu_resolve as-is).
 *  rcps4: default title is Ratchet & Clank (SFO still overrides it).
 *  rcps4: game allow-list (CUSA01073, image 9de90bfe…) is prepare-time for now
 *    (BB_SKIP_GAME_CHECK=1); loader-side gating is loader-stage TODO.
 * Minimal x86-64 native loader experiment. Not a PS4 emulator or game port. */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sched.h>
#include <inttypes.h>
#include <cpuid.h>
#include <xmmintrin.h>
#include "runtime.h"
#include "gpu/bbgpu.h"
/* rcps4: our resolve chain (delta -> stock runtime -> bbgpu), C linkage. */
#include "resolve_chain.h"
#if !defined(__x86_64__) || !defined(__GNUC__)
#error This prototype requires x86-64 GCC or Clang (including MinGW).
#endif
#ifdef _WIN32
#include "compat_win.h"
#include <windows.h>
#else
#include <sys/mman.h>
#include <malloc.h>
#include <unistd.h>
#include <signal.h>
#include <ucontext.h>
#include <fcntl.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <pthread.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#endif

typedef struct { uint64_t address, size, flags; } Segment;
typedef struct { uint64_t target, kind, value, addend; } Reloc;
static char (*names)[128];
static uint64_t import_count;
static unsigned char *image;
static size_t page_size;
typedef struct { uint64_t base, size, init, tls_address, tls_memsz, tls_filesz, tls_module; } LinkedModule;
static LinkedModule modules[16];
static uint64_t module_count;
static int entered_game;
static int gpu_enabled;
int vulkan_smoke(void);
static void fail(const char *message) {
    fprintf(stderr, "ERROR: %s\n", message);
    FILE *log = fopen("rcps4_error.log", "a");
    if (log) { fprintf(log, "ERROR: %s\n", message); fclose(log); }
    exit(1);
}

/* The game's code was compiled for the PS4's CPU (AMD Jaguar) and runs as it is: AVX, BMI1
 * (andn/bextr/blsr/tzcnt), MOVBE, LZCNT and POPCNT, thousands of each in eboot.bin. A CPU without
 * them stops at the first one with SIGILL (exit code 132, issue #26), and lzcnt/tzcnt even run as
 * bsr/bsf there, with other results. Said before the game starts; BB_SKIP_CPU_CHECK=1 skips it. */
static void check_cpu(void) {
    const char *skip = getenv("RC_SKIP_CPU_CHECK");
    if (!skip) skip = getenv("BB_SKIP_CPU_CHECK");
    if (skip && !strcmp(skip, "1")) return;
    unsigned a, b, c, d, leaf1_c = 0, leaf7_b = 0, ext1_c = 0;
    if (__get_cpuid(1, &a, &b, &c, &d)) leaf1_c = c;
    if (__get_cpuid_count(7, 0, &a, &b, &c, &d)) leaf7_b = b;
    if (__get_cpuid(0x80000001u, &a, &b, &c, &d)) ext1_c = c;
    int avx = (leaf1_c & bit_AVX) && (leaf1_c & bit_OSXSAVE);
    if (avx) {
        unsigned lo, hi;
        __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
        avx = (lo & 6) == 6; /* the OS saves SSE and AVX state */
    }
    const struct { int present; const char *name; } features[] = {
        {avx, "AVX"}, {(leaf7_b & bit_BMI) != 0, "BMI1"}, {(leaf1_c & bit_MOVBE) != 0, "MOVBE"},
        {(ext1_c & bit_LZCNT) != 0, "LZCNT"}, {(leaf1_c & bit_POPCNT) != 0, "POPCNT"},
        {(leaf1_c & bit_SSE4_2) != 0, "SSE4.2"},
    };
    char missing[64] = "";
    for (unsigned i = 0; i < sizeof(features) / sizeof(features[0]); ++i) {
        if (features[i].present) continue;
        if (missing[0]) strcat(missing, ", ");
        strcat(missing, features[i].name);
    }
    if (!missing[0]) return;
    fprintf(stderr,
            "ERROR: this CPU lacks %s. Bloodborne's code was compiled for the PS4's CPU and uses "
            "these instructions directly: it needs an Intel Haswell (4th generation Core, 2013) or "
            "newer, or an AMD Ryzen. BB_SKIP_CPU_CHECK=1 starts anyway.\n", missing);
    exit(1);
}
static uint64_t read64(FILE *f) {
    unsigned char b[8];
    if (fread(b, 1, 8, f) != 8) fail("truncated boot file");
    uint64_t n = 0;
    for (int i = 7; i >= 0; --i) n = (n << 8) | b[i];
    return n;
}
static size_t round_page(size_t size) { return (size + page_size - 1) & ~(page_size - 1); }
static void *allocate(size_t size) {
    void *low=runtime_low_map(size,PROT_READ|PROT_WRITE);
    if (low) return low;
#ifdef _WIN32
    void *p = VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!p) fail("VirtualAlloc failed");
#else
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) fail("mmap failed");
#endif
    return p;
}
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
static void *allocate_near(void *target, size_t size) {
    if (!target) return allocate(size);
    /* 1. Try runtime_low_map: if in range (+/- 1.5 GiB of target), use it */
    void *low = runtime_low_map(size, PROT_READ | PROT_WRITE);
    if (low) {
        int64_t diff = (int64_t)(uintptr_t)low - (int64_t)(uintptr_t)target;
        if (diff > -0x60000000LL && diff < 0x60000000LL) {
            return low;
        }
    }
#ifdef _WIN32
    uintptr_t base = (uintptr_t)target;
    /* Search outward in 64 KiB chunks within +/- 1.5 GiB of target */
    for (uintptr_t off = 0x10000; off < 0x60000000ull; off += 0x10000) {
        void *p = VirtualAlloc((void *)(base + off), size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (p) return p;
        if (base > off + 0x10000) {
            p = VirtualAlloc((void *)(base - off), size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (p) return p;
        }
    }
    void *p = VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!p) fail("VirtualAlloc failed");
    return p;
#else
    uintptr_t base = (uintptr_t)target;
    for (uintptr_t off = 0x10000; off < 0x60000000ull; off += 0x10000) {
        void *p = mmap((void *)(base + off), size, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (p != MAP_FAILED) return p;
        if (base > off + 0x10000) {
            p = mmap((void *)(base - off), size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
            if (p != MAP_FAILED) return p;
        }
    }
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) fail("mmap failed");
    return p;
#endif
}
static void protect(void *p, size_t size, unsigned flags) {
#ifdef _WIN32
    DWORD old, mode = PAGE_NOACCESS;
    if (flags & 1) mode = (flags & 2) ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ;
    else if (flags & 2) mode = PAGE_READWRITE;
    else if (flags & 4) mode = PAGE_READONLY;
    if (!VirtualProtect(p, size, mode, &old)) fail("VirtualProtect failed");
    FlushInstructionCache(GetCurrentProcess(), p, size);
#else
    int mode = ((flags & 4) ? PROT_READ : 0) | ((flags & 2) ? PROT_WRITE : 0) | ((flags & 1) ? PROT_EXEC : 0);
    if (mprotect(p, size, mode)) fail("mprotect failed");
#endif
}
/* rcps4: run init-array entries from rcps4-link.json (sibling of the boot file).
 * Sony's newer libcs do real work there (e.g. the SceLibcHeap singleton setup);
 * Bloodborne-era modules have empty arrays, so this is a no-op for them.
 * Entries arrive relocated (absolute runtime addresses); a straggler that
 * missed relocation reads as a tiny module offset (< 256 MiB, never a mapped
 * address). Modules and meta entries share link order. */
/* rcps4: init arrays from rcps4-link.json (sibling of the boot file).
 * Sony's newer libcs do real work there (e.g. the SceLibcHeap singleton setup);
 * Bloodborne-era modules have empty arrays, so this is a no-op for them.
 * Entries arrive relocated (absolute runtime addresses); a straggler that
 * missed relocation reads as a tiny module offset (< 256 MiB, never a mapped
 * address). Modules and meta entries share link order. */
#define RCPS4_MAX_MODULES 16
static uint64_t meta_pre[RCPS4_MAX_MODULES], meta_pren[RCPS4_MAX_MODULES];
static uint64_t meta_arr[RCPS4_MAX_MODULES], meta_arrn[RCPS4_MAX_MODULES];
static uint64_t meta_n;
static uint64_t json_num(const char **pp, const char *key) {
    const char *at = strstr(*pp, key);
    if (!at) return 0;
    at = strchr(at, ':');
    if (!at) return 0;
    return (uint64_t)strtoull(at + 1, (char **)pp, 10);
}
static void load_init_meta(const char *boot_path) {
    char path[4096];
    snprintf(path, sizeof(path), "%s", boot_path);
    char *slash = strrchr(path, '/');
    if (slash) memcpy(slash + 1, "rcps4-link.json", 16);
    else memcpy(path, "rcps4-link.json", 16);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    static char json[8192];
    size_t n = fread(json, 1, sizeof(json) - 1, f);
    fclose(f);
    if (!n) return;
    json[n] = 0;
    const char *p = json;
    while (meta_n < RCPS4_MAX_MODULES) {
        const char *e = strstr(p, "\"file\"");
        if (!e) break;
        p = e;
        meta_pre[meta_n] = json_num(&p, "\"preinit\"");
        meta_pren[meta_n] = json_num(&p, "\"preinit_count\"");
        meta_arr[meta_n] = json_num(&p, "\"init_array\"");
        meta_arrn[meta_n] = json_num(&p, "\"init_count\"");
        ++meta_n;
    }
}
static void run_init_array(const char *label, unsigned char *base, uint64_t array, uint64_t count) {
    if (!array || !count || count > 4096 || count % 8) return;
    for (uint64_t at = 0; at < count; at += 8) {
        uint64_t target;
        memcpy(&target, base + array + at, 8);
        if (!target) continue;
        unsigned char *fn = target < (uint64_t)256 * 1024 * 1024
                                ? base + target
                                : (unsigned char *)(uintptr_t)target;
        typedef int (ABI *InitArrayEntry)(uint64_t, void *, void *);
        int result = ((InitArrayEntry)fn)(0, NULL, NULL);
        printf("Module %s entry %llu at 0x%lx returned %d\n",
               label, (unsigned long long)(at / 8), (unsigned long)target, result);
        if (result) fail("module init-array entry failed");
    }
}
static ABI __attribute__((noreturn)) void unresolved(uint32_t id, uintptr_t argument) {
    if (id >= import_count) fail("bad import trap index");
    printf("STOP: first unsupported PS4 import: %s (index %u)\n", names[id], id);
    printf("API: %s\n", runtime_import_name(names[id]));
    printf("Caller return offset: 0x%" PRIxPTR "; first argument: 0x%" PRIxPTR "\n",
           (uintptr_t)__builtin_return_address(0) - (uintptr_t)image, argument);
    uintptr_t caller=(uintptr_t)__builtin_return_address(0)-(uintptr_t)image;
    for (uint64_t m=0;m<module_count;++m)
        if (caller>=modules[m].base && caller-modules[m].base<modules[m].size)
            printf("Caller in linked module %" PRIu64 " (%s): +0x%" PRIxPTR "\n",m,m==0 ? "libc.prx" : "system module",caller-modules[m].base);
    runtime_report();
    puts(entered_game ? "Original guest entry instructions executed; game initialization is incomplete." :
                        "Native libc initialization is incomplete; game entry has not run.");
    fflush(NULL);
    _exit(20); /* no destructors: GPU, audio and guest threads are still running */
}
#ifndef _WIN32
/* enter_on_stack(entry, arg0, arg1, stack_top): call entry(arg0,arg1) on a new stack. */void enter_on_stack(void *entry, void *arg0, void *arg1, void *top);
__asm__(".text\n.globl enter_on_stack\nenter_on_stack:\n"
        " push %rbp\n mov %rsp,%rbp\n and $-16,%rcx\n mov %rcx,%rsp\n"
        " mov %rdi,%rax\n mov %rsi,%rdi\n mov %rdx,%rsi\n call *%rax\n"
        " mov %rbp,%rsp\n pop %rbp\n ret\n");
#endif
static ABI void guest_exit(void) { puts("Runtime: process finalizer callback reached"); }
#ifndef _WIN32
/* rcps4: AMD SSE4a (EXTRQ/INSERTQ) emulation for non-AMD hosts. The PS4's
 * Jaguar has SSE4a; Intel does not, so the first use dies with SIGILL (the
 * CPU check above does not gate it: everything else on the list is present).
 * Both are bit-field moves implementable in a few integer ops. Returns 1 when
 * emulated (RIP advanced past the instruction), 0 otherwise. Recursion-safe:
 * a nested fault while reading a mem64 source bails out instead of looping. */
static int in_sse4a_emu;
static unsigned long long sse4a_count;
static int emulate_sse4a(ucontext_t *uc, uintptr_t rip) {
    if (rip - (uintptr_t)image >= 0x10000000 || in_sse4a_emu) return 0;
    const unsigned char *p = (const unsigned char *)rip;
    int rex = 0;
    if (*p >= 0x40 && *p <= 0x4f) rex = *p++;
    int is_insert;
    if (p[0] == 0xF2) is_insert = 1;
    else if (p[0] == 0x66) is_insert = 0;
    else return 0;
    if (p[1] != 0x0F || p[2] != 0x78) return 0;
    unsigned modrm = p[3];
    int mod = modrm >> 6, reg = ((modrm >> 3) & 7) | ((rex & 4) ? 8 : 0), rm = modrm & 7;
    p += 4;
    uint64_t src;
    if (mod == 3) {
        int sreg = rm | ((rex & 1) ? 8 : 0);
        if (!uc->uc_mcontext.fpregs) return 0;
        memcpy(&src, uc->uc_mcontext.fpregs->_xmm[sreg].element, 8);
    } else {
        /* mem64 source: [base + index*scale + disp]. Register file once. */
        uint64_t regs[16];
        regs[0] = uc->uc_mcontext.gregs[REG_RAX]; regs[1] = uc->uc_mcontext.gregs[REG_RCX];
        regs[2] = uc->uc_mcontext.gregs[REG_RDX]; regs[3] = uc->uc_mcontext.gregs[REG_RBX];
        regs[4] = uc->uc_mcontext.gregs[REG_RSP]; regs[5] = uc->uc_mcontext.gregs[REG_RBP];
        regs[6] = uc->uc_mcontext.gregs[REG_RSI]; regs[7] = uc->uc_mcontext.gregs[REG_RDI];
        regs[8] = uc->uc_mcontext.gregs[REG_R8]; regs[9] = uc->uc_mcontext.gregs[REG_R9];
        regs[10] = uc->uc_mcontext.gregs[REG_R10]; regs[11] = uc->uc_mcontext.gregs[REG_R11];
        regs[12] = uc->uc_mcontext.gregs[REG_R12]; regs[13] = uc->uc_mcontext.gregs[REG_R13];
        regs[14] = uc->uc_mcontext.gregs[REG_R14]; regs[15] = uc->uc_mcontext.gregs[REG_R15];
        uint64_t addr = 0;
        if (rm == 4) {
            unsigned sib = *p++;
            int scale = sib >> 6, index = ((sib >> 3) & 7) | ((rex & 2) ? 8 : 0);
            addr = regs[index] << scale;
            if ((sib & 7) == 5 && mod == 0) {
                int32_t d;
                memcpy(&d, p, 4); p += 4;
                /* RIP-relative: relative to the end of the full instruction
                 * (2 immediate bytes follow the displacement). */
                addr += (uint64_t)((int64_t)rip + (p - (const unsigned char *)rip) + 2 + d);
            } else {
                addr += regs[(sib & 7) | ((rex & 1) ? 8 : 0)];
                if (mod == 1) addr += (int64_t)(int8_t)*p++;
                else if (mod == 2) { int32_t d; memcpy(&d, p, 4); p += 4; addr += d; }
            }
        } else if (rm == 5 && mod == 0) {
            int32_t d;
            memcpy(&d, p, 4); p += 4;
            addr = (uint64_t)((int64_t)rip + (p - (const unsigned char *)rip) + 2 + d);
        } else {
            addr = regs[rm | ((rex & 1) ? 8 : 0)];
            if (mod == 1) addr += (int64_t)(int8_t)*p++;
            else if (mod == 2) { int32_t d; memcpy(&d, p, 4); p += 4; addr += d; }
        }
        in_sse4a_emu = 1;
        memcpy(&src, (const void *)addr, 8);
        in_sse4a_emu = 0;
    }
    unsigned len = (unsigned)(p - (const unsigned char *)rip) + 2;
    unsigned l = p[0] & 63, idx = p[1] & 63;
    if (!l) l = 64;
    if (!uc->uc_mcontext.fpregs) return 0;
    unsigned char dst[16];
    memcpy(dst, uc->uc_mcontext.fpregs->_xmm[reg].element, 16);
    if (is_insert) {
        __uint128_t d, m;
        memcpy(&d, dst, 16);
        m = l == 64 ? ~(__uint128_t)0 : (((__uint128_t)1 << l) - 1);
        d = (d & ~(m << idx)) | (((__uint128_t)(src & (uint64_t)m)) << idx);
        memcpy(dst, &d, 16);
    } else {
        uint64_t m = l == 64 ? ~0ULL : ((l == 64 ? ~0ULL : ((1ULL << l) - 1ULL)));
        uint64_t lo = (src >> idx) & m;
        memset(dst, 0, 16);
        memcpy(dst, &lo, 8);
    }
    memcpy(uc->uc_mcontext.fpregs->_xmm[reg].element, dst, 16);
    uc->uc_mcontext.gregs[REG_RIP] = (long long)(rip + len);
    if (++sse4a_count == 1 || sse4a_count % 10000000 == 0) {
        char msg[128];
        int n = snprintf(msg, sizeof(msg),
                         "RC SSE4a emulator: %s #%llu at guest offset 0x%lx\n",
                         is_insert ? "insertq" : "extrq", sse4a_count,
                         (unsigned long)(rip - (uintptr_t)image));
        { ssize_t written_ = write(2, msg, (size_t)n); (void)written_; }
    }
    return 1;
}
#endif
#ifndef bit_SSE4a
#define bit_SSE4a (1 << 6)
#endif
/* rcps4: AOT SSE4a patcher for Intel CPUs.
 * AMD Jaguar code in PS4 binaries contains insertq instructions (e.g. 5 instances
 * in R&C) that cause continuous SIGILL trap storms (~1.9M traps/sec) on Intel CPUs.
 * This AOT patcher finds them in executable segments and rewrites them into near jumps
 * to native trampolines using pinsrq and integer bit manipulation, preserving all host
 * registers, flags, and SysV AMD64 Red Zone. */
static void patch_sse4a(unsigned char *image, size_t size, Segment *segments, uint64_t ns,
                        unsigned char *tramp_buf, size_t tramp_cap) {
    unsigned a, b, c, d;
    int has_sse4a = 0;
    if (__get_cpuid(0x80000001u, &a, &b, &c, &d)) has_sse4a = (c & bit_SSE4a) != 0;
    const char *env = getenv("RC_PATCH_SSE4A");
    if (env) {
        if (!strcmp(env, "0")) {
            printf("AOT SSE4a: disabled via RC_PATCH_SSE4A=0.\n");
            return;
        }
        if (!strcmp(env, "1")) {
            printf("AOT SSE4a: force-enabled via RC_PATCH_SSE4A=1 (host CPU %s native SSE4a).\n",
                   has_sse4a ? "has" : "lacks");
            has_sse4a = 0;
        }
    }
    if (has_sse4a) {
        printf("AOT SSE4a: host CPU has native SSE4a; skipping patching.\n");
        return;
    }

    size_t tramp_offset = 0;
    unsigned long long patch_count = 0;

    for (uint64_t s = 0; s < ns; ++s) {
        if (!(segments[s].flags & 1)) continue; /* executable segments only */
        uint64_t seg_start = segments[s].address;
        uint64_t seg_end = seg_start + segments[s].size;
        if (seg_end > size) seg_end = size;
        if (seg_start >= seg_end) continue;

        for (uint64_t off = seg_start; off + 6 <= seg_end; ++off) {
            unsigned char *p = image + off;
            int rex = 0;
            if (*p >= 0x40 && *p <= 0x4f) {
                rex = *p++;
                if (off + 7 > seg_end) continue;
            }
            if (p[0] != 0xf2 || p[1] != 0x0f || p[2] != 0x78) continue;
            unsigned modrm = p[3];
            int mod = modrm >> 6;
            if (mod != 3) continue; /* register-to-register only */

            int reg = ((modrm >> 3) & 7) | ((rex & 4) ? 8 : 0);
            int rm = (modrm & 7) | ((rex & 1) ? 8 : 0);
            unsigned len = p[4] & 63;
            unsigned idx = p[5] & 63;
            if (!len) len = 64;

            size_t inst_len = (p + 6) - (image + off);
            if (inst_len < 5) continue;

            if (tramp_offset + 128 > tramp_cap) {
                fail("AOT SSE4a trampoline buffer exhausted");
            }

            unsigned char *t = tramp_buf + tramp_offset;
            uintptr_t t_addr = (uintptr_t)t;
            uintptr_t guest_inst = (uintptr_t)(image + off);
            uintptr_t ret_addr = guest_inst + inst_len;

            int64_t rel_to_tramp = (int64_t)t_addr - (int64_t)(guest_inst + 5);
            if (rel_to_tramp < INT32_MIN || rel_to_tramp > INT32_MAX) {
                fail("AOT SSE4a trampoline jump out of 32-bit range");
            }

            unsigned char *out = t;
            /* lea rsp, [rsp - 128] */
            *out++ = 0x48; *out++ = 0x8d; *out++ = 0x64; *out++ = 0x24; *out++ = 0x80;
            /* pushfq */
            *out++ = 0x9c;
            /* push rax; push rcx; push rdx */
            *out++ = 0x50; *out++ = 0x51; *out++ = 0x52;

            /* movq rax, xmm_dst: 66 [REX.W] 0F 7E /r */
            *out++ = 0x66;
            *out++ = 0x48 | ((reg >= 8) ? 4 : 0);
            *out++ = 0x0f; *out++ = 0x7e;
            *out++ = 0xc0 | ((reg & 7) << 3); /* rax is 0 */

            /* movq rcx, xmm_src: 66 [REX.W] 0F 7E /r */
            *out++ = 0x66;
            *out++ = 0x48 | ((rm >= 8) ? 4 : 0);
            *out++ = 0x0f; *out++ = 0x7e;
            *out++ = 0xc1 | ((rm & 7) << 3); /* rcx is 1 */

            uint64_t mask = (len == 64) ? ~0ULL : ((1ULL << len) - 1ULL);
            /* movabs rdx, mask: 48 ba <8 bytes> */
            *out++ = 0x48; *out++ = 0xba;
            memcpy(out, &mask, 8); out += 8;

            /* and rcx, rdx: 48 21 d1 */
            *out++ = 0x48; *out++ = 0x21; *out++ = 0xd1;

            if (idx > 0) {
                /* shl rcx, idx: 48 c1 e1 <idx> */
                *out++ = 0x48; *out++ = 0xc1; *out++ = 0xe1; *out++ = (unsigned char)idx;
            }

            uint64_t keep_mask = ~(mask << idx);
            /* movabs rdx, keep_mask: 48 ba <8 bytes> */
            *out++ = 0x48; *out++ = 0xba;
            memcpy(out, &keep_mask, 8); out += 8;

            /* and rax, rdx: 48 21 d0 */
            *out++ = 0x48; *out++ = 0x21; *out++ = 0xd0;

            /* or rax, rcx: 48 09 c8 */
            *out++ = 0x48; *out++ = 0x09; *out++ = 0xc8;

            /* pinsrq xmm_dst, rax, 0: 66 [REX.W] 0F 3A 22 /r 00 */
            *out++ = 0x66;
            *out++ = 0x48 | ((reg >= 8) ? 4 : 0);
            *out++ = 0x0f; *out++ = 0x3a; *out++ = 0x22;
            *out++ = 0xc0 | ((reg & 7) << 3);
            *out++ = 0x00;

            /* pop rdx; pop rcx; pop rax */
            *out++ = 0x5a; *out++ = 0x59; *out++ = 0x58;
            /* popfq */
            *out++ = 0x9d;
            /* lea rsp, [rsp + 128] */
            *out++ = 0x48; *out++ = 0x8d; *out++ = 0xa4; *out++ = 0x24;
            *out++ = 0x80; *out++ = 0x00; *out++ = 0x00; *out++ = 0x00;

            /* jmp ret_addr (rel32): e9 <rel32> */
            uintptr_t curr_jmp = (uintptr_t)out;
            int64_t rel_ret = (int64_t)ret_addr - (int64_t)(curr_jmp + 5);
            if (rel_ret < INT32_MIN || rel_ret > INT32_MAX) {
                fail("AOT SSE4a return jump out of 32-bit range");
            }
            int32_t rel_ret32 = (int32_t)rel_ret;
            *out++ = 0xe9;
            memcpy(out, &rel_ret32, 4); out += 4;

            tramp_offset += (out - t);

            /* Overwrite original instruction at image + off:
             * e9 <rel32> followed by NOPs (0x90) */
            int32_t rel_patch = (int32_t)rel_to_tramp;
            unsigned char *patch_dst = image + off;
            patch_dst[0] = 0xe9;
            memcpy(patch_dst + 1, &rel_patch, 4);
            for (size_t n = 5; n < inst_len; ++n) {
                patch_dst[n] = 0x90;
            }

            patch_count++;
            printf("AOT SSE4a patch #%llu: insertq xmm%d, xmm%d, %u, %u at image +0x%lx (trampoline +0x%lx)\n",
                   patch_count, reg, rm, len, idx, (unsigned long)off, (unsigned long)(t - tramp_buf));

            off += inst_len - 1;
        }
    }
    printf("AOT SSE4a patching complete: %llu instructions patched, %zu bytes trampolines generated\n",
           patch_count, tramp_offset);
}
#include "redzone_table.inc"

/* rcps4: System V AMD64 Red Zone protector for Windows.
 * On Windows x64, OS exception dispatch (KiUserExceptionDispatch) does not respect
 * the SysV 128-byte red zone below RSP. If a leaf function writes to GPU-tracked
 * memory ([rbx]), the resulting page fault saves CONTEXT over [rsp-0x8..-0x20],
 * corrupting local pointers.
 * This patch wraps vulnerable guest stores with:
 *   lea rsp, [rsp - 0x80]  ; shift RSP below red zone
 *   <original store>
 *   lea rsp, [rsp + 0x80]  ; restore RSP
 *   jmp <continuation>
 * If a page fault occurs during the store, Windows writes CONTEXT below the lowered
 * RSP, leaving the real red zone completely intact. */
static void patch_red_zones(unsigned char *image, size_t size,
                            unsigned char *tramp_buf, size_t tramp_cap) {
    int enabled = 0;
#ifdef _WIN32
    enabled = 1;
#endif
    const char *env = getenv("RC_RED_ZONE");
    if (env) {
        if (!strcmp(env, "0")) enabled = 0;
        else if (!strcmp(env, "1")) enabled = 1;
    }
    if (!enabled) {
        printf("Red zone protection: disabled (RC_RED_ZONE=0 or non-Windows).\n");
        return;
    }

    if (sizeof(rcps4_redzone_data) < 16 || memcmp(rcps4_redzone_data, "RCREDZN1", 8) != 0) {
        printf("Red zone protection: no valid embedded table found.\n");
        return;
    }

    uint32_t count = 0, version = 0;
    memcpy(&count, rcps4_redzone_data + 8, 4);
    memcpy(&version, rcps4_redzone_data + 12, 4);

    static const unsigned char LEA_DOWN[5] = { 0x48, 0x8d, 0x64, 0x24, 0x80 };
    static const unsigned char LEA_UP[8]   = { 0x48, 0x8d, 0xa4, 0x24, 0x80, 0x00, 0x00, 0x00 };

    size_t tramp_offset = 0;
    uint32_t applied = 0, skipped_bytes = 0, skipped_e9 = 0;
    const unsigned char *p = rcps4_redzone_data + 16;
    const unsigned char *end = rcps4_redzone_data + sizeof(rcps4_redzone_data);

    for (uint32_t i = 0; i < count && p + 8 <= end; ++i) {
        uint32_t offset = 0;
        uint16_t orig_len = 0, num_lens = 0;
        memcpy(&offset, p, 4); p += 4;
        memcpy(&orig_len, p, 2); p += 2;
        memcpy(&num_lens, p, 2); p += 2;

        if (p + num_lens + orig_len > end) break;
        const int8_t *lens = (const int8_t *)p; p += num_lens;
        const unsigned char *orig = p; p += orig_len;

        if (offset + orig_len > size) continue;

        /* If already patched with jmp rel32 (e.g. offline prepare) */
        if (image[offset] == 0xe9) {
            skipped_e9++;
            continue;
        }

        /* Check original bytes match eboot */
        if (memcmp(image + offset, orig, orig_len) != 0) {
            skipped_bytes++;
            continue;
        }

        /* Estimate trampoline space needed */
        size_t needed = 0;
        for (uint16_t j = 0; j < num_lens; ++j) {
            int len = lens[j];
            int abs_l = len < 0 ? -len : len;
            needed += (size_t)abs_l + (len < 0 ? (sizeof(LEA_DOWN) + sizeof(LEA_UP)) : 0);
        }
        needed += 5; /* jmp rel32 */
        needed += (-needed) & 15; /* 16-byte alignment */

        if (tramp_offset + needed > tramp_cap) {
            fail("Red zone trampoline buffer exhausted");
        }

        unsigned char *t = tramp_buf + tramp_offset;
        unsigned char *out = t;
        size_t pos = 0;

        for (uint16_t j = 0; j < num_lens; ++j) {
            int len = lens[j];
            int abs_l = len < 0 ? -len : len;
            if (len < 0) {
                memcpy(out, LEA_DOWN, sizeof(LEA_DOWN)); out += sizeof(LEA_DOWN);
                memcpy(out, orig + pos, abs_l); out += abs_l;
                memcpy(out, LEA_UP, sizeof(LEA_UP)); out += sizeof(LEA_UP);
            } else {
                memcpy(out, orig + pos, abs_l); out += abs_l;
            }
            pos += abs_l;
        }

        /* jmp back to image + offset + orig_len */
        uintptr_t ret_addr = (uintptr_t)(image + offset + orig_len);
        uintptr_t curr_jmp = (uintptr_t)out;
        int64_t rel_ret = (int64_t)ret_addr - (int64_t)(curr_jmp + 5);
        if (rel_ret < INT32_MIN || rel_ret > INT32_MAX) {
            fail("Red zone trampoline return jump out of 32-bit range");
        }
        int32_t rel_ret32 = (int32_t)rel_ret;
        *out++ = 0xe9;
        memcpy(out, &rel_ret32, 4); out += 4;

        while ((out - t) & 15) *out++ = 0xcc;
        tramp_offset += (out - t);

        /* Rewrite original instruction at image + offset */
        uintptr_t t_addr = (uintptr_t)t;
        uintptr_t site_addr = (uintptr_t)(image + offset);
        int64_t rel_to_tramp = (int64_t)t_addr - (int64_t)(site_addr + 5);
        if (rel_to_tramp < INT32_MIN || rel_to_tramp > INT32_MAX) {
            fail("Red zone trampoline entry jump out of 32-bit range");
        }
        int32_t rel_patch = (int32_t)rel_to_tramp;
        image[offset] = 0xe9;
        memcpy(image + offset + 1, &rel_patch, 4);
        memset(image + offset + 5, 0xcc, orig_len - 5);

        applied++;
    }

    printf("Red zone protection: %u / %u sites protected (%zu bytes trampolines, %u skipped offline, %u mismatches).\n",
           applied, count, tramp_offset, skipped_e9, skipped_bytes);
}
#ifdef _WIN32
static void describe_address(char *out, size_t size, uintptr_t address) {
    HMODULE module=NULL;
    char name[MAX_PATH]="?";
    if (image && address-(uintptr_t)image<0x20000000) { snprintf(out,size,"guest offset 0x%" PRIxPTR,address-(uintptr_t)image); return; }
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,(LPCSTR)address,&module) && module) {
        GetModuleFileNameA(module,name,sizeof(name));
        const char *base=strrchr(name,'\\');
        snprintf(out,size,"%s+0x%" PRIxPTR,base ? base+1 : name,address-(uintptr_t)module);
        return;
    }
    snprintf(out,size,"%p",(void *)address);
}
static int fatal_reported;
static LONG fatal_exception(EXCEPTION_POINTERS *info) {
    if (__atomic_exchange_n(&fatal_reported,1,__ATOMIC_ACQ_REL)) { Sleep(INFINITE); }
    const EXCEPTION_RECORD *record=info->ExceptionRecord;
    const CONTEXT *c=info->ContextRecord;
    char where[MAX_PATH+64];
    describe_address(where,sizeof(where),(uintptr_t)c->Rip);
    FILE *log = fopen("rcps4_crash.log", "w");
    const char *tname = runtime_thread_name();
    if (record->ExceptionCode==EXCEPTION_ACCESS_VIOLATION && record->NumberParameters>=2) {
        fprintf(stderr,"Fault: %s access to %p at %s (thread %lu '%s')\n",
                record->ExceptionInformation[0]==1 ? "write" : record->ExceptionInformation[0]==8 ? "execute" : "read",
                (void *)record->ExceptionInformation[1],where,GetCurrentThreadId(),tname);
        if (log) fprintf(log,"Fault: %s access to %p at %s (thread %lu '%s')\n",
                record->ExceptionInformation[0]==1 ? "write" : record->ExceptionInformation[0]==8 ? "execute" : "read",
                (void *)record->ExceptionInformation[1],where,GetCurrentThreadId(),tname);
    } else {
        fprintf(stderr,"Fault: exception 0x%08lx at %s (thread %lu '%s')\n",record->ExceptionCode,where,GetCurrentThreadId(),tname);
        if (log) fprintf(log,"Fault: exception 0x%08lx at %s (thread %lu '%s')\n",record->ExceptionCode,where,GetCurrentThreadId(),tname);
    }
    fprintf(stderr,"  rax=%016llx rbx=%016llx rcx=%016llx rdx=%016llx\n  rsi=%016llx rdi=%016llx rbp=%016llx rsp=%016llx\n",
            c->Rax,c->Rbx,c->Rcx,c->Rdx,c->Rsi,c->Rdi,c->Rbp,c->Rsp);
    if (log) fprintf(log,"  rax=%016llx rbx=%016llx rcx=%016llx rdx=%016llx\n  rsi=%016llx rdi=%016llx rbp=%016llx rsp=%016llx\n",
            c->Rax,c->Rbx,c->Rcx,c->Rdx,c->Rsi,c->Rdi,c->Rbp,c->Rsp);
    if (gpu_enabled) bbgpu_dump_guest_writes(info);

    /* If execution faulted at NULL or invalid address, inspect [rsp] for caller return address */
    if (c->Rip == 0 || (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record->ExceptionInformation[0] == 8)) {
        uintptr_t caller_ret = 0;
        SIZE_T got = 0;
        if (ReadProcessMemory(GetCurrentProcess(), (void *)c->Rsp, &caller_ret, sizeof(caller_ret), &got) && got == sizeof(caller_ret)) {
            char caller_where[MAX_PATH+64];
            describe_address(caller_where, sizeof(caller_where), caller_ret);
            fprintf(stderr, "  Caller of NULL (from [rsp]): %s\n", caller_where);
            if (log) fprintf(log, "  Caller of NULL (from [rsp]): %s\n", caller_where);
        }
    }

    uintptr_t rbp=(uintptr_t)c->Rbp;
    for (int depth=0; depth<24 && rbp; ++depth) {
        uintptr_t frame[2];
        SIZE_T got=0;
        if (!ReadProcessMemory(GetCurrentProcess(),(void *)rbp,frame,sizeof(frame),&got) || got!=sizeof(frame) || frame[0]<=rbp) break;
        describe_address(where,sizeof(where),frame[1]);
        fprintf(stderr,"  #%d %s\n",depth,where);
        if (log) fprintf(log,"  #%d %s\n",depth,where);
        rbp=frame[0];
    }

    /* Stack scan: catch return addresses and code pointers even if RBP chain was broken */
    fprintf(stderr, "Stack scan (rsp=%p):\n", (void *)c->Rsp);
    if (log) fprintf(log, "Stack scan (rsp=%p):\n", (void *)c->Rsp);
    for (int i = 0; i < 64; ++i) {
        uintptr_t val = 0;
        SIZE_T got = 0;
        if (ReadProcessMemory(GetCurrentProcess(), (void *)(c->Rsp + i * sizeof(uintptr_t)), &val, sizeof(val), &got) && got == sizeof(val)) {
            char val_where[MAX_PATH+64];
            describe_address(val_where, sizeof(val_where), val);
            if (strstr(val_where, "+") || strstr(val_where, "offset")) {
                fprintf(stderr, "  [rsp+0x%03x] %p (%s)\n", (unsigned)(i * sizeof(uintptr_t)), (void *)val, val_where);
                if (log) fprintf(log, "  [rsp+0x%03x] %p (%s)\n", (unsigned)(i * sizeof(uintptr_t)), (void *)val, val_where);
            }
        }
    }

    if (log) fclose(log);
    fflush(NULL);
    TerminateProcess(GetCurrentProcess(),3);
    return EXCEPTION_CONTINUE_SEARCH;
}
static LONG CALLBACK vectored_fault(EXCEPTION_POINTERS *info) {
    const EXCEPTION_RECORD *record=info->ExceptionRecord;
    DWORD code=record->ExceptionCode;
    if (code==EXCEPTION_ACCESS_VIOLATION && record->NumberParameters>=2) {
        if (gpu_enabled && bbgpu_handle_fault(info,(void *)record->ExceptionInformation[1])) return EXCEPTION_CONTINUE_EXECUTION;
        uintptr_t fault_addr = (uintptr_t)record->ExceptionInformation[1];
        if (runtime_fault_recover && fault_addr < 0x10000000000ull && fault_addr != (uintptr_t)-1) {
            unsigned long long *buffer=*runtime_fault_recover;
            runtime_fault_recover=NULL;
            CONTEXT *c=info->ContextRecord;
            c->Rsp=((c->Rsp-128)&~(DWORD64)15)-40;
            c->Rcx=(DWORD64)(uintptr_t)buffer;
            c->Rdx=1;
            c->Rip=(DWORD64)(uintptr_t)rc_longjmp;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    if (code==EXCEPTION_ACCESS_VIOLATION || code==EXCEPTION_ILLEGAL_INSTRUCTION || code==EXCEPTION_PRIV_INSTRUCTION ||
        code==EXCEPTION_STACK_OVERFLOW || code==EXCEPTION_INT_DIVIDE_BY_ZERO || code==EXCEPTION_DATATYPE_MISALIGNMENT ||
        code==0xC0000008) {
        return fatal_exception(info);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
static LONG WINAPI unhandled_fault(EXCEPTION_POINTERS *info) { return fatal_exception(info); }
uint32_t runtime_thread_tcb_offset(void);
static uint64_t patch_tcb_loads(const Segment *segments, uint64_t count) {
    static const unsigned char load[]={0x65,0x48,0x8b,0x04,0x25,0,0,0,0};
    uint32_t displacement=runtime_thread_tcb_offset();
    uint64_t patched=0;
    for (uint64_t s=0;s<count;++s) {
        if (!(segments[s].flags&1) || segments[s].size<sizeof(load)) continue;
        unsigned char *at=image+segments[s].address, *end=at+segments[s].size-sizeof(load);
        for (; at<=end; ++at)
            if (at[0]==0x65 && !memcmp(at,load,sizeof(load))) { memcpy(at+5,&displacement,4); ++patched; at+=sizeof(load)-1; }
    }
    return patched;
}
#else
static void fault(int sig, siginfo_t *info, void *context) {
    /* rcps4: AMD SSE4a faults resume here (probe.c emulation above). */
    if (sig == SIGILL) {
        ucontext_t *euc = context;
        if (emulate_sse4a(euc, (uintptr_t)euc->uc_mcontext.gregs[REG_RIP])) return;
    }
    /* GPU page tracking (write-protected guest pages) is resolved first. */
    /* GPU page tracking (write-protected guest pages) is resolved first. */
    /* rcps4: trace CPU writes into the write-trapped job-progress arena
     * (0x1105d4a000, observed r--s while main waits a -1.0 slot there). A
     * write fault inside this range IS a producer attempt: log its RIP.
     * Silence here during a hang = producers never write (dispatch side).
     * Env-gated (RC_TRACE_TRAPWR=1), capped. Local-only, revertible. */
    { static int trapwr_on = -1; static unsigned trapwr_n = 0;
      if (trapwr_on < 0) {
          const char *e = getenv("RC_TRACE_TRAPWR");
          trapwr_on = e && e[0] == '1';
      }
      uintptr_t fa_ = (uintptr_t)info->si_addr;
      if (trapwr_on > 0 && sig == SIGSEGV && fa_ >= 0x1105d4000ull &&
          fa_ < 0x1105e0000ull && trapwr_n++ < 5000) {
          ucontext_t *fuc = context;
          uintptr_t frip = (uintptr_t)fuc->uc_mcontext.gregs[REG_RIP];
          char msg[160]; int n_;
          if (frip - (uintptr_t)image < 0x10000000)
              n_ = snprintf(msg, sizeof(msg),
                            "RC trapwr fault addr=%p from guest 0x%lx\n",
                            (void*)fa_, (unsigned long)(frip - (uintptr_t)image));
          else
              n_ = snprintf(msg, sizeof(msg),
                            "RC trapwr fault addr=%p from host %p\n",
                            (void*)fa_, (void*)frip);
          { ssize_t w_ = write(2, msg, (size_t)n_); (void)w_; }
      }
    }
    if (gpu_enabled && sig == SIGSEGV && bbgpu_handle_fault(context, info->si_addr)) return;
    /* A speculative guest memory read (runtime_memory.c) failed: resume its recovery point. */
    if ((sig == SIGSEGV || sig == SIGBUS) && runtime_fault_recover &&
        (uintptr_t)info->si_addr < 0x10000000000ull && (uintptr_t)info->si_addr != (uintptr_t)-1) {
        sigjmp_buf *recover = runtime_fault_recover;
        runtime_fault_recover = NULL;
        sigset_t unblock;
        sigemptyset(&unblock);
        sigaddset(&unblock, sig);
        pthread_sigmask(SIG_UNBLOCK, &unblock, NULL);
        siglongjmp(*recover, 1);
    }
    /* The process is terminating: dladdr/snprintf are acceptable here. */
    ucontext_t *uc = context;
    uintptr_t rip = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
    char line[512];
    Dl_info where;
    if (rip - (uintptr_t)image < 0x10000000)
        snprintf(line, sizeof(line), "Guest fault (signal %d) at guest offset 0x%lx, address %p\n",
                 sig, (unsigned long)(rip - (uintptr_t)image), info->si_addr);
    else if (dladdr((void *)rip, &where) && where.dli_fname)
        snprintf(line, sizeof(line), "Host fault (signal %d) in %s+0x%lx (%s), address %p\n", sig, where.dli_fname,
                 (unsigned long)(rip - (uintptr_t)where.dli_fbase), where.dli_sname ? where.dli_sname : "?", info->si_addr);
    else
        snprintf(line, sizeof(line), "Fault (signal %d) at RIP %p, address %p\n", sig, (void *)rip, info->si_addr);
    { ssize_t written_=write(2, line, strlen(line)); (void)written_; }
    if (gpu_enabled) bbgpu_dump_guest_writes(context);
    /* rcps4: RC_ABORT_ON_FAULT=1 drops a core instead of exiting (post-mortem
     * debugging without perturbing the run like a debugger would). */
    const char *coredump = getenv("RC_ABORT_ON_FAULT");
    if (coredump && coredump[0] == '1') {
        sigset_t unblock;
        sigemptyset(&unblock);
        sigaddset(&unblock, sig);
        pthread_sigmask(SIG_UNBLOCK, &unblock, NULL);
        signal(sig, SIG_DFL);
        raise(sig);
    }
    /* Outside the image and any shared object (generated code, a freed mapping): the mapping
     * from /proc/self/maps, and the thread. */
    if (rip - (uintptr_t)image >= 0x10000000 && !(dladdr((void *)rip, &where) && where.dli_fname)) {
        char thread[32] = "?";
        pthread_getname_np(pthread_self(), thread, sizeof(thread));
        snprintf(line, sizeof(line), "  thread %s; mapping of RIP: ", thread);
        { ssize_t written_=write(2, line, strlen(line)); (void)written_; }
        FILE *maps = fopen("/proc/self/maps", "r");
        int found = 0;
        while (maps && fgets(line, sizeof(line), maps)) {
            unsigned long from, to;
            if (sscanf(line, "%lx-%lx", &from, &to) == 2 && rip >= from && rip < to) {
                ssize_t written_=write(2, line, strlen(line)); (void)written_;
                found = 1;
                break;
            }
        }
        if (maps) fclose(maps);
        if (!found) { ssize_t written_=write(2, "none\n", 5); (void)written_; }
    }
    /* Host call chain (frames with unwind info; guest frames end it). */
    void *frames[32];
    int depth = backtrace(frames, 32);
    for (int i = 2; i < depth; ++i) {
        if (dladdr(frames[i], &where) && where.dli_fname)
            snprintf(line, sizeof(line), "  #%d %s+0x%lx (%s)\n", i, where.dli_fname,
                     (unsigned long)((uintptr_t)frames[i] - (uintptr_t)where.dli_fbase), where.dli_sname ? where.dli_sname : "?");
        else
            snprintf(line, sizeof(line), "  #%d %p\n", i, frames[i]);
        ssize_t written_=write(2, line, strlen(line)); (void)written_;
    }
    _exit(128 + sig);
}
/* Watchdog: dump RIP and the rbp frame chain of every thread (guest offsets
 * when inside the image). Reads use process_vm_readv so bad frames cannot fault. */
static uintptr_t exe_base;
static void write_hex(char *out, uint64_t v) {
    const char digits[] = "0123456789abcdef";
    for (int i = 0; i < 16; ++i) out[i] = digits[(v >> (60 - i * 4)) & 15];
}
static void dump_frames(ucontext_t *uc) {
    char line[] = "  tid=0000000000000000 rip=0000000000000000 image-relative=0000000000000000 host-relative=0000000000000000\n";
    uintptr_t rip=(uintptr_t)uc->uc_mcontext.gregs[REG_RIP], rbp=(uintptr_t)uc->uc_mcontext.gregs[REG_RBP];
    uint64_t tid=(uint64_t)gettid();
    /* First argument register: the lock address when a thread waits on a futex. */
    char arg[]="  tid=0000000000000000 rdi=0000000000000000\n";
    write_hex(arg+6,tid); write_hex(arg+27,(uint64_t)uc->uc_mcontext.gregs[REG_RDI]);
    { ssize_t written_=write(2,arg,sizeof(arg)-1); (void)written_; }
    for (int depth=0; depth<24; ++depth) {
        write_hex(line+6,tid); write_hex(line+27,rip); write_hex(line+59,rip-(uintptr_t)image); write_hex(line+90,rip-exe_base);
        { ssize_t written_=write(2,line,sizeof(line)-1); (void)written_; }
        uintptr_t frame[2];
        struct iovec local={frame,sizeof(frame)}, remote={(void *)rbp,sizeof(frame)};
        if (!rbp || process_vm_readv(getpid(),&local,1,&remote,1,0)!=(ssize_t)sizeof(frame)) break;
        if (frame[0]<=rbp) break;
        rbp=frame[0]; rip=frame[1];
    }
}
static void thread_dump(int sig, siginfo_t *info, void *context) { (void)sig; (void)info; dump_frames(context); }
static void watchdog(int sig, siginfo_t *info, void *context) {
    (void)info;
    const char head[]="STOP: watchdog timeout; thread stacks:\n";
    { ssize_t written_=write(2,head,sizeof(head)-1); (void)written_; }
    dump_frames(context);
    int dir=open("/proc/self/task",O_RDONLY|O_DIRECTORY);
    char buffer[4096];
    long n;
    pid_t self=gettid();
    while (dir>=0 && (n=syscall(SYS_getdents64,dir,buffer,sizeof(buffer)))>0)
        for (long at=0; at<n;) {
            struct { uint64_t ino; int64_t off; unsigned short reclen; unsigned char type; char name[]; } *d=(void *)(buffer+at);
            pid_t tid=(pid_t)strtol(d->name,NULL,10);
            if (tid>0 && tid!=self) { syscall(SYS_tgkill,getpid(),tid,SIGUSR2); usleep(20000); }
            at+=d->reclen;
        }
    usleep(100000);
    _exit(128 + sig);
}
#endif
/* param.sfo lookup: string or integer value of key, 0 when absent. */
static int sfo_value(const char *path, const char *key, char *text, size_t text_size, uint32_t *number) {
    FILE *f=fopen(path,"rb");
    if (!f) return 0;
    unsigned char data[65536];
    size_t n=fread(data,1,sizeof(data),f); fclose(f);
    if (n<20 || memcmp(data,"\0PSF",4)) return 0;
    uint32_t keys, values, count;
    memcpy(&keys,data+8,4); memcpy(&values,data+12,4); memcpy(&count,data+16,4);
    for (uint32_t i=0;i<count && 20+i*16+16<=n;++i) {
        const unsigned char *e=data+20+i*16;
        uint16_t key_offset, format; uint32_t length, offset;
        memcpy(&key_offset,e,2); memcpy(&format,e+2,2); memcpy(&length,e+4,4); memcpy(&offset,e+12,4);
        if (keys+key_offset>=n || values+offset+length>n || strcmp((const char *)data+keys+key_offset,key)) continue;
        if (format==0x0404 && number && length>=4) { memcpy(number,data+values+offset,4); return 1; }
        if (text && text_size) {
            size_t copy=length<text_size-1 ? length : text_size-1;
            memcpy(text,data+values+offset,copy); text[copy]=0;
        }
        return 1;
    }
    return 0;
}
static int mapped(Segment *segments, uint64_t count, uint64_t address, uint64_t bytes) {
    for (uint64_t i = 0; i < count; ++i)
        if (address >= segments[i].address && bytes <= segments[i].size &&
            address - segments[i].address <= segments[i].size - bytes) return 1;
    return 0;
}
/* RCPATCH2 / BBPATCH2 (rc_patch.py): the patches' image base, then byte writes at image offsets, applied
 * after relocation. A write may replace a whole base-relative pointer slot (60/90 FPS++ swap
 * function pointers): the patch holds the address at the patches' base, rebased here. */
static void apply_patches(const char *path, Segment *segments, uint64_t ns, const Reloc *relocs, uint64_t nr) {
    FILE *f=fopen(path,"rb");
    char magic[8];
    if (!f || fread(magic,1,8,f)!=8 || (memcmp(magic,"RCPATCH2",8) && memcmp(magic,"BBPATCH2",8))) fail("invalid patch file");
    uint64_t base=read64(f), count=read64(f), bytes=0, rebased=0;
    unsigned char data[4096];
    for (uint64_t i=0;i<count;++i) {
        uint64_t offset=read64(f), length=read64(f);
        if (!length || length>sizeof(data) || !mapped(segments,ns,offset,length) || fread(data,1,length,f)!=length)
            fail("bad patch entry");
        uint64_t slots[sizeof(data)/8]; size_t nslots=0;
        for (uint64_t r=0;r<nr;++r) {
            if (!(relocs[r].target<offset+length && offset<relocs[r].target+8)) continue;
            uint64_t target=relocs[r].target, value;
            if (relocs[r].kind || target<offset || target+8>offset+length) fail("patch overlaps a relocation");
            memcpy(&value,data+(target-offset),8);
            if (value<base || !mapped(segments,ns,value-base,1)) fail("patch writes a pointer outside the image");
            slots[nslots++]=target;
        }
        memcpy(image+offset,data,length);
        for (size_t s=0;s<nslots;++s) {
            uint64_t value;
            memcpy(&value,image+slots[s],8);
            value=(uint64_t)(uintptr_t)image+(value-base);
            memcpy(image+slots[s],&value,8);
        }
        rebased+=nslots;
        bytes+=length;
    }
    if (fgetc(f)!=EOF) fail("trailing data in patch file");
    fclose(f);
    printf("Patches: %" PRIu64 " writes, %" PRIu64 " bytes applied, %" PRIu64 " pointers rebased\n",count,bytes,rebased);
}
/* Restarts the game through run.sh (the settings menu: a new render resolution is a patch
 * applied at start). Descriptors are closed first so the old GPU device and its memory are
 * released before the new process opens its own. */
volatile int runtime_restarting;
void runtime_restart(void) {
    fflush(NULL);
    puts("Runtime: restarting through run.sh");
    /* The GPU threads still run until exec: their Vulkan calls fail once the device fd is
     * closed below, and an assertion there must not end the process (exit 23) before exec. */
    runtime_restarting = 1;
    __sync_synchronize();
#ifndef _WIN32
    syscall(SYS_close_range, 3u, ~0u, 0u);
    execlp("bash", "bash", "run.sh", (char *)NULL);
    perror("runtime_restart: exec");
    _exit(1);
#endif
}

#ifdef _WIN32
static void cleanup_timer(void) {
    timeEndPeriod(1);
}
#endif

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    /* Set MXCSR and FPUCW registers to Orbis OS values (FTZ=1, DAZ=1) */
    _mm_setcsr(0x9fc0);
#if defined(__x86_64__) || defined(_M_X64)
    uint16_t fpucw = 0x037f;
    __asm__ __volatile__("fldcw %0" : : "m"(fpucw));
#endif
#ifdef _WIN32
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        freopen("CONOUT$", "w", stdout);
        freopen("CONOUT$", "w", stderr);
        freopen("CONIN$", "r", stdin);
    }
    timeBeginPeriod(1);
    atexit(cleanup_timer);
    ULONG_PTR stack_low = 0, stack_high = 0;
    GetCurrentThreadStackLimits(&stack_low, &stack_high);
    if (stack_low && stack_high > stack_low) {
        VirtualAlloc((void *)stack_low, stack_high - stack_low, MEM_COMMIT, PAGE_READWRITE);
    }
    SYSTEM_INFO system_info; GetSystemInfo(&system_info); page_size = system_info.dwPageSize;
    AddVectoredExceptionHandler(1, vectored_fault);
    SetUnhandledExceptionFilter(unhandled_fault);
    runtime_memory_reserve();
    runtime_thread_tcb_offset();
#else
    /* Keep host heap objects handed to the guest (thread handles, TLS) in the
       non-PIE brk heap, i.e. below 1 TiB: the guest packs pointers into 40 bits. */
    mallopt(M_ARENA_MAX,1);
    mallopt(M_MMAP_THRESHOLD,32*1024*1024);
#endif
    if (argc == 2 && !strcmp(argv[1], "--vulkan-only")) return vulkan_smoke();
    check_cpu();
    int cpu_only = 0, strict_imports = 0, no_patches = 0;
    unsigned timeout_seconds = 10;
    const char *content_profile=NULL, *app0=NULL, *user_dir=NULL, *patch_file=NULL;
    for (int i = 2; i < argc; ++i) {
        if (!strcmp(argv[i], "--cpu-only")) cpu_only = 1;
        else if (!strcmp(argv[i], "--strict-imports")) strict_imports = 1;
        else if (!strcmp(argv[i], "--no-patches")) no_patches = 1;
        else if (!strcmp(argv[i], "--content-profile") && i+1<argc) content_profile=argv[++i];
        else if (!strcmp(argv[i], "--app0") && i+1<argc) app0=argv[++i];
        else if (!strcmp(argv[i], "--user") && i+1<argc) user_dir=argv[++i];
        else if (!strcmp(argv[i], "--patches") && i+1<argc) patch_file=argv[++i];
        else if (!strcmp(argv[i], "--timeout") && i+1<argc) timeout_seconds=(unsigned)strtoul(argv[++i],NULL,10);
        else { fprintf(stderr, "Unknown option: %s\n", argv[i]); return 1; }
    }
    const char *no_patch_env = getenv("RC_NO_PATCHES");
    if (no_patch_env && no_patch_env[0] != '0') no_patches = 1;
    if (patch_file && (!strcmp(patch_file, "none") || !strcmp(patch_file, "off"))) no_patches = 1;
    if (argc < 2) {
        fprintf(stderr, "Usage: %s boot.bin [--cpu-only] [--strict-imports] [--no-patches] [--content-profile file] [--app0 dir] [--user dir] [--patches file] [--timeout seconds] | --vulkan-only\n", argv[0]);
        return 1;
    }
    if (content_profile) {
        FILE *profile=fopen(content_profile,"rb");
        unsigned char data[28];
        if (!profile) fail("cannot open content profile");
        if (fread(data,1,sizeof(data),profile)!=sizeof(data) || fgetc(profile)!=EOF || (memcmp(data,"RCCONT01",8) && memcmp(data,"BBCONT01",8))) fail("invalid content profile");
        fclose(profile);
        uint32_t values[5];
        for (unsigned i=0;i<5;++i) {
            unsigned char *p=data+8+i*4;
            values[i]=(uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;
        }
        runtime_content_configure(values);
    }
    if (app0) {
        runtime_file_configure(app0, user_dir ? user_dir : "user");
        char sfo[4096], id[16]="";
        snprintf(sfo,sizeof(sfo),"%s/sce_sys/param.sfo",app0);
        if (sfo_value(sfo,"INSTALL_DIR_SAVEDATA",id,sizeof(id),NULL) || sfo_value(sfo,"TITLE_ID",id,sizeof(id),NULL))
            runtime_savedata_configure(id);
        char serial[16]="", title[128]="", version[16]="";
        sfo_value(sfo,"TITLE_ID",serial,sizeof(serial),NULL);
        sfo_value(sfo,"TITLE",title,sizeof(title),NULL);
        sfo_value(sfo,"APP_VER",version,sizeof(version),NULL);
        runtime_net_configure(app0,serial,title,version);
    }
    bbgpu_register_kernel();
#ifdef _WIN32
    (void)timeout_seconds;
#else
    page_size = (size_t)sysconf(_SC_PAGESIZE);
    struct sigaction sa = {0}; sa.sa_sigaction = fault; sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL); sigaction(SIGILL, &sa, NULL); sigaction(SIGBUS, &sa, NULL);
    Dl_info self_info;
    if (dladdr((void *)main,&self_info)) exe_base=(uintptr_t)self_info.dli_fbase;
    struct sigaction dump = {0}; dump.sa_sigaction = thread_dump; dump.sa_flags = SA_SIGINFO|SA_RESTART;
    sigemptyset(&dump.sa_mask); sigaction(SIGUSR2, &dump, NULL);
    struct sigaction alarm_action = {0}; alarm_action.sa_sigaction = watchdog; alarm_action.sa_flags = SA_SIGINFO;
    sigemptyset(&alarm_action.sa_mask); sigaction(SIGALRM, &alarm_action, NULL);
    alarm(timeout_seconds); /* 0 disables the watchdog */
#endif
    FILE *f = fopen(argv[1], "rb");
    if (!f) fail("cannot open boot file; run rc_prepare.py first");
    char magic[8];
    if (fread(magic, 1, 8, f) != 8 || (
        memcmp(magic, "RCPROBE1", 8) && memcmp(magic, "RCPROBE2", 8) && memcmp(magic, "RCPROBE3", 8) && memcmp(magic, "RCPROBE4", 8) && memcmp(magic, "RCPROBE5", 8) &&
        memcmp(magic, "BBPROBE1", 8) && memcmp(magic, "BBPROBE2", 8) && memcmp(magic, "BBPROBE3", 8) && memcmp(magic, "BBPROBE4", 8) && memcmp(magic, "BBPROBE5", 8))) fail("bad boot file signature");
    uint64_t size = read64(f), entry = read64(f), ns = read64(f), nr = read64(f);
    import_count = read64(f);
    uint64_t capabilities = (memcmp(magic, "RCPROBE1", 8) && memcmp(magic, "BBPROBE1", 8)) ? read64(f) : 0;
    if (capabilities & ~UINT64_C(1)) fail("unknown runtime capabilities");
    runtime_start(strict_imports ? 0 : capabilities);
    if (!size || size > 512*1024*1024 || entry >= size || !ns || ns > 64 || nr > 1000000 || import_count > 100000)
        fail("boot file limits exceeded");
    int multi = !memcmp(magic, "RCPROBE5", 8) || !memcmp(magic, "BBPROBE5", 8);
    int linked = !memcmp(magic, "RCPROBE3", 8) || !memcmp(magic, "RCPROBE4", 8) || !memcmp(magic, "BBPROBE3", 8) || !memcmp(magic, "BBPROBE4", 8) || multi;
    int native_libc=linked && !strict_imports && (capabilities&1);
    uint64_t main_tls[4]={0};
    uint64_t nb=0,procparam=0;
    uint64_t *bindings=calloc(import_count ? import_count : 1,sizeof(*bindings));
    uint64_t *binding_kinds=calloc(import_count ? import_count : 1,sizeof(*binding_kinds));
    if (!bindings || !binding_kinds) fail("allocation failed");
    if (multi) {
        /* RCPROBE5 / BBPROBE5: procparam, eboot TLS, module table, bindings (rc_prepare.py). */
        procparam=read64(f);
        for (int i=0;i<4;++i) main_tls[i]=read64(f);
        module_count=read64(f);
        if (!module_count || module_count>sizeof(modules)/sizeof(*modules)) fail("invalid module count");
        for (uint64_t m=0;m<module_count;++m) {
            LinkedModule *x=&modules[m];
            x->base=read64(f); x->size=read64(f); x->init=read64(f); x->tls_address=read64(f);
            x->tls_memsz=read64(f); x->tls_filesz=read64(f); x->tls_module=read64(f);
        }
        nb=read64(f);
    } else if (linked) {
        LinkedModule *x=&modules[0];
        module_count=1;
        x->base=read64(f); x->size=read64(f); x->init=read64(f);
        x->tls_address=read64(f); x->tls_memsz=read64(f); x->tls_filesz=read64(f); x->tls_module=2; nb=read64(f);
        procparam=read64(f);
        if (!memcmp(magic, "RCPROBE4", 8) || !memcmp(magic, "BBPROBE4", 8)) for (int i=0;i<4;++i) main_tls[i]=read64(f);
    }
    if (linked) {
        if (main_tls[1]>main_tls[2] || main_tls[2]>1024*1024 || main_tls[0]>size ||
            main_tls[1]>size-main_tls[0] || (main_tls[3] & (main_tls[3]-1)) || main_tls[3]>4096)
            fail("invalid eboot TLS metadata");
        for (uint64_t m=0;m<module_count;++m) {
            LinkedModule *x=&modules[m];
            if (x->base>=size || !x->size || x->size>size-x->base || x->init<x->base || x->init-x->base>=x->size ||
                (x->tls_module && (x->tls_address>=size || x->tls_memsz>size-x->tls_address || x->tls_memsz>1024*1024 ||
                                   x->tls_filesz>x->tls_memsz || x->tls_module<2 || x->tls_module>7)))
                fail("invalid linked module metadata");
        }
        if (nb>import_count) fail("invalid binding count");
        for (uint64_t i=0;i<nb;++i) {
            uint64_t index=read64(f),address=read64(f),kind=read64(f);
            int inside=0;
            for (uint64_t m=0;m<module_count;++m)
                if (address>=modules[m].base && address-modules[m].base<modules[m].size) inside=1;
            if (index>=import_count || !inside || (kind!=1 && kind!=2) || bindings[index]) fail("invalid native binding");
            bindings[index]=address; binding_kinds[index]=kind;
        }
    }
    Segment *segments = calloc(ns, sizeof(*segments));
    Reloc *relocs = calloc(nr ? nr : 1, sizeof(*relocs));
    names = calloc(import_count ? import_count : 1, sizeof(*names));
    if (!segments || !relocs || !names) fail("allocation failed");
    for (uint64_t i = 0; i < ns; ++i) {
        segments[i].address = read64(f);
        segments[i].size = read64(f);
        segments[i].flags = read64(f);
        if (segments[i].address > size || segments[i].size > size - segments[i].address ||
            segments[i].address % page_size || segments[i].flags > 7) fail("bad segment");
    }
    if (fread(names, 128, import_count, f) != import_count) fail("truncated import names");
    for (uint64_t i = 0; i < import_count; ++i)
        if (!memchr(names[i], 0, 128)) fail("unterminated import name");
    for (uint64_t i = 0; i < nr; ++i) {
        relocs[i].target = read64(f);
        relocs[i].kind = read64(f);
        relocs[i].value = read64(f);
        relocs[i].addend = read64(f);
        if (!mapped(segments, ns, relocs[i].target, 8) || relocs[i].kind > 2 ||
            (relocs[i].kind && relocs[i].value >= import_count) ||
            (relocs[i].kind != 2 && relocs[i].addend) || relocs[i].addend >= page_size) fail("bad relocation");
    }
    for (uint64_t m=0;m<module_count;++m)
        if (!mapped(segments,ns,modules[m].init,1) || (modules[m].tls_module && !mapped(segments,ns,modules[m].tls_address,modules[m].tls_memsz)))
            fail("unmapped module metadata");
    if (module_count && !mapped(segments,ns,procparam,64)) fail("unmapped procparam");
    for (uint64_t i=0;i<import_count;++i) {
        if (!bindings[i]) continue;
        if (!mapped(segments,ns,bindings[i],1)) fail("unmapped native export");
        if (binding_kinds[i]==1) {
            int executable=0;
            for (uint64_t s=0;s<ns;++s)
                if ((segments[s].flags&1) && bindings[i]>=segments[s].address &&
                    bindings[i]-segments[s].address<segments[s].size) executable=1;
            if (!executable) fail("native function is not executable");
        }
    }
    image = allocate(round_page(size));
    if (fread(image, 1, size, f) != size || fgetc(f) != EOF) fail("incorrect memory image size");
    fclose(f);
    load_init_meta(argv[1]); /* rcps4: rcps4-link.json next to the boot file */
    size_t sse4a_tramp_cap = page_size;
    unsigned char *sse4a_trampolines = allocate_near(image, sse4a_tramp_cap);
    size_t rz_tramp_cap = 64 * 1024;
    unsigned char *rz_trampolines = allocate_near(image, rz_tramp_cap);
    if (!cpu_only) {
        /* rcps4: SFO overrides this; Ratchet & Clank is only the fallback. */
        char title[128]="Ratchet & Clank", serial[16]="UNKNOWN", sfo[4096];
        uint32_t attributes=0;
        snprintf(sfo,sizeof(sfo),"%s/sce_sys/param.sfo",app0 ? app0 : ".");
        sfo_value(sfo,"TITLE",title,sizeof(title),NULL);
        sfo_value(sfo,"TITLE_ID",serial,sizeof(serial),NULL);
        sfo_value(sfo,"ATTRIBUTE",NULL,0,&attributes);
        uint64_t sdk=0;
        if (procparam) memcpy(&sdk,image+procparam+16,8); /* procparam: size, magic, count, sdk_version */
        BbGpuConfig gpu={title,serial,user_dir ? user_dir : "user",(uint32_t)sdk,attributes,1920,1080};
        gpu_enabled=1; /* page tracking starts while the rasterizer registers guest memory */
        if (bbgpu_init(&gpu)) fail("GPU initialization failed");
        /* rcps4: re-fill Vulkan EXT dispatch (boot-time init stores NULLs on
         * some drivers; the first recorded draw would crash, see SPEC). */
        extern void rcps4_refill_dispatch();
        rcps4_refill_dispatch();
        printf("GPU: window and Vulkan presenter ready; SDK 0x%08x, %u HLE symbols\n",(unsigned)sdk,bbgpu_symbol_count());
    }
    unsigned char *traps = allocate(round_page((import_count + 1) * 32));
    unsigned char *data_traps = allocate((import_count + 1) * page_size);
    protect(data_traps, (import_count + 1) * page_size, 0);
    for (uint64_t i = 0; i < import_count; ++i) {
        unsigned char *t = traps + i * 32;
        /* SysV: mov edi, index; movabs rax, handler; jmp rax. No fake return values. */
        uint32_t index = (uint32_t)i;
        uintptr_t handler = (uintptr_t)unresolved;
        t[0] = 0x48; t[1] = 0x89; t[2] = 0xfe; /* mov rsi,rdi: preserve arg0 */
        t[3] = 0xbf; memcpy(t + 4, &index, 4);
        t[8] = 0x48; t[9] = 0xb8; memcpy(t + 10, &handler, 8);
        t[18] = 0xff; t[19] = 0xe0;
    }
    for (uint64_t i = 0; i < nr; ++i) {
        uintptr_t value = relocs[i].kind == 2 ? (uintptr_t)(data_traps + page_size * relocs[i].value + relocs[i].addend)
                        : relocs[i].kind == 1 ? (uintptr_t)(traps + 32 * relocs[i].value)
                        : (uintptr_t)image + relocs[i].value;
        if (relocs[i].kind) {
            /* rcps4: delta -> stock runtime (Bloodborne spelling) -> bbgpu (as-is). */
            uintptr_t resolved = rcps4_loader_resolve(names[relocs[i].value], relocs[i].kind == 2);
            if (resolved) value = resolved + relocs[i].addend;
            else if (native_libc && bindings[relocs[i].value]) {
                uint64_t address=bindings[relocs[i].value];
                if (binding_kinds[relocs[i].value]!=relocs[i].kind || !mapped(segments,ns,address,relocs[i].addend+1)) fail("native export kind/range mismatch");
                value=(uintptr_t)image+address+relocs[i].addend;
            }
        }
        memcpy(image + relocs[i].target, &value, 8);
    }
    if (patch_file && !no_patches) {
        apply_patches(patch_file, segments, ns, relocs, nr);
    } else if (no_patches) {
        printf("Patches disabled (--no-patches or RC_NO_PATCHES set); running clean unpatched binary.\n");
    }
    if (!cpu_only) bbgpu_patch_image(image, size);
    patch_sse4a(image, size, segments, ns, sse4a_trampolines, sse4a_tramp_cap);
    patch_red_zones(image, size, rz_trampolines, rz_tramp_cap);
#ifdef _WIN32
    printf("Guest TCB loads redirected to the TEB TLS slot: %" PRIu64 "\n", patch_tcb_loads(segments, ns));
#endif
    protect(sse4a_trampolines, sse4a_tramp_cap, 5);
    protect(rz_trampolines, rz_tramp_cap, 5);
    protect(traps, round_page((import_count + 1) * 32), 5);
    protect(image, round_page(size), 0);
    int executable_entry = 0;
    for (uint64_t i = 0; i < ns; ++i) {
        protect(image + segments[i].address, round_page(segments[i].size), (unsigned)segments[i].flags);
        if ((segments[i].flags & 1) && entry >= segments[i].address && entry - segments[i].address < segments[i].size)
            executable_entry = 1;
    }
    if (!executable_entry) fail("entry is not executable");
    printf("Mapped %" PRIu64 " bytes, %" PRIu64 " segments; applied %" PRIu64 " relocations\n", size, ns, nr);
    if (native_libc) {
        for (uint64_t m=0;m<module_count;++m) {
            int init_executable=0;
            for (uint64_t i=0;i<ns;++i)
                if ((segments[i].flags&1) && modules[m].init>=segments[i].address && modules[m].init-segments[i].address<segments[i].size) init_executable=1;
            if (!init_executable) fail("module init is not executable");
            if (modules[m].tls_module)
                runtime_set_module_tls(modules[m].tls_module,image+modules[m].tls_address,modules[m].tls_filesz,modules[m].tls_memsz);
        }
        runtime_set_main_tls(image+main_tls[0],main_tls[1],main_tls[2],main_tls[3]);
        runtime_thread_attach_main();
        runtime_set_procparam(image+procparam);
        /* Dependencies start in link order (libc first), as the PS4 dynamic linker does. */
        for (uint64_t m=0;m<module_count;++m) {
            /* rcps4: Sony preinit-array, then DT_INIT, then init-array. */
            if (m<meta_n) run_init_array("preinit",image+modules[m].base,meta_pre[m],meta_pren[m]);
            printf("Starting linked module %" PRIu64 " at image offset 0x%" PRIx64 "; native bindings=%" PRIu64 "\n",m,modules[m].init,nb);
            typedef int (ABI *ModuleInit)(uint64_t,void *,void *);
            int result=((ModuleInit)(image+modules[m].init))(0,NULL,NULL);
            printf("Module %" PRIu64 " initializer returned %d\n",m,result);
            if (result) fail("module initializer failed");
            if (m<meta_n) run_init_array("init",image+modules[m].base,meta_arr[m],meta_arrn[m]);
        }
    }
    printf("Entering original x86-64 code at guest offset 0x%" PRIx64 "\n", entry);
    /* rcps4: the boot thread (game main) is a spin-waiter in several init
     * protocols (TCB, queue kicks, phase counter): it checks before producers
     * run, sees "empty", and stalls forever. The PS4 priority scheduler always
     * lets producers win; Linux CFS does not. Demote main to SCHED_IDLE
     * (unprivileged, needs no sudo): producers at normal priority always run
     * first, and main still runs whenever nobody else is runnable. Placed
     * after all loader/HLE init so setup runs at full speed.
     * UPDATE: suspected in the 0x175d994 waiter hang — if a producer spins
     * while waiting on main (kick handshake), IDLE main starves = priority
     * inversion that stock ShadPS4 (no demotion) never has. Env-gated for A/B:
     * RC_SCHED_IDLE=0 skips the demotion. */
#ifndef _WIN32
    {
        const char *idle_env = getenv("RC_SCHED_IDLE");
        struct sched_param idle_param;
        memset(&idle_param, 0, sizeof(idle_param));
        if (idle_env && !strcmp(idle_env, "0"))
            printf("rcps4: SCHED_IDLE demotion skipped (RC_SCHED_IDLE=0)\n");
        else if (sched_setscheduler(0, SCHED_IDLE, &idle_param) != 0)
            perror("rcps4: SCHED_IDLE for main thread");
        else
            printf("rcps4: main thread at SCHED_IDLE (producers first)\n");
    }
#endif
    entered_game=1;
    struct { uint64_t argc; const char *argv[2]; } params = {1, {"/app0/eboot.bin", NULL}};
#ifdef _WIN32
    typedef void (ABI *Entry)(void *, void (ABI *)(void));
    ((Entry)(image + entry))(&params, guest_exit);
#else
    /* The guest main thread runs on a stack below 1 TiB like PS4 stacks. */
    enum { MAIN_STACK=8*1024*1024 };
    unsigned char *stack=runtime_low_map(MAIN_STACK,PROT_READ|PROT_WRITE);
    if (!stack) fail("cannot allocate guest main stack");
    enter_on_stack(image+entry,&params,(void *)guest_exit,stack+MAIN_STACK-64);
#endif
    fail("entry unexpectedly returned");
}
