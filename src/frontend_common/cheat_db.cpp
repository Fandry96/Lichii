// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/memory/cheat_engine.h"
#include "frontend_common/cheat_db.h"

namespace FrontendCommon::CheatDb {

namespace {

[[nodiscard]] bool IsHexChar(unsigned char ch) noexcept {
    return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
}

[[nodiscard]] char ToUpperAscii(unsigned char ch) noexcept {
    return static_cast<char>(std::toupper(ch));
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
    const std::string_view first_line =
        first_nl == std::string::npos ? std::string_view{trimmed}
                                      : std::string_view{trimmed}.substr(0, first_nl);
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

    for (const char ch : raw) {
        const auto uch = static_cast<unsigned char>(ch);
        if (uch < 0x20 || uch == 0x7F) {
            continue;
        }
        if (ch == '/' || ch == '\\' || ch == ':' || ch == '*' || ch == '?' || ch == '"' ||
            ch == '<' || ch == '>' || ch == '|') {
            if (!cleaned.empty() && !prev_space) {
                cleaned.push_back(' ');
                prev_space = true;
            }
            continue;
        }
        if (std::isspace(uch) != 0) {
            if (!cleaned.empty() && !prev_space) {
                cleaned.push_back(' ');
                prev_space = true;
            }
            continue;
        }
        cleaned.push_back(ch);
        prev_space = false;
        if (cleaned.size() >= kMaxPackNameLength) {
            break;
        }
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

std::optional<std::string> BuildCatalogUrl(std::string_view base_url, std::string_view title_id) {
    const auto norm_tid = NormalizeTitleId(title_id);
    if (!norm_tid) {
        return std::nullopt;
    }

    std::string base = TrimWhitespace(base_url);
    if (base.empty()) {
        return std::nullopt;
    }
    for (const char ch : base) {
        const auto uch = static_cast<unsigned char>(ch);
        if (uch <= 0x20 || uch == 0x7F) {
            return std::nullopt;
        }
    }

    const bool is_https = base.starts_with("https://") && base.size() > 8;
    const bool is_local_http =
        base.starts_with("http://127.0.0.1") || base.starts_with("http://localhost");
    if (!is_https && !is_local_http) {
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
            if (formatted.empty()) {
                ++result.skipped_invalid_cheats;
                continue;
            }

            // Verify that Lichii's TextCheatParser accepts this cheat block.
            const auto parsed = parser.Parse(formatted);
            const bool valid =
                is_master ? (!parsed.empty() && parsed[0].definition.num_opcodes > 0)
                          : (parsed.size() >= 2 && parsed[1].definition.num_opcodes > 0);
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

InstallResult InstallSelectedCheats(const std::filesystem::path& load_root,
                                    std::string_view title_id, std::string_view build_id,
                                    std::string_view pack_name,
                                    std::span<const CheatItem> selected_cheats) {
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
    const std::string content = FormatCheatFile(selected_cheats);
    if (content.empty()) {
        result.error = "Selected cheats contain no valid cheat code.";
        return result;
    }

    const Core::Memory::TextCheatParser parser;
    const auto parsed = parser.Parse(content);
    const bool has_any_opcode = std::ranges::any_of(
        parsed, [](const Core::Memory::CheatEntry& entry) { return entry.definition.num_opcodes > 0; });
    if (!has_any_opcode) {
        result.error = "Generated cheat file failed CheatEngine validation.";
        return result;
    }

    const std::filesystem::path title_dir = load_root / *norm_tid;
    const std::filesystem::path cheats_dir = title_dir / safe_pack / "cheats";
    const std::filesystem::path target_file = cheats_dir / (*norm_bid + ".txt");
    const std::filesystem::path temp_file = cheats_dir / (*norm_bid + ".txt.tmp");

    if (!IsPathInsideRoot(target_file, title_dir)) {
        result.error = "Refusing to write outside the game's load directory.";
        return result;
    }

    std::error_code ec;
    std::filesystem::create_directories(cheats_dir, ec);
    if (ec) {
        result.error = "Failed to create cheats directory: " + ec.message();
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

    std::filesystem::rename(temp_file, target_file, ec);
    if (ec) {
        // On Windows, rename over an existing file can fail on some filesystems; replace cleanly.
        std::error_code rm_ec;
        std::filesystem::remove(target_file, rm_ec);
        ec.clear();
        std::filesystem::rename(temp_file, target_file, ec);
        if (ec) {
            std::filesystem::remove(temp_file, rm_ec);
            result.error = "Failed to finalize cheat file: " + ec.message();
            return result;
        }
    }

    result.ok = true;
    result.installed_file = target_file;
    result.pack_name = safe_pack;
    result.cheat_count = selected_cheats.size();
    return result;
}

} // namespace FrontendCommon::CheatDb
