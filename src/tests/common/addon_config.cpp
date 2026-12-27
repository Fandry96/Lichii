// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include "common/mod_sets.h"
#include "common/settings.h"
#include "frontend_common/config.h"

namespace {

constexpr u64 OcarinaTitleId = 0x0400486024DEC000;
constexpr const char* DynamicFps = "Dynamic FPS by Dark (built-in)";
constexpr const char* MaxResolution = "Max Resolution (built-in)";

class AddonConfig final : public Config {
public:
    AddonConfig() {
        config = std::make_unique<CSimpleIniA>();
    }

    using Config::ReadDisabledAddOnValues;
    using Config::ReadModSetValues;
    using Config::SaveDisabledAddOnValues;
    using Config::SaveModSetValues;

    std::string Serialize() const {
        std::string data;
        REQUIRE(config->Save(data) >= 0);
        return data;
    }

    void Load(const std::string& data) {
        config = std::make_unique<CSimpleIniA>();
        REQUIRE(config->LoadData(data) >= 0);
        ReadDisabledAddOnValues();
        ReadModSetValues();
    }

private:
    void ReloadAllValues() override {}
    void SaveAllValues() override {}
    void ReadHidbusValues() override {}
    void ReadDebugControlValues() override {}
    void ReadPathValues() override {}
    void ReadShortcutValues() override {}
    void ReadUIValues() override {}
    void ReadUIGamelistValues() override {}
    void ReadUILayoutValues() override {}
    void ReadMultiplayerValues() override {}
    void SaveHidbusValues() override {}
    void SaveDebugControlValues() override {}
    void SavePathValues() override {}
    void SaveShortcutValues() override {}
    void SaveUIValues() override {}
    void SaveUIGamelistValues() override {}
    void SaveUILayoutValues() override {}
    void SaveMultiplayerValues() override {}
    std::vector<Settings::BasicSetting*>& FindRelevantList(Settings::Category category) override {
        return Settings::values.linkage.by_category[category];
    }
};

struct AddonSettingsScope {
    AddonSettingsScope()
        : disabled{std::exchange(Settings::values.disabled_addons, {})},
          mod_sets{std::exchange(Settings::values.mod_sets, {})} {}

    ~AddonSettingsScope() {
        Settings::values.disabled_addons = std::move(disabled);
        Settings::values.mod_sets = std::move(mod_sets);
    }

    decltype(Settings::values.disabled_addons) disabled;
    decltype(Settings::values.mod_sets) mod_sets;
};

} // namespace

TEST_CASE("Built-in Add-On disabling survives repeated config saves and loads", "[addon_config]") {
    AddonSettingsScope scope;
    AddonConfig config;
    Settings::values.disabled_addons[OcarinaTitleId] = {MaxResolution, DynamicFps};

    for (int i = 0; i < 3; ++i) {
        config.SaveDisabledAddOnValues();
        const auto saved = config.Serialize();
        Settings::values.disabled_addons.clear();
        config.Load(saved);
        REQUIRE(Settings::values.disabled_addons.at(OcarinaTitleId) ==
                std::vector<std::string>{MaxResolution, DynamicFps});
    }

    Settings::values.disabled_addons[OcarinaTitleId] = {DynamicFps};
    config.SaveDisabledAddOnValues();
    const auto disabled = config.Serialize();
    Settings::values.disabled_addons.clear();
    config.Load(disabled);
    REQUIRE(Settings::values.disabled_addons.at(OcarinaTitleId) ==
            std::vector<std::string>{DynamicFps});
    for (int i = 0; i < 3; ++i) {
        Settings::values.disabled_addons[OcarinaTitleId].clear();
        config.SaveDisabledAddOnValues();
        const auto enabled = config.Serialize();
        Settings::values.disabled_addons[OcarinaTitleId] = {MaxResolution, DynamicFps};
        config.Load(enabled);
        REQUIRE(Settings::values.disabled_addons.at(OcarinaTitleId).empty());
    }
}

TEST_CASE("Legacy Add-On configs retain default-on built-ins", "[addon_config]") {
    AddonSettingsScope scope;
    AddonConfig config;
    config.Load("[DisabledAddOns]\nsize=0\n");
    REQUIRE(Settings::values.disabled_addons.empty());
    config.SaveDisabledAddOnValues();
    config.Load(config.Serialize());
    REQUIRE(Settings::values.disabled_addons.empty());
    REQUIRE(Settings::values.mod_sets.empty());
}

TEST_CASE("Mod sets normalize, match, upsert, rename, and delete cleanly", "[addon_config]") {
    std::vector<Common::ModSet> sets;
    REQUIRE_FALSE(Common::UpsertModSet(sets, "   ", {}));
    REQUIRE(sets.empty());

    REQUIRE(Common::UpsertModSet(sets, "  Vanilla 60 FPS  ", {MaxResolution, DynamicFps, MaxResolution}));
    REQUIRE(sets.size() == 1);
    CHECK(sets[0].name == "Vanilla 60 FPS");
    const std::vector<std::string> expected_both{DynamicFps, MaxResolution};
    CHECK(sets[0].disabled_addons == expected_both);

    // Matching is order-independent.
    const std::vector<std::string> reversed{MaxResolution, DynamicFps};
    CHECK(Common::FindMatchingModSet(sets, reversed) == std::optional<std::size_t>{0});
    CHECK_FALSE(Common::FindMatchingModSet(sets, std::vector<std::string>{DynamicFps}).has_value());

    // Case-insensitive overwrite updates the existing entry in place.
    REQUIRE(Common::UpsertModSet(sets, "vanilla 60 fps", {DynamicFps}));
    REQUIRE(sets.size() == 1);
    CHECK(sets[0].name == "vanilla 60 fps");
    CHECK(sets[0].disabled_addons == std::vector<std::string>{DynamicFps});

    // Add second set, test rename collision rejection, rename success, and delete.
    REQUIRE(Common::UpsertModSet(sets, "HD Textures", {}));
    REQUIRE(sets.size() == 2);
    CHECK_FALSE(Common::RenameModSet(sets, "HD Textures", "VANILLA 60 FPS"));
    CHECK_FALSE(Common::RenameModSet(sets, "HD Textures", "   "));
    REQUIRE(Common::RenameModSet(sets, "HD Textures", "HD + Ultrawide"));
    CHECK(sets[1].name == "HD + Ultrawide");

    // Regular vs off-by-default add-on enablement check.
    CHECK(Common::IsAddonEnabledInSet(sets[0].disabled_addons, "NewMod", false));
    CHECK_FALSE(Common::IsAddonEnabledInSet(sets[0].disabled_addons, DynamicFps, false));
    const std::vector<std::string> with_opt_in{"+OptionalPatch"};
    CHECK(Common::IsAddonEnabledInSet(with_opt_in, "OptionalPatch", true, "+OptionalPatch"));
    CHECK_FALSE(Common::IsAddonEnabledInSet(sets[0].disabled_addons, "OptionalPatch", true,
                                            "+OptionalPatch"));

    REQUIRE(Common::DeleteModSet(sets, "VANILLA 60 FPS"));
    REQUIRE(sets.size() == 1);
    CHECK(sets[0].name == "HD + Ultrawide");
    CHECK_FALSE(Common::DeleteModSet(sets, "Missing"));
}

TEST_CASE("Per-game Mod Sets survive repeated config saves and loads", "[addon_config]") {
    AddonSettingsScope scope;
    AddonConfig config;
    constexpr u64 SecondTitleId = 0x0100000000010000;

    Common::UpsertModSet(Settings::values.mod_sets[OcarinaTitleId], "Vanilla 60",
                         {MaxResolution});
    Common::UpsertModSet(Settings::values.mod_sets[OcarinaTitleId], "All On", {});
    Common::UpsertModSet(Settings::values.mod_sets[SecondTitleId], "Randomizer",
                         {"BaseMod", "Update@131072"});

    for (int i = 0; i < 3; ++i) {
        config.SaveModSetValues();
        const auto saved = config.Serialize();
        Settings::values.mod_sets.clear();
        config.Load(saved);
        REQUIRE(Settings::values.mod_sets.size() == 2);
        REQUIRE(Settings::values.mod_sets.at(OcarinaTitleId).size() == 2);
        CHECK(Settings::values.mod_sets.at(OcarinaTitleId)[0].name == "Vanilla 60");
        CHECK(Settings::values.mod_sets.at(OcarinaTitleId)[0].disabled_addons ==
              std::vector<std::string>{MaxResolution});
        CHECK(Settings::values.mod_sets.at(OcarinaTitleId)[1].name == "All On");
        CHECK(Settings::values.mod_sets.at(OcarinaTitleId)[1].disabled_addons.empty());
        REQUIRE(Settings::values.mod_sets.at(SecondTitleId).size() == 1);
        CHECK(Settings::values.mod_sets.at(SecondTitleId)[0].name == "Randomizer");
        const std::vector<std::string> expected_second{"BaseMod", "Update@131072"};
        CHECK(Settings::values.mod_sets.at(SecondTitleId)[0].disabled_addons == expected_second);
    }

    // Deleting all mod sets clears [ModSets] cleanly on reload.
    Settings::values.mod_sets.clear();
    config.SaveModSetValues();
    config.Load(config.Serialize());
    REQUIRE(Settings::values.mod_sets.empty());
}

TEST_CASE("Mod Set names round-trip slashes, backslashes, quotes, and percents losslessly",
          "[addon_config]") {
    AddonSettingsScope scope;
    AddonConfig config;

    for (const std::string& sample : {std::string{"Fast\\Safe"}, std::string{"Fast/Safe"},
                                      std::string{"\"Quoted\""}, std::string{"100% Speed"}}) {
        const auto encoded = Common::EncodeModSetConfigName(sample);
        CHECK(encoded.find('\\') == std::string::npos);
        CHECK(encoded.find('/') == std::string::npos);
        CHECK(encoded.find('"') == std::string::npos);
        CHECK(Common::DecodeModSetConfigName(encoded) == sample);
    }

    CHECK(Common::EncodeModSetConfigName("Fast\\Safe") !=
          Common::EncodeModSetConfigName("Fast/Safe"));

    Common::UpsertModSet(Settings::values.mod_sets[OcarinaTitleId], "Fast\\Safe",
                         {MaxResolution, "HD\"Pack"});
    Common::UpsertModSet(Settings::values.mod_sets[OcarinaTitleId], "Fast/Safe",
                         {DynamicFps, "100% Speed\\Alt"});

    config.SaveModSetValues();
    const auto saved = config.Serialize();
    Settings::values.mod_sets.clear();
    config.Load(saved);

    REQUIRE(Settings::values.mod_sets.contains(OcarinaTitleId));
    const auto& loaded = Settings::values.mod_sets.at(OcarinaTitleId);
    REQUIRE(loaded.size() == 2);
    CHECK(loaded[0].name == "Fast\\Safe");
    const std::vector<std::string> expected_first{"HD\"Pack", MaxResolution};
    CHECK(loaded[0].disabled_addons == expected_first);
    CHECK(loaded[1].name == "Fast/Safe");
    const std::vector<std::string> expected_second{"100% Speed\\Alt", DynamicFps};
    CHECK(loaded[1].disabled_addons == expected_second);
}

TEST_CASE("Mod Set disabled add-ons keep leading and trailing whitespace",
          "[addon_config]") {
    AddonSettingsScope scope;
    AddonConfig config;

    CHECK(Common::EncodeModSetConfigName(" HD Pack ") == "%20HD Pack%20");
    CHECK(Common::EncodeModSetConfigName("\tTabbed\t") == "%09Tabbed%09");
    CHECK(Common::EncodeModSetConfigName("Inner  Spaces") == "Inner  Spaces");
    CHECK(Common::DecodeModSetConfigName("%20HD Pack%20") == " HD Pack ");

    const std::string padded_mod{" HD Pack "};
    const std::string tabbed_mod{"\tTabbed\t"};
    Common::UpsertModSet(Settings::values.mod_sets[OcarinaTitleId], "Padded Set",
                         {padded_mod, tabbed_mod});

    for (int i = 0; i < 2; ++i) {
        config.SaveModSetValues();
        const auto saved = config.Serialize();
        Settings::values.mod_sets.clear();
        config.Load(saved);

        REQUIRE(Settings::values.mod_sets.contains(OcarinaTitleId));
        const auto& loaded = Settings::values.mod_sets.at(OcarinaTitleId);
        REQUIRE(loaded.size() == 1);
        CHECK(loaded[0].name == "Padded Set");
        const auto& disabled = loaded[0].disabled_addons;
        REQUIRE(disabled.size() == 2);
        CHECK(std::find(disabled.begin(), disabled.end(), padded_mod) != disabled.end());
        CHECK(std::find(disabled.begin(), disabled.end(), tabbed_mod) != disabled.end());
    }
}

TEST_CASE("Mod set matching tolerates removed mods no longer present in the UI", "[addon_config]") {
    std::vector<Common::ModSet> sets;
    REQUIRE(Common::UpsertModSet(sets, "With Removed Mod", {DynamicFps, "RemovedMod"}));
    const std::vector<std::string> known_keys{DynamicFps, MaxResolution};
    const std::vector<std::string> current_disabled{DynamicFps};
    CHECK(Common::FindMatchingModSetForKeys(sets, current_disabled, known_keys) ==
          std::optional<std::size_t>{0});
}

TEST_CASE("Saving shrunk or deleted Mod Sets leaves zero orphaned INI keys", "[addon_config]") {
    AddonSettingsScope scope;
    AddonConfig config;
    constexpr u64 SecondTitleId = 0x0100000000010000;

    Common::UpsertModSet(Settings::values.mod_sets[OcarinaTitleId], "First Set",
                         {MaxResolution, DynamicFps, "OrphanDisabledMod"},
                         {MaxResolution, DynamicFps, "OrphanDisabledMod", "OrphanKnownMod"});
    Common::UpsertModSet(Settings::values.mod_sets[OcarinaTitleId], "Second Set",
                         {"OrphanSetTwoMod"}, {"OrphanSetTwoMod", "OrphanSetTwoKnown"});
    Common::UpsertModSet(Settings::values.mod_sets[SecondTitleId], "Third Set",
                         {"OrphanSetThreeMod"}, {"OrphanSetThreeMod"});
    config.SaveModSetValues();

    const auto initial = config.Serialize();
    REQUIRE(initial.find("3\\title_id") != std::string::npos);
    REQUIRE(initial.find("OrphanDisabledMod") != std::string::npos);
    REQUIRE(initial.find("OrphanKnownMod") != std::string::npos);

    // Shrink from 3 mod sets (first with 3 disabled + 4 known entries) to 1 mod set with 1 each.
    Settings::values.mod_sets.clear();
    Common::UpsertModSet(Settings::values.mod_sets[OcarinaTitleId], "First Set", {MaxResolution},
                         {MaxResolution});
    config.SaveModSetValues();

    const auto shrunk = config.Serialize();
    CHECK(shrunk.find("2\\") == std::string::npos);
    CHECK(shrunk.find("3\\") == std::string::npos);
    CHECK(shrunk.find("1\\disabled\\2\\") == std::string::npos);
    CHECK(shrunk.find("1\\disabled\\3\\") == std::string::npos);
    CHECK(shrunk.find("1\\known_addons\\2\\") == std::string::npos);
    CHECK(shrunk.find("1\\known_addons\\3\\") == std::string::npos);
    CHECK(shrunk.find("1\\known_addons\\4\\") == std::string::npos);
    CHECK(shrunk.find("Second Set") == std::string::npos);
    CHECK(shrunk.find("Third Set") == std::string::npos);
    CHECK(shrunk.find("OrphanDisabledMod") == std::string::npos);
    CHECK(shrunk.find("OrphanKnownMod") == std::string::npos);
    CHECK(shrunk.find("OrphanSetTwoMod") == std::string::npos);
    CHECK(shrunk.find("OrphanSetTwoKnown") == std::string::npos);
    CHECK(shrunk.find("OrphanSetThreeMod") == std::string::npos);

    Settings::values.mod_sets.clear();
    config.Load(shrunk);
    REQUIRE(Settings::values.mod_sets.size() == 1);
    REQUIRE(Settings::values.mod_sets.at(OcarinaTitleId).size() == 1);
    CHECK(Settings::values.mod_sets.at(OcarinaTitleId)[0].disabled_addons ==
          std::vector<std::string>{MaxResolution});
    CHECK(Settings::values.mod_sets.at(OcarinaTitleId)[0].known_addons ==
          std::vector<std::string>{MaxResolution});

    // Clear all mod sets and verify zero array entries remain under [ModSets].
    Settings::values.mod_sets.clear();
    config.SaveModSetValues();
    const auto cleared = config.Serialize();
    CHECK(cleared.find("1\\") == std::string::npos);
    CHECK(cleared.find("First Set") == std::string::npos);
    CHECK(cleared.find(MaxResolution) == std::string::npos);

    config.Load(cleared);
    CHECK(Settings::values.mod_sets.empty());
}

TEST_CASE("Mod set addon state helpers enforce update mutual exclusion, opt-ins, and matching",
          "[addon_config]") {
    const std::vector<Common::ModSetAddon> addons{
        {.key = "Update@131072", .enabled = true, .is_update = true},
        {.key = "Update@65536", .enabled = false, .is_update = true},
        {.key = DynamicFps, .enabled = false},
        {.key = "OptionalPatch",
         .enabled = true,
         .off_by_default = true,
         .enabled_key = "+OptionalPatch"},
    };

    // Stored disabled list and known keys encode regular disabled + off_by_default opt-ins.
    const std::vector<std::string> expected_stored{"+OptionalPatch", DynamicFps, "Update@65536"};
    CHECK(Common::ComputeStoredDisabledAddons(addons) == expected_stored);

    const std::vector<std::string> expected_known{
        "+OptionalPatch", DynamicFps, "OptionalPatch", "Update@131072", "Update@65536"};
    CHECK(Common::CollectKnownStoredAddonKeys(addons) == expected_known);

    // Selecting a set that does not disable either update enables only the first Update.
    const std::vector<std::string> two_updates_unblocked{DynamicFps};
    CHECK(Common::ResolveModSetAddonStates(addons, two_updates_unblocked) ==
          std::vector<bool>{true, false, false, false});

    // Selecting a set that disables the first update and opts in OptionalPatch enables the second.
    const std::vector<std::string> second_update_with_opt_in{"Update@131072", "+OptionalPatch"};
    CHECK(Common::ResolveModSetAddonStates(addons, second_update_with_opt_in) ==
          std::vector<bool>{false, true, true, true});

    // Empty enabled_key never matches an off_by_default item.
    CHECK_FALSE(Common::IsAddonEnabledInSet(std::vector<std::string>{""}, "OptionalPatch", true,
                                            ""));

    // Preferred active set name breaks ties when a removed mod distinguishes two sets.
    std::vector<Common::ModSet> sets;
    REQUIRE(Common::UpsertModSet(sets, "Clean Set", expected_stored));
    REQUIRE(Common::UpsertModSet(sets, "Set With Removed",
                                 {"+OptionalPatch", DynamicFps, "RemovedMod", "Update@65536"}));
    CHECK(Common::ResolveActiveModSet(sets, addons) == std::optional<std::size_t>{0});
    CHECK(Common::ResolveActiveModSet(sets, addons, "Set With Removed") ==
          std::optional<std::size_t>{1});

    // Mismatched state (e.g. second update forced off by mutual exclusion) falls back to Custom.
    std::vector<Common::ModSet> conflict_sets;
    REQUIRE(Common::UpsertModSet(conflict_sets, "Both Updates Allowed", {DynamicFps}));
    const std::vector<Common::ModSetAddon> after_mutual_exclusion{
        {.key = "Update@131072", .enabled = true, .is_update = true},
        {.key = "Update@65536", .enabled = false, .is_update = true},
        {.key = DynamicFps, .enabled = false},
        {.key = "OptionalPatch",
         .enabled = false,
         .off_by_default = true,
         .enabled_key = "+OptionalPatch"},
    };
    CHECK_FALSE(
        Common::ResolveActiveModSet(conflict_sets, after_mutual_exclusion, "Both Updates Allowed")
            .has_value());
}

TEST_CASE("Applying add-ons preserves hidden updates only when installed updates are hidden",
          "[addon_config]") {
    const std::vector<Common::ModSetAddon> visible_addons{
        {.key = DynamicFps, .enabled = false},
        {.key = "OptionalPatch",
         .enabled = true,
         .off_by_default = true,
         .enabled_key = "+OptionalPatch"},
    };
    const std::vector<std::string> previous_disabled{
        "Update", "Update (NAND)", "Update (SDMC)", "Update@131072", "StaleMod",
    };

    const std::vector<std::string> hidden_preserved{
        "+OptionalPatch", DynamicFps, "Update", "Update (NAND)", "Update (SDMC)", "Update@131072",
    };
    CHECK(Common::MergeAppliedDisabledAddons(visible_addons, previous_disabled, false) ==
          hidden_preserved);

    const std::vector<std::string> updates_visible{"+OptionalPatch", DynamicFps};
    CHECK(Common::MergeAppliedDisabledAddons(visible_addons, previous_disabled, true) ==
          updates_visible);

    // Checkable container update rows own their Update@<version> keys when installed updates are hidden.
    const std::vector<u32> container_versions{131072, 65536};
    const std::vector<Common::ModSetAddon> container_rows_one_on{
        {.key = "Update@131072", .enabled = true, .is_update = true},
        {.key = "Update@65536", .enabled = false, .is_update = true},
        {.key = DynamicFps, .enabled = false},
    };
    const std::vector<std::string> prev_with_umbrella{
        "Update", "Update (NAND)", "Update@131072", "Update@196608",
    };
    const std::vector<std::string> expected_one_container_on{
        DynamicFps, "Update (NAND)", "Update@196608", "Update@65536",
    };
    CHECK(Common::MergeAppliedDisabledAddons(container_rows_one_on, prev_with_umbrella, false,
                                             container_versions) == expected_one_container_on);
}

TEST_CASE("Saved Mod Sets disable newly installed mods while legacy empty-known_addons stay compatible",
          "[addon_config]") {
    AddonSettingsScope scope;
    AddonConfig config;

    // Initial snapshot when "Vanilla" and "Pack A" are captured.
    const std::vector<Common::ModSetAddon> vanilla_snapshot{
        {.key = DynamicFps, .enabled = false},
        {.key = MaxResolution, .enabled = false},
        {.key = "OptionalPatch",
         .enabled = false,
         .off_by_default = true,
         .enabled_key = "+OptionalPatch"},
    };
    const std::vector<Common::ModSetAddon> pack_a_snapshot{
        {.key = DynamicFps, .enabled = true},
        {.key = MaxResolution, .enabled = false},
        {.key = "OptionalPatch",
         .enabled = true,
         .off_by_default = true,
         .enabled_key = "+OptionalPatch"},
    };

    auto& sets = Settings::values.mod_sets[OcarinaTitleId];
    REQUIRE(Common::CaptureModSet(sets, "Vanilla", vanilla_snapshot));
    REQUIRE(Common::CaptureModSet(sets, "Pack A", pack_a_snapshot));
    // Legacy set saved without known_addons (empty vector).
    REQUIRE(Common::UpsertModSet(sets, "Legacy All On", {}));

    // Round-trip through INI serialization, plus a raw legacy INI block lacking known_addons keys.
    config.SaveModSetValues();
    const auto saved = config.Serialize();
    Settings::values.mod_sets.clear();
    config.Load(saved);

    const auto& loaded = Settings::values.mod_sets.at(OcarinaTitleId);
    REQUIRE(loaded.size() == 3);
    const std::vector<std::string> expected_known{DynamicFps, MaxResolution, "OptionalPatch"};
    CHECK(loaded[0].name == "Vanilla");
    CHECK(loaded[0].known_addons == expected_known);
    CHECK(loaded[1].name == "Pack A");
    CHECK(loaded[1].known_addons == expected_known);
    CHECK(loaded[2].name == "Legacy All On");
    CHECK(loaded[2].known_addons.empty());

    // Now a large new cheat pack ("ExtraCheatPack_1024Opcodes") is installed after saving sets!
    CHECK_FALSE(Common::IsAddonEnabledInSet(loaded[0], "ExtraCheatPack_1024Opcodes"));
    CHECK_FALSE(Common::IsAddonEnabledInSet(loaded[1], "ExtraCheatPack_1024Opcodes"));
    CHECK(Common::IsAddonEnabledInSet(loaded[1], DynamicFps));
    CHECK_FALSE(Common::IsAddonEnabledInSet(loaded[1], MaxResolution));
    CHECK(Common::IsAddonEnabledInSet(loaded[1], "OptionalPatch", true, "+OptionalPatch"));
    // Legacy empty-known_addons set retains backward-compatible default-enabled behavior.
    CHECK(Common::IsAddonEnabledInSet(loaded[2], "ExtraCheatPack_1024Opcodes"));

    // Freshly installed cheat pack defaults to Checked in UI -> neither Vanilla nor Pack A matches
    // until applied (falls back to Custom instead of falsely claiming Pack A is active).
    std::vector<Common::ModSetAddon> with_new_cheat_pack{
        {.key = DynamicFps, .enabled = true},
        {.key = MaxResolution, .enabled = false},
        {.key = "OptionalPatch",
         .enabled = true,
         .off_by_default = true,
         .enabled_key = "+OptionalPatch"},
        {.key = "ExtraCheatPack_1024Opcodes", .enabled = true},
    };
    CHECK_FALSE(Common::ResolveActiveModSet(loaded, with_new_cheat_pack, "Pack A").has_value());

    // Applying "Pack A" disables the newly installed cheat pack while keeping Pack A's own choices.
    const auto pack_a_states = Common::ResolveModSetAddonStates(with_new_cheat_pack, loaded[1]);
    REQUIRE(pack_a_states == std::vector<bool>{true, false, true, false});
    for (std::size_t i = 0; i < with_new_cheat_pack.size(); ++i) {
        with_new_cheat_pack[i].enabled = pack_a_states[i];
    }
    CHECK(Common::ResolveActiveModSet(loaded, with_new_cheat_pack, "Pack A") ==
          std::optional<std::size_t>{1});

    // Applying "Vanilla" disables all add-ons including the newly installed cheat pack.
    const auto vanilla_states = Common::ResolveModSetAddonStates(with_new_cheat_pack, loaded[0]);
    REQUIRE(vanilla_states == std::vector<bool>{false, false, false, false});
    for (std::size_t i = 0; i < with_new_cheat_pack.size(); ++i) {
        with_new_cheat_pack[i].enabled = vanilla_states[i];
    }
    CHECK(Common::ResolveActiveModSet(loaded, with_new_cheat_pack, "Vanilla") ==
          std::optional<std::size_t>{0});

    // Raw legacy INI without any known_addons sub-arrays loads with empty known_addons.
    AddonConfig legacy_ini;
    legacy_ini.Load(
        "[ModSets]\n"
        "size=1\n"
        "1\\title_id\\default=false\n"
        "1\\title_id=288309953924349952\n"
        "1\\name\\default=false\n"
        "1\\name=LegacyOnlyDisabled\n"
        "1\\disabled\\size=1\n"
        "1\\disabled\\1\\d\\default=false\n"
        "1\\disabled\\1\\d=Max Resolution (built-in)\n");
    REQUIRE(Settings::values.mod_sets.contains(OcarinaTitleId));
    const auto& raw_legacy = Settings::values.mod_sets.at(OcarinaTitleId);
    REQUIRE(raw_legacy.size() == 1);
    CHECK(raw_legacy[0].known_addons.empty());
    CHECK(Common::IsAddonEnabledInSet(raw_legacy[0], "ExtraCheatPack_1024Opcodes"));
    CHECK_FALSE(Common::IsAddonEnabledInSet(raw_legacy[0], MaxResolution));
}

TEST_CASE("Mod Sets saved without updates preserve current update selection while honoring explicit version choices",
          "[addon_config]") {
    AddonSettingsScope scope;
    AddonConfig config;

    // 1. Capture a set with one enabled mod when no updates are installed.
    auto& sets = Settings::values.mod_sets[OcarinaTitleId];
    const std::vector<Common::ModSetAddon> no_update_snapshot{
        {.key = DynamicFps, .enabled = true},
    };
    REQUIRE(Common::CaptureModSet(sets, "FPS Only", no_update_snapshot));

    // Round-trip through INI persistence to verify loaded known_addons behavior.
    config.SaveModSetValues();
    const auto saved_ini = config.Serialize();
    Settings::values.mod_sets.clear();
    config.Load(saved_ini);

    auto& loaded_sets = Settings::values.mod_sets.at(OcarinaTitleId);
    REQUIRE(loaded_sets.size() == 1);
    CHECK_FALSE(Common::ModSetKnowsAnyUpdate(loaded_sets[0]));

    // Later an enabled Update@65536 is installed: reapplying "FPS Only" keeps both the mod and
    // Update@65536 enabled (and still disables any newly installed non-update mod).
    std::vector<Common::ModSetAddon> with_added_update{
        {.key = "Update@65536", .enabled = true, .is_update = true},
        {.key = DynamicFps, .enabled = true},
        {.key = "NewlyInstalledMod", .enabled = true},
    };
    const auto preserved_enabled_states =
        Common::ResolveModSetAddonStates(with_added_update, loaded_sets[0]);
    REQUIRE(preserved_enabled_states == std::vector<bool>{true, true, false});
    for (std::size_t i = 0; i < with_added_update.size(); ++i) {
        with_added_update[i].enabled = preserved_enabled_states[i];
    }
    CHECK(Common::ResolveActiveModSet(loaded_sets, with_added_update, "FPS Only") ==
          std::optional<std::size_t>{0});

    // If the user currently selected a specific update among multiple (e.g. Update@65536 on,
    // Update@131072 off) or unchecked updates for base game, reapplying "FPS Only" preserves that
    // current update choice while still enforcing the single-update rule.
    const std::vector<Common::ModSetAddon> older_update_active{
        {.key = "Update@131072", .enabled = false, .is_update = true},
        {.key = "Update@65536", .enabled = true, .is_update = true},
        {.key = DynamicFps, .enabled = false},
    };
    CHECK(Common::ResolveModSetAddonStates(older_update_active, loaded_sets[0]) ==
          std::vector<bool>{false, true, true});

    const std::vector<Common::ModSetAddon> base_game_active{
        {.key = "Update@65536", .enabled = false, .is_update = true},
        {.key = DynamicFps, .enabled = false},
    };
    CHECK(Common::ResolveModSetAddonStates(base_game_active, loaded_sets[0]) ==
          std::vector<bool>{false, true});

    const std::vector<Common::ModSetAddon> duplicate_enabled_updates{
        {.key = "Update@131072", .enabled = true, .is_update = true},
        {.key = "Update@65536", .enabled = true, .is_update = true},
        {.key = DynamicFps, .enabled = true},
    };
    CHECK(Common::ResolveModSetAddonStates(duplicate_enabled_updates, loaded_sets[0]) ==
          std::vector<bool>{true, false, true});
    CHECK_FALSE(
        Common::ResolveActiveModSet(loaded_sets, duplicate_enabled_updates, "FPS Only").has_value());

    // 2. Explicit version choices: sets captured when updates ARE present remember Base vs v1.1 vs
    // v1.2 faithfully and enforce the single-update rule even if newer updates are added later.
    REQUIRE(Common::CaptureModSet(
        loaded_sets, "Explicit Base",
        std::vector<Common::ModSetAddon>{
            {.key = "Update@65536", .enabled = false, .is_update = true},
            {.key = DynamicFps, .enabled = true},
        }));
    REQUIRE(Common::CaptureModSet(
        loaded_sets, "Explicit v1.1",
        std::vector<Common::ModSetAddon>{
            {.key = "Update@131072", .enabled = false, .is_update = true},
            {.key = "Update@65536", .enabled = true, .is_update = true},
            {.key = DynamicFps, .enabled = true},
        }));
    REQUIRE(Common::CaptureModSet(
        loaded_sets, "Explicit v1.2",
        std::vector<Common::ModSetAddon>{
            {.key = "Update@131072", .enabled = true, .is_update = true},
            {.key = "Update@65536", .enabled = false, .is_update = true},
            {.key = DynamicFps, .enabled = false},
        }));

    CHECK(Common::ModSetKnowsAnyUpdate(loaded_sets[1]));
    CHECK(Common::ModSetKnowsAnyUpdate(loaded_sets[2]));
    CHECK(Common::ModSetKnowsAnyUpdate(loaded_sets[3]));

    // Suppose a newer Update@196608 is later installed and enabled alongside 131072 and 65536.
    std::vector<Common::ModSetAddon> three_updates{
        {.key = "Update@196608", .enabled = true, .is_update = true},
        {.key = "Update@131072", .enabled = false, .is_update = true},
        {.key = "Update@65536", .enabled = false, .is_update = true},
        {.key = DynamicFps, .enabled = false},
    };

    // Applying "Explicit Base" disables all updates including the newly installed Update@196608.
    const auto base_states = Common::ResolveModSetAddonStates(three_updates, loaded_sets[1]);
    REQUIRE(base_states == std::vector<bool>{false, false, false, true});
    for (std::size_t i = 0; i < three_updates.size(); ++i) {
        three_updates[i].enabled = base_states[i];
    }
    CHECK(Common::ResolveActiveModSet(loaded_sets, three_updates, "Explicit Base") ==
          std::optional<std::size_t>{1});

    // Applying "Explicit v1.1" switches cleanly to Update@65536.
    const auto v1_1_states = Common::ResolveModSetAddonStates(three_updates, loaded_sets[2]);
    REQUIRE(v1_1_states == std::vector<bool>{false, false, true, true});
    for (std::size_t i = 0; i < three_updates.size(); ++i) {
        three_updates[i].enabled = v1_1_states[i];
    }
    CHECK(Common::ResolveActiveModSet(loaded_sets, three_updates, "Explicit v1.1") ==
          std::optional<std::size_t>{2});

    // Applying "Explicit v1.2" switches cleanly to Update@131072.
    const auto v1_2_states = Common::ResolveModSetAddonStates(three_updates, loaded_sets[3]);
    REQUIRE(v1_2_states == std::vector<bool>{false, true, false, false});
    for (std::size_t i = 0; i < three_updates.size(); ++i) {
        three_updates[i].enabled = v1_2_states[i];
    }
    CHECK(Common::ResolveActiveModSet(loaded_sets, three_updates, "Explicit v1.2") ==
          std::optional<std::size_t>{3});

    // Manual/INI set with multiple known updates left enabled still enforces single-update rule.
    Common::ModSet both_known_enabled{
        .name = "Manual Both Updates",
        .disabled_addons = {},
        .known_addons = {DynamicFps, "Update@131072", "Update@65536"},
    };
    CHECK(Common::ResolveModSetAddonStates(three_updates, both_known_enabled) ==
          std::vector<bool>{false, true, false, true});
}
