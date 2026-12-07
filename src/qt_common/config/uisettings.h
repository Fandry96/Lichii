// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2016 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <string>
#include <vector>
#include <QByteArray>
#include <QMetaType>
#include <QString>
#include <QStringList>
#include <QVector>
#include <qdir.h>
#include "common/common_types.h"
#include "common/settings.h"
#include "common/settings_enums.h"
#include "qt_common/config/qt_config.h"

using Settings::Category;
using Settings::ConfirmStop;
using Settings::Setting;
using Settings::SwitchableSetting;

#ifndef CANNOT_EXPLICITLY_INSTANTIATE
namespace Settings {
extern template class Setting<bool>;
extern template class Setting<std::string>;
extern template class Setting<u16, true>;
extern template class Setting<u32>;
extern template class Setting<u8, true>;
extern template class Setting<u8>;
extern template class Setting<unsigned long long>;
} // namespace Settings
#endif

namespace UISettings {

inline constexpr u32 AutomaticGameIconSize = 513;

bool IsDarkTheme();

/// The Basic home screen keeps the old window: the system title bar and a classic theme in place of
/// the Lichii one. Decided once when Lichii starts, from the saved home screen.
void SetClassicWindow(bool classic);
bool ClassicWindow();
// How the game list shows games: as the list in the old window, whatever Spotlight saved for
// itself.
Settings::GameListMode EffectiveGameListMode();

struct ContextualShortcut {
    std::string keyseq;
    std::string controller_keyseq;
    int context;
    bool repeat;
};

struct Shortcut {
    std::string name;
    std::string group;
    ContextualShortcut shortcut;
};

enum class Theme {
    Dark,
    Light,
};

static constexpr Theme default_theme{Theme::Dark};

using Themes = std::array<std::pair<const char*, const char*>, 2>;
extern const Themes themes;

/// The new design's theme for a configured one: the classic Qt themes map to Dark, except the
/// light "default" and "colorful" ones, which map to Light.
std::string ThemeFromConfig(const std::string& theme);

struct GameDir {
    std::string path;
    bool deep_scan = false;
    bool expanded = false;
    bool operator==(const GameDir& rhs) const {
        return path == rhs.path;
    }
    bool operator!=(const GameDir& rhs) const {
        return !operator==(rhs);
    }
};

struct Values {
    Settings::Linkage linkage{1000};

    QByteArray geometry;
    QByteArray state;

    QByteArray renderwindow_geometry;

    QByteArray gamelist_header_state;
    QByteArray chat_room_splitter_state;

    Setting<bool> single_window_mode{linkage, true, "singleWindowMode", Category::Ui};
    Setting<bool> fullscreen{linkage, false, "fullscreen", Category::Ui};
    Setting<bool> preserve_window_size{linkage, true, "preserveWindowSize", Category::Ui};
    Setting<bool> show_filter_bar{linkage, true, "showFilterBar", Category::Ui};
    Setting<bool> show_status_bar{linkage, true, "showStatusBar", Category::Ui};
    Setting<bool> show_menu_bar{linkage, false, "showMenuBar", Category::Ui};
    Setting<bool> system_title_bar{linkage, false, "system_title_bar", Category::UiGeneral};
    // Spotlight::SetBackgroundTone: the new design's background brightness, 0 by default.
    Setting<int> background_tone{linkage, 0, "backgroundTone", Category::Ui};

    SwitchableSetting<ConfirmStop> confirm_before_stopping{linkage,
                                                           ConfirmStop::Ask_Always,
                                                           "confirmStop",
                                                           Category::UiGeneral,
                                                           Settings::Specialization::Default,
                                                           true,
                                                           true};

    Setting<bool> first_start{linkage, true, "firstStart", Category::Ui};
    Setting<u32> last_seen_release{linkage, 0, "last_seen_release", Category::Ui};
    // The Basic and Channel home screens, and the per-release chooser, are opt-in. While this is
    // off the main window always shows Spotlight, whatever launcher_style holds.
    Setting<bool> alternate_home_screens{linkage, false, "alternate_home_screens", Category::Ui};
    // Which home screen the main window shows: Spotlight (newest grid), Classic or Channel.
    Setting<Settings::LauncherStyle> launcher_style{linkage, Settings::LauncherStyle::Spotlight,
                                                    "launcher_style", Category::Ui};
    // The release the style chooser last appeared in; 0xFFFFFFFF until it was ever shown.
    Setting<u32> launcher_style_asked_release{linkage, 0xFFFFFFFFu,
                                              "launcher_style_asked_release", Category::Ui};
    // Channel: holding Minus and Plus for a second opens the pause menu, like the logo button.
    Setting<bool> pause_menu_chord{linkage, true, "pause_menu_chord", Category::Ui};
    // Channel: the tip about Steam and Game Bar taking the logo button was shown.
    Setting<bool> guide_button_tip_shown{linkage, false, "guide_button_tip_shown", Category::Ui};
    // Channel: games ordered by when they were last played; off orders them by name. The game in
    // play always comes first either way.
    Setting<bool> channel_auto_order{linkage, true, "channel_auto_order", Category::Ui};
    // Channel: click and hover sounds on the home screen and its pages.
    Setting<bool> channel_sounds{linkage, true, "channel_sounds", Category::Ui};
    // Channel: pages and menus fade and slide; off shows them at once.
    Setting<bool> channel_animations{linkage, true, "channel_animations", Category::Ui};
    // Channel: the logo shakes and opens into the home screen when Lichii starts.
    Setting<bool> channel_intro{linkage, true, "channel_intro", Category::Ui};
    // Channel: soft background music on the home screen.
    Setting<bool> channel_music{linkage, true, "channel_music", Category::Ui};
    // Channel: loudness of the menu music, 0 to 100 (50 is the original level).
    Setting<int> channel_music_volume{linkage, 50, "channel_music_volume", Category::Ui};
    // Channel: a game's own music file plays while its tile is selected.
    Setting<bool> channel_game_music{linkage, true, "channel_game_music", Category::Ui};
    // Channel: how strongly the custom background picture shows, 0 to 100 (100 as before).
    Setting<int> channel_background_opacity{linkage, 100, "channel_background_opacity",
                                            Category::Ui};
    // Channel: colours picked for the menu backdrop, the buttons and tiles, and the highlight
    // (#rrggbb); empty for the theme's own.
    Setting<std::string> channel_menu_color{linkage, {}, "channel_menu_color", Category::Ui};
    Setting<std::string> channel_button_color{linkage, {}, "channel_button_color", Category::Ui};
    Setting<std::string> channel_highlight_color{linkage, {}, "channel_highlight_color",
                                                 Category::Ui};
    // Channel: the player's birthday as "MM-dd", empty for none; on that day the home says
    // Happy birthday!
    Setting<std::string> channel_birthday{linkage, {}, "channel_birthday", Category::Ui};
    // Channel: player 1's bindings as the home last set them itself, and a keyboard player 1's
    // own keys while a pad it gave them stands in for them, one per line; empty for none. Kept
    // across restarts so an unplugged pad still gives the keys back.
    Setting<std::string> channel_auto_bindings{linkage, {}, "channel_auto_bindings", Category::Ui};
    Setting<std::string> channel_keys_before_pad{
        linkage, {}, "channel_keys_before_pad", Category::Ui};
    // Channel performance: frames per second for animations, memory for scaled pictures (MB),
    // moving pictures (GIF art) and the random tile effects.
    Setting<int> channel_fps{linkage, 60, "channel_fps", Category::Ui};
    Setting<int> channel_cache_mb{linkage, 128, "channel_cache_mb", Category::Ui};
    Setting<bool> channel_animated_art{linkage, true, "channel_animated_art", Category::Ui};
    Setting<bool> channel_effects{linkage, true, "channel_effects", Category::Ui};
    // Channel: round icons for the buttons below the tiles instead of the glass bar.
    Setting<bool> channel_bar_icons{linkage, false, "channel_bar_icons", Category::Ui};
    // Channel grid: columns (1 to 6) and rows (1 to 4) of tiles, 0 to fit the window, and the
    // tile height as a percentage of its width (40 to 100; 75 as before).
    Setting<int> channel_grid_columns{linkage, 0, "channel_grid_columns", Category::Ui};
    Setting<int> channel_grid_rows{linkage, 0, "channel_grid_rows", Category::Ui};
    Setting<int> channel_tile_height{linkage, 75, "channel_tile_height", Category::Ui};
    Setting<bool> show_low_ram_warning{linkage, true, "show_low_ram_warning", Category::Ui};
    Setting<bool> pause_when_in_background{linkage,
                                           false,
                                           "pauseWhenInBackground",
                                           Category::UiGeneral,
                                           Settings::Specialization::Default,
                                           true,
                                           true};
    Setting<bool> mute_when_in_background{linkage,
                                          false,
                                          "muteWhenInBackground",
                                          Category::UiAudio,
                                          Settings::Specialization::Default,
                                          true,
                                          true};
    Setting<bool> hide_mouse{
        linkage, true, "hideInactiveMouse", Category::UiGeneral, Settings::Specialization::Default,
        true,    true};
    // Set when Vulkan is known to crash the application
    bool has_broken_vulkan = false;

    Setting<bool> select_user_on_boot{linkage,
                                      false,
                                      "select_user_on_boot",
                                      Category::UiGeneral,
                                      Settings::Specialization::Default,
                                      true,
                                      true};

    Setting<bool> check_for_updates{linkage, true, "check_for_updates", Category::UiGeneral};
    // Release tag the user chose to skip, and the epoch second before which updates stay quiet.
    Setting<std::string> skipped_update_tag{linkage, {}, "skipped_update_tag", Category::Ui};
    Setting<unsigned long long> update_remind_at{linkage, 0, "update_remind_at", Category::Ui};

    // Linux/MinGW may support (requires libdl support)
    SwitchableSetting<bool> enable_gamemode{linkage,
#ifndef _MSC_VER
                                            true,
#else
                                            false,
#endif
                                            "enable_gamemode", Category::UiGeneral};
#ifdef __unix__
    SwitchableSetting<bool> gui_force_x11{linkage, false, "gui_force_x11", Category::UiGeneral};
    Setting<bool> gui_hide_backend_warning{linkage, false, "gui_hide_backend_warning",
                                           Category::UiGeneral};
#endif

    // Discord RPC
    Setting<bool> enable_discord_presence{linkage, false, "enable_discord_presence", Category::Ui};
    Setting<std::string> mod_store_api_url{linkage, "https://lichii-api.zortos.me",
                                           "mod_store_api_url", Category::Ui,
                                           Settings::Specialization::Default, false};

    // logging
    Setting<bool> show_console{linkage, false, "showConsole", Category::Ui};

    // Screenshots
    Setting<bool> enable_screenshot_save_as{linkage, false, "enable_screenshot_save_as",
                                            Category::Screenshots};
    Setting<u32> screenshot_height{linkage, 0, "screenshot_height", Category::Screenshots};

    std::string roms_path;
    std::string game_dir_deprecated;
    bool game_dir_deprecated_deepscan;
    QVector<GameDir> game_dirs;
    QStringList recent_files;
    Setting<std::string> language{linkage, {}, "language", Category::Paths};

    // Optional key that enables the SteamGridDB icon fallback
    Setting<std::string> steamgriddb_api_key{linkage, {}, "steamgriddb_api_key", Category::Ui};
    Setting<bool> steamgriddb_auto_art{linkage, true, "steamgriddb_auto_art", Category::Ui};

    std::string theme;

    // Shortcut name <Shortcut, context>
    std::vector<Shortcut> shortcuts;

    Setting<u32> callout_flags{linkage, 0, "calloutFlags", Category::Ui};

    // multiplayer settings
    Setting<std::string> multiplayer_nickname{linkage, {}, "nickname", Category::Multiplayer};
    Setting<std::string> multiplayer_filter_text{linkage, {}, "filter_text", Category::Multiplayer};
    Setting<bool> multiplayer_filter_games_owned{linkage, false, "filter_games_owned",
                                                 Category::Multiplayer};
    Setting<bool> multiplayer_filter_hide_empty{linkage, false, "filter_games_hide_empty",
                                                Category::Multiplayer};
    Setting<bool> multiplayer_filter_hide_full{linkage, false, "filter_games_hide_full",
                                               Category::Multiplayer};
    Setting<std::string> multiplayer_ip{linkage, {}, "ip", Category::Multiplayer};
    Setting<u16, true> multiplayer_port{linkage,    24872,  0,
                                        UINT16_MAX, "port", Category::Multiplayer};
    Setting<std::string> multiplayer_room_nickname{
        linkage, {}, "room_nickname", Category::Multiplayer};
    Setting<std::string> multiplayer_room_name{linkage, {}, "room_name", Category::Multiplayer};
    Setting<u8, true> multiplayer_max_player{linkage, 8, 0, 8, "max_player", Category::Multiplayer};
    Setting<u16, true> multiplayer_room_port{linkage,    24872,       0,
                                             UINT16_MAX, "room_port", Category::Multiplayer};
    Setting<u8, true> multiplayer_host_type{linkage, 0, 0, 1, "host_type", Category::Multiplayer};
    Setting<unsigned long long> multiplayer_game_id{linkage, {}, "game_id", Category::Multiplayer};
    Setting<std::string> multiplayer_room_description{
        linkage, {}, "room_description", Category::Multiplayer};
    std::pair<std::vector<std::string>, std::vector<std::string>> multiplayer_ban_list;

    // Game List
    Setting<bool> show_add_ons{linkage, true, "show_add_ons", Category::UiGameList};
    Setting<u32, true> game_icon_size{linkage, AutomaticGameIconSize, 0, AutomaticGameIconSize,
                                      "game_icon_size", Category::UiGameList};
    Setting<u32, true> game_cover_size{
        linkage, AutomaticGameIconSize, 0, AutomaticGameIconSize, "game_cover_size",
        Category::UiGameList};
    Setting<u32, true> folder_icon_size{linkage, 48, 8, 512, "folder_icon_size", Category::UiGameList};
    Setting<u8> row_1_text_id{linkage, 3, "row_1_text_id", Category::UiGameList};
    Setting<u8> row_2_text_id{linkage, 2, "row_2_text_id", Category::UiGameList};
    Setting<Settings::GameListMode> game_list_mode{linkage, Settings::GameListMode::GridView,
                                                   "game_list_mode", Category::UiGameList};
    Setting<bool> show_game_name{linkage, false, "show_game_name", Category::UiGameList};
    // The new design's banner height in pixels; 0 sizes it with the window.
    Setting<u16, true> banner_height{linkage, 0, 0, 1024, "banner_height", Category::UiGameList};

    std::atomic_bool is_game_list_reload_pending{false};
    bool reset_game_list_cache_pending = false;
    Setting<bool> cache_game_list{linkage, true, "cache_game_list", Category::UiGameList};
    Setting<bool> favorites_expanded{linkage, true, "favorites_expanded", Category::UiGameList};
    QVector<u64> favorited_ids;
    QMap<u64, QDir> ryujinx_link_paths;

    // perf overlay
    Setting<bool> show_perf_overlay{linkage, false, "show_perf_overlay", Category::UiGameList};

    // Size & File Types Column
    Setting<bool> show_size{linkage, true, "show_size", Category::UiGameList};
    Setting<bool> show_types{linkage, true, "show_types", Category::UiGameList};

    // Play time
    Setting<bool> show_play_time{linkage, true, "show_play_time", Category::UiGameList};

    // misc
    Setting<bool> show_fw_warning{linkage, true, "show_fw_warning", Category::Miscellaneous};

    bool configuration_applied;
    bool reset_to_defaults;
    bool shortcut_already_warned{false};
};

extern Values values;

// The list rows and the grid/carousel covers keep separate sizes.
Setting<u32, true>& CurrentGameIconSize();

u32 CalculateWidth(u32 height, Settings::AspectRatio ratio);

void SaveWindowState();
void RestoreWindowState(std::unique_ptr<QtConfig>& qtConfig);

// sync with uisettings.cpp
extern const std::array<Shortcut, 36> default_hotkeys;

} // namespace UISettings

Q_DECLARE_METATYPE(UISettings::GameDir*);

// These metatype declarations cannot be in common/settings.h because core is devoid of QT
Q_DECLARE_METATYPE(Settings::CpuAccuracy);
Q_DECLARE_METATYPE(Settings::GpuAccuracy);
Q_DECLARE_METATYPE(Settings::DmaAccuracy);
Q_DECLARE_METATYPE(Settings::FullscreenMode);
Q_DECLARE_METATYPE(Settings::NvdecEmulation);
Q_DECLARE_METATYPE(Settings::ResolutionSetup);
Q_DECLARE_METATYPE(Settings::ScalingFilter);
Q_DECLARE_METATYPE(Settings::AntiAliasing);
Q_DECLARE_METATYPE(Settings::RendererBackend);
Q_DECLARE_METATYPE(Settings::AstcRecompression);
Q_DECLARE_METATYPE(Settings::AstcDecodeMode);
Q_DECLARE_METATYPE(Settings::SpirvOptimizeMode);
