// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <imgui.h>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace rc::ui {

namespace detail {

inline uint16_t ReadBE16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

inline uint32_t ReadBE32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

// Verifies that font data at index 0 is a valid TrueType or CFF1 SFNT (explicitly rejecting
// CFF2 variable fonts that trigger IM_ASSERT_USER_ERROR inside ImGui's stb_truetype loader).
inline bool IsSupportedSfntFontData(const uint8_t* data, size_t size) {
    if (!data || size < 16) return false;

    uint32_t offset = 0;
    const uint32_t top_tag = ReadBE32(data);
    if (top_tag == 0x74746366u) { // 'ttcf'
        const uint32_t num_fonts = ReadBE32(data + 8);
        if (num_fonts == 0 || size < 16) return false;
        offset = ReadBE32(data + 12);
    }

    if (offset > size || size - offset < 12) return false;
    const uint32_t sfnt_ver = ReadBE32(data + offset);
    if (sfnt_ver != 0x00010000u && sfnt_ver != 0x74727565u && sfnt_ver != 0x4F54544Fu) {
        return false; // Not 1.0 / 'true' / 'OTTO'
    }

    const uint16_t num_tables = ReadBE16(data + offset + 4);
    if (num_tables == 0 || offset + 12 + static_cast<size_t>(num_tables) * 16 > size) {
        return false;
    }

    bool has_cmap = false, has_head = false, has_hhea = false, has_hmtx = false;
    bool has_glyf = false, has_loca = false, has_cff = false;
    for (uint16_t i = 0; i < num_tables; ++i) {
        const uint8_t* rec = data + offset + 12 + static_cast<size_t>(i) * 16;
        const uint32_t tag = ReadBE32(rec);
        const uint32_t tbl_off = ReadBE32(rec + 8);
        const uint32_t tbl_len = ReadBE32(rec + 12);
        if (tbl_off > size || tbl_len > size - tbl_off) continue;

        if (tag == 0x636D6170u) has_cmap = true;      // 'cmap'
        else if (tag == 0x68656164u) has_head = true; // 'head'
        else if (tag == 0x68686561u) has_hhea = true; // 'hhea'
        else if (tag == 0x686D7478u) has_hmtx = true; // 'hmtx'
        else if (tag == 0x676C7966u) has_glyf = true; // 'glyf'
        else if (tag == 0x6C6F6361u) has_loca = true; // 'loca'
        else if (tag == 0x43464620u) has_cff = true;  // 'CFF '
    }

    if (!has_cmap || !has_head || !has_hhea || !has_hmtx) return false;
    return (has_glyf && has_loca) || (!has_glyf && has_cff);
}

struct CachedFontBuffer {
    std::vector<uint8_t> bytes;
};

inline bool TryLoadFontBuffer(const std::filesystem::path& path, std::vector<CachedFontBuffer>& out) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || std::filesystem::is_directory(path, ec)) {
        return false;
    }
    const uintmax_t fsize = std::filesystem::file_size(path, ec);
    if (ec || fsize < 64 || fsize > 64ull * 1024 * 1024) {
        return false;
    }

    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) return false;

    std::vector<uint8_t> buf(static_cast<size_t>(fsize));
    if (!ifs.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()))) {
        return false;
    }
    if (!IsSupportedSfntFontData(buf.data(), buf.size())) {
        return false;
    }

    out.push_back(CachedFontBuffer{std::move(buf)});
    return true;
}

inline const std::vector<CachedFontBuffer>& GetSystemFallbackFontBuffers() {
    static std::mutex s_mutex;
    static bool s_initialized = false;
    static std::vector<CachedFontBuffer> s_buffers;

    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_initialized) {
        return s_buffers;
    }
    s_initialized = true;

    auto try_first_group = [](const std::vector<std::filesystem::path>& candidates) {
        for (const auto& p : candidates) {
            if (TryLoadFontBuffer(p, s_buffers)) {
                return true;
            }
        }
        return false;
    };

#if defined(_WIN32)
    std::filesystem::path fonts_dir = "C:\\Windows\\Fonts";
    wchar_t win_dir_w[MAX_PATH] = {0};
    UINT win_len = GetWindowsDirectoryW(win_dir_w, MAX_PATH);
    if (win_len > 0 && win_len < MAX_PATH) {
        int utf8_len = WideCharToMultiByte(CP_UTF8, 0, win_dir_w, static_cast<int>(win_len), nullptr, 0, nullptr, nullptr);
        if (utf8_len > 0) {
            std::string win_dir_u8(static_cast<size_t>(utf8_len), '\0');
            WideCharToMultiByte(CP_UTF8, 0, win_dir_w, static_cast<int>(win_len), win_dir_u8.data(), utf8_len, nullptr, nullptr);
            fonts_dir = std::filesystem::path(win_dir_u8) / "Fonts";
        }
    }

    // Simplified Chinese (+ broad CJK)
    try_first_group({fonts_dir / "msyh.ttc", fonts_dir / "simhei.ttf", fonts_dir / "simsun.ttc"});
    // Traditional Chinese
    try_first_group({fonts_dir / "msjh.ttc", fonts_dir / "mingliu.ttc"});
    // Japanese
    try_first_group({fonts_dir / "YuGothM.ttc", fonts_dir / "YuGothR.ttc", fonts_dir / "meiryo.ttc", fonts_dir / "msgothic.ttc"});
    // Korean
    try_first_group({fonts_dir / "malgun.ttf", fonts_dir / "gulim.ttc"});
    // Latin-Ext / Arabic / Symbols
    try_first_group({fonts_dir / "segoeui.ttf", fonts_dir / "tahoma.ttf"});
#else
    // Broad CJK fallback (DroidSansFallbackFull covers JP/KR/TC/SC; NotoSansCJK-Regular if non-VF CFF1)
    if (!try_first_group({
            "/usr/share/fonts/google-droid-sans-fonts/DroidSansFallbackFull.ttf",
            "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
            "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
            "/usr/share/fonts/TTF/NotoSansCJK-Regular.ttc",
            "/usr/share/fonts/wenquanyi/wqy-microhei/wqy-microhei.ttc",
            "/usr/share/fonts/wenquanyi/wqy-zenhei/wqy-zenhei.ttc",
            "/usr/share/fonts/adobe-source-han-sans/SourceHanSans-Regular.otf",
        })) {
        try_first_group({
            "/usr/share/fonts/google-droid-sans-fonts/DroidSansJapanese.ttf",
            "/usr/share/fonts/truetype/noto/NotoSansJP-Regular.ttf",
        });
    }
    // Dedicated Korean Hangul fallback (DroidSansFallbackFull lacks complete Hangul syllables)
    try_first_group({
        "/usr/share/fonts/truetype/nanum/NanumGothic.ttf",
        "/usr/share/fonts/nanum/NanumGothic.ttf",
        "/usr/share/fonts/TTF/NanumGothic.ttf",
        "/usr/share/fonts/truetype/unfonts-core/UnDotum.ttf",
        "/usr/share/fonts/unfonts-core/UnDotum.ttf",
        "/usr/share/fonts/baekmuk-ttf/gulim.ttf",
        "/usr/share/fonts/truetype/noto/NotoSansKR-Regular.ttf",
        "/usr/share/fonts/noto-cjk/NotoSansCJKkr-Regular.otf",
    });
    // Arabic / extra script fallback
    try_first_group({
        "/usr/share/fonts/google-droid-sans-fonts/DroidKufi-Regular.ttf",
        "/usr/share/fonts/truetype/noto/NotoNaskhArabic-Regular.ttf",
    });
#endif

    return s_buffers;
}

} // namespace detail

inline void MergeSystemFallbackFonts(ImGuiIO& io, float size_pixels, bool pixel_snap_h = false) {
    const auto& bufs = detail::GetSystemFallbackFontBuffers();
    for (const auto& entry : bufs) {
        ImFontConfig cfg;
        cfg.MergeMode = true;
        cfg.FontDataOwnedByAtlas = false;
        cfg.PixelSnapH = pixel_snap_h;
        cfg.OversampleH = 1;
        cfg.OversampleV = 1;
        io.Fonts->AddFontFromMemoryTTF(
            const_cast<uint8_t*>(entry.bytes.data()),
            static_cast<int>(entry.bytes.size()),
            size_pixels,
            &cfg,
            nullptr);
    }
}

} // namespace rc::ui
