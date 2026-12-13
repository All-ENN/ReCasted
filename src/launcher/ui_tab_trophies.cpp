#include "ui.h"
#include "ui_theme.h"
#include "ui_widgets.h"
#include <cfloat>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace rc {

static std::string FormatTrophyTimestamp(int64_t ts) {
    if (ts <= 0) return "";
    std::time_t t = static_cast<std::time_t>(ts);
    std::tm tm_buf{};
#if defined(_WIN32)
    localtime_s(&tm_buf, &t);
#else
    localtime_r(&t, &tm_buf);
#endif
    char buf[64];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", &tm_buf);
    return std::string(buf);
}

static ImU32 GetTrophyGradeColor(char grade) {
    switch (grade) {
        case 'P': return IM_COL32(108, 226, 255, 255); // Platinum #6ce2ff
        case 'G': return IM_COL32(255, 215, 0, 255);   // Gold #ffd700
        case 'S': return IM_COL32(192, 192, 192, 255); // Silver #c0c0c0
        case 'B': return IM_COL32(205, 127, 50, 255);  // Bronze #cd7f32
        default:  return IM_COL32(180, 180, 180, 255);
    }
}

static const char* GetTrophyGradeName(char grade) {
    switch (grade) {
        case 'P': return "PLATINUM";
        case 'G': return "GOLD";
        case 'S': return "SILVER";
        case 'B': return "BRONZE";
        default:  return "TROPHY";
    }
}

std::filesystem::path LauncherUI::GetTrophiesLogPath() const {
    std::error_code ec;

    // 1. Direct trophies folder in app directory (where trophies/icons lives)
    std::filesystem::path p_app_trophies = app_dir_ / "trophies" / "trophies.log";
    if (std::filesystem::exists(p_app_trophies, ec)) {
        return p_app_trophies;
    }

    // 2. Relative trophies folder in working directory
    std::filesystem::path p_cwd_trophies = "trophies/trophies.log";
    if (std::filesystem::exists(p_cwd_trophies, ec)) {
        return p_cwd_trophies;
    }

    // 3. Custom user_dir trophies folder
    if (!config_.user_dir.empty()) {
        std::filesystem::path p(config_.user_dir);
        if (p.is_relative()) p = app_dir_ / p;
        if (std::filesystem::exists(p / "trophies" / "trophies.log", ec)) {
            return p / "trophies" / "trophies.log";
        }
        if (std::filesystem::exists(p / "trophies.log", ec)) {
            return p / "trophies.log";
        }
    }

    // 4. Game directory trophies folder
    std::filesystem::path game_p(config_.game_path);
    if (!game_p.empty()) {
        if (game_p.is_relative()) game_p = app_dir_ / game_p;
        std::filesystem::path p_game_trophies = game_p / "trophies" / "trophies.log";
        if (std::filesystem::exists(p_game_trophies, ec)) {
            return p_game_trophies;
        }
        std::filesystem::path p_sibling = game_p.parent_path() / "trophies" / "trophies.log";
        if (std::filesystem::exists(p_sibling, ec)) {
            return p_sibling;
        }
    }

    // 5. Legacy fallbacks in user/
    std::filesystem::path p_app_user = app_dir_ / "user" / "trophies.log";
    if (std::filesystem::exists(p_app_user, ec)) {
        return p_app_user;
    }

    // Default: write and read from trophies/trophies.log
    return p_app_trophies;
}

void LauncherUI::RefreshTrophies() {
    for (auto& st : trophy_states_) {
        st.unlocked = false;
        st.timestamp = 0;
    }

    auto parse_log_file = [this](const std::filesystem::path& p) {
        std::error_code ec;
        if (!std::filesystem::exists(p, ec)) return;
        std::ifstream file(p);
        if (!file.is_open()) return;
        std::string line;
        while (std::getline(file, line)) {
            if (line.empty()) continue;
            std::istringstream iss(line);
            int id = -1;
            int64_t ts = 0;
            if (iss >> id) {
                iss >> ts;
                if (id >= 0 && id < rc::trophy::TOTAL_TROPHIES) {
                    trophy_states_[id].unlocked = true;
                    if (trophy_states_[id].timestamp == 0 || (ts > 0 && ts < trophy_states_[id].timestamp)) {
                        trophy_states_[id].timestamp = ts;
                    }
                }
            }
        }
    };

    std::filesystem::path primary_log = GetTrophiesLogPath();
    parse_log_file(primary_log);

    // Also check and merge legacy locations
    std::vector<std::filesystem::path> extra_candidates = {
        app_dir_ / "user" / "trophies.log",
        app_dir_ / "trophies.log",
        std::filesystem::path("trophies/trophies.log"),
        app_dir_ / "trophies" / "trophies.log"
    };
    if (!config_.user_dir.empty()) {
        std::filesystem::path u(config_.user_dir);
        if (u.is_relative()) u = app_dir_ / u;
        extra_candidates.push_back(u / "trophies.log");
        extra_candidates.push_back(u / "trophies" / "trophies.log");
    }
    for (const auto& cp : extra_candidates) {
        if (cp != primary_log) {
            parse_log_file(cp);
        }
    }

    bool unlocked_arr[rc::trophy::TOTAL_TROPHIES];
    for (int i = 0; i < rc::trophy::TOTAL_TROPHIES; ++i) {
        unlocked_arr[i] = trophy_states_[i].unlocked;
    }

    if (rc::trophy::IsPlatinumDue(unlocked_arr)) {
        trophy_states_[rc::trophy::PLATINUM_ID].unlocked = true;
        if (trophy_states_[rc::trophy::PLATINUM_ID].timestamp == 0) {
            int64_t max_ts = 0;
            for (int i = 1; i < rc::trophy::TOTAL_TROPHIES; ++i) {
                if (trophy_states_[i].timestamp > max_ts) {
                    max_ts = trophy_states_[i].timestamp;
                }
            }
            trophy_states_[rc::trophy::PLATINUM_ID].timestamp = max_ts;
        }
    }

    unlocked_count_ = 0;
    count_p_ = 0;
    count_g_ = 0;
    count_s_ = 0;
    count_b_ = 0;

    for (int i = 0; i < rc::trophy::TOTAL_TROPHIES; ++i) {
        if (trophy_states_[i].unlocked) {
            unlocked_count_++;
            const auto* def = rc::trophy::GetTrophy(config_.language, i);
            char g = def ? def->grade : 'B';
            if (g == 'P') count_p_++;
            else if (g == 'G') count_g_++;
            else if (g == 'S') count_s_++;
            else if (g == 'B') count_b_++;
        }
    }
}

void LauncherUI::CheckTrophiesRefresh(bool force) {
    auto now = std::chrono::steady_clock::now();
    if (!force) {
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_trophy_refresh_).count() < 1000) {
            return;
        }
    }
    last_trophy_refresh_ = now;
    RefreshTrophies();
}

void LauncherUI::ResetTrophyProgress() {
    std::vector<std::filesystem::path> targets = {
        GetTrophiesLogPath(),
        app_dir_ / "trophies" / "trophies.log",
        std::filesystem::path("trophies/trophies.log"),
        app_dir_ / "user" / "trophies.log",
        app_dir_ / "trophies.log"
    };
    if (!config_.user_dir.empty()) {
        std::filesystem::path u(config_.user_dir);
        if (u.is_relative()) u = app_dir_ / u;
        targets.push_back(u / "trophies" / "trophies.log");
        targets.push_back(u / "trophies.log");
    }
    std::filesystem::path game_p(config_.game_path);
    if (!game_p.empty()) {
        if (game_p.is_relative()) game_p = app_dir_ / game_p;
        targets.push_back(game_p / "trophies" / "trophies.log");
        targets.push_back(game_p.parent_path() / "trophies" / "trophies.log");
    }

    std::error_code ec;
    for (const auto& p : targets) {
        if (std::filesystem::exists(p, ec)) {
            std::filesystem::remove(p, ec);
        }
    }

    RefreshTrophies();

    std::string t = GetCurrentTimeString();
    process_manager_.AppendLog("[" + t + "] [Trophies] All unlocked trophy progress has been deleted.");
}

void LauncherUI::RenderTrophiesTab() {
    CheckTrophiesRefresh(false);
    static bool s_open_reset_modal = false;

    // Top Overview Panel
    rc::ui::BeginSectionPanel("TrophiesOverviewPanel", "TROPHIES & ACHIEVEMENTS", nullptr);

    int unlocked = unlocked_count_;
    int total = rc::trophy::TOTAL_TROPHIES;
    float pct = (total > 0) ? static_cast<float>(unlocked) / static_cast<float>(total) : 0.0f;
    int pct_int = static_cast<int>(pct * 100.0f + 0.5f);

    // Progress text & bar
    if (LauncherFonts::Regular) ImGui::PushFont(LauncherFonts::Regular);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextPrimary());
    ImGui::Text("Unlocked: %d / %d (%d%%)", unlocked, total, pct_int);
    ImGui::PopStyleColor();
    if (LauncherFonts::Regular) ImGui::PopFont();

    ImGui::Dummy(ImVec2(0, 4.0f * scale_));

    ImGui::PushStyleColor(ImGuiCol_PlotHistogram, UITheme::ColorCyan());
    ImGui::PushStyleColor(ImGuiCol_FrameBg, UITheme::BgInput());
    ImGui::ProgressBar(pct, ImVec2(-1.0f, 10.0f * scale_), "");
    ImGui::PopStyleColor(2);

    ImGui::Dummy(ImVec2(0, 8.0f * scale_));

    auto DrawCustomButton = [](const char* id, const char* label, ImVec2 pos, ImVec2 size,
                               ImU32 bg_col, ImU32 bg_hover, ImU32 border_col, ImU32 text_col,
                               ImFont* font, const char* tooltip) -> bool {
        ImGui::SetCursorScreenPos(pos);
        ImGui::InvisibleButton(id, size);
        bool clicked = ImGui::IsItemClicked();
        bool hovered = ImGui::IsItemHovered();

        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), hovered ? bg_hover : bg_col);
        dl->AddRect(pos, ImVec2(pos.x + size.x, pos.y + size.y), border_col);

        if (font) ImGui::PushFont(font);
        ImVec2 txt_sz = ImGui::CalcTextSize(label);
        ImVec2 txt_pos(
            pos.x + (size.x - txt_sz.x) * 0.5f,
            pos.y + (size.y - txt_sz.y) * 0.5f
        );
        dl->AddText(txt_pos, text_col, label);
        if (font) ImGui::PopFont();

        if (hovered && tooltip && *tooltip) {
            ImGui::SetTooltip("%s", tooltip);
        }
        return clicked;
    };

    auto DrawBadgeCounter = [this](const char* grade_name, int count, int grade_total, ImU32 col, ImU32 bg_col) {
        char txt[64];
        std::snprintf(txt, sizeof(txt), "%s %d/%d", grade_name, count, grade_total);
        rc::ui::DrawBadge(txt, bg_col, col, col);
        (void)scale_;
    };

    DrawBadgeCounter("Platinum", count_p_, 1, IM_COL32(108, 226, 255, 255), IM_COL32(18, 38, 48, 255));
    ImGui::SameLine(0, 8.0f * scale_);
    DrawBadgeCounter("Gold", count_g_, 2, IM_COL32(255, 215, 0, 255), IM_COL32(48, 40, 12, 255));
    ImGui::SameLine(0, 8.0f * scale_);
    DrawBadgeCounter("Silver", count_s_, 14, IM_COL32(192, 192, 192, 255), IM_COL32(36, 36, 36, 255));
    ImGui::SameLine(0, 8.0f * scale_);
    DrawBadgeCounter("Bronze", count_b_, 30, IM_COL32(205, 127, 50, 255), IM_COL32(42, 28, 16, 255));

    // Reset Progress Button (right-aligned in badge row)
    float reset_btn_w = 116.0f * scale_;
    float reset_btn_h = 24.0f * scale_;
    float avail_w = ImGui::GetContentRegionAvail().x;
    if (avail_w > reset_btn_w + 10.0f * scale_) {
        ImGui::SameLine(ImGui::GetCursorPosX() + avail_w - reset_btn_w);
    } else {
        ImGui::SameLine(0, 16.0f * scale_);
    }
    ImVec2 reset_pos = ImGui::GetCursorScreenPos();
    if (DrawCustomButton("##ResetTrophiesBtn", "Reset Progress", reset_pos, ImVec2(reset_btn_w, reset_btn_h),
                         IM_COL32(45, 22, 22, 255), IM_COL32(75, 28, 28, 255),
                         IM_COL32(140, 50, 50, 255), IM_COL32(255, 120, 120, 255),
                         LauncherFonts::Small, "Erase all unlocked trophy progress and reset to zero")) {
        s_open_reset_modal = true;
    }

    ImGui::Dummy(ImVec2(0, 10.0f * scale_));

    // Filter Buttons
    auto DrawFilterBtn = [this](const char* label, TrophyFilter filter_val, float btn_w) {
        bool is_sel = (trophy_filter_ == filter_val);
        float btn_h = 28.0f * scale_;
        ImVec2 p = ImGui::GetCursorScreenPos();

        ImGui::InvisibleButton(label, ImVec2(btn_w, btn_h));
        bool hovered = ImGui::IsItemHovered();
        if (ImGui::IsItemClicked()) {
            trophy_filter_ = filter_val;
        }

        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImU32 bg_col = is_sel ? IM_COL32(0, 210, 255, 255) : (hovered ? IM_COL32(51, 51, 51, 255) : IM_COL32(33, 33, 33, 255));
        ImU32 border_col = is_sel ? IM_COL32(0, 210, 255, 255) : (hovered ? IM_COL32(78, 78, 78, 255) : IM_COL32(56, 56, 56, 255));
        ImU32 text_col = is_sel ? IM_COL32(0, 0, 0, 255) : (hovered ? IM_COL32(255, 255, 255, 255) : IM_COL32(208, 208, 208, 255));

        dl->AddRectFilled(p, ImVec2(p.x + btn_w, p.y + btn_h), bg_col);
        dl->AddRect(p, ImVec2(p.x + btn_w, p.y + btn_h), border_col);

        if (LauncherFonts::Regular) ImGui::PushFont(LauncherFonts::Regular);
        ImVec2 txt_sz = ImGui::CalcTextSize(label);
        ImVec2 txt_pos(
            p.x + (btn_w - txt_sz.x) * 0.5f,
            p.y + (btn_h - txt_sz.y) * 0.5f
        );
        dl->AddText(txt_pos, text_col, label);
        if (LauncherFonts::Regular) ImGui::PopFont();
    };

    float row_y = ImGui::GetCursorPosY();

    DrawFilterBtn("All", TrophyFilter::All, 72.0f * scale_);
    ImGui::SameLine(0, 6.0f * scale_);
    DrawFilterBtn("Unlocked", TrophyFilter::Unlocked, 100.0f * scale_);
    ImGui::SameLine(0, 6.0f * scale_);
    DrawFilterBtn("Locked", TrophyFilter::Locked, 86.0f * scale_);

    // Search filter input
    ImGui::SameLine(0, 18.0f * scale_);
    ImGui::SetCursorPosY(row_y + 1.0f * scale_);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, UITheme::BgInput());
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, UITheme::BgInputHover());
    ImGui::PushStyleColor(ImGuiCol_Border, UITheme::BorderDim());
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f * scale_, 4.0f * scale_));
    ImGui::SetNextItemWidth(220.0f * scale_);
    ImGui::InputTextWithHint("##TrophySearch", "Search trophy name...", trophy_search_buf_, sizeof(trophy_search_buf_));
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(3);

    // Show Hidden Checkbox
    ImGui::SameLine(0, 18.0f * scale_);
    ImGui::SetCursorPosY(row_y + 4.0f * scale_);
    ImGui::PushStyleColor(ImGuiCol_CheckMark, UITheme::ColorCyan());
    ImGui::Checkbox("Show Hidden Trophies", &show_hidden_trophies_);
    ImGui::PopStyleColor();

    rc::ui::EndSectionPanel();

    ImGui::Dummy(ImVec2(0, 4.0f * scale_));

    // Scrollable Trophy List
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 8.0f * scale_));
    ImGui::BeginChild("TrophyListScroll", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None, ImGuiWindowFlags_None);

    const float small_font_sz = 14.5f * scale_;
    const float reg_font_sz = 18.0f * scale_;
    int visible_count = 0;

    for (int i = 0; i < rc::trophy::TOTAL_TROPHIES; ++i) {
        const rc::trophy::TrophyDef* def = rc::trophy::GetTrophy(config_.language, i);
        if (!def) continue;

        bool is_unlocked = trophy_states_[i].unlocked;
        int64_t unlock_ts = trophy_states_[i].timestamp;

        // Filter: All / Unlocked / Locked
        if (trophy_filter_ == TrophyFilter::Unlocked && !is_unlocked) continue;
        if (trophy_filter_ == TrophyFilter::Locked && is_unlocked) continue;

        // Title & Description resolution
        std::string title;
        std::string desc;
        if (is_unlocked || !def->hidden || show_hidden_trophies_) {
            title = def->name;
            desc = def->desc;
        } else {
            title = "Hidden Trophy";
            desc = "This is a secret trophy. Keep playing to uncover it.";
        }

        // Search text filter
        if (trophy_search_buf_[0] != '\0') {
            if (!CaseInsensitiveFind(title, trophy_search_buf_)) {
                continue;
            }
        }

        visible_count++;

        ImGui::PushID(i);

        float card_w = ImGui::GetContentRegionAvail().x;
        ImVec2 p = ImGui::GetCursorScreenPos();

        float pad_x = 14.0f * scale_;
        float badge_w = 78.0f * scale_;
        float badge_h = 22.0f * scale_;
        float text_offset_x = pad_x + badge_w + 14.0f * scale_;
        float right_pad = 16.0f * scale_;

        std::string status_str = is_unlocked ? "[UNLOCKED]" : "[LOCKED]";
        std::string time_str = is_unlocked ? FormatTrophyTimestamp(unlock_ts) : "";

        float wrap_w = card_w - text_offset_x - right_pad;
        if (wrap_w < 100.0f * scale_) wrap_w = 100.0f * scale_;

        float card_h = 76.0f * scale_;
        if (LauncherFonts::Small) {
            ImVec2 desc_sz = LauncherFonts::Small->CalcTextSizeA(small_font_sz, FLT_MAX, wrap_w, desc.c_str());
            float needed_h = 40.0f * scale_ + desc_sz.y + 12.0f * scale_;
            if (needed_h > card_h) card_h = needed_h;
        }

        ImGui::InvisibleButton("CardBtn", ImVec2(card_w, card_h));
        bool is_hovered = ImGui::IsItemHovered();

        ImDrawList* dl = ImGui::GetWindowDrawList();

        ImU32 bg_col;
        ImU32 border_col;
        if (is_unlocked) {
            bg_col = is_hovered ? IM_COL32(36, 42, 40, 255) : IM_COL32(30, 35, 33, 255);
            border_col = is_hovered ? IM_COL32(75, 130, 95, 255) : IM_COL32(48, 68, 56, 255);
            if (def->grade == 'P') {
                border_col = is_hovered ? IM_COL32(108, 226, 255, 255) : IM_COL32(50, 110, 135, 255);
            }
        } else {
            bg_col = is_hovered ? IM_COL32(35, 35, 35, 255) : IM_COL32(28, 28, 28, 255);
            border_col = is_hovered ? IM_COL32(68, 68, 68, 255) : IM_COL32(46, 46, 46, 255);
        }

        dl->AddRectFilled(p, ImVec2(p.x + card_w, p.y + card_h), bg_col);
        dl->AddRect(p, ImVec2(p.x + card_w, p.y + card_h), border_col);

        // Grade Badge
        const char* grade_name = GetTrophyGradeName(def->grade);
        ImU32 grade_col = GetTrophyGradeColor(def->grade);
        ImU32 badge_bg = IM_COL32(24, 24, 24, 255);
        if (def->grade == 'P') badge_bg = IM_COL32(18, 38, 48, 255);
        else if (def->grade == 'G') badge_bg = IM_COL32(48, 40, 12, 255);
        else if (def->grade == 'S') badge_bg = IM_COL32(36, 36, 36, 255);
        else if (def->grade == 'B') badge_bg = IM_COL32(42, 28, 16, 255);

        ImVec2 badge_p(p.x + pad_x, p.y + 11.0f * scale_);
        dl->AddRectFilled(badge_p, ImVec2(badge_p.x + badge_w, badge_p.y + badge_h), badge_bg);
        dl->AddRect(badge_p, ImVec2(badge_p.x + badge_w, badge_p.y + badge_h), grade_col);

        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImVec2 badge_txt_sz = ImGui::CalcTextSize(grade_name);
        dl->AddText(ImVec2(badge_p.x + (badge_w - badge_txt_sz.x) * 0.5f,
                           badge_p.y + (badge_h - badge_txt_sz.y) * 0.5f),
                    grade_col, grade_name);
        if (LauncherFonts::Small) ImGui::PopFont();

        // Right status block (calculate position first so title does not collide)
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImVec2 status_sz = ImGui::CalcTextSize(status_str.c_str());
        ImVec2 time_sz = time_str.empty() ? ImVec2(0, 0) : ImGui::CalcTextSize(time_str.c_str());
        float total_st_w = status_sz.x + (time_str.empty() ? 0.0f : (time_sz.x + 8.0f * scale_));

        float st_x = p.x + card_w - right_pad - total_st_w;
        float st_y = p.y + 13.0f * scale_;

        if (is_unlocked) {
            dl->AddText(ImVec2(st_x, st_y), IM_COL32(63, 185, 80, 255), status_str.c_str());
            if (!time_str.empty()) {
                dl->AddText(ImVec2(st_x + status_sz.x + 8.0f * scale_, st_y), IM_COL32(140, 140, 140, 255), time_str.c_str());
            }
        } else {
            dl->AddText(ImVec2(st_x, st_y), IM_COL32(140, 140, 140, 255), status_str.c_str());
        }
        if (LauncherFonts::Small) ImGui::PopFont();

        // Trophy Title
        ImU32 title_col;
        if (is_unlocked) {
            title_col = IM_COL32(255, 255, 255, 255);
        } else {
            title_col = (def->hidden && !show_hidden_trophies_) ? IM_COL32(140, 140, 140, 255) : IM_COL32(208, 208, 208, 255);
        }

        float max_title_w = st_x - (p.x + text_offset_x) - 10.0f * scale_;
        if (max_title_w < 50.0f * scale_) max_title_w = 50.0f * scale_;

        if (LauncherFonts::Regular) {
            dl->AddText(LauncherFonts::Regular, reg_font_sz,
                        ImVec2(p.x + text_offset_x, p.y + 12.0f * scale_),
                        title_col, title.c_str(), nullptr, max_title_w);
        } else {
            dl->AddText(ImVec2(p.x + text_offset_x, p.y + 12.0f * scale_), title_col, title.c_str());
        }

        // Description
        ImU32 desc_col = is_unlocked ? IM_COL32(200, 200, 200, 255) : IM_COL32(140, 140, 140, 255);
        if (LauncherFonts::Small) {
            dl->AddText(LauncherFonts::Small, small_font_sz,
                        ImVec2(p.x + text_offset_x, p.y + 38.0f * scale_),
                        desc_col, desc.c_str(), nullptr, wrap_w);
        } else {
            dl->AddText(ImVec2(p.x + text_offset_x, p.y + 38.0f * scale_), desc_col, desc.c_str());
        }

        ImGui::PopID();
    }

    if (visible_count == 0) {
        ImGui::Dummy(ImVec2(0, 20.0f * scale_));
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
        ImGui::TextUnformatted("No trophies match the current filter or search criteria.");
        ImGui::PopStyleColor();
    }

    ImGui::EndChild();
    ImGui::PopStyleVar();

    // -------------------------------------------------------------------------
    // POPUP MODAL: Confirmation for Reset Trophy Progress
    // -------------------------------------------------------------------------
    if (s_open_reset_modal) {
        ImGui::OpenPopup("Reset Trophy Progress?");
        s_open_reset_modal = false;
    }

    ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));

    ImGui::PushStyleColor(ImGuiCol_PopupBg, IM_COL32(24, 24, 28, 255));
    ImGui::PushStyleColor(ImGuiCol_Border, IM_COL32(180, 50, 50, 255));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(24.0f * scale_, 20.0f * scale_));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f * scale_);

    if (ImGui::BeginPopupModal("Reset Trophy Progress?", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove)) {
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(255, 90, 90, 255));
        if (LauncherFonts::Regular) ImGui::PushFont(LauncherFonts::Regular);
        ImGui::TextUnformatted("WARNING: Irreversible Action");
        if (LauncherFonts::Regular) ImGui::PopFont();
        ImGui::PopStyleColor();

        ImGui::Dummy(ImVec2(0, 8.0f * scale_));
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextSecondary());
        ImGui::TextWrapped("Are you sure you want to delete all unlocked trophy progress?\n\nThis will permanently erase your trophy log and reset all 47 trophies back to locked state.");
        ImGui::PopStyleColor();

        ImGui::Dummy(ImVec2(0, 14.0f * scale_));
        ImGui::Separator();
        ImGui::Dummy(ImVec2(0, 10.0f * scale_));

        float btn_h = 32.0f * scale_;
        float btn_w1 = 140.0f * scale_;
        float btn_w2 = 100.0f * scale_;

        ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(170, 40, 40, 255));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(210, 50, 50, 255));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, IM_COL32(140, 30, 30, 255));
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(255, 255, 255, 255));
        if (ImGui::Button("Yes, Delete All", ImVec2(btn_w1, btn_h))) {
            ResetTrophyProgress();
            ImGui::CloseCurrentPopup();
        }
        ImGui::PopStyleColor(4);

        ImGui::SameLine(0, 12.0f * scale_);

        ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(45, 45, 45, 255));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(65, 65, 65, 255));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, IM_COL32(35, 35, 35, 255));
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(220, 220, 220, 255));
        if (ImGui::Button("Cancel", ImVec2(btn_w2, btn_h))) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::PopStyleColor(4);

        ImGui::EndPopup();
    }
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
}

} // namespace rc
