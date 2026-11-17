#include "patch_engine.h"

#include <toml++/toml.hpp>

#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace rc::patch {

namespace {

// Helper to convert hex string like "F3 0F 10 05 ?? ?? ?? ?? F3 0F 59" into byte + mask vectors
struct Pattern {
    std::vector<uint8_t> bytes;
    std::vector<bool> mask; // true = must match byte, false = wildcard

    bool Empty() const { return bytes.empty(); }
};

Pattern ParsePattern(const std::string& pat_str) {
    Pattern p;
    std::istringstream iss(pat_str);
    std::string token;
    while (iss >> token) {
        if (token == "??" || token == "?") {
            p.bytes.push_back(0);
            p.mask.push_back(false);
        } else {
            try {
                auto b = static_cast<uint8_t>(std::stoul(token, nullptr, 16));
                p.bytes.push_back(b);
                p.mask.push_back(true);
            } catch (...) {
                // Ignore invalid token
            }
        }
    }
    return p;
}

std::vector<uint8_t> ParseHexBytes(const std::string& hex_str) {
    std::vector<uint8_t> bytes;
    std::istringstream iss(hex_str);
    std::string token;
    while (iss >> token) {
        if (token == "??" || token == "?") {
            continue;
        }
        try {
            auto b = static_cast<uint8_t>(std::stoul(token, nullptr, 16));
            bytes.push_back(b);
        } catch (...) {
        }
    }
    return bytes;
}

std::string BytesToHex(const uint8_t* data, size_t len) {
    std::ostringstream oss;
    for (size_t i = 0; i < len; ++i) {
        if (i > 0) oss << " ";
        char buf[8];
        std::snprintf(buf, sizeof(buf), "%02X", data[i]);
        oss << buf;
    }
    return oss.str();
}

// Scans an executable segment for a pattern
uintptr_t FindPattern(const uint8_t* seg_data, size_t seg_size, const Pattern& pat) {
    if (pat.Empty() || pat.bytes.size() > seg_size) return 0;
    const size_t pat_len = pat.bytes.size();
    const size_t limit = seg_size - pat_len;

    const uint8_t first_byte = pat.bytes[0];
    const bool check_first = pat.mask[0];

    for (size_t i = 0; i <= limit; ++i) {
        if (check_first && seg_data[i] != first_byte) {
            continue;
        }
        bool match = true;
        for (size_t j = 1; j < pat_len; ++j) {
            if (pat.mask[j] && seg_data[i + j] != pat.bytes[j]) {
                match = false;
                break;
            }
        }
        if (match) {
            return reinterpret_cast<uintptr_t>(seg_data + i);
        }
    }
    return 0;
}

// Simple arithmetic & bitwise expression evaluator supporting variables
class ExpressionEvaluator {
public:
    explicit ExpressionEvaluator(std::string expr) : expr_(std::move(expr)), pos_(0) {}

    double Parse() {
        pos_ = 0;
        double result = ParseBitwiseOr();
        SkipWhitespace();
        return result;
    }

private:
    std::string expr_;
    size_t pos_;

    void SkipWhitespace() {
        while (pos_ < expr_.size() && std::isspace(static_cast<unsigned char>(expr_[pos_]))) {
            pos_++;
        }
    }

    char Peek() {
        SkipWhitespace();
        if (pos_ < expr_.size()) return expr_[pos_];
        return '\0';
    }

    char Get() {
        SkipWhitespace();
        if (pos_ < expr_.size()) return expr_[pos_++];
        return '\0';
    }

    double ParsePrimary() {
        SkipWhitespace();
        char c = Peek();
        if (c == '(') {
            Get(); // consume '('
            double val = ParseBitwiseOr();
            if (Peek() == ')') Get(); // consume ')'
            return val;
        }

        if (c == '+' || c == '-') {
            char op = Get();
            double val = ParsePrimary();
            return (op == '-') ? -val : val;
        }

        if (c == '~') {
            Get();
            auto val = static_cast<int64_t>(ParsePrimary());
            return static_cast<double>(~val);
        }

        // Parse number (decimal, float, or hex with 0x)
        if (std::isxdigit(static_cast<unsigned char>(c)) || c == '.') {
            size_t start = pos_;
            if (c == '0' && pos_ + 1 < expr_.size() && (expr_[pos_ + 1] == 'x' || expr_[pos_ + 1] == 'X')) {
                pos_ += 2;
                while (pos_ < expr_.size() && std::isxdigit(static_cast<unsigned char>(expr_[pos_]))) {
                    pos_++;
                }
                uint64_t val = std::stoull(expr_.substr(start, pos_ - start), nullptr, 16);
                return static_cast<double>(val);
            } else {
                while (pos_ < expr_.size() && (std::isdigit(static_cast<unsigned char>(expr_[pos_])) ||
                                               expr_[pos_] == '.' || expr_[pos_] == 'f' || expr_[pos_] == 'F')) {
                    if (expr_[pos_] == 'f' || expr_[pos_] == 'F') {
                        pos_++;
                        break;
                    }
                    pos_++;
                }
                double val = std::stod(expr_.substr(start, pos_ - start));
                return val;
            }
        }

        return 0.0;
    }

    double ParseMultiplicative() {
        double left = ParsePrimary();
        while (true) {
            char op = Peek();
            if (op == '*' || op == '/' || op == '%') {
                Get();
                double right = ParsePrimary();
                if (op == '*') left *= right;
                else if (op == '/') {
                    left = (std::abs(right) > 1e-9) ? (left / right) : 0.0;
                } else if (op == '%') {
                    auto r = static_cast<int64_t>(right);
                    left = (r != 0) ? static_cast<double>(static_cast<int64_t>(left) % r) : 0.0;
                }
            } else {
                break;
            }
        }
        return left;
    }

    double ParseAdditive() {
        double left = ParseMultiplicative();
        while (true) {
            char op = Peek();
            if (op == '+' || op == '-') {
                Get();
                double right = ParseMultiplicative();
                if (op == '+') left += right;
                else left -= right;
            } else {
                break;
            }
        }
        return left;
    }

    double ParseShift() {
        double left = ParseAdditive();
        while (true) {
            if (pos_ + 1 < expr_.size()) {
                if (expr_[pos_] == '<' && expr_[pos_ + 1] == '<') {
                    pos_ += 2;
                    auto r = static_cast<int64_t>(ParseAdditive());
                    left = static_cast<double>(static_cast<int64_t>(left) << r);
                    continue;
                } else if (expr_[pos_] == '>' && expr_[pos_ + 1] == '>') {
                    pos_ += 2;
                    auto r = static_cast<int64_t>(ParseAdditive());
                    left = static_cast<double>(static_cast<int64_t>(left) >> r);
                    continue;
                }
            }
            break;
        }
        return left;
    }

    double ParseBitwiseAnd() {
        double left = ParseShift();
        while (Peek() == '&') {
            Get();
            auto r = static_cast<int64_t>(ParseShift());
            left = static_cast<double>(static_cast<int64_t>(left) & r);
        }
        return left;
    }

    double ParseBitwiseXor() {
        double left = ParseBitwiseAnd();
        while (Peek() == '^') {
            Get();
            auto r = static_cast<int64_t>(ParseBitwiseAnd());
            left = static_cast<double>(static_cast<int64_t>(left) ^ r);
        }
        return left;
    }

    double ParseBitwiseOr() {
        double left = ParseBitwiseXor();
        while (Peek() == '|') {
            Get();
            auto r = static_cast<int64_t>(ParseBitwiseXor());
            left = static_cast<double>(static_cast<int64_t>(left) | r);
        }
        return left;
    }
};

std::string SubstituteVariables(std::string text, const std::map<std::string, std::string>& vars) {
    for (const auto& [k, v] : vars) {
        std::string placeholder = "{" + k + "}";
        size_t pos = 0;
        while ((pos = text.find(placeholder, pos)) != std::string::npos) {
            text.replace(pos, placeholder.length(), v);
            pos += v.length();
        }
    }
    return text;
}

double EvaluateExpression(const std::string& raw_expr, const std::map<std::string, std::string>& vars) {
    std::string substituted = SubstituteVariables(raw_expr, vars);
    ExpressionEvaluator eval(substituted);
    return eval.Parse();
}

} // namespace

int ApplySinglePatchFile(const std::filesystem::path& file_path,
                         unsigned char* image,
                         size_t size,
                         const LoaderSegment* segments,
                         uint64_t ns) {
    if (!std::filesystem::exists(file_path)) {
        std::cerr << "[Patch Engine] File not found: " << file_path << "\n";
        return 0;
    }

    toml::table tbl;
    try {
        tbl = toml::parse_file(file_path.string());
    } catch (const toml::parse_error& err) {
        std::cerr << "[Patch Engine] TOML parse error in " << file_path << ": " << err.description() << "\n";
        return 0;
    }

    // Read metadata
    std::string title = file_path.stem().string();
    if (auto meta = tbl["meta"].as_table()) {
        if (auto t = (*meta)["title"].value<std::string>()) {
            title = *t;
        }
    }

    // Collect parameters into variables map
    std::map<std::string, std::string> vars;

    if (auto params = tbl["param"].as_table()) {
        for (const auto& [param_key, param_node] : *params) {
            std::string p_name = std::string(param_key.str());
            if (auto p_tbl = param_node.as_table()) {
                std::string type = (*p_tbl)["type"].value_or("int");

                if (type == "preset") {
                    std::string selected = (*p_tbl)["value"].value_or((*p_tbl)["default"].value_or(""));
                    vars[p_name] = selected;

                    if (auto opts = (*p_tbl)["options"].as_table()) {
                        if (auto opt = (*opts)[selected].as_table()) {
                            if (auto consts = (*opt)["constants"].as_table()) {
                                for (const auto& [c_key, c_val] : *consts) {
                                    std::string ck = std::string(c_key.str());
                                    std::ostringstream oss;
                                    if (c_val.is_integer()) oss << c_val.as_integer()->get();
                                    else if (c_val.is_floating_point()) oss << c_val.as_floating_point()->get();
                                    else if (c_val.is_string()) oss << c_val.as_string()->get();
                                    std::string val_str = oss.str();

                                    vars[p_name + "." + ck] = val_str;
                                    vars[ck] = val_str; // convenient direct alias
                                }
                            }
                        }
                    }
                } else {
                    // Primitive number (int, float)
                    std::ostringstream oss;
                    if (auto val = (*p_tbl)["value"].node()) {
                        if (val->is_integer()) oss << val->as_integer()->get();
                        else if (val->is_floating_point()) oss << val->as_floating_point()->get();
                        else if (val->is_string()) oss << val->as_string()->get();
                    } else if (auto def = (*p_tbl)["default"].node()) {
                        if (def->is_integer()) oss << def->as_integer()->get();
                        else if (def->is_floating_point()) oss << def->as_floating_point()->get();
                        else if (def->is_string()) oss << def->as_string()->get();
                    }
                    std::string val_str = oss.str();
                    if (!val_str.empty()) {
                        vars[p_name] = val_str;
                    }
                }
            }
        }
    }

    std::cout << "[Patch Engine] Loading patch '" << title << "' (" << file_path.filename().string() << ")\n";

    // Read [[patch]] rules
    auto patch_array = tbl["patch"].as_array();
    if (!patch_array) {
        return 0;
    }

    int applied_count = 0;

    for (const auto& rule_node : *patch_array) {
        auto rule = rule_node.as_table();
        if (!rule) continue;

        std::string rule_name = (*rule)["name"].value_or("unnamed_rule");

        uint64_t target_offset = 0;
        bool target_found = false;

        // 1. AOB Pattern scanning mode (primary when pattern is provided)
        if (rule->contains("pattern")) {
            std::string pat_str = (*rule)["pattern"].value_or("");
            Pattern pat = ParsePattern(pat_str);
            int64_t p_offset = (*rule)["offset"].value_or(0);

            if (!pat.Empty()) {
                for (uint64_t s = 0; s < ns; ++s) {
                    uint64_t seg_start = segments[s].address;
                    uint64_t seg_size = segments[s].size;
                    if (seg_start >= size) continue;
                    if (seg_start + seg_size > size) seg_size = size - seg_start;

                    uintptr_t match = FindPattern(image + seg_start, seg_size, pat);
                    if (match != 0) {
                        uintptr_t match_offset = (match - reinterpret_cast<uintptr_t>(image)) + p_offset;
                        target_offset = static_cast<uint64_t>(match_offset);
                        target_found = true;
                        break;
                    }
                }
            }
        }

        // 2. Direct address targeting mode (used if no pattern, or as fallback)
        if (!target_found && (rule->contains("address") || (!rule->contains("pattern") && rule->contains("offset")))) {
            uint64_t raw_addr = 0;
            if (auto a = (*rule)["address"].node()) {
                if (a->is_integer()) raw_addr = static_cast<uint64_t>(a->as_integer()->get());
            } else if (auto o = (*rule)["offset"].node()) {
                if (o->is_integer()) raw_addr = static_cast<uint64_t>(o->as_integer()->get());
            }

            if (raw_addr > 0) {
                target_offset = raw_addr;
                target_found = true;
            }
        }

        if (!target_found) {
            std::cerr << "  [FAIL] Rule '" << rule_name << "': target address/pattern not found!\n";
            continue;
        }

        if (target_offset >= size) {
            std::cerr << "  [FAIL] Rule '" << rule_name << "': offset +0x" << std::hex << target_offset
                      << " is outside image boundary!\n" << std::dec;
            continue;
        }

        // 3. Safety Verification (expect)
        if (rule->contains("expect")) {
            std::string expect_str = (*rule)["expect"].value_or("");
            std::vector<uint8_t> expected_bytes = ParseHexBytes(expect_str);

            if (!expected_bytes.empty()) {
                if (target_offset + expected_bytes.size() > size) {
                    std::cerr << "  [FAIL] Rule '" << rule_name << "': expected range overflows image!\n";
                    continue;
                }
                if (std::memcmp(image + target_offset, expected_bytes.data(), expected_bytes.size()) != 0) {
                    std::cerr << "  [SAFETY ABORT] Rule '" << rule_name << "' at +0x" << std::hex << target_offset
                              << ": expected [" << expect_str << "] but memory contains ["
                              << BytesToHex(image + target_offset, expected_bytes.size()) << "]!\n" << std::dec;
                    continue;
                }
            }
        }

        // 4. Compute replacement payload (write)
        std::vector<uint8_t> write_bytes;

        auto w_node = rule->get("write");
        if (!w_node) {
            std::cerr << "  [FAIL] Rule '" << rule_name << "': missing 'write' field!\n";
            continue;
        }

        if (auto w_str = w_node->as_string()) {
            std::string sub = SubstituteVariables(w_str->get(), vars);
            write_bytes = ParseHexBytes(sub);
        } else if (auto w_tbl = w_node->as_table()) {
            if (auto hex_val = w_tbl->get("hex")) {
                std::string sub = SubstituteVariables(hex_val->value_or(""), vars);
                std::vector<uint8_t> h = ParseHexBytes(sub);
                write_bytes.insert(write_bytes.end(), h.begin(), h.end());
            }
            if (auto f32_val = w_tbl->get("f32")) {
                std::string expr = f32_val->value_or("");
                auto val = static_cast<float>(EvaluateExpression(expr, vars));
                size_t old_sz = write_bytes.size();
                write_bytes.resize(old_sz + sizeof(float));
                std::memcpy(write_bytes.data() + old_sz, &val, sizeof(float));
            } else if (auto f64_val = w_tbl->get("f64")) {
                std::string expr = f64_val->value_or("");
                double val = EvaluateExpression(expr, vars);
                size_t old_sz = write_bytes.size();
                write_bytes.resize(old_sz + sizeof(double));
                std::memcpy(write_bytes.data() + old_sz, &val, sizeof(double));
            } else if (auto u8_val = w_tbl->get("u8")) {
                std::string expr = u8_val->value_or("");
                auto val = static_cast<uint8_t>(EvaluateExpression(expr, vars));
                size_t old_sz = write_bytes.size();
                write_bytes.resize(old_sz + sizeof(uint8_t));
                std::memcpy(write_bytes.data() + old_sz, &val, sizeof(uint8_t));
            } else if (auto u16_val = w_tbl->get("u16")) {
                std::string expr = u16_val->value_or("");
                auto val = static_cast<uint16_t>(EvaluateExpression(expr, vars));
                size_t old_sz = write_bytes.size();
                write_bytes.resize(old_sz + sizeof(uint16_t));
                std::memcpy(write_bytes.data() + old_sz, &val, sizeof(uint16_t));
            } else if (auto u32_val = w_tbl->get("u32")) {
                std::string expr = u32_val->value_or("");
                auto val = static_cast<uint32_t>(EvaluateExpression(expr, vars));
                size_t old_sz = write_bytes.size();
                write_bytes.resize(old_sz + sizeof(uint32_t));
                std::memcpy(write_bytes.data() + old_sz, &val, sizeof(uint32_t));
            } else if (auto u64_val = w_tbl->get("u64")) {
                std::string expr = u64_val->value_or("");
                auto val = static_cast<uint64_t>(EvaluateExpression(expr, vars));
                size_t old_sz = write_bytes.size();
                write_bytes.resize(old_sz + sizeof(uint64_t));
                std::memcpy(write_bytes.data() + old_sz, &val, sizeof(uint64_t));
            } else if (auto pair_node = w_tbl->get("u32_pair")) {
                if (auto u32_pair = pair_node->as_array()) {
                    if (u32_pair->size() >= 2) {
                        std::string expr0 = (*u32_pair)[0].value_or("");
                        std::string expr1 = (*u32_pair)[1].value_or("");
                        auto v0 = static_cast<uint32_t>(EvaluateExpression(expr0, vars));
                        auto v1 = static_cast<uint32_t>(EvaluateExpression(expr1, vars));
                        size_t old_sz = write_bytes.size();
                        write_bytes.resize(old_sz + 8);
                        std::memcpy(write_bytes.data() + old_sz, &v0, 4);
                        std::memcpy(write_bytes.data() + old_sz + 4, &v1, 4);
                    }
                }
            }
        }

        if (write_bytes.empty()) {
            std::cerr << "  [FAIL] Rule '" << rule_name << "': payload is empty or invalid!\n";
            continue;
        }

        if (target_offset + write_bytes.size() > size) {
            std::cerr << "  [FAIL] Rule '" << rule_name << "': write payload exceeds image boundary!\n";
            continue;
        }

        // Apply patch in RAM
        std::memcpy(image + target_offset, write_bytes.data(), write_bytes.size());
        std::cout << "  [OK] Applied rule '" << rule_name << "' at +0x" << std::hex << target_offset
                  << " (" << std::dec << write_bytes.size() << " bytes)\n";
        applied_count++;
    }

    return applied_count;
}

} // namespace rc::patch

extern "C" int apply_toml_patches(const char* patches_dir_str,
                                  unsigned char* image,
                                  size_t size,
                                  const LoaderSegment* segments,
                                  uint64_t ns) {
    std::filesystem::path patches_dir = patches_dir_str ? patches_dir_str : "patches";
    std::filesystem::path active_file = patches_dir / "active.txt";

    // If patches_dir itself is a file (e.g. direct path to a .toml or active.txt)
    if (std::filesystem::is_regular_file(patches_dir)) {
        if (patches_dir.extension() == ".toml") {
            return rc::patch::ApplySinglePatchFile(patches_dir, image, size, segments, ns);
        }
        active_file = patches_dir;
        patches_dir = active_file.parent_path();
    }

    if (!std::filesystem::exists(active_file)) {
        // No active.txt found
        return 0;
    }

    std::ifstream file(active_file);
    if (!file.is_open()) {
        std::cerr << "[Patch Engine] Cannot open " << active_file << "\n";
        return 0;
    }

    std::cout << "=======================================================\n";
    std::cout << " [Patch Engine] Loading TOML Patches via " << active_file.filename().string() << "\n";
    std::cout << "=======================================================\n";

    int total_applied = 0;
    std::string line;
    while (std::getline(file, line)) {
        // Trim whitespace
        size_t first = line.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) continue;
        size_t last = line.find_last_not_of(" \t\r\n");
        std::string filename = line.substr(first, (last - first + 1));

        // Skip comments and empty lines
        if (filename.empty() || filename[0] == '#' || filename[0] == ';') continue;

        std::filesystem::path toml_path = patches_dir / filename;
        if (!toml_path.has_extension()) {
            toml_path += ".toml";
        }

        int count = rc::patch::ApplySinglePatchFile(toml_path, image, size, segments, ns);
        total_applied += count;
    }

    std::cout << "[Patch Engine] Total rules applied: " << total_applied << "\n\n";
    return total_applied;
}
