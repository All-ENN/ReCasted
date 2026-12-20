#pragma GCC optimize ("no-exceptions")

#include "runtime_host_glyphs.h"
#include "runtime.h"
#include "common/xbox_glyphs_data.h"

#include <ctype.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <mutex>

#define ABI __attribute__((sysv_abi))

namespace {

constexpr const char *kLogTag = "HostGlyphs";
constexpr const char *kVirtualArchiveName = "rc_host_glyphs";
constexpr uint32_t kMaxArchives = 64;
constexpr size_t kSlotAlign = 0x1000;
constexpr uint32_t kTocTagLocations = 0xdcd720b5u;

// Unique AOB signatures (address-independent across 1.09 builds).
constexpr const char *kAob_ArchiveTocInit =
    "55 48 89 e5 41 57 41 56 53 50 48 89 f3 49 89 fe be a9 ad e8 ed";

constexpr const char *kAob_ArchiveTocFindAsset =
    "55 48 89 e5 41 56 53 48 63 d2 48 89 f0 48 89 fb 89 c9 "
    "48 8d 34 52 48 c1 e6 04 48 03 33 44 8b 34 ce 8b 54 ce 04 be 08 00 00 00";

const uint8_t kExpected_ArchiveTocInit[6] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};

enum class GlyphMode : uint8_t {
    Off = 0,
    Xbox,
    Kbm,
};

struct GfxTarget {
    uint64_t hash;
    const char *debug_name;
};

constexpr GfxTarget kGfxTargets[] = {
    { UINT64_C(0xA18CE20105759B9B), "hud/messages.gfx" },
    { UINT64_C(0xA40513778BF0F364), "hud/objectives.gfx" },
    { UINT64_C(0x879FBE68762C1EFA), "hud/pois.gfx" },
    { UINT64_C(0x84617C58E15BAB11), "hud/progressbar.gfx" },
    { UINT64_C(0xBAFACEA48ACDC71C), "hud/quickselect.gfx" },
    { UINT64_C(0x8CA3CB5281004C2E), "loading.gfx" },
    { UINT64_C(0x9697D2097693653E), "lobby/main.gfx" },
    { UINT64_C(0x946A509C1E012846), "overlay.gfx" },
    { UINT64_C(0xB62B44EFEA93F337), "pause/cardsmenu.gfx" },
    { UINT64_C(0xA623C10B6908EF2B), "pause/weaponsmenu.gfx" },
    { UINT64_C(0x823843385452F855), "pauseshell.gfx" },
    { UINT64_C(0xAD83252CC69E417D), "popup/bataliaturretui.gfx" },
    { UINT64_C(0x898BF1DA6AE11458), "popup/galacticmap.gfx" },
    { UINT64_C(0xB00B0BA171DD3405), "popup/racescreens.gfx" },
    { UINT64_C(0x9E7298B7F8521843), "popup/trespasser.gfx" },
    { UINT64_C(0x993F1C31F95D0E48), "vendor/weaponupgrademenu.gfx" },
    { UINT64_C(0xAFC91EBB96C0DA43), "vendor/weaponvendormenu.gfx" },
};

// Native inline-texture dimensions for ui\textures\buttons\ps4\key_0..20.texture.
constexpr uint16_t kKeyTexHeights[21] = {
    64, 64, 64, 64, 64,  // 0..4   D-pad
    40, 40, 40, 40,      // 5..8   L1, L2, R1, R2
    64, 64, 64, 64,      // 9..12  L3, L, R3, R
    64, 24,              // 13..14 Touchpad, Options
    64, 64, 64, 64,      // 15..18 Cross, Square, Triangle, Circle
    64, 40,              // 19..20 L-up, Touchpad-wide
};

struct KbmLabels {
    char cross[8];
    char circle[8];
    char square[8];
    char triangle[8];
    char l1[8];
    char l2[8];
    char r1[8];
    char r2[8];
    char l3[8];
    char r3[8];
    char options[8];
    char touchpad[8];
    char dpad_up[8];
    char dpad_down[8];
    char dpad_left[8];
    char dpad_right[8];
    char stick_l[8];
    char stick_r[8];
};

struct TocSizeEntry {
    uint32_t copy_count;
    uint32_t size;
    uint32_t offset_index;
};
static_assert(sizeof(TocSizeEntry) == 12, "TocSizeEntry must be 12 bytes");

struct TocLocationEntry {
    uint32_t archive_index;
    uint32_t byte_offset;
};
static_assert(sizeof(TocLocationEntry) == 8, "TocLocationEntry must be 8 bytes");

struct TocArchiveEntry {
    uint64_t meta;
    char name[16];
};
static_assert(sizeof(TocArchiveEntry) == 24, "TocArchiveEntry must be 24 bytes");

struct ArchiveTOC {
    void *spans;                  // +0x00 (0xede8ada9)
    uint64_t *asset_ids;          // +0x08 (0x506d7b8a)
    void *stream_ids;             // +0x10 (0x6d921d7b)
    TocSizeEntry *sizes;          // +0x18 (0x65bcf461)
    TocLocationEntry *locations;  // +0x20 (0xdcd720b5)
    TocArchiveEntry *archives;    // +0x28 (0x398abff0)
    uint32_t stream_count;        // +0x30
    uint32_t archive_count;       // +0x34
    uint32_t asset_count;         // +0x38
};

typedef uint8_t (ABI *ArchiveTocInit_Fn)(ArchiveTOC *toc, const uint8_t *tad);
typedef TocSizeEntry *(ABI *ArchiveTocFindAsset_Fn)(ArchiveTOC *toc, uint64_t hash, int lang, uint32_t bucket);

ArchiveTocInit_Fn orig_ArchiveTocInit = nullptr;
ArchiveTocFindAsset_Fn g_find_asset = nullptr;

GlyphMode g_mode = GlyphMode::Off;
KbmLabels g_kbm = {};
std::mutex g_glyph_mutex;
uint8_t *g_virtual_archive = nullptr;
size_t g_virtual_archive_size = 0;
TocArchiveEntry g_expanded_archives[kMaxArchives] = {};

// ============================================================================
// Exception-free byte buffer (safe under MinGW sysv_abi + no-exceptions)
// ============================================================================

struct ByteBuf {
    uint8_t *data = nullptr;
    size_t size = 0;
    size_t cap = 0;

    void reset() {
        free(data);
        data = nullptr;
        size = 0;
        cap = 0;
    }

    bool reserve(size_t need) {
        if (need <= cap) return true;
        size_t ncap = cap ? cap : 256;
        while (ncap < need) ncap *= 2;
        uint8_t *nd = static_cast<uint8_t *>(realloc(data, ncap));
        if (!nd) return false;
        data = nd;
        cap = ncap;
        return true;
    }

    bool push(uint8_t b) {
        if (!reserve(size + 1)) return false;
        data[size++] = b;
        return true;
    }

    bool append(const void *src, size_t n) {
        if (!n) return true;
        if (!reserve(size + n)) return false;
        memcpy(data + size, src, n);
        size += n;
        return true;
    }

    bool push_u16(uint16_t v) {
        uint8_t b[2] = {static_cast<uint8_t>(v & 0xFF), static_cast<uint8_t>((v >> 8) & 0xFF)};
        return append(b, 2);
    }

    bool push_u32(uint32_t v) {
        uint8_t b[4] = {
            static_cast<uint8_t>(v & 0xFF),
            static_cast<uint8_t>((v >> 8) & 0xFF),
            static_cast<uint8_t>((v >> 16) & 0xFF),
            static_cast<uint8_t>((v >> 24) & 0xFF),
        };
        return append(b, 4);
    }

    void swap(ByteBuf &other) {
        std::swap(data, other.data);
        std::swap(size, other.size);
        std::swap(cap, other.cap);
    }
};

static size_t align_up(size_t value, size_t align) {
    return (value + align - 1) & ~(align - 1);
}

static uint16_t read_u16(const uint8_t *p) {
    uint16_t v = 0;
    memcpy(&v, p, 2);
    return v;
}

static uint32_t read_u32(const uint8_t *p) {
    uint32_t v = 0;
    memcpy(&v, p, 4);
    return v;
}

static bool get_dat1_section_length(const uint8_t *tad, uint32_t tag, uint32_t *out_len) {
    if (!tad || !out_len) return false;
    uint32_t magic = read_u32(tad);
    uint32_t section_count = read_u32(tad + 12);
    if (magic != 0x44415431u || section_count == 0 || section_count > 64) return false;
    for (uint32_t i = 0; i < section_count; ++i) {
        if (read_u32(tad + 16 + i * 12) == tag) {
            *out_len = read_u32(tad + 16 + i * 12 + 8);
            return true;
        }
    }
    return false;
}

static int str_ieq(const char *a, const char *b) {
    while (*a && *b) {
        int ca = tolower(static_cast<unsigned char>(*a++));
        int cb = tolower(static_cast<unsigned char>(*b++));
        if (ca != cb) return 0;
    }
    return *a == '\0' && *b == '\0';
}

// ============================================================================
// Keyboard / Mouse binding name shortening
// ============================================================================

static void shorten_key_name(const char *raw, char *out, size_t out_size) {
    if (!raw || !*raw) {
        snprintf(out, out_size, "-");
        return;
    }
    static const struct { const char *sdl; const char *short_lbl; } kAliases[] = {
        { "Space",        "SPC"  },
        { "Left Ctrl",    "CTRL" },
        { "Right Ctrl",   "RCTL" },
        { "Left Shift",   "SHF"  },
        { "Right Shift",  "RSHF" },
        { "Left Alt",     "ALT"  },
        { "Right Alt",    "RALT" },
        { "Return",       "ENT"  },
        { "Keypad Enter", "ENT"  },
        { "Escape",       "ESC"  },
        { "Tab",          "TAB"  },
        { "Backspace",    "BSP"  },
        { "CapsLock",     "CAP"  },
        { "Delete",       "DEL"  },
        { "Insert",       "INS"  },
        { "PageUp",       "PGU"  },
        { "PageDown",     "PGD"  },
        { "Home",         "HOM"  },
        { "End",          "END"  },
        { "Mouse Left",   "LMB"  },
        { "Mouse Right",  "RMB"  },
        { "Mouse Middle", "MMB"  },
        { "Mouse X1",     "M4"   },
        { "Mouse X2",     "M5"   },
        { "Wheel Up",     "MW^"  },
        { "Wheel Down",   "MWv"  },
        { "Up",           "^"    },
        { "Down",         "v"    },
        { "Left",         "<"    },
        { "Right",        ">"    },
    };
    for (const auto &a : kAliases) {
        if (str_ieq(raw, a.sdl)) {
            snprintf(out, out_size, "%s", a.short_lbl);
            return;
        }
    }
    size_t n = strlen(raw);
    size_t cap = std::min<size_t>(4, out_size - 1);
    size_t j = 0;
    for (size_t i = 0; i < n && j < cap; ++i) {
        unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c == ' ') continue;
        out[j++] = static_cast<char>(toupper(c));
    }
    out[j] = '\0';
    if (j == 0) snprintf(out, out_size, "-");
}

static void fetch_kbm_label(const char *input, int prefer_mouse, char out[8]) {
    char raw[64] = {};
    if (runtime_pad_get_input_key_label(input, prefer_mouse, raw, sizeof(raw))) {
        shorten_key_name(raw, out, 8);
    } else {
        snprintf(out, 8, "-");
    }
}

static void load_kbm_labels() {
    fetch_kbm_label("cross",    0, g_kbm.cross);
    fetch_kbm_label("circle",   1, g_kbm.circle);
    fetch_kbm_label("square",   0, g_kbm.square);
    fetch_kbm_label("triangle", 0, g_kbm.triangle);
    fetch_kbm_label("l1",       0, g_kbm.l1);
    fetch_kbm_label("l2",       1, g_kbm.l2);
    fetch_kbm_label("r1",       0, g_kbm.r1);
    fetch_kbm_label("r2",       0, g_kbm.r2);
    fetch_kbm_label("l3",       0, g_kbm.l3);
    fetch_kbm_label("r3",       0, g_kbm.r3);
    fetch_kbm_label("options",  0, g_kbm.options);
    fetch_kbm_label("touchpad", 0, g_kbm.touchpad);
    fetch_kbm_label("up",       0, g_kbm.dpad_up);
    fetch_kbm_label("down",     0, g_kbm.dpad_down);
    fetch_kbm_label("left",     0, g_kbm.dpad_left);
    fetch_kbm_label("right",    0, g_kbm.dpad_right);

    char mu[8] = {}, ml[8] = {}, md[8] = {}, mr[8] = {};
    fetch_kbm_label("move_up",    0, mu);
    fetch_kbm_label("move_left",  0, ml);
    fetch_kbm_label("move_down",  0, md);
    fetch_kbm_label("move_right", 0, mr);
    if (strcmp(mu, "-") == 0 && strcmp(ml, "-") == 0 && strcmp(md, "-") == 0 && strcmp(mr, "-") == 0) {
        snprintf(g_kbm.stick_l, sizeof(g_kbm.stick_l), "-");
    } else if (strcmp(mu, "W") == 0 && strcmp(ml, "A") == 0 && strcmp(md, "S") == 0 && strcmp(mr, "D") == 0) {
        snprintf(g_kbm.stick_l, sizeof(g_kbm.stick_l), "WASD");
    } else {
        snprintf(g_kbm.stick_l, sizeof(g_kbm.stick_l), "%c%c%c%c",
                 mu[0] ? mu[0] : '-', ml[0] ? ml[0] : '-',
                 md[0] ? md[0] : '-', mr[0] ? mr[0] : '-');
    }

    if (runtime_pad_mouse_look_enabled()) {
        snprintf(g_kbm.stick_r, sizeof(g_kbm.stick_r), "MS");
    } else {
        char lu[8] = {}, ll[8] = {}, ld[8] = {}, lr[8] = {};
        fetch_kbm_label("look_up",    0, lu);
        fetch_kbm_label("look_left",  0, ll);
        fetch_kbm_label("look_down",  0, ld);
        fetch_kbm_label("look_right", 0, lr);
        if (strcmp(lu, "-") == 0 && strcmp(ll, "-") == 0 && strcmp(ld, "-") == 0 && strcmp(lr, "-") == 0) {
            snprintf(g_kbm.stick_r, sizeof(g_kbm.stick_r), "-");
        } else if (strcmp(lu, "^") == 0 && strcmp(ll, "<") == 0 && strcmp(ld, "v") == 0 && strcmp(lr, ">") == 0) {
            snprintf(g_kbm.stick_r, sizeof(g_kbm.stick_r), "ARW");
        } else {
            snprintf(g_kbm.stick_r, sizeof(g_kbm.stick_r), "%c%c%c%c",
                     lu[0] ? lu[0] : '-', ll[0] ? ll[0] : '-',
                     ld[0] ? ld[0] : '-', lr[0] ? lr[0] : '-');
        }
    }
}

// ============================================================================
// Shared single-stroke vector font (normalized cell: x in [-0.46..0.46], y in [-0.50..0.50])
// Used by BOTH SWF DefineShape4 generator AND runtime RGBA8 SDF rasterizer!
// ============================================================================

struct Seg {
    float x0, y0, x1, y1;
};

struct SegList {
    Seg segs[24];
    size_t count = 0;
    void add(float x0, float y0, float x1, float y1) {
        if (count < 24) segs[count++] = {x0, y0, x1, y1};
    }
    void poly(const float *pts, size_t n_pts) {
        for (size_t i = 0; i + 1 < n_pts; ++i) {
            add(pts[i * 2], pts[i * 2 + 1], pts[(i + 1) * 2], pts[(i + 1) * 2 + 1]);
        }
    }
};

static void append_char_strokes(char raw_ch, SegList &sl) {
    char c = static_cast<char>(toupper(static_cast<unsigned char>(raw_ch)));
    switch (c) {
    case 'A': { const float p[] = {-0.38f,0.50f, 0.0f,-0.50f, 0.38f,0.50f}; sl.poly(p,3); sl.add(-0.24f,0.16f, 0.24f,0.16f); break; }
    case 'B': { const float p[] = {-0.34f,-0.50f, 0.12f,-0.50f, 0.34f,-0.36f, 0.34f,-0.14f, 0.12f,-0.02f, -0.34f,-0.02f}; sl.poly(p,6);
                const float q[] = {0.14f,-0.02f, 0.38f,0.12f, 0.38f,0.36f, 0.14f,0.50f, -0.34f,0.50f, -0.34f,-0.50f}; sl.poly(q,6); break; }
    case 'C': { const float p[] = {0.34f,-0.34f, 0.16f,-0.50f, -0.16f,-0.50f, -0.36f,-0.30f, -0.36f,0.30f, -0.16f,0.50f, 0.16f,0.50f, 0.34f,0.34f}; sl.poly(p,8); break; }
    case 'D': { const float p[] = {-0.34f,-0.50f, 0.08f,-0.50f, 0.34f,-0.28f, 0.34f,0.28f, 0.08f,0.50f, -0.34f,0.50f, -0.34f,-0.50f}; sl.poly(p,7); break; }
    case 'E': { const float p[] = {0.32f,-0.50f, -0.32f,-0.50f, -0.32f,0.50f, 0.32f,0.50f}; sl.poly(p,4); sl.add(-0.32f,-0.02f, 0.22f,-0.02f); break; }
    case 'F': { const float p[] = {0.32f,-0.50f, -0.32f,-0.50f, -0.32f,0.50f}; sl.poly(p,3); sl.add(-0.32f,-0.02f, 0.22f,-0.02f); break; }
    case 'G': { const float p[] = {0.34f,-0.34f, 0.16f,-0.50f, -0.16f,-0.50f, -0.36f,-0.30f, -0.36f,0.30f, -0.16f,0.50f, 0.18f,0.50f, 0.36f,0.32f, 0.36f,0.04f, 0.06f,0.04f}; sl.poly(p,10); break; }
    case 'H': sl.add(-0.34f,-0.50f, -0.34f,0.50f); sl.add(0.34f,-0.50f, 0.34f,0.50f); sl.add(-0.34f,-0.02f, 0.34f,-0.02f); break;
    case 'I': sl.add(0.0f,-0.50f, 0.0f,0.50f); sl.add(-0.22f,-0.50f, 0.22f,-0.50f); sl.add(-0.22f,0.50f, 0.22f,0.50f); break;
    case 'J': { const float p[] = {0.24f,-0.50f, 0.24f,0.28f, 0.08f,0.50f, -0.16f,0.50f, -0.32f,0.32f}; sl.poly(p,5); break; }
    case 'K': sl.add(-0.34f,-0.50f, -0.34f,0.50f); sl.add(0.32f,-0.50f, -0.30f,0.06f); sl.add(-0.14f,-0.08f, 0.34f,0.50f); break;
    case 'L': { const float p[] = {-0.30f,-0.50f, -0.30f,0.50f, 0.32f,0.50f}; sl.poly(p,3); break; }
    case 'M': { const float p[] = {-0.38f,0.50f, -0.38f,-0.50f, 0.0f,0.12f, 0.38f,-0.50f, 0.38f,0.50f}; sl.poly(p,5); break; }
    case 'N': { const float p[] = {-0.34f,0.50f, -0.34f,-0.50f, 0.34f,0.50f, 0.34f,-0.50f}; sl.poly(p,4); break; }
    case 'O': { const float p[] = {-0.14f,-0.50f, 0.14f,-0.50f, 0.36f,-0.28f, 0.36f,0.28f, 0.14f,0.50f, -0.14f,0.50f, -0.36f,0.28f, -0.36f,-0.28f, -0.14f,-0.50f}; sl.poly(p,9); break; }
    case 'P': { const float p[] = {-0.34f,0.50f, -0.34f,-0.50f, 0.12f,-0.50f, 0.34f,-0.34f, 0.34f,-0.10f, 0.12f,0.06f, -0.34f,0.06f}; sl.poly(p,7); break; }
    case 'Q': { const float p[] = {-0.14f,-0.50f, 0.14f,-0.50f, 0.36f,-0.28f, 0.36f,0.26f, 0.14f,0.48f, -0.14f,0.48f, -0.36f,0.26f, -0.36f,-0.28f, -0.14f,-0.50f}; sl.poly(p,9); sl.add(0.08f,0.20f, 0.40f,0.54f); break; }
    case 'R': { const float p[] = {-0.34f,0.50f, -0.34f,-0.50f, 0.12f,-0.50f, 0.34f,-0.34f, 0.34f,-0.12f, 0.12f,0.04f, -0.34f,0.04f}; sl.poly(p,7); sl.add(0.04f,0.04f, 0.36f,0.50f); break; }
    case 'S': { const float p[] = {0.32f,-0.36f, 0.16f,-0.50f, -0.16f,-0.50f, -0.34f,-0.34f, -0.34f,-0.14f, -0.14f,0.0f, 0.16f,0.04f, 0.34f,0.18f, 0.34f,0.34f, 0.16f,0.50f, -0.16f,0.50f, -0.34f,0.34f}; sl.poly(p,12); break; }
    case 'T': sl.add(-0.36f,-0.50f, 0.36f,-0.50f); sl.add(0.0f,-0.50f, 0.0f,0.50f); break;
    case 'U': { const float p[] = {-0.34f,-0.50f, -0.34f,0.28f, -0.14f,0.50f, 0.14f,0.50f, 0.34f,0.28f, 0.34f,-0.50f}; sl.poly(p,6); break; }
    case 'V': { const float p[] = {-0.36f,-0.50f, 0.0f,0.50f, 0.36f,-0.50f}; sl.poly(p,3); break; }
    case 'W': { const float p[] = {-0.40f,-0.50f, -0.22f,0.50f, 0.0f,-0.10f, 0.22f,0.50f, 0.40f,-0.50f}; sl.poly(p,5); break; }
    case 'X': sl.add(-0.34f,-0.50f, 0.34f,0.50f); sl.add(0.34f,-0.50f, -0.34f,0.50f); break;
    case 'Y': sl.add(-0.36f,-0.50f, 0.0f,0.02f); sl.add(0.36f,-0.50f, 0.0f,0.02f); sl.add(0.0f,0.02f, 0.0f,0.50f); break;
    case 'Z': { const float p[] = {-0.34f,-0.50f, 0.34f,-0.50f, -0.34f,0.50f, 0.34f,0.50f}; sl.poly(p,4); break; }
    case '0': { const float p[] = {-0.14f,-0.50f, 0.14f,-0.50f, 0.34f,-0.28f, 0.34f,0.28f, 0.14f,0.50f, -0.14f,0.50f, -0.34f,0.28f, -0.34f,-0.28f, -0.14f,-0.50f}; sl.poly(p,9); sl.add(-0.24f,0.34f, 0.24f,-0.34f); break; }
    case '1': { const float p[] = {-0.16f,-0.30f, 0.04f,-0.50f, 0.04f,0.50f}; sl.poly(p,3); sl.add(-0.20f,0.50f, 0.24f,0.50f); break; }
    case '2': { const float p[] = {-0.30f,-0.30f, -0.12f,-0.50f, 0.14f,-0.50f, 0.32f,-0.32f, 0.32f,-0.12f, -0.32f,0.50f, 0.34f,0.50f}; sl.poly(p,7); break; }
    case '3': { const float p[] = {-0.30f,-0.36f, -0.12f,-0.50f, 0.14f,-0.50f, 0.32f,-0.34f, 0.32f,-0.16f, 0.10f,-0.02f, -0.06f,-0.02f}; sl.poly(p,7);
                const float q[] = {0.10f,-0.02f, 0.34f,0.14f, 0.34f,0.34f, 0.14f,0.50f, -0.14f,0.50f, -0.32f,0.34f}; sl.poly(q,6); break; }
    case '4': { const float p[] = {0.18f,0.50f, 0.18f,-0.50f, -0.34f,0.18f, 0.36f,0.18f}; sl.poly(p,4); break; }
    case '5': { const float p[] = {0.30f,-0.50f, -0.28f,-0.50f, -0.30f,-0.06f, 0.12f,-0.06f, 0.32f,0.10f, 0.32f,0.34f, 0.12f,0.50f, -0.16f,0.50f, -0.32f,0.34f}; sl.poly(p,9); break; }
    case '6': { const float p[] = {0.26f,-0.38f, 0.10f,-0.50f, -0.14f,-0.50f, -0.34f,-0.26f, -0.34f,0.30f, -0.14f,0.50f, 0.14f,0.50f, 0.34f,0.32f, 0.34f,0.10f, 0.14f,-0.06f, -0.34f,-0.06f}; sl.poly(p,11); break; }
    case '7': { const float p[] = {-0.34f,-0.50f, 0.34f,-0.50f, -0.10f,0.50f}; sl.poly(p,3); break; }
    case '8': { const float p[] = {-0.14f,-0.02f, -0.30f,-0.16f, -0.30f,-0.34f, -0.14f,-0.50f, 0.14f,-0.50f, 0.30f,-0.34f, 0.30f,-0.16f, 0.14f,-0.02f, -0.14f,-0.02f, -0.34f,0.14f, -0.34f,0.34f, -0.14f,0.50f, 0.14f,0.50f, 0.34f,0.34f, 0.34f,0.14f, 0.14f,-0.02f}; sl.poly(p,16); break; }
    case '9': { const float p[] = {-0.28f,0.38f, -0.12f,0.50f, 0.14f,0.50f, 0.34f,0.28f, 0.34f,-0.30f, 0.14f,-0.50f, -0.14f,-0.50f, -0.34f,-0.32f, -0.34f,-0.10f, -0.14f,0.06f, 0.34f,0.06f}; sl.poly(p,11); break; }
    case '-': sl.add(-0.28f,0.0f, 0.28f,0.0f); break;
    case '=': sl.add(-0.28f,-0.14f, 0.28f,-0.14f); sl.add(-0.28f,0.16f, 0.28f,0.16f); break;
    case '+': sl.add(-0.28f,0.0f, 0.28f,0.0f); sl.add(0.0f,-0.28f, 0.0f,0.28f); break;
    case '/': sl.add(-0.26f,0.48f, 0.26f,-0.48f); break;
    case '\\': sl.add(-0.26f,-0.48f, 0.26f,0.48f); break;
    case '.': sl.add(-0.02f,0.44f, 0.02f,0.44f); break;
    case ',': sl.add(0.04f,0.38f, -0.06f,0.54f); break;
    case ';': sl.add(0.0f,-0.10f, 0.0f,-0.06f); sl.add(0.04f,0.38f, -0.06f,0.54f); break;
    case '\'': sl.add(0.0f,-0.48f, 0.0f,-0.14f); break;
    case '[': { const float p[] = {0.14f,-0.50f, -0.16f,-0.50f, -0.16f,0.50f, 0.14f,0.50f}; sl.poly(p,4); break; }
    case ']': { const float p[] = {-0.14f,-0.50f, 0.16f,-0.50f, 0.16f,0.50f, -0.14f,0.50f}; sl.poly(p,4); break; }
    case '^': { const float p[] = {-0.28f,-0.08f, 0.0f,-0.42f, 0.28f,-0.08f}; sl.poly(p,3); sl.add(0.0f,-0.42f, 0.0f,0.44f); break; }
    case '<': { const float p[] = {0.10f,-0.28f, -0.26f,0.0f, 0.10f,0.28f}; sl.poly(p,3); sl.add(-0.26f,0.0f, 0.34f,0.0f); break; }
    case '>': { const float p[] = {-0.10f,-0.28f, 0.26f,0.0f, -0.10f,0.28f}; sl.poly(p,3); sl.add(0.26f,0.0f, -0.34f,0.0f); break; }
    default:  sl.add(-0.24f,0.0f, 0.24f,0.0f); break;
    }
}

// Note: lowercase 'v' in MWv is an arrow, uppercase 'V' is the letter V.
static void append_text_char(char ch, SegList &sl) {
    if (ch == 'v') {
        const float p[] = {-0.28f,0.08f, 0.0f,0.42f, 0.28f,0.08f};
        sl.poly(p, 3);
        sl.add(0.0f,0.42f, 0.0f,-0.44f);
        return;
    }
    if (ch == 'V') {
        const float p[] = {-0.36f,-0.50f, 0.0f,0.50f, 0.36f,-0.50f};
        sl.poly(p, 3);
        return;
    }
    append_char_strokes(ch, sl);
}

// ============================================================================
// Minimal SWF bitstream helpers (for reading RECT and building DefineShape4)
// ============================================================================

struct SwfRect {
    int32_t xmin, xmax, ymin, ymax;
};

struct BitReader {
    const uint8_t *data;
    size_t size;
    size_t pos = 0;
    int bit = 0;

    uint32_t u(int n) {
        uint32_t v = 0;
        for (int i = 0; i < n; ++i) {
            if (pos >= size) return v;
            uint32_t b = (data[pos] >> (7 - bit)) & 1u;
            v = (v << 1) | b;
            if (++bit == 8) { bit = 0; ++pos; }
        }
        return v;
    }

    int32_t s(int n) {
        uint32_t v = u(n);
        if (n > 0 && (v & (1u << (n - 1)))) {
            return static_cast<int32_t>(v | (~0u << n));
        }
        return static_cast<int32_t>(v);
    }

    void align() {
        if (bit != 0) { bit = 0; ++pos; }
    }

    SwfRect rect() {
        int nb = static_cast<int>(u(5));
        SwfRect r{s(nb), s(nb), s(nb), s(nb)};
        align();
        return r;
    }
};

struct BitWriter {
    ByteBuf &buf;
    uint8_t cur = 0;
    int bit = 0;

    void u(uint32_t v, int n) {
        for (int i = n - 1; i >= 0; --i) {
            cur = static_cast<uint8_t>((cur << 1) | ((v >> i) & 1u));
            if (++bit == 8) {
                buf.push(cur);
                cur = 0;
                bit = 0;
            }
        }
    }

    void s(int32_t v, int n) {
        uint32_t mask = (n >= 32) ? 0xFFFFFFFFu : ((1u << n) - 1u);
        u(static_cast<uint32_t>(v) & mask, n);
    }

    void align() {
        if (bit != 0) {
            cur <<= (8 - bit);
            buf.push(cur);
            cur = 0;
            bit = 0;
        }
    }

    static int sbits(int32_t v) {
        int b = 1;
        while (b < 32) {
            int32_t lo = -(1 << (b - 1));
            int32_t hi = (1 << (b - 1)) - 1;
            if (v >= lo && v <= hi) return b;
            ++b;
        }
        return 32;
    }

    void rect(const SwfRect &r) {
        int nb = std::max({sbits(r.xmin), sbits(r.xmax), sbits(r.ymin), sbits(r.ymax)});
        u(static_cast<uint32_t>(nb), 5);
        s(r.xmin, nb);
        s(r.xmax, nb);
        s(r.ymin, nb);
        s(r.ymax, nb);
        align();
    }

    void move_to(int32_t x, int32_t y, int fill0, int num_fill_bits, int line_st, int num_line_bits) {
        int set_f0 = (fill0 >= 0) ? 1 : 0;
        int set_ls = (line_st >= 0) ? 1 : 0;
        u(0, 1);
        u(0, 1);
        u(static_cast<uint32_t>(set_ls), 1);
        u(0, 1);
        u(static_cast<uint32_t>(set_f0), 1);
        u(1, 1);
        int mb = std::max(sbits(x), sbits(y));
        u(static_cast<uint32_t>(mb), 5);
        s(x, mb);
        s(y, mb);
        if (set_f0) u(static_cast<uint32_t>(fill0), num_fill_bits);
        if (set_ls) u(static_cast<uint32_t>(line_st), num_line_bits);
    }

    void line_delta(int32_t dx, int32_t dy) {
        if (dx == 0 && dy == 0) return;
        int nb = std::max({2, sbits(dx), sbits(dy)});
        u(1, 1);
        u(1, 1);
        u(static_cast<uint32_t>(nb - 2), 4);
        u(1, 1);
        s(dx, nb);
        s(dy, nb);
    }

    void curve_delta(int32_t cx, int32_t cy, int32_t ax, int32_t ay) {
        int nb = std::max({2, sbits(cx), sbits(cy), sbits(ax), sbits(ay)});
        u(1, 1);
        u(0, 1);
        u(static_cast<uint32_t>(nb - 2), 4);
        s(cx, nb);
        s(cy, nb);
        s(ax, nb);
        s(ay, nb);
    }

    void end_shape() {
        u(0, 6);
        align();
    }
};

struct Rgba {
    uint8_t r, g, b, a;
};

static void push_rgba(ByteBuf &out, Rgba c) {
    uint8_t b[4] = {c.r, c.g, c.b, c.a};
    out.append(b, 4);
}

enum class GlyphKind : uint8_t {
    None = 0,
    BtnA,
    BtnB,
    BtnX,
    BtnY,
    BtnLB,
    BtnLT,
    BtnRB,
    BtnRT,
    BtnL3,
    BtnR3,
    StickL,
    StickR,
};

static int glyph_priority(GlyphKind k) {
    switch (k) {
    case GlyphKind::BtnA:
    case GlyphKind::BtnB:
    case GlyphKind::BtnX:
    case GlyphKind::BtnY:
        return 3;
    case GlyphKind::BtnLT:
    case GlyphKind::BtnRT:
        return 2;
    case GlyphKind::BtnLB:
    case GlyphKind::BtnRB:
    case GlyphKind::BtnL3:
    case GlyphKind::BtnR3:
        return 1;
    default:
        return 0;
    }
}

struct Vec2 { float x, y; };

static void emit_polyline(BitWriter &bw, float cx, float cy, float sx, float sy,
                          const Vec2 *pts, size_t n, int fill0, int line_st) {
    if (n < 2) return;
    int32_t px = static_cast<int32_t>(lroundf(cx + pts[0].x * sx));
    int32_t py = static_cast<int32_t>(lroundf(cy + pts[0].y * sy));
    bw.move_to(px, py, fill0, 1, line_st, 2);
    for (size_t i = 1; i < n; ++i) {
        int32_t nx = static_cast<int32_t>(lroundf(cx + pts[i].x * sx));
        int32_t ny = static_cast<int32_t>(lroundf(cy + pts[i].y * sy));
        bw.line_delta(nx - px, ny - py);
        px = nx;
        py = ny;
    }
}

static void emit_quad(BitWriter &bw, float cx, float cy, float sx, float sy,
                      Vec2 pc, Vec2 p1, int32_t &cur_x, int32_t &cur_y) {
    int32_t cpx = static_cast<int32_t>(lroundf(cx + pc.x * sx));
    int32_t cpy = static_cast<int32_t>(lroundf(cy + pc.y * sy));
    int32_t ax = static_cast<int32_t>(lroundf(cx + p1.x * sx));
    int32_t ay = static_cast<int32_t>(lroundf(cy + p1.y * sy));
    bw.curve_delta(cpx - cur_x, cpy - cur_y, ax - cpx, ay - cpy);
    cur_x = ax;
    cur_y = ay;
}

static void emit_circle(BitWriter &bw, float cx, float cy, float rx, float ry) {
    constexpr int kSegs = 8;
    constexpr float kPi = 3.14159265358979323846f;
    const float step = (2.0f * kPi) / kSegs;
    const float cr = 1.0f / cosf(step * 0.5f);
    int32_t cur_x = static_cast<int32_t>(lroundf(cx + rx));
    int32_t cur_y = static_cast<int32_t>(lroundf(cy));
    bw.move_to(cur_x, cur_y, 1, 1, 1, 2);
    for (int i = 0; i < kSegs; ++i) {
        float a1 = (i + 1) * step;
        float am = i * step + step * 0.5f;
        emit_quad(bw, cx, cy, rx, ry, {cosf(am) * cr, sinf(am) * cr}, {cosf(a1), sinf(a1)}, cur_x, cur_y);
    }
}

static void emit_rounded_rect(BitWriter &bw, float x0, float y0, float x1, float y1, float r) {
    r = std::min({r, (x1 - x0) * 0.45f, (y1 - y0) * 0.45f});
    int32_t cur_x = static_cast<int32_t>(lroundf(x0 + r));
    int32_t cur_y = static_cast<int32_t>(lroundf(y0));
    bw.move_to(cur_x, cur_y, 1, 1, 1, 2);
    auto line_to = [&](float tx, float ty) {
        int32_t nx = static_cast<int32_t>(lroundf(tx));
        int32_t ny = static_cast<int32_t>(lroundf(ty));
        bw.line_delta(nx - cur_x, ny - cur_y);
        cur_x = nx; cur_y = ny;
    };
    auto arc_to = [&](float cpx, float cpy, float tx, float ty) {
        int32_t ix = static_cast<int32_t>(lroundf(cpx));
        int32_t iy = static_cast<int32_t>(lroundf(cpy));
        int32_t nx = static_cast<int32_t>(lroundf(tx));
        int32_t ny = static_cast<int32_t>(lroundf(ty));
        bw.curve_delta(ix - cur_x, iy - cur_y, nx - ix, ny - iy);
        cur_x = nx; cur_y = ny;
    };
    line_to(x1 - r, y0);
    arc_to(x1, y0, x1, y0 + r);
    line_to(x1, y1 - r);
    arc_to(x1, y1, x1 - r, y1);
    line_to(x0 + r, y1);
    arc_to(x0, y1, x0, y1 - r);
    line_to(x0, y0 + r);
    arc_to(x0, y0, x0 + r, y0);
}

static void emit_letter_A(BitWriter &bw, float cx, float cy, float sx, float sy) {
    const Vec2 arch[] = { {-0.48f, 0.54f}, {0.0f, -0.54f}, {0.48f, 0.54f} };
    const Vec2 bar[]  = { {-0.30f, 0.16f}, {0.30f, 0.16f} };
    emit_polyline(bw, cx, cy, sx, sy, arch, 3, 0, 2);
    emit_polyline(bw, cx, cy, sx, sy, bar, 2, -1, -1);
}

static void emit_letter_X(BitWriter &bw, float cx, float cy, float sx, float sy) {
    const Vec2 d1[] = { {-0.42f, -0.52f}, {0.42f, 0.52f} };
    const Vec2 d2[] = { {0.42f, -0.52f}, {-0.42f, 0.52f} };
    emit_polyline(bw, cx, cy, sx, sy, d1, 2, 0, 2);
    emit_polyline(bw, cx, cy, sx, sy, d2, 2, -1, -1);
}

static void emit_letter_Y(BitWriter &bw, float cx, float cy, float sx, float sy) {
    const Vec2 l[]    = { {-0.42f, -0.52f}, {0.0f, 0.04f} };
    const Vec2 r[]    = { {0.42f, -0.52f}, {0.0f, 0.04f} };
    const Vec2 stem[] = { {0.0f, 0.04f}, {0.0f, 0.54f} };
    emit_polyline(bw, cx, cy, sx, sy, l, 2, 0, 2);
    emit_polyline(bw, cx, cy, sx, sy, r, 2, -1, -1);
    emit_polyline(bw, cx, cy, sx, sy, stem, 2, -1, -1);
}

static void emit_letter_B(BitWriter &bw, float cx, float cy, float sx, float sy) {
    const Vec2 spine[] = { {-0.36f, -0.52f}, {-0.36f, 0.52f} };
    emit_polyline(bw, cx, cy, sx, sy, spine, 2, 0, 2);
    int32_t px = static_cast<int32_t>(lroundf(cx + (-0.36f) * sx));
    int32_t py = static_cast<int32_t>(lroundf(cy + (-0.52f) * sy));
    bw.move_to(px, py, -1, 1, -1, 2);
    auto lt = [&](float x, float y) {
        int32_t nx = static_cast<int32_t>(lroundf(cx + x * sx));
        int32_t ny = static_cast<int32_t>(lroundf(cy + y * sy));
        bw.line_delta(nx - px, ny - py); px = nx; py = ny;
    };
    lt(0.08f, -0.52f);
    emit_quad(bw, cx, cy, sx, sy, {0.38f, -0.52f}, {0.38f, -0.27f}, px, py);
    emit_quad(bw, cx, cy, sx, sy, {0.38f, -0.02f}, {0.08f, -0.02f}, px, py);
    lt(-0.36f, -0.02f);
    lt(0.12f, -0.02f);
    emit_quad(bw, cx, cy, sx, sy, {0.44f, -0.02f}, {0.44f, 0.25f}, px, py);
    emit_quad(bw, cx, cy, sx, sy, {0.44f, 0.52f}, {0.12f, 0.52f}, px, py);
    lt(-0.36f, 0.52f);
}

static void emit_letter_L(BitWriter &bw, float cx, float cy, float sx, float sy) {
    const Vec2 p[] = { {-0.32f, -0.50f}, {-0.32f, 0.50f}, {0.36f, 0.50f} };
    emit_polyline(bw, cx, cy, sx, sy, p, 3, 0, 2);
}

static void emit_letter_T(BitWriter &bw, float cx, float cy, float sx, float sy) {
    const Vec2 top[]  = { {-0.40f, -0.50f}, {0.40f, -0.50f} };
    const Vec2 stem[] = { {0.0f, -0.50f}, {0.0f, 0.50f} };
    emit_polyline(bw, cx, cy, sx, sy, top, 2, 0, 2);
    emit_polyline(bw, cx, cy, sx, sy, stem, 2, -1, -1);
}

static void emit_letter_R(BitWriter &bw, float cx, float cy, float sx, float sy) {
    const Vec2 spine[] = { {-0.36f, 0.50f}, {-0.36f, -0.50f} };
    emit_polyline(bw, cx, cy, sx, sy, spine, 2, 0, 2);
    int32_t px = static_cast<int32_t>(lroundf(cx + (-0.36f) * sx));
    int32_t py = static_cast<int32_t>(lroundf(cy + (-0.50f) * sy));
    bw.move_to(px, py, -1, 1, -1, 2);
    auto lt = [&](float x, float y) {
        int32_t nx = static_cast<int32_t>(lroundf(cx + x * sx));
        int32_t ny = static_cast<int32_t>(lroundf(cy + y * sy));
        bw.line_delta(nx - px, ny - py); px = nx; py = ny;
    };
    lt(0.08f, -0.50f);
    emit_quad(bw, cx, cy, sx, sy, {0.40f, -0.50f}, {0.40f, -0.24f}, px, py);
    emit_quad(bw, cx, cy, sx, sy, {0.40f, 0.02f}, {0.08f, 0.02f}, px, py);
    lt(-0.36f, 0.02f);
    const Vec2 leg[] = { {0.02f, 0.02f}, {0.40f, 0.50f} };
    emit_polyline(bw, cx, cy, sx, sy, leg, 2, -1, -1);
}

static const char *kbm_label_for_kind(GlyphKind kind) {
    switch (kind) {
    case GlyphKind::BtnA:  return g_kbm.cross;
    case GlyphKind::BtnB:  return g_kbm.circle;
    case GlyphKind::BtnX:  return g_kbm.square;
    case GlyphKind::BtnY:  return g_kbm.triangle;
    case GlyphKind::BtnLB: return g_kbm.l1;
    case GlyphKind::BtnLT: return g_kbm.l2;
    case GlyphKind::BtnRB:  return g_kbm.r1;
    case GlyphKind::BtnRT:  return g_kbm.r2;
    case GlyphKind::BtnL3:  return g_kbm.l3;
    case GlyphKind::BtnR3:  return g_kbm.r3;
    case GlyphKind::StickL: return g_kbm.stick_l;
    case GlyphKind::StickR: return g_kbm.stick_r;
    default:               return "?";
    }
}

static ByteBuf build_xbox_shape4(uint16_t shape_id, const SwfRect &bounds, GlyphKind kind) {
    const float w = static_cast<float>(bounds.xmax - bounds.xmin);
    const float h = static_cast<float>(bounds.ymax - bounds.ymin);
    const float cx = (bounds.xmin + bounds.xmax) * 0.5f;
    const float cy = (bounds.ymin + bounds.ymax) * 0.5f;

    const Rgba kBgFill{34, 31, 31, 255};
    const Rgba kRimCol{130, 128, 126, 255};
    const Rgba kTextCol{232, 232, 230, 255};
    Rgba glyph_col = kTextCol;
    bool is_pill = false;
    switch (kind) {
    case GlyphKind::BtnA:  glyph_col = {104, 196, 112, 255}; break;
    case GlyphKind::BtnX:  glyph_col = {92, 174, 232, 255};  break;
    case GlyphKind::BtnY:  glyph_col = {232, 192, 78, 255};  break;
    case GlyphKind::BtnB:  glyph_col = {221, 95, 68, 255};   break;
    case GlyphKind::BtnLB:
    case GlyphKind::BtnLT:
    case GlyphKind::BtnRB:
    case GlyphKind::BtnRT: is_pill = true; break;
    default: break;
    }

    const float min_dim = std::min(w, h);
    uint16_t rim_w = static_cast<uint16_t>(std::max(14.0f, min_dim * 0.045f));
    uint16_t glyph_w = static_cast<uint16_t>(std::max(20.0f, min_dim * (is_pill ? 0.056f : 0.066f)));
    const int32_t pad = static_cast<int32_t>(rim_w / 2 + 2);
    const SwfRect shape_bounds{bounds.xmin - pad, bounds.xmax + pad, bounds.ymin - pad, bounds.ymax + pad};

    ByteBuf body;
    body.reserve(256);
    body.push_u16(shape_id);

    BitWriter bw{body};
    bw.rect(shape_bounds);
    bw.rect(bounds);
    body.push(0x01);

    body.push(1);
    body.push(0x00);
    push_rgba(body, kBgFill);

    body.push(2);
    body.push_u16(rim_w);
    body.push_u16(0x0000);
    push_rgba(body, kRimCol);
    body.push_u16(glyph_w);
    body.push_u16(0x0000);
    push_rgba(body, glyph_col);

    body.push(0x12);

    BitWriter sbw{body};
    if (!is_pill) {
        float rx = w * 0.44f;
        float ry = h * 0.44f;
        emit_circle(sbw, cx, cy, rx, ry);
        float gs = std::min(rx, ry) * 0.86f;
        switch (kind) {
        case GlyphKind::BtnA: emit_letter_A(sbw, cx, cy, gs, gs); break;
        case GlyphKind::BtnB: emit_letter_B(sbw, cx, cy, gs, gs); break;
        case GlyphKind::BtnX: emit_letter_X(sbw, cx, cy, gs, gs); break;
        case GlyphKind::BtnY: emit_letter_Y(sbw, cx, cy, gs, gs); break;
        case GlyphKind::BtnL3:
        case GlyphKind::BtnR3: {
            const char *txt = (kind == GlyphKind::BtnL3) ? "LS" : "RS";
            float ls = std::min(rx, ry) * 0.72f;
            float off = ls * 0.46f;
            bool first_stroke = true;
            for (int ci = 0; ci < 2; ++ci) {
                SegList sl;
                append_text_char(txt[ci], sl);
                float ox = (ci == 0) ? (cx - off) : (cx + off);
                for (size_t s = 0; s < sl.count; ++s) {
                    const Seg &sg = sl.segs[s];
                    const Vec2 pts[2] = { {sg.x0, sg.y0}, {sg.x1, sg.y1} };
                    emit_polyline(sbw, ox, cy, ls, ls, pts, 2, first_stroke ? 0 : -1, first_stroke ? 2 : -1);
                    first_stroke = false;
                }
            }
            break;
        }
        default: break;
        }
    } else {
        float hw = w * 0.46f;
        float hh = h * 0.44f;
        float rad = hh * 0.42f;
        emit_rounded_rect(sbw, cx - hw, cy - hh, cx + hw, cy + hh, rad);
        float ls = hh * 0.78f;
        float off = ls * 0.48f;
        switch (kind) {
        case GlyphKind::BtnLB: emit_letter_L(sbw, cx - off, cy, ls, ls); emit_letter_B(sbw, cx + off, cy, ls, ls); break;
        case GlyphKind::BtnLT: emit_letter_L(sbw, cx - off, cy, ls, ls); emit_letter_T(sbw, cx + off, cy, ls, ls); break;
        case GlyphKind::BtnRB: emit_letter_R(sbw, cx - off, cy, ls, ls); emit_letter_B(sbw, cx + off, cy, ls, ls); break;
        case GlyphKind::BtnRT: emit_letter_R(sbw, cx - off, cy, ls, ls); emit_letter_T(sbw, cx + off, cy, ls, ls); break;
        default: break;
        }
    }
    sbw.end_shape();
    return body;
}

static ByteBuf build_kbm_shape4(uint16_t shape_id, const SwfRect &bounds, const char *label) {
    const float w = static_cast<float>(bounds.xmax - bounds.xmin);
    const float h = static_cast<float>(bounds.ymax - bounds.ymin);
    const float cx = (bounds.xmin + bounds.xmax) * 0.5f;
    const float cy = (bounds.ymin + bounds.ymax) * 0.5f;

    const size_t n = strlen(label);
    const bool multi = (n >= 2);
    // Single-char keys use a crisp square keycap; multi-char keys widen to a clean pill.
    const float hh = std::min(h * 0.44f, w * 0.46f);
    const float min_hw = hh * (n <= 1 ? 0.96f : (n == 2 ? 1.25f : (n == 3 ? 1.50f : 1.72f)));
    const float hw = std::max(w * 0.44f, min_hw);
    const float rad = hh * 0.30f;

    const Rgba kBgFill{34, 31, 31, 255};
    const Rgba kRimCol{142, 140, 138, 255};
    const Rgba kTextCol{236, 236, 232, 255};

    const float min_dim = std::min(hw * 2.0f, hh * 2.0f);
    uint16_t rim_w = static_cast<uint16_t>(std::max(14.0f, min_dim * 0.050f));
    uint16_t glyph_w = static_cast<uint16_t>(std::max(18.0f, min_dim * (multi ? 0.056f : 0.068f)));
    const int32_t pad = static_cast<int32_t>(rim_w / 2 + 4);
    const SwfRect edge_bounds{
        static_cast<int32_t>(lroundf(cx - hw)),
        static_cast<int32_t>(lroundf(cx + hw)),
        static_cast<int32_t>(lroundf(cy - hh)),
        static_cast<int32_t>(lroundf(cy + hh)),
    };
    const SwfRect shape_bounds{
        edge_bounds.xmin - pad, edge_bounds.xmax + pad,
        edge_bounds.ymin - pad, edge_bounds.ymax + pad,
    };

    ByteBuf body;
    body.reserve(384);
    body.push_u16(shape_id);

    BitWriter bw{body};
    bw.rect(shape_bounds);
    bw.rect(edge_bounds);
    body.push(0x01);

    body.push(1);
    body.push(0x00);
    push_rgba(body, kBgFill);

    body.push(2);
    body.push_u16(rim_w);
    body.push_u16(0x0000);
    push_rgba(body, kRimCol);
    body.push_u16(glyph_w);
    body.push_u16(0x0000);
    push_rgba(body, kTextCol);

    body.push(0x12);

    BitWriter sbw{body};
    emit_rounded_rect(sbw, cx - hw, cy - hh, cx + hw, cy + hh, rad);

    // Lay out stroke-font characters centered inside the keycap.
    const float max_text_w = hw * 1.56f;
    const float char_h_base = hh * (n <= 1 ? 0.88f : 0.74f);
    const float advance_ratio = 0.96f;
    float char_s = char_h_base;
    if (n > 1) {
        float needed_w = char_s * (static_cast<float>(n - 1) * advance_ratio + 0.78f);
        if (needed_w > max_text_w) {
            char_s *= max_text_w / needed_w;
        }
    }
    const float step_x = char_s * advance_ratio;
    const float start_x = cx - step_x * (static_cast<float>(n - 1) * 0.5f);
    bool first_stroke = true;
    for (size_t i = 0; i < n; ++i) {
        SegList sl;
        append_text_char(label[i], sl);
        float ox = start_x + static_cast<float>(i) * step_x;
        for (size_t s = 0; s < sl.count; ++s) {
            const Seg &sg = sl.segs[s];
            const Vec2 pts[2] = { {sg.x0, sg.y0}, {sg.x1, sg.y1} };
            emit_polyline(sbw, ox, cy, char_s, char_s, pts, 2, first_stroke ? 0 : -1, first_stroke ? 2 : -1);
            first_stroke = false;
        }
    }
    sbw.end_shape();
    return body;
}

// ============================================================================
// Runtime SDF rasterizer for KBM inline key_0..20.texture (RGBA8, Orbis 8x8 Morton)
// ============================================================================

static float dist_to_segment(float px, float py, float x0, float y0, float x1, float y1) {
    float vx = x1 - x0, vy = y1 - y0;
    float wx = px - x0, wy = py - y0;
    float c1 = wx * vx + wy * vy;
    if (c1 <= 0.0f) return sqrtf(wx * wx + wy * wy);
    float c2 = vx * vx + vy * vy;
    if (c2 <= c1) {
        float dx = px - x1, dy = py - y1;
        return sqrtf(dx * dx + dy * dy);
    }
    float t = c1 / c2;
    float dx = px - (x0 + t * vx), dy = py - (y0 + t * vy);
    return sqrtf(dx * dx + dy * dy);
}

static float sd_rounded_box(float px, float py, float hw, float hh, float r) {
    float qx = fabsf(px) - (hw - r);
    float qy = fabsf(py) - (hh - r);
    float ax = std::max(qx, 0.0f);
    float ay = std::max(qy, 0.0f);
    return sqrtf(ax * ax + ay * ay) + std::min(std::max(qx, qy), 0.0f) - r;
}

static uint32_t morton_8x8(uint32_t x, uint32_t y) {
    uint32_t m = 0;
    for (uint32_t b = 0; b < 3; ++b) {
        m |= ((x >> b) & 1u) << (2u * b);
        m |= ((y >> b) & 1u) << (2u * b + 1u);
    }
    return m;
}

static void build_1tad_rgba8_header(uint8_t raw84[84], uint16_t width, uint16_t height, uint32_t sd_len) {
    memset(raw84, 0, 84);
    // "1TAD", version/type 0x8c4b013d, header_size=0x54, section_count=1
    memcpy(raw84 + 0x00, "1TAD", 4);
    const uint32_t magic_ver = 0x8c4b013du;
    const uint32_t hdr_size = 0x54u;
    const uint32_t sec_count = 1u;
    const uint32_t sec_tag = 0x4ede3593u;
    const uint32_t sec_off = 0x30u;
    const uint32_t sec_len = 0x24u;
    memcpy(raw84 + 0x04, &magic_ver, 4);
    memcpy(raw84 + 0x08, &hdr_size, 4);
    memcpy(raw84 + 0x0c, &sec_count, 4);
    memcpy(raw84 + 0x10, &sec_tag, 4);
    memcpy(raw84 + 0x14, &sec_off, 4);
    memcpy(raw84 + 0x18, &sec_len, 4);
    memcpy(raw84 + 0x1c, "Texture Built File", 18);

    // Section 0x4ede3593 (36 bytes at +0x30)
    uint8_t *sec = raw84 + 0x30;
    const uint16_t one = 1;
    const uint16_t flags = 0x0010u;
    const uint16_t dxgi_rgba8 = 0x001cu; // DXGI_FORMAT_R8G8B8A8_UNORM
    const uint16_t tile_1d_thin = 0x000du; // kTileModeThin_1dThin (8x8 Morton pixels)
    memcpy(sec + 0x00, &sd_len, 4);
    memcpy(sec + 0x08, &width, 2);
    memcpy(sec + 0x0a, &height, 2);
    memcpy(sec + 0x0c, &width, 2);
    memcpy(sec + 0x0e, &height, 2);
    memcpy(sec + 0x10, &one, 2);
    memcpy(sec + 0x12, &flags, 2);
    memcpy(sec + 0x14, &dxgi_rgba8, 2);
    memcpy(sec + 0x16, &tile_1d_thin, 2);
    memcpy(sec + 0x1c, &one, 2);
    sec[0x1e] = 1; // built_mips
    sec[0x1f] = 0; // stream_mips
    sec[0x20] = 1;
    sec[0x21] = 1;
    sec[0x22] = 1;
    sec[0x23] = 0;
}

static bool build_kbm_texture_asset(uint16_t width, uint16_t height, const char *label,
                                    bool up_arrow, ByteBuf &out_blob) {
    const uint32_t sd_len = static_cast<uint32_t>(width) * static_cast<uint32_t>(height) * 4u;
    const size_t raw_len = 84u + sd_len;
    ByteBuf raw;
    if (!raw.reserve(raw_len)) return false;
    raw.size = raw_len;
    memset(raw.data, 0, raw_len);
    build_1tad_rgba8_header(raw.data, width, height, sd_len);

    // Precompute stroke segments in pixel space.
    SegList all_segs[4];
    float ox_arr[4] = {};
    const size_t n = strlen(label);
    const float cx = width * 0.5f;
    const float cy = up_arrow ? (height * 0.62f) : (height * 0.50f);
    const float box_hh = up_arrow ? (height * 0.34f) : (height * 0.44f);
    const float box_hw = std::min(width * 0.46f,
                                  box_hh * (n <= 1 ? 1.05f : (n == 2 ? 1.32f : (n == 3 ? 1.56f : 1.72f))));
    const float box_r = std::min(box_hw, box_hh) * 0.28f;
    const float rim_t = std::max(1.2f, box_hh * 0.085f);

    const float max_tw = box_hw * 1.56f;
    float char_s = box_hh * (n <= 1 ? 0.90f : 0.72f);
    if (n > 1) {
        float needed = char_s * (static_cast<float>(n - 1) * 0.96f + 0.78f);
        if (needed > max_tw) char_s *= max_tw / needed;
    }
    const float step_x = char_s * 0.96f;
    const float start_x = cx - step_x * (static_cast<float>(n - 1) * 0.5f);
    const float stroke_r = std::max(0.85f, char_s * 0.105f);
    const size_t nc = std::min<size_t>(n, 4);
    for (size_t i = 0; i < nc; ++i) {
        append_text_char(label[i], all_segs[i]);
        ox_arr[i] = start_x + static_cast<float>(i) * step_x;
    }

    uint8_t *pix_dst = raw.data + 84;
    const uint32_t tiles_x = width / 8u;
    auto blend = [](float bg, float fg, float a) { return bg * (1.0f - a) + fg * a; };
    auto clamp01 = [](float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); };

    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            float px = static_cast<float>(x) + 0.5f;
            float py = static_cast<float>(y) + 0.5f;

            float sd = sd_rounded_box(px - cx, py - cy, box_hw, box_hh, box_r);
            float out_a = clamp01(0.5f - sd);
            float r = 34.0f, g = 31.0f, b = 31.0f;

            // Keycap rim highlight.
            float rim_cov = clamp01(0.5f - (fabsf(sd + rim_t * 0.5f) - rim_t * 0.5f));
            r = blend(r, 146.0f, rim_cov);
            g = blend(g, 144.0f, rim_cov);
            b = blend(b, 142.0f, rim_cov);

            // Crisp text strokes.
            float min_d = 1e9f;
            for (size_t i = 0; i < nc; ++i) {
                for (size_t s = 0; s < all_segs[i].count; ++s) {
                    const Seg &sg = all_segs[i].segs[s];
                    float d = dist_to_segment(px, py,
                                              ox_arr[i] + sg.x0 * char_s, cy + sg.y0 * char_s,
                                              ox_arr[i] + sg.x1 * char_s, cy + sg.y1 * char_s);
                    if (d < min_d) min_d = d;
                }
            }
            float txt_cov = clamp01(stroke_r + 0.5f - min_d);
            r = blend(r, 236.0f, txt_cov);
            g = blend(g, 236.0f, txt_cov);
            b = blend(b, 232.0f, txt_cov);

            // Optional upward arrow above keycap (key_19: move forward / stick up).
            if (up_arrow) {
                float ad = std::min(
                    dist_to_segment(px, py, cx, 4.5f, cx - 8.0f, 12.5f),
                    std::min(dist_to_segment(px, py, cx, 4.5f, cx + 8.0f, 12.5f),
                             dist_to_segment(px, py, cx, 4.5f, cx, 16.5f)));
                float arr_a = clamp01(2.1f + 0.5f - ad);
                if (arr_a > 0.0f) {
                    float na = arr_a + out_a * (1.0f - arr_a);
                    if (na > 0.0f) {
                        r = (224.0f * arr_a + r * out_a * (1.0f - arr_a)) / na;
                        g = (224.0f * arr_a + g * out_a * (1.0f - arr_a)) / na;
                        b = (220.0f * arr_a + b * out_a * (1.0f - arr_a)) / na;
                    }
                    out_a = na;
                }
            }

            uint32_t tile = (y / 8u) * tiles_x + (x / 8u);
            uint32_t idx = (tile * 64u + morton_8x8(x & 7u, y & 7u)) * 4u;
            pix_dst[idx + 0] = static_cast<uint8_t>(std::clamp(r + 0.5f, 0.0f, 255.0f));
            pix_dst[idx + 1] = static_cast<uint8_t>(std::clamp(g + 0.5f, 0.0f, 255.0f));
            pix_dst[idx + 2] = static_cast<uint8_t>(std::clamp(b + 0.5f, 0.0f, 255.0f));
            pix_dst[idx + 3] = static_cast<uint8_t>(std::clamp(out_a * 255.0f + 0.5f, 0.0f, 255.0f));
        }
    }

    // Wrap raw 1TAD in single-layer Insomniac literal-only archive framing.
    out_blob.reset();
    out_blob.reserve(36 + 64 + raw_len);
    out_blob.push_u32(0x8c4b013du);
    out_blob.push_u32(84u);
    out_blob.push_u32(sd_len);
    for (int i = 0; i < 6; ++i) out_blob.push_u32(0u);
    out_blob.push(0xF0);
    size_t rem = raw_len - 15u;
    while (rem >= 255u) {
        out_blob.push(0xFF);
        rem -= 255u;
    }
    out_blob.push(static_cast<uint8_t>(rem));
    out_blob.append(raw.data, raw_len);
    raw.reset();
    return true;
}

static const char *kbm_label_for_key_tex(uint8_t key) {
    switch (key) {
    case 0:  return "1-4";
    case 1:  return g_kbm.dpad_down;
    case 2:  return g_kbm.dpad_left;
    case 3:  return g_kbm.dpad_right;
    case 4:  return g_kbm.dpad_up;
    case 5:  return g_kbm.l1;
    case 6:  return g_kbm.l2;
    case 7:  return g_kbm.r1;
    case 8:  return g_kbm.r2;
    case 9:  return g_kbm.l3;
    case 10: return g_kbm.stick_l;
    case 11: return g_kbm.r3;
    case 12: return g_kbm.stick_r;
    case 13: return g_kbm.touchpad;
    case 14: return g_kbm.options;
    case 15: return g_kbm.cross;
    case 16: return g_kbm.square;
    case 17: return g_kbm.triangle;
    case 18: return g_kbm.circle;
    case 19: return g_kbm.stick_l;
    case 20: return g_kbm.touchpad;
    default: return "?";
    }
}

// ============================================================================
// GFx tag scanner & patcher (shapes + DefineEditText labels)
// ============================================================================

struct SwfTagRef {
    uint16_t type;
    size_t body_off;
    uint32_t body_len;
};

struct IdTagPair {
    uint16_t id;
    size_t tag_idx;
};

struct ShapeReplace {
    uint16_t shape_id;
    size_t tag_idx;
    GlyphKind kind;
    ByteBuf body;
};

static bool find_tag_by_id(const IdTagPair *arr, size_t n, uint16_t id, size_t *out_idx) {
    for (size_t i = 0; i < n; ++i) {
        if (arr[i].id == id) { *out_idx = arr[i].tag_idx; return true; }
    }
    return false;
}

static bool get_wrapper_sprite_shape_id(const uint8_t *sprite_body, uint32_t len, uint16_t *out_shape_id) {
    if (len < 6) return false;
    size_t p = 4;
    while (p + 2 <= len) {
        uint16_t stc = read_u16(sprite_body + p);
        p += 2;
        uint16_t st = stc >> 6;
        uint32_t sln = stc & 0x3Fu;
        if (sln == 0x3Fu) {
            if (p + 4 > len) return false;
            sln = read_u32(sprite_body + p);
            p += 4;
        }
        if (p + sln > len) return false;
        if (st == 26 && sln >= 5 && (sprite_body[p] & 0x02)) {
            *out_shape_id = read_u16(sprite_body + p + 3);
            return true;
        }
        p += sln;
        if (st == 0) break;
    }
    return false;
}

static bool bytes_contain(const uint8_t *hay, size_t hlen, const uint8_t *needle, size_t nlen) {
    if (hlen < nlen) return false;
    for (size_t i = 0; i + nlen <= hlen; ++i) {
        if (memcmp(hay + i, needle, nlen) == 0) return true;
    }
    return false;
}

static uint64_t fnv1a_64(const uint8_t *data, size_t len) {
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    for (size_t i = 0; i < len; ++i) {
        h = (h ^ data[i]) * UINT64_C(0x100000001b3);
    }
    return h;
}

static GlyphKind detect_sony_shoulder_pill_hash(const uint8_t *body_after_id, size_t len) {
    static const struct { uint64_t hash; uint16_t len; GlyphKind kind; } kPillSigs[] = {
        { UINT64_C(0x4DD582D18CE8322C), 130, GlyphKind::BtnLB },
        { UINT64_C(0x9F18BE4AFF542EF9), 200, GlyphKind::BtnLB },
        { UINT64_C(0x85831D01C633EA35), 200, GlyphKind::BtnLB },
        { UINT64_C(0xAA15C8E4EF180F74), 145, GlyphKind::BtnLT },
        { UINT64_C(0x2442C2663557F591), 260, GlyphKind::BtnLT },
        { UINT64_C(0xE9DDC3A420331A19), 260, GlyphKind::BtnLT },
        { UINT64_C(0x972BE9AF7DA760C1), 260, GlyphKind::BtnLT },
        { UINT64_C(0x988B7AC6B4EE3C86), 128, GlyphKind::BtnRB },
        { UINT64_C(0xE26BA4CBF3A46D23), 239, GlyphKind::BtnRB },
        { UINT64_C(0x9D292122E2B64914), 239, GlyphKind::BtnRB },
        { UINT64_C(0x7A5C99858D76CF49), 145, GlyphKind::BtnRT },
        { UINT64_C(0x6566665CB778C7CF), 300, GlyphKind::BtnRT },
        { UINT64_C(0x3593C566E4CEFAFA), 300, GlyphKind::BtnRT },
        { UINT64_C(0xCED6459A06E2C241), 310, GlyphKind::BtnRT },
    };
    bool len_ok = false;
    for (const auto &s : kPillSigs) {
        if (s.len == len) { len_ok = true; break; }
    }
    if (!len_ok) return GlyphKind::None;
    uint64_t h = fnv1a_64(body_after_id, len);
    for (const auto &s : kPillSigs) {
        if (s.len == len && s.hash == h) return s.kind;
    }
    return GlyphKind::None;
}

static GlyphKind detect_sony_stick_hash(const uint8_t *body_after_id, size_t len) {
    static const struct { uint64_t hash; uint16_t len; GlyphKind kind; } kStickSigs[] = {
        { UINT64_C(0xBA720270F0369EDA), 566, GlyphKind::StickL }, // hud/pois.gfx shape 19
        { UINT64_C(0x7035D5932AE022EF), 602, GlyphKind::StickR }, // hud/pois.gfx shape 27
    };
    bool len_ok = false;
    for (const auto &s : kStickSigs) {
        if (s.len == len) { len_ok = true; break; }
    }
    if (!len_ok) return GlyphKind::None;
    uint64_t h = fnv1a_64(body_after_id, len);
    for (const auto &s : kStickSigs) {
        if (s.len == len && s.hash == h) return s.kind;
    }
    return GlyphKind::None;
}

static GlyphKind detect_sony_face_button_color(const uint8_t *body, size_t len) {
    static const struct { uint8_t rgba[4]; GlyphKind kind; } kColorSigs[] = {
        { {199, 138, 167, 255}, GlyphKind::BtnX },
        { {156, 162, 208, 255}, GlyphKind::BtnA },
        { {147, 153, 196, 255}, GlyphKind::BtnA },
        { {218,  93,  58, 255}, GlyphKind::BtnB },
        { {221,  95,  57, 255}, GlyphKind::BtnB },
        { { 67, 174, 145, 255}, GlyphKind::BtnY },
        { { 67, 173, 145, 255}, GlyphKind::BtnY },
    };
    for (const auto &sig : kColorSigs) {
        if (bytes_contain(body, len, sig.rgba, 4)) return sig.kind;
    }
    return GlyphKind::None;
}

static void replace_fixed_bytes(uint8_t *buf, size_t sz, const char *from, const char *to, size_t n, uint32_t *counter) {
    if (sz < n) return;
    for (size_t i = 0; i + n <= sz; ++i) {
        if (memcmp(buf + i, from, n) == 0) {
            memcpy(buf + i, to, n);
            if (counter) ++(*counter);
            i += n - 1;
        }
    }
}

static bool read_u30(const uint8_t *buf, size_t len, size_t *pos, uint32_t *out) {
    uint32_t v = 0;
    int shift = 0;
    for (int i = 0; i < 5; ++i) {
        if (*pos >= len) return false;
        uint8_t b = buf[(*pos)++];
        v |= static_cast<uint32_t>(b & 0x7Fu) << shift;
        if (!(b & 0x80u)) { *out = v; return true; }
        shift += 7;
    }
    return false;
}

static void write_u30(ByteBuf &out, uint32_t v) {
    do {
        uint8_t b = static_cast<uint8_t>(v & 0x7Fu);
        v >>= 7;
        if (v != 0) b |= 0x80u;
        out.push(b);
    } while (v != 0);
}

// Rewrites exact button labels ("L1", "L2", "R1", "R2", "L3", "R3") in a DoABC (tag 82)
// AVM2 constant pool string table. Strings are index-addressed, so length changes are safe.
static bool rewrite_doabc_button_strings(const uint8_t *src, uint32_t len, ByteBuf &out, uint32_t *out_replacements) {
    if (len < 16) return false;
    size_t p = 4; // flags
    while (p < len && src[p] != 0) ++p;
    if (p + 5 >= len) return false;
    p += 1; // null terminator of name
    p += 4; // minor(2) + major(2)

    uint32_t cnt = 0, tmp = 0;
    if (!read_u30(src, len, &p, &cnt)) return false; // ints
    for (uint32_t i = 1; i < cnt; ++i) if (!read_u30(src, len, &p, &tmp)) return false;
    if (!read_u30(src, len, &p, &cnt)) return false; // uints
    for (uint32_t i = 1; i < cnt; ++i) if (!read_u30(src, len, &p, &tmp)) return false;
    if (!read_u30(src, len, &p, &cnt)) return false; // doubles
    if (cnt > 1) {
        size_t dbytes = static_cast<size_t>(cnt - 1) * 8u;
        if (p + dbytes > len) return false;
        p += dbytes;
    }

    uint32_t scnt = 0;
    if (!read_u30(src, len, &p, &scnt)) return false;
    if (scnt <= 1) return false;

    const size_t strings_start = p;
    uint32_t hits = 0;
    size_t scan_p = p;
    for (uint32_t i = 1; i < scnt; ++i) {
        uint32_t slen = 0;
        if (!read_u30(src, len, &scan_p, &slen) || scan_p + slen > len) return false;
        const char *s = reinterpret_cast<const char *>(src + scan_p);
        if (slen == 2 && (
                memcmp(s, "L1", 2) == 0 || memcmp(s, "L2", 2) == 0 ||
                memcmp(s, "R1", 2) == 0 || memcmp(s, "R2", 2) == 0 ||
                memcmp(s, "L3", 2) == 0 || memcmp(s, "R3", 2) == 0)) {
            ++hits;
        }
        scan_p += slen;
    }
    if (hits == 0) return false;

    out.reset();
    out.reserve(len + 64);
    out.append(src, strings_start);
    p = strings_start;
    for (uint32_t i = 1; i < scnt; ++i) {
        uint32_t slen = 0;
        if (!read_u30(src, len, &p, &slen) || p + slen > len) { out.reset(); return false; }
        const char *s = reinterpret_cast<const char *>(src + p);
        const char *rep = nullptr;
        if (slen == 2) {
            if (memcmp(s, "L1", 2) == 0) rep = g_kbm.l1;
            else if (memcmp(s, "L2", 2) == 0) rep = g_kbm.l2;
            else if (memcmp(s, "R1", 2) == 0) rep = g_kbm.r1;
            else if (memcmp(s, "R2", 2) == 0) rep = g_kbm.r2;
            else if (memcmp(s, "L3", 2) == 0) rep = g_kbm.l3;
            else if (memcmp(s, "R3", 2) == 0) rep = g_kbm.r3;
        }
        if (rep) {
            uint32_t rlen = static_cast<uint32_t>(strlen(rep));
            write_u30(out, rlen);
            out.append(rep, rlen);
        } else {
            write_u30(out, slen);
            out.append(src + p, slen);
        }
        p += slen;
    }
    out.append(src + p, len - p);
    if (out_replacements) *out_replacements += hits;
    return true;
}

static bool rewrite_edit_text_var(const uint8_t *src, uint32_t len, ByteBuf &out, uint32_t *out_replacements) {
    struct TextRule { const char *from; char to[32]; };
    TextRule rules[7] = {};
    rules[0].from = ">L1<"; snprintf(rules[0].to, sizeof(rules[0].to), ">%s<", g_kbm.l1);
    rules[1].from = ">L2<"; snprintf(rules[1].to, sizeof(rules[1].to), ">%s<", g_kbm.l2);
    rules[2].from = ">R1<"; snprintf(rules[2].to, sizeof(rules[2].to), ">%s<", g_kbm.r1);
    rules[3].from = ">R2<"; snprintf(rules[3].to, sizeof(rules[3].to), ">%s<", g_kbm.r2);
    rules[4].from = ">L3<"; snprintf(rules[4].to, sizeof(rules[4].to), ">%s<", g_kbm.l3);
    rules[5].from = ">R3<"; snprintf(rules[5].to, sizeof(rules[5].to), ">%s<", g_kbm.r3);
    rules[6].from = "Press L1 or R1 ";
    snprintf(rules[6].to, sizeof(rules[6].to), "Press %s or %s ", g_kbm.l1, g_kbm.r1);

    uint32_t hits = 0;
    out.reset();
    out.reserve(len + 32);
    for (uint32_t i = 0; i < len; ) {
        bool matched = false;
        for (const auto &rl : rules) {
            size_t fl = strlen(rl.from);
            if (i + fl <= len && memcmp(src + i, rl.from, fl) == 0) {
                out.append(rl.to, strlen(rl.to));
                i += static_cast<uint32_t>(fl);
                ++hits;
                matched = true;
                break;
            }
        }
        if (!matched) out.push(src[i++]);
    }
    if (hits == 0) {
        out.reset();
        return false;
    }
    if (out_replacements) *out_replacements += hits;
    return true;
}

static bool patch_gfx_in_memory(ByteBuf &gfx, uint32_t *out_shapes, uint32_t *out_texts) {
    if (gfx.size < 16 || memcmp(gfx.data, "GFX", 3) != 0) return false;
    if (read_u32(gfx.data + 4) != gfx.size) return false;

    BitReader br{gfx.data, gfx.size, 8, 0};
    (void)br.rect();
    size_t hdr_end = br.pos + 4;
    if (hdr_end >= gfx.size) return false;

    constexpr size_t kMaxTags = 2048;
    SwfTagRef *tags = static_cast<SwfTagRef *>(malloc(kMaxTags * sizeof(SwfTagRef)));
    IdTagPair *shape_map = static_cast<IdTagPair *>(malloc(kMaxTags * sizeof(IdTagPair)));
    IdTagPair *sprite_map = static_cast<IdTagPair *>(malloc(kMaxTags * sizeof(IdTagPair)));
    if (!tags || !shape_map || !sprite_map) {
        free(tags); free(shape_map); free(sprite_map);
        return false;
    }

    size_t n_tags = 0, n_shapes = 0, n_sprites = 0;
    size_t pos = hdr_end;
    bool end_ok = false;
    while (pos + 2 <= gfx.size && n_tags < kMaxTags) {
        uint16_t tc = read_u16(gfx.data + pos);
        pos += 2;
        uint16_t type = tc >> 6;
        uint32_t len = tc & 0x3Fu;
        if (len == 0x3Fu) {
            if (pos + 4 > gfx.size) break;
            len = read_u32(gfx.data + pos);
            pos += 4;
        }
        if (pos + len > gfx.size) break;
        size_t tidx = n_tags++;
        tags[tidx] = {type, pos, len};
        if (len >= 2) {
            uint16_t cid = read_u16(gfx.data + pos);
            if (type == 2 || type == 22 || type == 32 || type == 83) {
                shape_map[n_shapes++] = {cid, tidx};
            } else if (type == 39) {
                sprite_map[n_sprites++] = {cid, tidx};
            }
        }
        pos += len;
        if (type == 0) { end_ok = true; break; }
    }

    ShapeReplace reps[28] = {};
    size_t n_reps = 0;

    if (end_ok) {
        static const struct { const char *label; GlyphKind kind; bool kbm_only; } kMap[] = {
            { "button_a",      GlyphKind::BtnA,   false },
            { "button_b",      GlyphKind::BtnB,   false },
            { "button_x",      GlyphKind::BtnX,   false },
            { "button_y",      GlyphKind::BtnY,   false },
            { "trigger_left",  GlyphKind::BtnLT,  false },
            { "trigger_right", GlyphKind::BtnRT,  false },
            { "bumper_left",        GlyphKind::BtnLB,  false },
            { "bumper_right",       GlyphKind::BtnRB,  false },
            { "button_left_stick",  GlyphKind::BtnL3,  false },
            { "button_right_stick", GlyphKind::BtnR3,  false },
            { "stick_left",         GlyphKind::StickL, true  },
            { "stick_right",        GlyphKind::StickR, true  },
        };
        constexpr size_t kMapCount = sizeof(kMap) / sizeof(kMap[0]);

        for (size_t i = 0; i < n_sprites; ++i) {
            const SwfTagRef &st_ref = tags[sprite_map[i].tag_idx];
            if (st_ref.body_len < 6) continue;
            const uint8_t *sb = gfx.data + st_ref.body_off;
            uint16_t depth1_cid = 0;
            bool has_d1 = false;
            uint16_t mapped_sprites[kMapCount] = {};
            bool mapped_ok[kMapCount] = {};
            char cur_label[48] = {};
            size_t p = 4;
            while (p + 2 <= st_ref.body_len) {
                uint16_t stc = read_u16(sb + p); p += 2;
                uint16_t st = stc >> 6;
                uint32_t sln = stc & 0x3Fu;
                if (sln == 0x3Fu) {
                    if (p + 4 > st_ref.body_len) break;
                    sln = read_u32(sb + p); p += 4;
                }
                if (p + sln > st_ref.body_len) break;
                const uint8_t *sub = sb + p;
                if (st == 43 && sln > 0) {
                    size_t ncpy = std::min<size_t>(sln, sizeof(cur_label) - 1);
                    size_t z = 0;
                    while (z < ncpy && sub[z] != 0) ++z;
                    memcpy(cur_label, sub, z);
                    cur_label[z] = '\0';
                } else if (st == 26 && sln >= 5 && (sub[0] & 0x02)) {
                    if (read_u16(sub + 1) == 1) {
                        depth1_cid = read_u16(sub + 3);
                        has_d1 = true;
                    }
                } else if (st == 28 && sln >= 2) {
                    if (read_u16(sub) == 1) has_d1 = false;
                } else if (st == 1) {
                    if (cur_label[0] && has_d1) {
                        for (size_t k = 0; k < kMapCount; ++k) {
                            if (strcmp(cur_label, kMap[k].label) == 0) {
                                mapped_sprites[k] = depth1_cid;
                                mapped_ok[k] = true;
                            }
                        }
                    }
                    cur_label[0] = '\0';
                } else if (st == 0) {
                    break;
                }
                p += sln;
            }
            if (mapped_ok[0] && mapped_ok[3]) {
                for (size_t k = 0; k < kMapCount; ++k) {
                    if (!mapped_ok[k]) continue;
                    if (kMap[k].kbm_only && g_mode != GlyphMode::Kbm) continue;
                    size_t wrap_tag_idx = 0;
                    if (!find_tag_by_id(sprite_map, n_sprites, mapped_sprites[k], &wrap_tag_idx)) continue;
                    const SwfTagRef &wt = tags[wrap_tag_idx];
                    uint16_t shape_id = 0;
                    if (!get_wrapper_sprite_shape_id(gfx.data + wt.body_off, wt.body_len, &shape_id)) continue;
                    size_t shape_tag_idx = 0;
                    if (!find_tag_by_id(shape_map, n_shapes, shape_id, &shape_tag_idx)) continue;

                    bool found = false;
                    for (size_t r = 0; r < n_reps; ++r) {
                        if (reps[r].shape_id == shape_id) {
                            found = true;
                            if (glyph_priority(kMap[k].kind) > glyph_priority(reps[r].kind)) {
                                reps[r].kind = kMap[k].kind;
                            }
                            break;
                        }
                    }
                    if (!found && n_reps < 28) {
                        reps[n_reps].shape_id = shape_id;
                        reps[n_reps].tag_idx = shape_tag_idx;
                        reps[n_reps].kind = kMap[k].kind;
                        ++n_reps;
                    }
                }
            }
        }

        // Fallback pass: standalone PS4 face buttons & Sony L1/L2/R1/R2 shoulder pills.
        for (size_t i = 0; i < n_shapes && n_reps < 28; ++i) {
            const SwfTagRef &st = tags[shape_map[i].tag_idx];
            if (st.type != 83 || st.body_len < 32) continue;
            uint16_t sid = shape_map[i].id;
            bool already = false;
            for (size_t r = 0; r < n_reps; ++r) {
                if (reps[r].shape_id == sid) { already = true; break; }
            }
            if (already) continue;

            GlyphKind pill_kind = detect_sony_shoulder_pill_hash(gfx.data + st.body_off + 2, st.body_len - 2);
            if (pill_kind != GlyphKind::None) {
                reps[n_reps].shape_id = sid;
                reps[n_reps].tag_idx = shape_map[i].tag_idx;
                reps[n_reps].kind = pill_kind;
                ++n_reps;
                continue;
            }

            if (g_mode == GlyphMode::Kbm) {
                GlyphKind stick_kind = detect_sony_stick_hash(gfx.data + st.body_off + 2, st.body_len - 2);
                if (stick_kind != GlyphKind::None) {
                    reps[n_reps].shape_id = sid;
                    reps[n_reps].tag_idx = shape_map[i].tag_idx;
                    reps[n_reps].kind = stick_kind;
                    ++n_reps;
                    continue;
                }
            }

            GlyphKind kind = detect_sony_face_button_color(gfx.data + st.body_off, st.body_len);
            if (kind == GlyphKind::None) continue;
            BitReader sr{gfx.data + st.body_off, st.body_len, 2, 0};
            (void)sr.rect();
            SwfRect eb = sr.rect();
            int32_t w = eb.xmax - eb.xmin;
            int32_t h = eb.ymax - eb.ymin;
            if (w < 400 || w > 2000 || h < 400 || h > 2000) continue;
            float ratio = static_cast<float>(w) / static_cast<float>(h);
            if (ratio < 0.85f || ratio > 1.18f) continue;
            reps[n_reps].shape_id = sid;
            reps[n_reps].tag_idx = shape_map[i].tag_idx;
            reps[n_reps].kind = kind;
            ++n_reps;
        }
    }

    uint32_t replaced_shapes = 0;
    for (size_t r = 0; r < n_reps; ++r) {
        const SwfTagRef &t = tags[reps[r].tag_idx];
        BitReader sr{gfx.data + t.body_off, t.body_len, 2, 0};
        SwfRect sb = sr.rect();
        if (t.type == 83) {
            sb = sr.rect(); // edgeBounds avoids uneven bevel/stroke overhang in shapeBounds.
        }
        int32_t w = sb.xmax - sb.xmin;
        int32_t h = sb.ymax - sb.ymin;
        if (w <= 0 || h <= 0 || w > 4000 || h > 4000) continue;
        if (g_mode == GlyphMode::Kbm) {
            reps[r].body = build_kbm_shape4(reps[r].shape_id, sb, kbm_label_for_kind(reps[r].kind));
        } else {
            reps[r].body = build_xbox_shape4(reps[r].shape_id, sb, reps[r].kind);
        }
        ++replaced_shapes;
    }

    // Variable-length DefineEditText & DoABC string pool replacements for KBM mode.
    uint32_t replaced_texts = 0;
    struct TagOverride { size_t tag_idx; uint16_t tag_type; ByteBuf body; };
    TagOverride text_ov[20] = {};
    size_t n_text_ov = 0;
    if (g_mode == GlyphMode::Kbm && end_ok) {
        for (size_t i = 0; i < n_tags && n_text_ov < 20; ++i) {
            ByteBuf nb;
            if (tags[i].type == 37) {
                if (rewrite_edit_text_var(gfx.data + tags[i].body_off, tags[i].body_len, nb, &replaced_texts)) {
                    text_ov[n_text_ov++] = {i, 37u, nb};
                }
            } else if (tags[i].type == 82) {
                if (rewrite_doabc_button_strings(gfx.data + tags[i].body_off, tags[i].body_len, nb, &replaced_texts)) {
                    text_ov[n_text_ov++] = {i, 82u, nb};
                }
            }
        }
    }

    if (replaced_shapes > 0 || n_text_ov > 0) {
        ByteBuf out;
        out.reserve(gfx.size + 4096);
        out.append(gfx.data, hdr_end);
        for (size_t i = 0; i < n_tags; ++i) {
            const SwfTagRef &t = tags[i];
            uint16_t tag_type = t.type;
            const uint8_t *bptr = gfx.data + t.body_off;
            uint32_t blen = t.body_len;
            for (size_t r = 0; r < n_reps; ++r) {
                if (reps[r].tag_idx == i && reps[r].body.size > 0) {
                    tag_type = 83u;
                    bptr = reps[r].body.data;
                    blen = static_cast<uint32_t>(reps[r].body.size);
                    break;
                }
            }
            for (size_t k = 0; k < n_text_ov; ++k) {
                if (text_ov[k].tag_idx == i) {
                    tag_type = text_ov[k].tag_type;
                    bptr = text_ov[k].body.data;
                    blen = static_cast<uint32_t>(text_ov[k].body.size);
                    break;
                }
            }
            if (blen < 63 && tag_type != 83u) {
                out.push_u16(static_cast<uint16_t>((tag_type << 6) | blen));
            } else {
                out.push_u16(static_cast<uint16_t>((tag_type << 6) | 0x3Fu));
                out.push_u32(blen);
            }
            out.append(bptr, blen);
        }
        uint32_t new_len = static_cast<uint32_t>(out.size);
        memcpy(out.data + 4, &new_len, 4);
        gfx.swap(out);
    }

    for (size_t r = 0; r < n_reps; ++r) reps[r].body.reset();
    for (size_t k = 0; k < n_text_ov; ++k) text_ov[k].body.reset();
    free(tags);
    free(shape_map);
    free(sprite_map);

    if (g_mode == GlyphMode::Xbox) {
        replace_fixed_bytes(gfx.data, gfx.size, ">L1<", ">LB<", 4, &replaced_texts);
        replace_fixed_bytes(gfx.data, gfx.size, ">L2<", ">LT<", 4, &replaced_texts);
        replace_fixed_bytes(gfx.data, gfx.size, ">R1<", ">RB<", 4, &replaced_texts);
        replace_fixed_bytes(gfx.data, gfx.size, ">R2<", ">RT<", 4, &replaced_texts);
        replace_fixed_bytes(gfx.data, gfx.size, ">L3<", ">LS<", 4, &replaced_texts);
        replace_fixed_bytes(gfx.data, gfx.size, ">R3<", ">RS<", 4, &replaced_texts);
        replace_fixed_bytes(gfx.data, gfx.size, "Press L1 or R1 ", "Press LB or RB ", 15, &replaced_texts);
        replace_fixed_bytes(gfx.data, gfx.size, "\x02L1\x02L2\x02R2\x02R1", "\x02LB\x02LT\x02RT\x02RB", 12, &replaced_texts);
        replace_fixed_bytes(gfx.data, gfx.size, "\x02L1\x02L2", "\x02LB\x02LT", 6, &replaced_texts);
    }

    if (out_shapes) *out_shapes = replaced_shapes;
    if (out_texts) *out_texts = replaced_texts;
    return (replaced_shapes > 0 || replaced_texts > 0);
}

static bool read_archive_asset(const ArchiveTOC *toc, uint32_t orig_arch_count,
                               uint32_t arch_idx, uint32_t offset, uint32_t size,
                               ByteBuf &out) {
    if (arch_idx >= orig_arch_count || size == 0 || size > 16u * 1024u * 1024u) return false;
    char name[17] = {};
    memcpy(name, toc->archives[arch_idx].name, 16);
    char guest_path[128] = {};
    snprintf(guest_path, sizeof(guest_path), "/app0/asset_archive/%s", name);
    int64_t fd = runtime_file_open(guest_path, 0, 0);
    if (fd < 0) return false;
    out.reset();
    if (!out.reserve(size)) {
        runtime_file_close(static_cast<int>(fd));
        return false;
    }
    size_t done = 0;
    while (done < size) {
        int64_t n = runtime_file_pread(static_cast<int>(fd), out.data + done,
                                       static_cast<uint64_t>(size - done),
                                       static_cast<int64_t>(offset) + static_cast<int64_t>(done));
        if (n <= 0) {
            runtime_file_close(static_cast<int>(fd));
            out.reset();
            return false;
        }
        done += static_cast<size_t>(n);
    }
    out.size = size;
    runtime_file_close(static_cast<int>(fd));
    return true;
}

struct PendingSlot {
    TocSizeEntry *entry;
    uint32_t offset_index;
    uint32_t offset_in_varch;
    const uint8_t *raw_ptr;
    ByteBuf owned;
    uint32_t size;
};

static uint8_t ABI hook_ArchiveTocInit(ArchiveTOC *toc, const uint8_t *tad) {
    uint8_t ok = orig_ArchiveTocInit(toc, tad);
    if (!ok || !toc || !tad) return ok;

    if (!toc->spans || !toc->asset_ids || !toc->sizes || !toc->locations || !toc->archives) {
        fprintf(stderr, "[%s] Warning: ArchiveTOC missing required sections; skipping redirection.\n", kLogTag);
        return ok;
    }
    if (toc->archive_count == 0 || toc->archive_count >= kMaxArchives) {
        fprintf(stderr, "[%s] Warning: archive_count=%u leaves no slot below %u; skipping redirection.\n",
                kLogTag, toc->archive_count, kMaxArchives);
        return ok;
    }

    uint32_t loc_bytes = 0;
    if (!get_dat1_section_length(tad, kTocTagLocations, &loc_bytes) || (loc_bytes % sizeof(TocLocationEntry)) != 0) {
        fprintf(stderr, "[%s] Warning: could not validate TOC locations section size; skipping redirection.\n", kLogTag);
        return ok;
    }
    const uint32_t loc_count = loc_bytes / sizeof(TocLocationEntry);
    const uint32_t orig_arch_count = toc->archive_count;

    if (g_mode == GlyphMode::Kbm) {
        load_kbm_labels();
        printf("[%s] KBM labels: A=%s B=%s X=%s Y=%s LB=%s LT=%s RB=%s RT=%s LS=%s RS=%s ENT=%s TAB=%s L=%s R=%s\n",
               kLogTag, g_kbm.cross, g_kbm.circle, g_kbm.square, g_kbm.triangle,
               g_kbm.l1, g_kbm.l2, g_kbm.r1, g_kbm.r2, g_kbm.l3, g_kbm.r3,
               g_kbm.options, g_kbm.touchpad, g_kbm.stick_l, g_kbm.stick_r);
    }

    constexpr size_t kMaxSlots = 64;
    PendingSlot slots[kMaxSlots] = {};
    size_t n_slots = 0;
    size_t total_varch = 0;

    // 1. Collect all 21 inline-markup glyph textures (key_0..20.texture).
    const size_t tex_count = sizeof(kRcXboxGlyphAssets) / sizeof(kRcXboxGlyphAssets[0]);
    uint32_t tex_patched = 0;
    for (size_t i = 0; i < tex_count && n_slots < kMaxSlots; ++i) {
        const RcXboxGlyphAsset &asset = kRcXboxGlyphAssets[i];
        TocSizeEntry *entry = g_find_asset(toc, asset.hash, 0, 0);
        if (!entry || entry->copy_count != 1 || entry->offset_index >= loc_count) continue;
        PendingSlot &s = slots[n_slots++];
        s.entry = entry;
        s.offset_index = entry->offset_index;
        s.offset_in_varch = static_cast<uint32_t>(total_varch);
        if (g_mode == GlyphMode::Kbm) {
            uint16_t h = (asset.key < 21) ? kKeyTexHeights[asset.key] : 64;
            if (!build_kbm_texture_asset(64, h, kbm_label_for_key_tex(asset.key), asset.key == 19, s.owned)) {
                --n_slots;
                continue;
            }
            s.size = static_cast<uint32_t>(s.owned.size);
        } else {
            s.raw_ptr = asset.data;
            s.size = asset.size;
        }
        total_varch += align_up(s.size, kSlotAlign);
        ++tex_patched;
    }

    // 2. Patch Scaleform GFx UI movies purely in memory.
    const size_t gfx_count = sizeof(kGfxTargets) / sizeof(kGfxTargets[0]);
    uint32_t gfx_patched = 0;
    uint32_t total_shapes = 0;
    uint32_t total_texts = 0;
    for (size_t i = 0; i < gfx_count && n_slots < kMaxSlots; ++i) {
        const GfxTarget &gt = kGfxTargets[i];
        TocSizeEntry *entry = g_find_asset(toc, gt.hash, 0, 0);
        if (!entry || entry->copy_count != 1 || entry->offset_index >= loc_count) continue;
        const TocLocationEntry loc = toc->locations[entry->offset_index];
        ByteBuf data;
        if (!read_archive_asset(toc, orig_arch_count, loc.archive_index, loc.byte_offset, entry->size, data)) {
            fprintf(stderr, "[%s] Warning: failed to read %s for in-memory patching.\n", kLogTag, gt.debug_name);
            continue;
        }
        uint32_t ns = 0, nt = 0;
        if (!patch_gfx_in_memory(data, &ns, &nt)) {
            data.reset();
            continue;
        }
        PendingSlot &s = slots[n_slots++];
        s.entry = entry;
        s.offset_index = entry->offset_index;
        s.offset_in_varch = static_cast<uint32_t>(total_varch);
        s.size = static_cast<uint32_t>(data.size);
        s.owned = data;
        total_varch += align_up(s.size, kSlotAlign);
        ++gfx_patched;
        total_shapes += ns;
        total_texts += nt;
    }

    if (n_slots == 0 || total_varch == 0) return ok;

    std::lock_guard<std::mutex> lock(g_glyph_mutex);
    uint8_t *buf = static_cast<uint8_t *>(calloc(1, total_varch));
    if (!buf) {
        fprintf(stderr, "[%s] Error: failed to allocate %zu bytes for virtual archive.\n", kLogTag, total_varch);
        for (size_t i = 0; i < n_slots; ++i) slots[i].owned.reset();
        return ok;
    }
    for (size_t i = 0; i < n_slots; ++i) {
        const PendingSlot &s = slots[i];
        const uint8_t *src = s.raw_ptr ? s.raw_ptr : s.owned.data;
        memcpy(buf + s.offset_in_varch, src, s.size);
    }
    for (size_t i = 0; i < n_slots; ++i) slots[i].owned.reset();

    free(g_virtual_archive);
    g_virtual_archive = buf;
    g_virtual_archive_size = total_varch;

    if (runtime_file_register_virtual(kVirtualArchiveName, g_virtual_archive, g_virtual_archive_size) != 0) {
        fprintf(stderr, "[%s] Error: failed to register virtual file '%s'.\n", kLogTag, kVirtualArchiveName);
        return ok;
    }

    memcpy(g_expanded_archives, toc->archives, orig_arch_count * sizeof(TocArchiveEntry));
    TocArchiveEntry *varch = &g_expanded_archives[orig_arch_count];
    memset(varch, 0, sizeof(*varch));
    varch->meta = UINT64_C(0x0000999900000000);
    snprintf(varch->name, sizeof(varch->name), "%s", kVirtualArchiveName);
    toc->archives = g_expanded_archives;
    toc->archive_count = orig_arch_count + 1;

    for (size_t i = 0; i < n_slots; ++i) {
        slots[i].entry->size = slots[i].size;
        toc->locations[slots[i].offset_index].archive_index = orig_arch_count;
        toc->locations[slots[i].offset_index].byte_offset = slots[i].offset_in_varch;
    }

    printf("[%s] Mounted virtual archive '%s' (%s) as slot %u (%zu bytes): %u/%zu textures, %u/%zu GFx (%u shapes, %u labels).\n",
           kLogTag, kVirtualArchiveName,
           (g_mode == GlyphMode::Kbm) ? "kbm" : "xbox",
           orig_arch_count, g_virtual_archive_size,
           tex_patched, tex_count, gfx_patched, gfx_count, total_shapes, total_texts);
    fflush(stdout);
    return ok;
}

static GlyphMode parse_glyph_mode() {
    const char *env = getenv("RC_GLYPHS");
    if (!env || !*env) return GlyphMode::Off;
    if (str_ieq(env, "xbox") || str_ieq(env, "xb") || strcmp(env, "1") == 0) {
        return GlyphMode::Xbox;
    }
    if (str_ieq(env, "kbm") || str_ieq(env, "kb") || str_ieq(env, "keyboard") || str_ieq(env, "pc")) {
        return GlyphMode::Kbm;
    }
    if (str_ieq(env, "ps") || str_ieq(env, "ps4") || str_ieq(env, "off") || strcmp(env, "0") == 0) {
        return GlyphMode::Off;
    }
    fprintf(stderr, "[%s] Unknown RC_GLYPHS='%s' (expected: ps4, xbox, kbm); keeping original PS4 glyphs.\n",
            kLogTag, env);
    return GlyphMode::Off;
}

} // namespace

extern "C" void runtime_host_glyphs_install(unsigned char *image, size_t size,
                                            const RcRuntimeSegment *segments, uint64_t ns,
                                            void *tramp_buf, size_t tramp_cap) {
    g_mode = parse_glyph_mode();
    if (g_mode == GlyphMode::Off) {
        return;
    }

    uint64_t toc_init_off = 0;
    uint64_t find_asset_off = 0;
    if (!rc::hook::FindUniquePattern(kLogTag, "ArchiveTOC::Init", image, size, segments, ns,
                                     kAob_ArchiveTocInit, &toc_init_off, true) ||
        !rc::hook::FindUniquePattern(kLogTag, "ArchiveTOC::FindAsset", image, size, segments, ns,
                                     kAob_ArchiveTocFindAsset, &find_asset_off, true)) {
        fprintf(stderr, "[%s] Failed to locate ArchiveTOC functions; host glyphs disabled.\n", kLogTag);
        return;
    }

    g_find_asset = reinterpret_cast<ArchiveTocFindAsset_Fn>(image + find_asset_off);

    rc::hook::HookTransaction tx(kLogTag, image, size, tramp_buf, tramp_cap);
    tx.Add("ArchiveTOC::Init", toc_init_off, kExpected_ArchiveTocInit,
           sizeof(kExpected_ArchiveTocInit),
           reinterpret_cast<void *>(&hook_ArchiveTocInit),
           reinterpret_cast<void **>(&orig_ArchiveTocInit));
    if (!tx.Commit()) {
        fprintf(stderr, "[%s] Hook transaction failed; host glyphs disabled.\n", kLogTag);
        return;
    }

    printf("[%s] RC_GLYPHS=%s: installed in-memory TOC redirection hook (Init=0x%llx, Find=0x%llx).\n",
           kLogTag,
           (g_mode == GlyphMode::Kbm) ? "kbm" : "xbox",
           static_cast<unsigned long long>(toc_init_off),
           static_cast<unsigned long long>(find_asset_off));
    fflush(stdout);
}
