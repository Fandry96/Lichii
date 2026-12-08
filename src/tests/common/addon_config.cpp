// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <utility>
#include <catch2/catch_test_macros.hpp>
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
