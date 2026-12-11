// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#include <nlohmann/json.hpp>

#include "common/fs/path_util.h"
#include "core/memory/cheat_engine.h"
#include "core/memory/dmnt_cheat_vm.h"
#include "frontend_common/cheat_db.h"

namespace FrontendCommon::CheatDb {

namespace {

[[nodiscard]] bool IsHexChar(unsigned char ch) noexcept {
    return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
}

[[nodiscard]] char ToUpperAscii(unsigned char ch) noexcept {
    return static_cast<char>(std::toupper(ch));
}

[[nodiscard]] std::string ToLowerAscii(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (const char ch : input) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

[[nodiscard]] std::string TrimWhitespace(std::string_view input) {
    std::size_t start = 0;
    while (start < input.size() &&
           std::isspace(static_cast<unsigned char>(input[start])) != 0) {
        ++start;
    }
    std::size_t end = input.size();
    while (end > start &&
           std::isspace(static_cast<unsigned char>(input[end - 1])) != 0) {
        --end;
    }
    return std::string{input.substr(start, end - start)};
}

[[nodiscard]] std::string NormalizeLineEndings(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (std::size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '\r') {
            if (i + 1 < input.size() && input[i + 1] == '\n') {
                ++i;
            }
            out.push_back('\n');
        } else {
            out.push_back(input[i]);
        }
    }
    return out;
}

[[nodiscard]] bool IsReservedWindowsName(std::string_view name) {
    std::string upper;
    upper.reserve(name.size());
    for (const char ch : name) {
        upper.push_back(ToUpperAscii(static_cast<unsigned char>(ch)));
    }
    const auto dot = upper.find('.');
    const std::string_view stem =
        dot == std::string::npos ? std::string_view{upper} : std::string_view{upper}.substr(0, dot);

    static constexpr std::array<std::string_view, 22> kReserved = {
        "CON",  "PRN",  "AUX",  "NUL",  "COM1", "COM2", "COM3", "COM4",
        "COM5", "COM6", "COM7", "COM8", "COM9", "LPT1", "LPT2", "LPT3",
        "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9",
    };
    return std::ranges::find(kReserved, stem) != kReserved.end();
}

[[nodiscard]] bool IsAllZeros(std::string_view hex) noexcept {
    return std::ranges::all_of(hex, [](char ch) { return ch == '0'; });
}

[[nodiscard]] std::filesystem::path PathFromUtf8(std::string_view utf8) {
    return std::filesystem::path(std::u8string_view(
        reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
}

[[nodiscard]] std::size_t Utf8SequenceLength(unsigned char lead) noexcept {
    if ((lead & 0x80U) == 0) {
        return 1;
    }
    if ((lead & 0xE0U) == 0xC0U) {
        return 2;
    }
    if ((lead & 0xF0U) == 0xE0U) {
        return 3;
    }
    if ((lead & 0xF8U) == 0xF0U) {
        return 4;
    }
    return 0;
}

[[nodiscard]] bool IsValidUtf8Multibyte(std::string_view seq) noexcept {
    if (seq.size() < 2 || seq.size() > 4) {
        return false;
    }
    const auto b0 = static_cast<unsigned char>(seq[0]);
    const auto b1 = static_cast<unsigned char>(seq[1]);
    if ((b1 & 0xC0U) != 0x80U) {
        return false;
    }
    if (seq.size() == 2) {
        const std::uint32_t cp =
            (static_cast<std::uint32_t>(b0 & 0x1FU) << 6) | static_cast<std::uint32_t>(b1 & 0x3FU);
        return cp >= 0x80U;
    }
    const auto b2 = static_cast<unsigned char>(seq[2]);
    if ((b2 & 0xC0U) != 0x80U) {
        return false;
    }
    if (seq.size() == 3) {
        const std::uint32_t cp = (static_cast<std::uint32_t>(b0 & 0x0FU) << 12) |
                                 (static_cast<std::uint32_t>(b1 & 0x3FU) << 6) |
                                 static_cast<std::uint32_t>(b2 & 0x3FU);
        return cp >= 0x800U && (cp < 0xD800U || cp > 0xDFFFU);
    }
    const auto b3 = static_cast<unsigned char>(seq[3]);
    if ((b3 & 0xC0U) != 0x80U) {
        return false;
    }
    const std::uint32_t cp = (static_cast<std::uint32_t>(b0 & 0x07U) << 18) |
                             (static_cast<std::uint32_t>(b1 & 0x3FU) << 12) |
                             (static_cast<std::uint32_t>(b2 & 0x3FU) << 6) |
                             static_cast<std::uint32_t>(b3 & 0x3FU);
    return cp >= 0x10000U && cp <= 0x10FFFFU;
}

[[nodiscard]] std::string ExtractAttribution(const nlohmann::json& value) {
    if (value.is_string()) {
        return TrimWhitespace(value.get<std::string>());
    }
    if (!value.is_object()) {
        return {};
    }
    std::string out;
    for (const auto& [k, v] : value.items()) {
        if (!v.is_string()) {
            continue;
        }
        const std::string text = TrimWhitespace(v.get<std::string>());
        if (text.empty()) {
            continue;
        }
        if (!out.empty()) {
            out += " | ";
        }
        out += k + ": " + text;
    }
    return out;
}

[[nodiscard]] std::string StripOuterBrackets(std::string_view key, bool& is_master) {
    const std::string trimmed = TrimWhitespace(key);
    is_master = false;
    if (trimmed.size() >= 2 && trimmed.front() == '{' && trimmed.back() == '}') {
        is_master = true;
        return TrimWhitespace(std::string_view{trimmed}.substr(1, trimmed.size() - 2));
    }
    if (trimmed.size() >= 2 && trimmed.front() == '[' && trimmed.back() == ']') {
        return TrimWhitespace(std::string_view{trimmed}.substr(1, trimmed.size() - 2));
    }
    return trimmed;
}

[[nodiscard]] std::string EnsureCheatHeader(std::string_view name, bool is_master,
                                            std::string_view raw_code) {
    std::string normalized = NormalizeLineEndings(raw_code);
    const std::string trimmed = TrimWhitespace(normalized);
    if (trimmed.empty()) {
        return {};
    }
    const char open = is_master ? '{' : '[';
    const char close = is_master ? '}' : ']';

    const auto first_nl = trimmed.find('\n');
    std::string_view first_line =
        first_nl == std::string::npos ? std::string_view{trimmed}
                                      : std::string_view{trimmed}.substr(0, first_nl);
    while (!first_line.empty() && (first_line.back() == ' ' || first_line.back() == '\t')) {
        first_line.remove_suffix(1);
    }
    const bool has_header =
        first_line.size() >= 2 &&
        ((first_line.front() == '[' && first_line.back() == ']') ||
         (first_line.front() == '{' && first_line.back() == '}'));

    std::string out;
    if (!has_header) {
        out.push_back(open);
        out.append(name);
        out.push_back(close);
        out.push_back('\n');
    }
    out.append(trimmed);
    if (out.back() != '\n') {
        out.push_back('\n');
    }
    return out;
}

[[nodiscard]] bool IsPathInsideRoot(const std::filesystem::path& candidate,
                                    const std::filesystem::path& root) {
    const auto norm_root = root.lexically_normal();
    const auto norm_cand = candidate.lexically_normal();
    auto r_it = norm_root.begin();
    auto c_it = norm_cand.begin();
    for (; r_it != norm_root.end(); ++r_it, ++c_it) {
        if (c_it == norm_cand.end() || *r_it != *c_it) {
            return false;
        }
    }
    return c_it != norm_cand.end();
}

[[nodiscard]] std::size_t CountEnabledOpcodes(
    std::span<const Core::Memory::CheatEntry> entries) noexcept {
    std::size_t total = 0;
    for (const auto& entry : entries) {
        if (entry.enabled) {
            total += entry.definition.num_opcodes;
        }
    }
    return total;
}

[[nodiscard]] bool IsValidPort(std::string_view port_str) noexcept {
    if (port_str.empty() || port_str.size() > 5) {
        return false;
    }
    unsigned int val = 0;
    for (const char ch : port_str) {
        if (ch < '0' || ch > '9') {
            return false;
        }
        val = val * 10U + static_cast<unsigned int>(ch - '0');
    }
    return val >= 1U && val <= 65535U;
}

[[nodiscard]] bool AtomicReplaceFile(const std::filesystem::path& temp_file,
                                     const std::filesystem::path& target_file,
                                     std::string& error_out) {
#ifdef _WIN32
    if (!MoveFileExW(temp_file.c_str(), target_file.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        error_out = "Failed to replace cheat file (Win32 error " +
                    std::to_string(GetLastError()) + ").";
        return false;
    }
    return true;
#else
    std::error_code ec;
    std::filesystem::rename(temp_file, target_file, ec);
    if (ec) {
        error_out = "Failed to finalize cheat file: " + ec.message();
        return false;
    }
    return true;
#endif
}

[[nodiscard]] bool HasSingleCheatSection(std::string_view text) noexcept {
    std::size_t section_count = 0;
    std::size_t pos = 0;
    while (pos < text.size()) {
        const std::size_t nl = text.find('\n', pos);
        const std::string_view line =
            nl == std::string_view::npos ? text.substr(pos) : text.substr(pos, nl - pos);
        pos = nl == std::string_view::npos ? text.size() : nl + 1;

        std::size_t i = 0;
        while (i < line.size()) {
            while (i < line.size() &&
                   std::isspace(static_cast<unsigned char>(line[i])) != 0) {
                ++i;
            }
            if (i >= line.size()) {
                break;
            }
            if (line[i] == '[' || line[i] == '{') {
                const char close = line[i] == '[' ? ']' : '}';
                ++section_count;
                if (section_count > 1) {
                    return false;
                }
                const std::size_t close_pos = line.find(close, i + 1);
                if (close_pos == std::string_view::npos) {
                    return false;
                }
                i = close_pos + 1;
            } else {
                ++i;
            }
        }
    }
    return section_count == 1;
}

[[nodiscard]] bool IsExactCheatFilename(std::string_view file_name, std::string_view upper_txt,
                                        std::string_view lower_txt) noexcept {
    return file_name == upper_txt || file_name == lower_txt;
}

[[nodiscard]] std::size_t CountOpcodesInFile(const std::filesystem::path& file_path) {
    std::ifstream in(file_path, std::ios::binary);
    if (!in) {
        return 0;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string text = ss.str();
    const auto parsed = Core::Memory::TextCheatParser{}.Parse(text);
    return CountEnabledOpcodes(parsed);
}

} // namespace

std::optional<std::string> NormalizeTitleId(std::string_view raw) {
    const std::string trimmed = TrimWhitespace(raw);
    if (trimmed.size() != 16) {
        return std::nullopt;
    }
    std::string out;
    out.reserve(16);
    for (const char ch : trimmed) {
        const auto uch = static_cast<unsigned char>(ch);
        if (!IsHexChar(uch)) {
            return std::nullopt;
        }
        out.push_back(ToUpperAscii(uch));
    }
    if (IsAllZeros(out)) {
        return std::nullopt;
    }
    return out;
}

std::optional<std::string> NormalizeBuildId(std::string_view raw) {
    const std::string trimmed = TrimWhitespace(raw);
    if (trimmed.size() != 16 && trimmed.size() != 64) {
        return std::nullopt;
    }
    for (const char ch : trimmed) {
        if (!IsHexChar(static_cast<unsigned char>(ch))) {
            return std::nullopt;
        }
    }
    std::string out;
    out.reserve(16);
    for (std::size_t i = 0; i < 16; ++i) {
        out.push_back(ToUpperAscii(static_cast<unsigned char>(trimmed[i])));
    }
    if (IsAllZeros(out)) {
        return std::nullopt;
    }
    return out;
}

std::string SanitizePackName(std::string_view raw) {
    std::string cleaned;
    cleaned.reserve(std::min(raw.size(), kMaxPackNameLength));
    bool prev_space = false;

    for (std::size_t i = 0; i < raw.size();) {
        const auto uch = static_cast<unsigned char>(raw[i]);
        const std::size_t seq_len = Utf8SequenceLength(uch);
        if (seq_len == 0 || i + seq_len > raw.size()) {
            ++i;
            continue;
        }
        if (seq_len > 1) {
            const std::string_view seq = raw.substr(i, seq_len);
            if (!IsValidUtf8Multibyte(seq)) {
                ++i;
                continue;
            }
            if (cleaned.size() + seq_len > kMaxPackNameLength) {
                break;
            }
            cleaned.append(seq);
            prev_space = false;
            i += seq_len;
            continue;
        }

        const char ch = raw[i++];
        if (uch < 0x20 || uch == 0x7F) {
            continue;
        }
        if (ch == '/' || ch == '\\' || ch == ':' || ch == '*' || ch == '?' || ch == '"' ||
            ch == '<' || ch == '>' || ch == '|') {
            if (!cleaned.empty() && !prev_space) {
                if (cleaned.size() + 1 > kMaxPackNameLength) {
                    break;
                }
                cleaned.push_back(' ');
                prev_space = true;
            }
            continue;
        }
        if (std::isspace(uch) != 0) {
            if (!cleaned.empty() && !prev_space) {
                if (cleaned.size() + 1 > kMaxPackNameLength) {
                    break;
                }
                cleaned.push_back(' ');
                prev_space = true;
            }
            continue;
        }
        if (cleaned.size() + 1 > kMaxPackNameLength) {
            break;
        }
        cleaned.push_back(ch);
        prev_space = false;
    }

    // Trim trailing spaces and dots (disallowed on Windows directory names).
    while (!cleaned.empty() && (cleaned.back() == ' ' || cleaned.back() == '.')) {
        cleaned.pop_back();
    }
    // Trim leading dots/spaces to avoid hidden/traversal-like names such as "..".
    std::size_t leading = 0;
    while (leading < cleaned.size() && (cleaned[leading] == ' ' || cleaned[leading] == '.')) {
        ++leading;
    }
    cleaned.erase(0, leading);

    if (cleaned.empty() || cleaned == "." || cleaned == ".." || IsReservedWindowsName(cleaned)) {
        return "Online Cheats";
    }
    return cleaned;
}

bool IsAllowedCatalogUrl(std::string_view raw_url) {
    const std::string trimmed = TrimWhitespace(raw_url);
    if (trimmed.empty()) {
        return false;
    }
    for (const char ch : trimmed) {
        const auto uch = static_cast<unsigned char>(ch);
        if (uch <= 0x20 || uch == 0x7F) {
            return false;
        }
    }

    const auto scheme_sep = trimmed.find("://");
    if (scheme_sep == std::string::npos) {
        return false;
    }
    const std::string scheme = ToLowerAscii(std::string_view{trimmed}.substr(0, scheme_sep));
    const std::string_view rest = std::string_view{trimmed}.substr(scheme_sep + 3);
    if (rest.empty()) {
        return false;
    }

    const auto authority_end = rest.find_first_of("/?#");
    const std::string_view authority =
        authority_end == std::string_view::npos ? rest : rest.substr(0, authority_end);
    if (authority.empty() || authority.find('@') != std::string_view::npos) {
        return false;
    }

    std::string_view host = authority;
    if (!host.empty() && host.front() == '[') {
        const auto close_bracket = host.find(']');
        if (close_bracket == std::string_view::npos) {
            return false;
        }
        const std::string_view trailing = host.substr(close_bracket + 1);
        if (!trailing.empty() && (trailing.front() != ':' || !IsValidPort(trailing.substr(1)))) {
            return false;
        }
        host = host.substr(1, close_bracket - 1);
    } else if (const auto colon = host.rfind(':'); colon != std::string_view::npos) {
        if (!IsValidPort(host.substr(colon + 1))) {
            return false;
        }
        host = host.substr(0, colon);
    }

    if (host.empty()) {
        return false;
    }

    if (scheme == "https") {
        return true;
    }
    if (scheme == "http") {
        const std::string lower_host = ToLowerAscii(host);
        return lower_host == "localhost" || lower_host == "127.0.0.1";
    }
    return false;
}

std::optional<std::string> BuildCatalogUrl(std::string_view base_url, std::string_view title_id) {
    const auto norm_tid = NormalizeTitleId(title_id);
    if (!norm_tid) {
        return std::nullopt;
    }

    std::string base = TrimWhitespace(base_url);
    if (!IsAllowedCatalogUrl(base)) {
        return std::nullopt;
    }

    while (!base.empty() && base.back() == '/') {
        base.pop_back();
    }
    return base + "/" + *norm_tid + ".json";
}

ParseResult ParseTitleCatalogJson(std::string_view json_text, std::string_view expected_title_id) {
    ParseResult result;
    const auto norm_tid = NormalizeTitleId(expected_title_id);
    if (!norm_tid) {
        result.error = "Invalid Title ID.";
        return result;
    }
    if (json_text.empty()) {
        result.error = "Empty cheat database response.";
        return result;
    }
    if (json_text.size() > kMaxCatalogBytes) {
        result.error = "Cheat database response exceeds maximum allowed size (4 MiB).";
        return result;
    }

    nlohmann::json root;
    try {
        root = nlohmann::json::parse(json_text);
    } catch (const nlohmann::json::exception& ex) {
        result.error = std::string{"Malformed cheat database JSON: "} + ex.what();
        return result;
    }

    if (!root.is_object()) {
        result.error = "Cheat database JSON root must be an object.";
        return result;
    }

    result.catalog.title_id = *norm_tid;
    Core::Memory::TextCheatParser parser;

    for (const auto& [key, value] : root.items()) {
        if (key == "attribution") {
            result.catalog.attribution = ExtractAttribution(value);
            continue;
        }
        const auto norm_bid = NormalizeBuildId(key);
        if (!norm_bid || !value.is_object()) {
            continue;
        }

        BuildCheats build;
        build.build_id = *norm_bid;

        for (const auto& [cheat_key, cheat_val] : value.items()) {
            if (build.cheats.size() >= kMaxCheatsPerBuild) {
                break;
            }
            if (!cheat_val.is_string()) {
                ++result.skipped_invalid_cheats;
                continue;
            }

            bool is_master = false;
            std::string display_name = StripOuterBrackets(cheat_key, is_master);
            if (display_name.empty()) {
                ++result.skipped_invalid_cheats;
                continue;
            }

            std::string formatted =
                EnsureCheatHeader(display_name, is_master, cheat_val.get<std::string>());
            if (formatted.empty() || !HasSingleCheatSection(formatted)) {
                ++result.skipped_invalid_cheats;
                continue;
            }

            // Require exactly one parser entry of the expected kind per catalog row.
            const auto parsed = parser.Parse(formatted);
            const bool valid =
                is_master
                    ? (parsed.size() == 1 && parsed[0].definition.num_opcodes > 0)
                    : (parsed.size() == 2 && parsed[0].definition.num_opcodes == 0 &&
                       parsed[1].definition.num_opcodes > 0);
            if (!valid) {
                ++result.skipped_invalid_cheats;
                continue;
            }

            build.cheats.push_back(CheatItem{
                .name = std::move(display_name),
                .code = std::move(formatted),
                .is_master = is_master,
            });
        }

        if (!build.cheats.empty()) {
            std::ranges::stable_sort(build.cheats, [](const CheatItem& a, const CheatItem& b) {
                if (a.is_master != b.is_master) {
                    return a.is_master > b.is_master;
                }
                return a.name < b.name;
            });
            result.catalog.builds.push_back(std::move(build));
        }
    }

    std::ranges::sort(result.catalog.builds, [](const BuildCheats& a, const BuildCheats& b) {
        return a.build_id < b.build_id;
    });

    result.ok = true;
    return result;
}

const BuildCheats* FindMatchingBuild(const TitleCheatCatalog& catalog, std::string_view build_id) {
    const auto norm_bid = NormalizeBuildId(build_id);
    if (!norm_bid) {
        return nullptr;
    }
    for (const auto& build : catalog.builds) {
        if (build.build_id == *norm_bid) {
            return &build;
        }
    }
    return nullptr;
}

std::string FormatCheatFile(std::span<const CheatItem> selected_cheats) {
    std::vector<const CheatItem*> ordered;
    ordered.reserve(selected_cheats.size());
    for (const auto& item : selected_cheats) {
        if (item.is_master) {
            ordered.push_back(&item);
        }
    }
    for (const auto& item : selected_cheats) {
        if (!item.is_master) {
            ordered.push_back(&item);
        }
    }

    std::string out;
    for (const CheatItem* item : ordered) {
        const std::string block = EnsureCheatHeader(item->name, item->is_master, item->code);
        if (block.empty()) {
            continue;
        }
        if (!out.empty()) {
            out.push_back('\n');
        }
        out.append(block);
    }
    return out;
}

std::optional<std::filesystem::path> ResolveCheatFilePath(
    const std::filesystem::path& load_root, std::string_view title_id, std::string_view build_id,
    std::string_view pack_name) {
    if (load_root.empty()) {
        return std::nullopt;
    }
    const auto norm_tid = NormalizeTitleId(title_id);
    const auto norm_bid = NormalizeBuildId(build_id);
    if (!norm_tid || !norm_bid) {
        return std::nullopt;
    }

    const std::string safe_pack = SanitizePackName(pack_name);
    const std::filesystem::path title_dir = load_root / PathFromUtf8(*norm_tid);
    const std::filesystem::path target_file =
        title_dir / PathFromUtf8(safe_pack) / "cheats" / PathFromUtf8(*norm_bid + ".txt");
    if (!IsPathInsideRoot(target_file, title_dir)) {
        return std::nullopt;
    }
    return target_file;
}

std::optional<std::filesystem::path> FindExistingCheatFilePath(
    const std::filesystem::path& load_root, std::string_view title_id, std::string_view build_id,
    std::string_view pack_name) {
    const auto target_opt = ResolveCheatFilePath(load_root, title_id, build_id, pack_name);
    if (!target_opt) {
        return std::nullopt;
    }
    std::error_code ec;
    if (std::filesystem::is_regular_file(*target_opt, ec)) {
        return target_opt;
    }
    const auto norm_bid = NormalizeBuildId(build_id);
    if (!norm_bid) {
        return std::nullopt;
    }
    const std::filesystem::path cheats_dir = target_opt->parent_path();
    if (!std::filesystem::is_directory(cheats_dir, ec)) {
        return std::nullopt;
    }
    const std::string lower_txt = ToLowerAscii(*norm_bid) + ".txt";
    std::error_code iter_ec;
    for (const auto& entry : std::filesystem::directory_iterator(cheats_dir, iter_ec)) {
        if (iter_ec) {
            break;
        }
        std::error_code file_ec;
        if (!entry.is_regular_file(file_ec)) {
            continue;
        }
        const std::string entry_name = Common::FS::PathToUTF8String(entry.path().filename());
        if (ToLowerAscii(entry_name) == lower_txt) {
            return entry.path();
        }
    }
    return std::nullopt;
}

std::size_t CountOtherEnabledPackOpcodes(const std::filesystem::path& load_root,
                                         std::string_view title_id, std::string_view build_id,
                                         std::string_view exclude_pack_name,
                                         std::span<const std::string> disabled_addons) {
    const auto norm_tid = NormalizeTitleId(title_id);
    const auto norm_bid = NormalizeBuildId(build_id);
    if (load_root.empty() || !norm_tid || !norm_bid) {
        return 0;
    }

    const std::filesystem::path title_dir = load_root / PathFromUtf8(*norm_tid);
    std::error_code ec;
    if (!std::filesystem::is_directory(title_dir, ec)) {
        return 0;
    }

    std::unordered_set<std::string> disabled_set;
    disabled_set.reserve(disabled_addons.size());
    for (const auto& name : disabled_addons) {
        disabled_set.insert(name);
    }

    const std::string excluded = SanitizePackName(exclude_pack_name);
    const std::filesystem::path excluded_dir = title_dir / PathFromUtf8(excluded);
    std::error_code excl_exists_ec;
    const bool excluded_dir_exists = std::filesystem::is_directory(excluded_dir, excl_exists_ec);
    const std::string upper_txt = *norm_bid + ".txt";
    const std::string lower_txt = ToLowerAscii(*norm_bid) + ".txt";

    std::size_t total_opcodes = 0;
    std::error_code iter_ec;
    for (const auto& entry : std::filesystem::directory_iterator(title_dir, iter_ec)) {
        if (iter_ec) {
            break;
        }
        const std::string entry_name = Common::FS::PathToUTF8String(entry.path().filename());
        if (disabled_set.contains(entry_name)) {
            continue;
        }
        std::error_code entry_ec;
        if (entry.is_directory(entry_ec)) {
            if (entry_name == excluded) {
                continue;
            }
            if (excluded_dir_exists) {
                std::error_code eq_ec;
                if (std::filesystem::equivalent(entry.path(), excluded_dir, eq_ec) && !eq_ec) {
                    continue;
                }
            }
            std::error_code sub_iter_ec;
            for (const auto& sub : std::filesystem::directory_iterator(entry.path(), sub_iter_ec)) {
                if (sub_iter_ec) {
                    break;
                }
                std::error_code sub_ec;
                if (!sub.is_directory(sub_ec)) {
                    continue;
                }
                const std::string sub_name =
                    ToLowerAscii(Common::FS::PathToUTF8String(sub.path().filename()));
                if (sub_name != "cheats") {
                    continue;
                }
                std::vector<std::filesystem::path> counted_files;
                std::error_code cheat_iter_ec;
                for (const auto& cheat_file :
                     std::filesystem::directory_iterator(sub.path(), cheat_iter_ec)) {
                    if (cheat_iter_ec) {
                        break;
                    }
                    std::error_code file_ec;
                    if (!cheat_file.is_regular_file(file_ec)) {
                        continue;
                    }
                    const std::string file_name =
                        Common::FS::PathToUTF8String(cheat_file.path().filename());
                    if (!IsExactCheatFilename(file_name, upper_txt, lower_txt)) {
                        continue;
                    }
                    const bool already_counted = std::ranges::any_of(
                        counted_files, [&](const std::filesystem::path& seen_path) {
                            std::error_code eq_ec;
                            return std::filesystem::equivalent(cheat_file.path(), seen_path,
                                                               eq_ec) &&
                                   !eq_ec;
                        });
                    if (already_counted) {
                        continue;
                    }
                    counted_files.push_back(cheat_file.path());
                    total_opcodes += CountOpcodesInFile(cheat_file.path());
                }
                break;
            }
        } else if (entry.is_regular_file(entry_ec) && entry_name.starts_with("cheat_")) {
            total_opcodes += CountOpcodesInFile(entry.path());
        }
    }
    return total_opcodes;
}

InstallResult InstallSelectedCheats(const std::filesystem::path& load_root,
                                    std::string_view title_id, std::string_view build_id,
                                    std::string_view pack_name,
                                    std::span<const CheatItem> selected_cheats,
                                    std::span<const std::string> disabled_addons) {
    InstallResult result;
    if (load_root.empty()) {
        result.error = "Load directory is not configured.";
        return result;
    }
    const auto norm_tid = NormalizeTitleId(title_id);
    if (!norm_tid) {
        result.error = "Invalid Title ID.";
        return result;
    }
    const auto norm_bid = NormalizeBuildId(build_id);
    if (!norm_bid) {
        result.error = "Invalid Build ID.";
        return result;
    }
    if (selected_cheats.empty()) {
        result.error = "Select at least one cheat to install.";
        return result;
    }

    const std::string safe_pack = SanitizePackName(pack_name);
    const auto target_opt = ResolveCheatFilePath(load_root, *norm_tid, *norm_bid, safe_pack);
    if (!target_opt) {
        result.error = "Refusing to write outside the game's load directory.";
        return result;
    }

    const std::string content = FormatCheatFile(selected_cheats);
    if (content.empty()) {
        result.error = "Selected cheats contain no valid cheat code.";
        return result;
    }

    const Core::Memory::TextCheatParser parser;
    const auto parsed = parser.Parse(content);
    const std::size_t selected_opcodes = CountEnabledOpcodes(parsed);
    if (selected_opcodes == 0) {
        result.error = "Generated cheat file failed CheatEngine validation.";
        return result;
    }

    constexpr std::size_t kMaxVmOpcodes = Core::Memory::DmntCheatVm::MaximumProgramOpcodeCount;
    if (selected_opcodes > kMaxVmOpcodes) {
        result.error = "Selected cheats require " + std::to_string(selected_opcodes) +
                       " VM opcode words, exceeding the maximum of " +
                       std::to_string(kMaxVmOpcodes) +
                       ". Deselect some cheats and try again.";
        return result;
    }

    const std::size_t other_opcodes =
        CountOtherEnabledPackOpcodes(load_root, *norm_tid, *norm_bid, safe_pack, disabled_addons);
    const std::size_t combined_opcodes = selected_opcodes + other_opcodes;
    if (combined_opcodes > kMaxVmOpcodes) {
        result.error = "Combined enabled cheats for this build would require " +
                       std::to_string(combined_opcodes) + " VM opcode words (" +
                       std::to_string(selected_opcodes) + " selected + " +
                       std::to_string(other_opcodes) +
                       " from other enabled packs), exceeding the VM limit of " +
                       std::to_string(kMaxVmOpcodes) +
                       ". Disable another cheat pack or select fewer cheats.";
        return result;
    }

    const std::filesystem::path target_file = *target_opt;
    const std::filesystem::path cheats_dir = target_file.parent_path();
    const std::filesystem::path temp_file = cheats_dir / PathFromUtf8(*norm_bid + ".txt.tmp");

    std::error_code ec;
    std::filesystem::create_directories(cheats_dir, ec);
    if (ec) {
        result.error = "Failed to create cheats directory: " + ec.message();
        return result;
    }

    // Enumerate stale differently-cased <build_id>.txt files before replacing the target file so
    // any directory inspection failure aborts cleanly without leaving stale duplicates behind.
    const std::string upper_txt = *norm_bid + ".txt";
    const std::string lower_txt = ToLowerAscii(*norm_bid) + ".txt";
    std::error_code cleanup_iter_ec;
    std::vector<std::filesystem::path> stale_files;
    for (auto it = std::filesystem::directory_iterator(cheats_dir, cleanup_iter_ec);
         !cleanup_iter_ec && it != std::filesystem::directory_iterator{};
         it.increment(cleanup_iter_ec)) {
        std::error_code file_ec;
        if (!it->is_regular_file(file_ec)) {
            continue;
        }
        const std::string entry_name = Common::FS::PathToUTF8String(it->path().filename());
        if (entry_name != upper_txt && ToLowerAscii(entry_name) == lower_txt) {
            stale_files.push_back(it->path());
        }
    }
    if (cleanup_iter_ec) {
        result.error = "Failed to inspect cheats directory: " + cleanup_iter_ec.message();
        return result;
    }

    {
        std::ofstream out(temp_file, std::ios::binary | std::ios::trunc);
        if (!out) {
            result.error = "Failed to open temporary cheat file for writing.";
            return result;
        }
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        out.flush();
        if (!out) {
            out.close();
            std::filesystem::remove(temp_file, ec);
            result.error = "Failed while writing temporary cheat file.";
            return result;
        }
    }

    std::string replace_error;
    if (!AtomicReplaceFile(temp_file, target_file, replace_error)) {
        std::error_code rm_ec;
        std::filesystem::remove(temp_file, rm_ec);
        result.error = std::move(replace_error);
        return result;
    }

    // On case-sensitive filesystems (e.g. Linux), remove any stale differently-cased
    // <build_id>.txt (such as lowercase) in the same cheats directory so PatchManager
    // never loads both files and exceeds the 1024-opcode VM limit.
    for (const auto& stale : stale_files) {
        std::error_code eq_ec;
        const bool same_file = std::filesystem::equivalent(stale, target_file, eq_ec);
        if (eq_ec) {
            if (eq_ec == std::errc::no_such_file_or_directory) {
                continue;
            }
            result.error = "Failed to verify stale cheat file '" +
                           Common::FS::PathToUTF8String(stale.filename()) +
                           "': " + eq_ec.message();
            return result;
        }
        if (same_file) {
            continue;
        }
        std::error_code rm_ec;
        std::filesystem::remove(stale, rm_ec);
        if (rm_ec) {
            result.error = "Failed to remove stale cheat file '" +
                           Common::FS::PathToUTF8String(stale.filename()) +
                           "': " + rm_ec.message();
            return result;
        }
    }

    result.ok = true;
    result.installed_file = target_file;
    result.pack_name = safe_pack;
    result.cheat_count = selected_cheats.size();
    result.opcode_count = selected_opcodes;
    result.combined_opcode_count = combined_opcodes;
    return result;
}

} // namespace FrontendCommon::CheatDb
