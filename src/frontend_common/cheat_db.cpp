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
#include <unordered_map>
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

[[nodiscard]] std::string ExtractAttribution(const nlohmann::ordered_json& value) {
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

[[nodiscard]] bool IsValidPort(std::string_view port_str, std::uint16_t& port_out) noexcept {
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
    if (val < 1U || val > 65535U) {
        return false;
    }
    port_out = static_cast<std::uint16_t>(val);
    return true;
}

[[nodiscard]] std::optional<std::uint32_t> ParseCanonicalIpv4(std::string_view host) noexcept {
    std::uint32_t result = 0;
    std::size_t pos = 0;
    for (int part_idx = 0; part_idx < 4; ++part_idx) {
        const std::size_t dot = host.find('.', pos);
        if (part_idx < 3) {
            if (dot == std::string_view::npos) {
                return std::nullopt;
            }
        } else if (dot != std::string_view::npos) {
            return std::nullopt;
        }
        const std::string_view part =
            dot == std::string_view::npos ? host.substr(pos) : host.substr(pos, dot - pos);
        if (part.empty() || part.size() > 3 || (part.size() > 1 && part.front() == '0')) {
            return std::nullopt;
        }
        unsigned int octet = 0;
        for (const char ch : part) {
            if (ch < '0' || ch > '9') {
                return std::nullopt;
            }
            octet = octet * 10U + static_cast<unsigned int>(ch - '0');
        }
        if (octet > 255U) {
            return std::nullopt;
        }
        result = (result << 8U) | static_cast<std::uint32_t>(octet);
        if (dot != std::string_view::npos) {
            pos = dot + 1;
        }
    }
    return result;
}

[[nodiscard]] std::optional<std::array<std::uint8_t, 16>> ParseIpv6Address(
    std::string_view host) {
    if (host.empty() || host.size() > 45) {
        return std::nullopt;
    }

    const auto parse_groups = [](std::string_view segment_list, bool allow_trailing_ipv4,
                                 std::vector<std::uint16_t>& words) -> bool {
        if (segment_list.empty()) {
            return true;
        }
        std::size_t pos = 0;
        while (true) {
            const std::size_t colon = segment_list.find(':', pos);
            const bool is_last = (colon == std::string_view::npos);
            const std::string_view group =
                is_last ? segment_list.substr(pos) : segment_list.substr(pos, colon - pos);
            if (group.empty()) {
                return false;
            }
            if (is_last && allow_trailing_ipv4 && group.find('.') != std::string_view::npos) {
                const auto ipv4 = ParseCanonicalIpv4(group);
                if (!ipv4) {
                    return false;
                }
                words.push_back(static_cast<std::uint16_t>((*ipv4 >> 16U) & 0xFFFFU));
                words.push_back(static_cast<std::uint16_t>(*ipv4 & 0xFFFFU));
            } else {
                if (group.size() > 4) {
                    return false;
                }
                std::uint16_t value = 0;
                for (const char ch : group) {
                    const auto uch = static_cast<unsigned char>(ch);
                    if (!IsHexChar(uch)) {
                        return false;
                    }
                    const unsigned int nibble =
                        (uch >= '0' && uch <= '9')
                            ? static_cast<unsigned int>(uch - '0')
                            : static_cast<unsigned int>((uch | 0x20U) - 'a' + 10U);
                    value = static_cast<std::uint16_t>((value << 4U) | nibble);
                }
                words.push_back(value);
            }
            if (is_last) {
                break;
            }
            pos = colon + 1;
        }
        return true;
    };

    std::array<std::uint8_t, 16> bytes{};
    const std::size_t double_colon = host.find("::");
    if (double_colon == std::string_view::npos) {
        std::vector<std::uint16_t> words;
        words.reserve(8);
        if (!parse_groups(host, true, words) || words.size() != 8) {
            return std::nullopt;
        }
        for (std::size_t i = 0; i < 8; ++i) {
            bytes[i * 2] = static_cast<std::uint8_t>((words[i] >> 8U) & 0xFFU);
            bytes[i * 2 + 1] = static_cast<std::uint8_t>(words[i] & 0xFFU);
        }
        return bytes;
    }

    const std::string_view left_part = host.substr(0, double_colon);
    const std::string_view right_part = host.substr(double_colon + 2);
    if (right_part.find("::") != std::string_view::npos) {
        return std::nullopt;
    }

    std::vector<std::uint16_t> left_words;
    std::vector<std::uint16_t> right_words;
    if (!parse_groups(left_part, false, left_words) ||
        !parse_groups(right_part, true, right_words) ||
        left_words.size() + right_words.size() > 7) {
        return std::nullopt;
    }

    for (std::size_t i = 0; i < left_words.size(); ++i) {
        bytes[i * 2] = static_cast<std::uint8_t>((left_words[i] >> 8U) & 0xFFU);
        bytes[i * 2 + 1] = static_cast<std::uint8_t>(left_words[i] & 0xFFU);
    }
    const std::size_t right_offset = 8 - right_words.size();
    for (std::size_t i = 0; i < right_words.size(); ++i) {
        const std::size_t word_idx = right_offset + i;
        bytes[word_idx * 2] = static_cast<std::uint8_t>((right_words[i] >> 8U) & 0xFFU);
        bytes[word_idx * 2 + 1] = static_cast<std::uint8_t>(right_words[i] & 0xFFU);
    }
    return bytes;
}

[[nodiscard]] bool IsNonPublicIpv4(std::uint32_t ipv4) noexcept {
    const auto a = static_cast<std::uint8_t>((ipv4 >> 24U) & 0xFFU);
    const auto b = static_cast<std::uint8_t>((ipv4 >> 16U) & 0xFFU);
    if (a == 0U || a == 10U || a == 127U || a >= 224U) {
        return true;
    }
    if (a == 100U && (b & 0xC0U) == 64U) {
        return true;
    }
    if (a == 169U && b == 254U) {
        return true;
    }
    if (a == 172U && b >= 16U && b <= 31U) {
        return true;
    }
    if (a == 192U && b == 168U) {
        return true;
    }
    return false;
}

[[nodiscard]] bool IsNonPublicIpv6(const std::array<std::uint8_t, 16>& bytes) noexcept {
    const bool first_80_zero =
        std::all_of(bytes.begin(), bytes.begin() + 10, [](std::uint8_t b) { return b == 0U; });
    if (first_80_zero && bytes[10] == 0U && bytes[11] == 0U) {
        // Covers :: (unspecified), ::1 (loopback), and deprecated ::/96 IPv4-compatible range.
        return true;
    }
    if (first_80_zero && bytes[10] == 0xFFU && bytes[11] == 0xFFU) {
        const std::uint32_t mapped_ipv4 = (static_cast<std::uint32_t>(bytes[12]) << 24U) |
                                          (static_cast<std::uint32_t>(bytes[13]) << 16U) |
                                          (static_cast<std::uint32_t>(bytes[14]) << 8U) |
                                          static_cast<std::uint32_t>(bytes[15]);
        return IsNonPublicIpv4(mapped_ipv4);
    }
    if (bytes[0] == 0x00U && bytes[1] == 0x64U && bytes[2] == 0xFFU && bytes[3] == 0x9BU &&
        std::all_of(bytes.begin() + 4, bytes.begin() + 12,
                    [](std::uint8_t b) { return b == 0U; })) {
        const std::uint32_t nat64_ipv4 = (static_cast<std::uint32_t>(bytes[12]) << 24U) |
                                         (static_cast<std::uint32_t>(bytes[13]) << 16U) |
                                         (static_cast<std::uint32_t>(bytes[14]) << 8U) |
                                         static_cast<std::uint32_t>(bytes[15]);
        return IsNonPublicIpv4(nat64_ipv4);
    }
    if ((bytes[0] & 0xFEU) == 0xFCU) {
        return true; // fc00::/7 unique local
    }
    if (bytes[0] == 0xFEU && (bytes[1] & 0xC0U) == 0x80U) {
        return true; // fe80::/10 link-local
    }
    if (bytes[0] == 0xFFU) {
        return true; // ff00::/8 multicast
    }
    return false;
}

struct ParsedCatalogUrl {
    std::string scheme;
    std::string host;
    bool is_ipv6{false};
    std::optional<std::uint32_t> ipv4;
    std::optional<std::array<std::uint8_t, 16>> ipv6;
    std::uint16_t effective_port{0};
};

[[nodiscard]] std::optional<ParsedCatalogUrl> ParseCatalogUrl(std::string_view raw_url) {
    const std::string trimmed = TrimWhitespace(raw_url);
    if (trimmed.empty()) {
        return std::nullopt;
    }
    for (const char ch : trimmed) {
        const auto uch = static_cast<unsigned char>(ch);
        if (uch <= 0x20U || uch == 0x7FU || ch == '\\') {
            return std::nullopt;
        }
    }

    const auto scheme_sep = trimmed.find("://");
    if (scheme_sep == std::string::npos) {
        return std::nullopt;
    }
    ParsedCatalogUrl parsed;
    parsed.scheme = ToLowerAscii(std::string_view{trimmed}.substr(0, scheme_sep));
    if (parsed.scheme != "https" && parsed.scheme != "http") {
        return std::nullopt;
    }

    const std::string_view rest = std::string_view{trimmed}.substr(scheme_sep + 3);
    if (rest.empty()) {
        return std::nullopt;
    }

    const auto authority_end = rest.find_first_of("/?#");
    const std::string_view authority =
        authority_end == std::string_view::npos ? rest : rest.substr(0, authority_end);
    if (authority.empty() || authority.find('@') != std::string_view::npos) {
        return std::nullopt;
    }

    std::uint16_t port = parsed.scheme == "https" ? 443U : 80U;
    std::string_view raw_host = authority;
    if (raw_host.front() == '[') {
        const auto close_bracket = raw_host.find(']');
        if (close_bracket == std::string_view::npos) {
            return std::nullopt;
        }
        const std::string_view trailing = raw_host.substr(close_bracket + 1);
        if (!trailing.empty()) {
            if (trailing.front() != ':' || !IsValidPort(trailing.substr(1), port)) {
                return std::nullopt;
            }
        }
        raw_host = raw_host.substr(1, close_bracket - 1);
        parsed.is_ipv6 = true;
        parsed.host = ToLowerAscii(raw_host);
        parsed.ipv6 = ParseIpv6Address(parsed.host);
        if (!parsed.ipv6) {
            return std::nullopt;
        }
    } else {
        if (const auto colon = raw_host.rfind(':'); colon != std::string_view::npos) {
            if (!IsValidPort(raw_host.substr(colon + 1), port)) {
                return std::nullopt;
            }
            raw_host = raw_host.substr(0, colon);
        }
        if (raw_host.empty() || raw_host.front() == '.' ||
            raw_host.find(':') != std::string_view::npos) {
            return std::nullopt;
        }
        for (const char ch : raw_host) {
            const auto uch = static_cast<unsigned char>(ch);
            const bool ok_char = (uch >= 'a' && uch <= 'z') || (uch >= 'A' && uch <= 'Z') ||
                                 (uch >= '0' && uch <= '9') || ch == '-' || ch == '.';
            if (!ok_char) {
                return std::nullopt;
            }
        }
        parsed.host = ToLowerAscii(raw_host);
        std::string_view host_no_dot = parsed.host;
        while (!host_no_dot.empty() && host_no_dot.back() == '.') {
            host_no_dot.remove_suffix(1);
        }
        if (host_no_dot.empty() || host_no_dot.find("..") != std::string_view::npos) {
            return std::nullopt;
        }
        const std::size_t last_dot = host_no_dot.rfind('.');
        const std::string_view last_label =
            last_dot == std::string_view::npos ? host_no_dot : host_no_dot.substr(last_dot + 1);
        if (!last_label.empty() && last_label.front() >= '0' && last_label.front() <= '9') {
            parsed.ipv4 = ParseCanonicalIpv4(parsed.host);
            if (!parsed.ipv4) {
                return std::nullopt;
            }
        }
    }

    parsed.effective_port = port;
    return parsed;
}

[[nodiscard]] bool IsAllowedParsedCatalogUrl(const ParsedCatalogUrl& parsed) noexcept {
    if (parsed.scheme == "https") {
        return true;
    }
    if (parsed.scheme == "http") {
        return !parsed.is_ipv6 && (parsed.host == "localhost" || parsed.host == "127.0.0.1");
    }
    return false;
}

[[nodiscard]] bool IsLocalTestLoopbackOrigin(const ParsedCatalogUrl& parsed) noexcept {
    return !parsed.is_ipv6 && (parsed.host == "localhost" || parsed.host == "127.0.0.1");
}

[[nodiscard]] bool IsRestrictedRedirectTargetHost(const ParsedCatalogUrl& parsed) noexcept {
    if (parsed.is_ipv6) {
        return !parsed.ipv6 || IsNonPublicIpv6(*parsed.ipv6);
    }
    if (parsed.ipv4) {
        return IsNonPublicIpv4(*parsed.ipv4);
    }
    std::string_view host_no_dot = parsed.host;
    while (!host_no_dot.empty() && host_no_dot.back() == '.') {
        host_no_dot.remove_suffix(1);
    }
    return host_no_dot == "localhost" || host_no_dot.ends_with(".localhost");
}

[[nodiscard]] std::string FormatTitleIdHex(u64 title_id) {
    static constexpr char kHexDigits[] = "0123456789ABCDEF";
    std::string out(16, '0');
    for (int i = 15; i >= 0; --i) {
        out[static_cast<std::size_t>(i)] = kHexDigits[title_id & 0xFU];
        title_id >>= 4U;
    }
    return out;
}

[[nodiscard]] std::string ExtractFormattedSectionName(std::string_view formatted_code) {
    const std::size_t nl = formatted_code.find('\n');
    const std::string_view first_line =
        nl == std::string_view::npos ? formatted_code : formatted_code.substr(0, nl);
    bool dummy_master = false;
    return StripOuterBrackets(first_line, dummy_master);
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
    const auto parsed = ParseCatalogUrl(raw_url);
    return parsed.has_value() && IsAllowedParsedCatalogUrl(*parsed);
}

bool IsAllowedCatalogRedirectUrl(std::string_view current_url, std::string_view target_url) {
    const auto current = ParseCatalogUrl(current_url);
    const auto target = ParseCatalogUrl(target_url);
    if (!current || !target || !IsAllowedParsedCatalogUrl(*current) ||
        !IsAllowedParsedCatalogUrl(*target)) {
        return false;
    }
    if (current->scheme == "https" && target->scheme != "https") {
        return false;
    }
    if (IsRestrictedRedirectTargetHost(*target)) {
        return IsLocalTestLoopbackOrigin(*current) && current->scheme == target->scheme &&
               current->host == target->host && current->effective_port == target->effective_port;
    }
    return true;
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

    nlohmann::ordered_json root;
    try {
        root = nlohmann::ordered_json::parse(json_text);
    } catch (const nlohmann::ordered_json::exception& ex) {
        result.error = std::string{"Malformed cheat database JSON: "} + ex.what();
        return result;
    }

    if (!root.is_object()) {
        result.error = "Cheat database JSON root must be an object.";
        return result;
    }

    result.catalog.title_id = *norm_tid;
    Core::Memory::TextCheatParser parser;
    std::unordered_map<std::string, std::size_t> build_index_by_id;

    for (const auto& [key, value] : root.items()) {
        if (key == "attribution") {
            result.catalog.attribution = ExtractAttribution(value);
            continue;
        }
        const auto norm_bid = NormalizeBuildId(key);
        if (!norm_bid || !value.is_object()) {
            continue;
        }

        BuildCheats* target_build = nullptr;
        if (const auto existing_it = build_index_by_id.find(*norm_bid);
            existing_it != build_index_by_id.end()) {
            target_build = &result.catalog.builds[existing_it->second];
        } else {
            const std::size_t idx = result.catalog.builds.size();
            result.catalog.builds.push_back(BuildCheats{.build_id = *norm_bid, .cheats = {}});
            build_index_by_id.emplace(*norm_bid, idx);
            target_build = &result.catalog.builds.back();
        }

        for (const auto& [cheat_key, cheat_val] : value.items()) {
            if (target_build->cheats.size() >= kMaxCheatsPerBuild) {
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

            const std::string section_name = ExtractFormattedSectionName(formatted);
            const bool duplicate = std::ranges::any_of(
                target_build->cheats, [&](const CheatItem& existing) {
                    return existing.is_master == is_master &&
                           (existing.name == display_name ||
                            ExtractFormattedSectionName(existing.code) == section_name);
                });
            if (duplicate) {
                continue;
            }

            target_build->cheats.push_back(CheatItem{
                .name = std::move(display_name),
                .code = std::move(formatted),
                .is_master = is_master,
            });
        }
    }

    std::erase_if(result.catalog.builds,
                  [](const BuildCheats& build) { return build.cheats.empty(); });
    for (auto& build : result.catalog.builds) {
        std::ranges::stable_sort(build.cheats, [](const CheatItem& a, const CheatItem& b) {
            if (a.is_master != b.is_master) {
                return a.is_master > b.is_master;
            }
            return a.name < b.name;
        });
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
                                         std::span<const std::string> disabled_addons,
                                         u64 parent_title_id) {
    const auto norm_tid = NormalizeTitleId(title_id);
    const auto norm_bid = NormalizeBuildId(build_id);
    if (load_root.empty() || !norm_tid || !norm_bid) {
        return 0;
    }

    const std::filesystem::path title_dir = load_root / PathFromUtf8(*norm_tid);
    std::error_code title_ec;
    const bool has_title_dir = std::filesystem::is_directory(title_dir, title_ec);

    std::filesystem::path parent_dir;
    bool has_parent_dir = false;
    if (parent_title_id != 0) {
        const std::string parent_hex = FormatTitleIdHex(parent_title_id);
        if (parent_hex != *norm_tid) {
            parent_dir = load_root / PathFromUtf8(parent_hex);
            std::error_code parent_ec;
            has_parent_dir = std::filesystem::is_directory(parent_dir, parent_ec);
            if (has_parent_dir && has_title_dir) {
                std::error_code eq_dir_ec;
                if (std::filesystem::equivalent(title_dir, parent_dir, eq_dir_ec) && !eq_dir_ec) {
                    has_parent_dir = false;
                }
            }
        }
    }
    if (!has_title_dir && !has_parent_dir) {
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
    const bool excluded_dir_exists =
        has_title_dir && std::filesystem::is_directory(excluded_dir, excl_exists_ec);
    const std::string upper_txt = *norm_bid + ".txt";
    const std::string lower_txt = ToLowerAscii(*norm_bid) + ".txt";

    // Track pack cheat filenames and top-level cheat_* files shadowed by `load/<title_id>` so
    // layered `load/<parent_title_id>` entries match `LayeredVfsDirectory` + `CreateCheatList`.
    struct ShadowedPackFiles {
        bool upper{false};
        bool lower{false};
    };
    std::unordered_map<std::string, ShadowedPackFiles> shadowed_packs;
    // Installing into `load/<title_id>/<excluded>/cheats/<BUILD_ID>.txt` shadows `<BUILD_ID>.txt`
    // in any same-named pack under `load/<parent_title_id>`.
    shadowed_packs[excluded].upper = true;
    std::unordered_set<std::string> shadowed_top_files;

    std::size_t total_opcodes = 0;

    const auto scan_title_root = [&](const std::filesystem::path& root_dir, bool is_primary_layer) {
        std::error_code iter_ec;
        for (const auto& entry : std::filesystem::directory_iterator(root_dir, iter_ec)) {
            if (iter_ec) {
                break;
            }
            const std::string entry_name = Common::FS::PathToUTF8String(entry.path().filename());
            if (disabled_set.contains(entry_name)) {
                continue;
            }
            std::error_code entry_ec;
            if (entry.is_directory(entry_ec)) {
                if (is_primary_layer) {
                    if (entry_name == excluded) {
                        continue;
                    }
                    if (excluded_dir_exists) {
                        std::error_code eq_ec;
                        if (std::filesystem::equivalent(entry.path(), excluded_dir, eq_ec) &&
                            !eq_ec) {
                            shadowed_packs[entry_name].upper = true;
                            shadowed_packs[entry_name].lower = true;
                            continue;
                        }
                    }
                }
                std::error_code sub_iter_ec;
                for (const auto& sub :
                     std::filesystem::directory_iterator(entry.path(), sub_iter_ec)) {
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
                    if (is_primary_layer && entry_name != excluded) {
                        std::error_code case_ec;
                        const bool case_insensitive_cheats_dir =
                            std::filesystem::exists(sub.path() / PathFromUtf8(upper_txt),
                                                    case_ec) &&
                            !case_ec &&
                            std::filesystem::exists(sub.path() / PathFromUtf8(lower_txt),
                                                    case_ec) &&
                            !case_ec &&
                            std::filesystem::equivalent(sub.path() / PathFromUtf8(upper_txt),
                                                        sub.path() / PathFromUtf8(lower_txt),
                                                        case_ec) &&
                            !case_ec;
                        if (case_insensitive_cheats_dir) {
                            shadowed_packs[entry_name].upper = true;
                            shadowed_packs[entry_name].lower = true;
                        }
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
                        const bool is_upper = (file_name == upper_txt);
                        if (!is_primary_layer) {
                            const auto shadow_it = shadowed_packs.find(entry_name);
                            if (shadow_it != shadowed_packs.end() &&
                                (is_upper ? shadow_it->second.upper : shadow_it->second.lower)) {
                                continue;
                            }
                        } else {
                            auto& flags = shadowed_packs[entry_name];
                            if (is_upper) {
                                flags.upper = true;
                            } else {
                                flags.lower = true;
                            }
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
                if (!is_primary_layer && shadowed_top_files.contains(entry_name)) {
                    continue;
                }
                if (is_primary_layer) {
                    shadowed_top_files.insert(entry_name);
                }
                total_opcodes += CountOpcodesInFile(entry.path());
            }
        }
    };

    if (has_title_dir) {
        scan_title_root(title_dir, true);
    }
    if (has_parent_dir) {
        scan_title_root(parent_dir, false);
    }
    return total_opcodes;
}

InstallResult InstallSelectedCheats(const std::filesystem::path& load_root,
                                    std::string_view title_id, std::string_view build_id,
                                    std::string_view pack_name,
                                    std::span<const CheatItem> selected_cheats,
                                    std::span<const std::string> disabled_addons,
                                    u64 parent_title_id) {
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

    const std::size_t other_opcodes = CountOtherEnabledPackOpcodes(
        load_root, *norm_tid, *norm_bid, safe_pack, disabled_addons, parent_title_id);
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
