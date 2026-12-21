// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/memory/cheat_engine.h"
#include "frontend_common/cheat_db.h"
#include "tests/common/temp_dir.h"

namespace {

using namespace FrontendCommon::CheatDb;

std::string ReadAllText(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

} // namespace

TEST_CASE("CheatDb normalizes Title IDs and Build IDs strictly", "[frontend_common][cheat_db]") {
    CHECK(NormalizeTitleId("01007ef00011e000") == std::optional<std::string>{"01007EF00011E000"});
    CHECK(NormalizeTitleId("  01007EF00011E000 \n") ==
          std::optional<std::string>{"01007EF00011E000"});
    CHECK_FALSE(NormalizeTitleId("0000000000000000").has_value());
    CHECK_FALSE(NormalizeTitleId("01007EF0").has_value());
    CHECK_FALSE(NormalizeTitleId("01007EF00011E00Z").has_value());

    CHECK(NormalizeBuildId("abcdef0123456789") == std::optional<std::string>{"ABCDEF0123456789"});
    CHECK(NormalizeBuildId(
              "abcdef0123456789000000000000000000000000000000000000000000000000") ==
          std::optional<std::string>{"ABCDEF0123456789"});
    CHECK_FALSE(NormalizeBuildId("0000000000000000").has_value());
    CHECK_FALSE(NormalizeBuildId("short").has_value());
    CHECK_FALSE(NormalizeBuildId("../../../etc/pas").has_value());
}

TEST_CASE("CheatDb sanitizes pack folder names against traversal and reserved names",
          "[frontend_common][cheat_db]") {
    CHECK(SanitizePackName("  My Cheats!  ") == "My Cheats!");
    CHECK(SanitizePackName("../../evil/pack") == "evil pack");
    CHECK(SanitizePackName("..") == "Online Cheats");
    CHECK(SanitizePackName("...") == "Online Cheats");
    CHECK(SanitizePackName("CON") == "Online Cheats");
    CHECK(SanitizePackName("nul.txt") == "Online Cheats");
    CHECK(SanitizePackName("   ") == "Online Cheats");
    CHECK(SanitizePackName(std::string(120, 'A')).size() == kMaxPackNameLength);

    // UTF-8 multi-byte character at boundary must not be split into invalid UTF-8.
    const std::string utf8_boundary = std::string(63, 'A') + "\xC3\xA9"; // 63 ASCII + 'é' (2 bytes)
    const std::string sanitized_utf8 = SanitizePackName(utf8_boundary);
    CHECK(sanitized_utf8 == std::string(63, 'A'));

    // Overlong UTF-8 sequences, UTF-16 surrogates, and > U+10FFFF codepoints must be rejected.
    CHECK(SanitizePackName("a\xC0\xAF"
                           "b") == "ab");
    CHECK(SanitizePackName("\xC0\xAF") == "Online Cheats");
    CHECK(SanitizePackName("a\xE0\x80\xAF"
                           "b") == "ab");
    CHECK(SanitizePackName("a\xF0\x80\x80\xAF"
                           "b") == "ab");
    CHECK(SanitizePackName("a\xED\xA0\x80"
                           "b\xED\xBF\xBF"
                           "c") == "abc");
    CHECK(SanitizePackName("a\xF4\x90\x80\x80"
                           "b\xF5\x80\x80\x80"
                           "c") == "abc");
    CHECK(SanitizePackName("Pack \xF0\x9F\x8E\xAE") == "Pack \xF0\x9F\x8E\xAE");
}

TEST_CASE("CheatDb builds HTTPS-safe catalog URLs and validates redirect targets",
          "[frontend_common][cheat_db]") {
    CHECK(BuildCatalogUrl(kDefaultDatabaseBaseUrl, "01007ef00011e000") ==
          std::optional<std::string>{
              "https://raw.githubusercontent.com/HamletDuFromage/switch-cheats-db/master/cheats/"
              "01007EF00011E000.json"});
    CHECK(BuildCatalogUrl("http://127.0.0.1:8080/cheats/", "01007ef00011e000") ==
          std::optional<std::string>{"http://127.0.0.1:8080/cheats/01007EF00011E000.json"});
    CHECK(BuildCatalogUrl("http://localhost:9000/cheats", "01007ef00011e000") ==
          std::optional<std::string>{"http://localhost:9000/cheats/01007EF00011E000.json"});
    CHECK_FALSE(BuildCatalogUrl("http://localhost.evil.com/cheats", "01007ef00011e000").has_value());
    CHECK_FALSE(BuildCatalogUrl("http://127.0.0.1.evil.com/cheats", "01007ef00011e000").has_value());
    CHECK_FALSE(BuildCatalogUrl("http://example.com/cheats", "01007ef00011e000").has_value());
    CHECK_FALSE(BuildCatalogUrl("file:///etc/passwd", "01007ef00011e000").has_value());
    CHECK_FALSE(BuildCatalogUrl("https://example.com/has space", "01007ef00011e000").has_value());
    CHECK(IsAllowedCatalogUrl("https://example.com/file.json"));
    CHECK(IsAllowedCatalogUrl("http://localhost:8080/file.json"));
    CHECK_FALSE(IsAllowedCatalogUrl("http://localhost.evil.com/file.json"));
    CHECK_FALSE(IsAllowedCatalogUrl("http://user@localhost/file.json"));

    // Redirect validation: reject https -> http downgrade and non-loopback -> loopback/private/
    // link-local SSRF redirects while allowing public HTTPS and same-origin loopback redirects.
    CHECK(IsAllowedCatalogRedirectUrl(
        "https://raw.githubusercontent.com/HamletDuFromage/switch-cheats-db/master/cheats/"
        "01007EF00011E000.json",
        "https://objects.githubusercontent.com/01007EF00011E000.json"));
    CHECK(IsAllowedCatalogRedirectUrl("http://127.0.0.1:8080/cheats/01007EF00011E000.json",
                                      "http://127.0.0.1:8080/v2/01007EF00011E000.json"));
    CHECK(IsAllowedCatalogRedirectUrl("http://127.0.0.1/a.json", "http://127.0.0.1/b.json"));
    CHECK(IsAllowedCatalogRedirectUrl("http://localhost:9000/a.json",
                                      "http://localhost:9000/b.json"));

    // Scheme downgrade https -> http (even to 127.0.0.1 / localhost) must be blocked.
    CHECK_FALSE(IsAllowedCatalogRedirectUrl("https://example.com/01007EF00011E000.json",
                                            "http://127.0.0.1:8080/admin"));
    CHECK_FALSE(IsAllowedCatalogRedirectUrl("https://example.com/01007EF00011E000.json",
                                            "http://localhost:8080/admin"));
    CHECK_FALSE(IsAllowedCatalogRedirectUrl("https://example.com/01007EF00011E000.json",
                                            "http://example.com/01007EF00011E000.json"));

    // Redirects from public hosts to loopback, unspecified, private, or link-local hosts blocked.
    CHECK_FALSE(IsAllowedCatalogRedirectUrl("https://example.com/a.json",
                                            "https://localhost/b.json"));
    CHECK_FALSE(IsAllowedCatalogRedirectUrl("https://example.com/a.json",
                                            "https://sub.localhost./b.json"));
    CHECK_FALSE(IsAllowedCatalogRedirectUrl("https://example.com/a.json",
                                            "https://127.0.0.1/b.json"));
    CHECK_FALSE(IsAllowedCatalogRedirectUrl("https://example.com/a.json",
                                            "https://127.255.0.2/b.json"));
    CHECK_FALSE(IsAllowedCatalogRedirectUrl("https://example.com/a.json",
                                            "https://[::1]/b.json"));
    CHECK_FALSE(IsAllowedCatalogRedirectUrl("https://example.com/a.json",
                                            "https://[::]/b.json"));
    CHECK_FALSE(IsAllowedCatalogRedirectUrl("https://example.com/a.json",
                                            "https://0.0.0.0/b.json"));
    CHECK_FALSE(IsAllowedCatalogRedirectUrl("https://example.com/a.json",
                                            "https://10.0.0.1/b.json"));
    CHECK_FALSE(IsAllowedCatalogRedirectUrl("https://example.com/a.json",
                                            "https://172.16.0.1/b.json"));
    CHECK_FALSE(IsAllowedCatalogRedirectUrl("https://example.com/a.json",
                                            "https://172.31.255.254/b.json"));
    CHECK(IsAllowedCatalogRedirectUrl("https://example.com/a.json",
                                      "https://172.32.0.1/b.json"));
    CHECK_FALSE(IsAllowedCatalogRedirectUrl("https://example.com/a.json",
                                            "https://192.168.1.1/b.json"));
    CHECK_FALSE(IsAllowedCatalogRedirectUrl("https://example.com/a.json",
                                            "https://169.254.169.254/latest/meta-data/"));
    CHECK_FALSE(IsAllowedCatalogRedirectUrl("https://example.com/a.json",
                                            "https://[fc00::1]/b.json"));
    CHECK_FALSE(IsAllowedCatalogRedirectUrl("https://example.com/a.json",
                                            "https://[fd12:3456::1]/b.json"));
    CHECK_FALSE(IsAllowedCatalogRedirectUrl("https://example.com/a.json",
                                            "https://[fe80::1]/b.json"));
    CHECK_FALSE(IsAllowedCatalogRedirectUrl("https://example.com/a.json",
                                            "https://[::ffff:127.0.0.1]/b.json"));
    CHECK_FALSE(IsAllowedCatalogRedirectUrl("https://example.com/a.json",
                                            "https://2130706433/b.json"));
    CHECK_FALSE(IsAllowedCatalogRedirectUrl("https://example.com/a.json",
                                            "https://0177.0.0.1/b.json"));
    // Cross-port loopback redirect is not same-origin and must be blocked.
    CHECK_FALSE(IsAllowedCatalogRedirectUrl("http://127.0.0.1:8080/a.json",
                                            "http://127.0.0.1:9090/b.json"));
}

TEST_CASE("CheatDb parses Switch cheat JSON, matches Build ID, and skips invalid entries",
          "[frontend_common][cheat_db]") {
    const std::string json = R"json({
        "attribution": {
            "source": "Community DB"
        },
        "ABCDEF0123456789": {
            "{Master Code}": "{Master Code}\n04000000 00001000 11223344\n",
            "[Infinite Health]": "[Infinite Health]\n04000000 00001234 00000063\n",
            "[Headerless Speed]": "04000000 00005678 00000002",
            "[Trailing Space]": "[Trailing Space] \t \n04000000 0000ABCD 00000001\n",
            "[Broken Entry]": "not valid opcodes at all",
            "[Utf8 Body]": "[Utf8 Body]\n\u2014 comment\n04000000 00001234 00000001\n",
            "[Multi Section]": "[Multi Section]\n04000000 00000010 00000001\n[Smuggled]\n04000000 00000020 00000002\n",
            "[NonString]": 42
        },
        "1122334455667788": {
            "[Alt Build Cheat]": "[Alt Build Cheat]\n04000000 00009999 00000001\n"
        },
        "not_a_build_id": {
            "[Ignored]": "[Ignored]\n04000000 00000001 00000001\n"
        }
    })json";

    const auto parsed = ParseTitleCatalogJson(json, "01007EF00011E000");
    REQUIRE(parsed.ok);
    CHECK(parsed.catalog.title_id == "01007EF00011E000");
    CHECK(parsed.catalog.attribution == "source: Community DB");
    CHECK(parsed.skipped_invalid_cheats == 4);
    REQUIRE(parsed.catalog.builds.size() == 2);

    const auto* matched = FindMatchingBuild(
        parsed.catalog, "abcdef0123456789000000000000000000000000000000000000000000000000");
    REQUIRE(matched != nullptr);
    REQUIRE(matched->cheats.size() == 4);
    // Master code sorted first.
    CHECK(matched->cheats[0].is_master);
    CHECK(matched->cheats[0].name == "Master Code");
    CHECK(matched->cheats[1].name == "Headerless Speed");
    CHECK(matched->cheats[2].name == "Infinite Health");
    CHECK(matched->cheats[3].name == "Trailing Space");
    CHECK(matched->cheats[3].code == "[Trailing Space] \t \n04000000 0000ABCD 00000001\n");

    CHECK(FindMatchingBuild(parsed.catalog, "FFFFFFFFFFFFFFFF") == nullptr);
}

TEST_CASE("CheatDb merges duplicate normalized 16-char and 64-char Build ID keys",
          "[frontend_common][cheat_db]") {
    const std::string json = R"json({
        "ABCDEF0123456789": {
            "{Master Code}": "{Master Code}\n04000000 00001000 11223344\n",
            "[Infinite Health]": "[Infinite Health]\n04000000 00001234 00000063\n"
        },
        "abcdef0123456789000000000000000000000000000000000000000000000000": {
            "[Infinite Health]": "[Infinite Health]\n04000000 00001234 00000099\n",
            "[Max Coins]": "[Max Coins]\n04000000 00002000 000003E7\n"
        },
        "abcdef0123456789": {
            "[Alias Key]": "[Max Coins]\n04000000 00002000 000003E7\n",
            "[Moon Jump]": "04000000 00003000 00000001"
        }
    })json";

    const auto parsed = ParseTitleCatalogJson(json, "01007EF00011E000");
    REQUIRE(parsed.ok);
    REQUIRE(parsed.catalog.builds.size() == 1);
    const auto& merged = parsed.catalog.builds.front();
    CHECK(merged.build_id == "ABCDEF0123456789");
    REQUIRE(merged.cheats.size() == 4);
    CHECK(merged.cheats[0].is_master);
    CHECK(merged.cheats[0].name == "Master Code");
    CHECK(merged.cheats[1].name == "Infinite Health");
    CHECK(merged.cheats[1].code == "[Infinite Health]\n04000000 00001234 00000063\n");
    CHECK(merged.cheats[2].name == "Max Coins");
    CHECK(merged.cheats[3].name == "Moon Jump");
}

TEST_CASE("CheatDb rejects malformed JSON and oversized payloads", "[frontend_common][cheat_db]") {
    CHECK_FALSE(ParseTitleCatalogJson("{broken json", "01007EF00011E000").ok);
    CHECK_FALSE(ParseTitleCatalogJson("[]", "01007EF00011E000").ok);
    CHECK_FALSE(ParseTitleCatalogJson("", "01007EF00011E000").ok);

    const std::string oversized =
        "{\"ABCDEF0123456789\":{}}" + std::string(kMaxCatalogBytes, ' ');
    CHECK_FALSE(ParseTitleCatalogJson(oversized, "01007EF00011E000").ok);
}

TEST_CASE("TextCheatParser handles non-ASCII UTF-8 bytes without crash or UB",
          "[frontend_common][cheat_db]") {
    const Core::Memory::TextCheatParser parser;

    const auto utf8_name = parser.Parse("[Caf\xC3\xA9 Cheat]\n04000000 00001234 00000001\n");
    REQUIRE(utf8_name.size() == 2);
    CHECK(std::string{utf8_name[1].definition.readable_name.data()} == "Caf\xC3\xA9 Cheat");

    CHECK(parser.Parse("[Utf8Comment]\n\xE2\x80\x94 comment\n04000000 00001234 00000001\n")
              .empty());
    CHECK(parser.Parse("[Utf8Hex]\n0400\xC3\xA9"
                       "00 00001234 00000001\n")
              .empty());
}

TEST_CASE("CheatDb installs selected cheats atomically and round-trips via TextCheatParser",
          "[frontend_common][cheat_db]") {
    Tests::TempDir tmp("lichii_cheat_db_test");
    const std::vector<CheatItem> cheats = {
        CheatItem{
            .name = "Infinite HP",
            .code = "[Infinite HP]\n04000000 00001234 00000063\n",
            .is_master = false,
        },
        CheatItem{
            .name = "Master",
            .code = "{Master}\n04000000 00001000 00000001\n",
            .is_master = true,
        },
    };

    const auto installed = InstallSelectedCheats(
        tmp.Path(), "01007ef00011e000", "abcdef0123456789", "../My Pack/Cheats", cheats);
    REQUIRE(installed.ok);
    CHECK(installed.pack_name == "My Pack Cheats");
    CHECK(installed.cheat_count == 2);
    CHECK(installed.installed_file == tmp.Path() / "01007EF00011E000" / "My Pack Cheats" /
                                          "cheats" / "ABCDEF0123456789.txt");
    REQUIRE(std::filesystem::exists(installed.installed_file));
    CHECK_FALSE(std::filesystem::exists(installed.installed_file.string() + ".tmp"));

    const std::string written = ReadAllText(installed.installed_file);
    const auto parsed = Core::Memory::TextCheatParser{}.Parse(written);
    REQUIRE(parsed.size() == 2);
    CHECK(parsed[0].definition.num_opcodes == 3);
    CHECK(std::string{parsed[1].definition.readable_name.data()} == "Infinite HP");
    CHECK(parsed[1].definition.opcodes[2] == 0x63);

    // Overwriting an existing cheat pack succeeds cleanly.
    const std::vector<CheatItem> updated = {cheats[0]};
    const auto reinstalled = InstallSelectedCheats(
        tmp.Path(), "01007EF00011E000", "ABCDEF0123456789", "../My Pack/Cheats", updated);
    REQUIRE(reinstalled.ok);
    CHECK(reinstalled.cheat_count == 1);
    CHECK(reinstalled.opcode_count == 3);

    // Reject a selection whose combined VM opcodes exceed MaximumProgramOpcodeCount (1024 words).
    // Each line "04000000 00001234 00000001" is 3 opcode words; 85 lines = 255 words per cheat.
    std::string big_body;
    for (int line = 0; line < 85; ++line) {
        big_body += "04000000 00001234 00000001\n";
    }
    std::vector<CheatItem> too_large;
    for (int idx = 0; idx < 5; ++idx) {
        too_large.push_back(CheatItem{
            .name = "Big_" + std::to_string(idx),
            .code = "[Big_" + std::to_string(idx) + "]\n" + big_body,
            .is_master = false,
        });
    }
    const auto rejected_single = InstallSelectedCheats(
        tmp.Path(), "01007EF00011E000", "ABCDEF0123456789", "Huge Pack", too_large);
    CHECK_FALSE(rejected_single.ok);

    // Four 255-word cheats = 1020 words fits on its own, but combined with existing 3-word pack
    // (1023) fits, whereas adding a 6-word pack pushes total to 1026 > 1024 and is rejected.
    std::vector<CheatItem> four_big(too_large.begin(), too_large.begin() + 4);
    const auto pack_a = InstallSelectedCheats(
        tmp.Path(), "01007EF00011E000", "1122334455667788", "Pack A", four_big);
    REQUIRE(pack_a.ok);
    CHECK(pack_a.opcode_count == 1020);

    const std::vector<CheatItem> six_word_pack = {
        CheatItem{
            .name = "OverflowPack",
            .code = "[OverflowPack]\n04000000 00001234 00000001\n04000000 00001238 00000002\n",
            .is_master = false,
        },
    };
    const auto rejected_combined = InstallSelectedCheats(
        tmp.Path(), "01007EF00011E000", "1122334455667788", "Pack B", six_word_pack);
    CHECK_FALSE(rejected_combined.ok);

    // If Pack A is disabled, Pack B installs cleanly.
    const std::vector<std::string> disabled{"Pack A"};
    const auto allowed_when_disabled = InstallSelectedCheats(
        tmp.Path(), "01007EF00011E000", "1122334455667788", "Pack B", six_word_pack, disabled);
    CHECK(allowed_when_disabled.ok);

    // Replacing an existing 1020-word pack in place must exclude the target directory on all OSes.
    const auto replaced_exact_pack = InstallSelectedCheats(
        tmp.Path(), "01007EF00011E000", "1122334455667788", "Pack A", four_big,
        std::vector<std::string>{"Pack B"});
    CHECK(replaced_exact_pack.ok);

    // Replacing using different casing ("pack a" vs "Pack A"): on case-insensitive volumes
    // (Windows/macOS), both resolve to the same directory and must succeed (1020 words); on
    // case-sensitive volumes (Linux ext4), they are distinct directories (2040 words > 1024).
    std::error_code eq_ec;
    const bool case_insensitive_fs =
        std::filesystem::equivalent(tmp.Path() / "01007EF00011E000" / "Pack A",
                                    tmp.Path() / "01007EF00011E000" / "pack a", eq_ec) &&
        !eq_ec;
    const auto replaced_different_case = InstallSelectedCheats(
        tmp.Path(), "01007EF00011E000", "1122334455667788", "pack a", four_big,
        std::vector<std::string>{"Pack B"});
    CHECK(replaced_different_case.ok == case_insensitive_fs);

    // Differently-cased <build_id>.txt inside the target pack is detected and cleaned up on
    // install so case-sensitive filesystems never retain both upper and lower files.
    const auto case_cheats_dir = tmp.Path() / "01007EF00011E000" / "CasePack" / "cheats";
    std::filesystem::create_directories(case_cheats_dir);
    {
        std::ofstream lower_out(case_cheats_dir / "fedcba9876543210.txt", std::ios::binary);
        lower_out << "[OldLower]\n04000000 00001234 00000001\n";
    }
    const auto found_existing = FindExistingCheatFilePath(
        tmp.Path(), "01007EF00011E000", "FEDCBA9876543210", "CasePack");
    REQUIRE(found_existing.has_value());
    CHECK(std::filesystem::exists(*found_existing));

    const auto replaced_case_file = InstallSelectedCheats(
        tmp.Path(), "01007EF00011E000", "FEDCBA9876543210", "CasePack", updated);
    REQUIRE(replaced_case_file.ok);
    std::size_t file_count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(case_cheats_dir)) {
        if (entry.is_regular_file()) {
            ++file_count;
        }
    }
    CHECK(file_count == 1);
    CHECK(CountOtherEnabledPackOpcodes(tmp.Path(), "01007EF00011E000", "fedcba9876543210",
                                       "DifferentPack") == 3);
}

TEST_CASE("CheatDb rejects multi-section catalog rows before TextCheatParser allocation",
          "[frontend_common][cheat_db]") {
    std::string huge_multi_section;
    huge_multi_section.reserve(600000U * 5U);
    for (int i = 0; i < 600000; ++i) {
        huge_multi_section += "[A]\\n";
    }

    const std::string json =
        std::string{R"({"ABCDEF0123456789":{)"} +
        R"("{Master}":"{Master}\n04000000 00001000 11223344\n",)" +
        R"("[Heal {HP}]":"[Heal {HP}]\n04000000 00001234 00000001\n",)" +
        R"("[HugeSpam]":")" + huge_multi_section + R"(",)" +
        R"("[InlineSpam]":"[A][B]\n04000000 00001234 00000001\n"})" + "}";

    const auto parsed = ParseTitleCatalogJson(json, "01007EF00011E000");
    REQUIRE(parsed.ok);
    CHECK(parsed.skipped_invalid_cheats == 2);
    REQUIRE(parsed.catalog.builds.size() == 1);
    REQUIRE(parsed.catalog.builds[0].cheats.size() == 2);
    CHECK(parsed.catalog.builds[0].cheats[0].is_master);
    CHECK(parsed.catalog.builds[0].cheats[1].name == "Heal {HP}");
}

TEST_CASE("CheatDb matches exact .txt cheat filenames and deduplicates hardlinked files",
          "[frontend_common][cheat_db]") {
    Tests::TempDir tmp("lichii_cheat_db_ext_hardlink");
    const std::filesystem::path title_dir = tmp.Path() / "01007EF00011E000";

    const auto write_file = [](const std::filesystem::path& path, std::string_view text) {
        std::filesystem::create_directories(path.parent_path());
        std::ofstream out(path, std::ios::binary);
        REQUIRE(out.good());
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
    };

    // Uppercase and mixed-case extensions must be ignored.
    write_file(title_dir / "PackUpperExt" / "cheats" / "ABCDEF0123456789.TXT",
               "[UpperExt]\n04000000 00001234 00000001\n");
    write_file(title_dir / "PackMixedExt" / "cheats" / "abcdef0123456789.Txt",
               "[MixedExt]\n04000000 00001234 00000001\n");
    CHECK(CountOtherEnabledPackOpcodes(tmp.Path(), "01007EF00011E000", "ABCDEF0123456789",
                                       "Excluded") == 0);

    // Lowercase <build_id>.txt with lowercase .txt is counted.
    write_file(title_dir / "PackLowerTxt" / "cheats" / "abcdef0123456789.txt",
               "[LowerTxt]\n04000000 00001234 00000001\n04000000 00001238 00000002\n");
    CHECK(CountOtherEnabledPackOpcodes(tmp.Path(), "01007EF00011E000", "ABCDEF0123456789",
                                       "Excluded") == 6);

    // Hardlinked uppercase + lowercase .txt inside the same pack must be counted once.
    const std::filesystem::path hl_cheats_dir = title_dir / "PackHardlink" / "cheats";
    const std::filesystem::path hl_upper = hl_cheats_dir / "11223344556677AA.txt";
    const std::filesystem::path hl_lower = hl_cheats_dir / "11223344556677aa.txt";
    write_file(hl_upper, "[Hardlinked]\n04000000 00001234 00000001\n");
    std::error_code link_ec;
    std::filesystem::create_hard_link(hl_upper, hl_lower, link_ec);
    CHECK(CountOtherEnabledPackOpcodes(tmp.Path(), "01007EF00011E000", "11223344556677AA",
                                       "Excluded") == 3);

    // Distinct uppercase + lowercase .txt on case-sensitive volumes are both counted.
    const std::filesystem::path distinct_dir = title_dir / "PackDistinctCase" / "cheats";
    const std::filesystem::path dist_upper = distinct_dir / "22334455667788BB.txt";
    const std::filesystem::path dist_lower = distinct_dir / "22334455667788bb.txt";
    write_file(dist_upper, "[Upper]\n04000000 00001234 00000001\n");
    std::error_code exists_ec;
    if (!std::filesystem::exists(dist_lower, exists_ec)) {
        write_file(dist_lower,
                   "[Lower]\n04000000 00001234 00000001\n04000000 00001238 00000002\n");
        CHECK(CountOtherEnabledPackOpcodes(tmp.Path(), "01007EF00011E000", "22334455667788BB",
                                           "Excluded") == 9);
    }
}

TEST_CASE("CheatDb fails cleanly before replacing if cheats directory cannot be enumerated",
          "[frontend_common][cheat_db]") {
    Tests::TempDir tmp("lichii_cheat_db_enum_err");
    const std::vector<CheatItem> initial = {
        CheatItem{
            .name = "Initial",
            .code = "[Initial]\n04000000 00001234 00000001\n",
            .is_master = false,
        },
    };
    const auto first_install = InstallSelectedCheats(
        tmp.Path(), "01007EF00011E000", "FEDCBA9876543210", "ErrorPack", initial);
    REQUIRE(first_install.ok);

    const std::filesystem::path cheats_dir = first_install.installed_file.parent_path();
    std::error_code perm_ec;
    std::filesystem::permissions(cheats_dir, std::filesystem::perms::none,
                                 std::filesystem::perm_options::replace, perm_ec);
    if (!perm_ec) {
        std::error_code probe_ec;
        std::filesystem::directory_iterator probe(cheats_dir, probe_ec);
        if (probe_ec) {
            const std::vector<CheatItem> replacement = {
                CheatItem{
                    .name = "Replacement",
                    .code = "[Replacement]\n04000000 00005678 00000002\n",
                    .is_master = false,
                },
            };
            const auto failed = InstallSelectedCheats(
                tmp.Path(), "01007EF00011E000", "FEDCBA9876543210", "ErrorPack", replacement);
            CHECK_FALSE(failed.ok);
            CHECK_FALSE(failed.error.empty());

            std::filesystem::permissions(cheats_dir, std::filesystem::perms::owner_all,
                                         std::filesystem::perm_options::replace, perm_ec);
            CHECK(ReadAllText(first_install.installed_file).find("[Initial]") != std::string::npos);
        } else {
            std::filesystem::permissions(cheats_dir, std::filesystem::perms::owner_all,
                                         std::filesystem::perm_options::replace, perm_ec);
        }
    }
}

TEST_CASE("CheatDb counts inherited parent-title cheat opcodes matching PatchManager layering",
          "[frontend_common][cheat_db]") {
    Tests::TempDir tmp("lichii_cheat_db_parent_title");
    constexpr u64 kParentTid = 0x01007EF00011E000ULL;
    constexpr std::string_view kParentTidHex = "01007EF00011E000";
    constexpr std::string_view kChildTidHex = "01007EF00011E001";
    constexpr std::string_view kBuildId = "ABCDEF0123456789";

    std::string big_body;
    for (int line = 0; line < 85; ++line) {
        big_body += "04000000 00001234 00000001\n";
    }
    std::vector<CheatItem> four_big;
    for (int idx = 0; idx < 4; ++idx) {
        four_big.push_back(CheatItem{
            .name = "ParentBig_" + std::to_string(idx),
            .code = "[ParentBig_" + std::to_string(idx) + "]\n" + big_body,
            .is_master = false,
        });
    }

    // Install 1020 opcodes under load/<parent_title_id>/ParentPack even before load/<child> exists.
    const auto parent_install =
        InstallSelectedCheats(tmp.Path(), kParentTidHex, kBuildId, "ParentPack", four_big);
    REQUIRE(parent_install.ok);
    CHECK(parent_install.opcode_count == 1020);

    CHECK(CountOtherEnabledPackOpcodes(tmp.Path(), kChildTidHex, kBuildId, "ChildPack", {},
                                       kParentTid) == 1020);
    CHECK(CountOtherEnabledPackOpcodes(tmp.Path(), kChildTidHex, kBuildId, "ChildPack",
                                       std::vector<std::string>{"ParentPack"}, kParentTid) == 0);

    // Installing a 6-opcode pack on the child title exceeds 1024 when inherited ParentPack is
    // enabled, but succeeds when ParentPack is disabled.
    const std::vector<CheatItem> six_word_pack = {
        CheatItem{
            .name = "ChildOverflow",
            .code = "[ChildOverflow]\n04000000 00001234 00000001\n04000000 00001238 00000002\n",
            .is_master = false,
        },
    };
    const auto rejected_with_parent = InstallSelectedCheats(
        tmp.Path(), kChildTidHex, kBuildId, "ChildPack", six_word_pack, {}, kParentTid);
    CHECK_FALSE(rejected_with_parent.ok);

    const auto allowed_parent_disabled = InstallSelectedCheats(
        tmp.Path(), kChildTidHex, kBuildId, "ChildPack", six_word_pack,
        std::vector<std::string>{"ParentPack"}, kParentTid);
    REQUIRE(allowed_parent_disabled.ok);
    CHECK(allowed_parent_disabled.combined_opcode_count == 6);

    // A same-named pack on child shadows `<BUILD_ID>.txt` from parent instead of double-counting.
    const std::vector<CheatItem> three_word_pack = {
        CheatItem{
            .name = "ChildOverride",
            .code = "[ChildOverride]\n04000000 00001234 00000001\n",
            .is_master = false,
        },
    };
    const auto override_install = InstallSelectedCheats(
        tmp.Path(), kChildTidHex, kBuildId, "ParentPack", three_word_pack, {}, kParentTid);
    REQUIRE(override_install.ok);
    CHECK(override_install.combined_opcode_count == 9);
    CHECK(CountOtherEnabledPackOpcodes(tmp.Path(), kChildTidHex, kBuildId, "OtherPack", {},
                                       kParentTid) == 9);
}
