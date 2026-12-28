# SPDX-FileCopyrightText: Copyright 2026 Lichii Project
# SPDX-License-Identifier: GPL-3.0-or-later

add_executable(qt_settings_tests
    settings.cpp
    ../../lichii/automatic_reports_dialog.cpp
    ../../lichii/bug_report_dialog.cpp
    ../../lichii/bug_report_privacy.qrc
    ../../lichii/bug_report_privacy_dialog.cpp
    ../../lichii/hotkeys.cpp
    ../../lichii/configuration/configuration_shared.cpp
    ../../lichii/configuration/configure_audio.cpp
    ../../lichii/configuration/configure_filesystem.cpp
    ../../lichii/configuration/configure_input_advanced.cpp
    ../../lichii/configuration/configure_input_per_game.cpp
    ../../lichii/configuration/configure_input_player.cpp
    ../../lichii/configuration/configure_input_player_widget.cpp
    ../../lichii/configuration/configure_motion_from_buttons.cpp
    ../../lichii/configuration/configure_mouse_panning.cpp
    ../../lichii/configuration/configure_touch_from_button.cpp
    ../../lichii/configuration/configure_touch_widget.h
    ../../lichii/configuration/input_profiles.cpp
    ../../lichii/configuration/shared_widget.cpp
    ../../lichii/game/artwork_image.cpp
    ../../lichii/game/search_field.cpp
    ../../lichii/libqt_common.cpp
    ../../lichii/multiplayer/host_room.cpp
    ../../lichii/multiplayer/message.cpp
    ../../lichii/sent_reports.cpp
    ../../lichii/spotlight/confirm.cpp
    ../../lichii/spotlight/dialog.cpp
    ../../lichii/spotlight/dither.cpp
    ../../lichii/spotlight/file_picker.cpp
    ../../lichii/spotlight/fullscreen_hint.cpp
    ../../lichii/spotlight/menu.cpp
    ../../lichii/spotlight/quick_settings.cpp
    ../../lichii/spotlight/settings_page.cpp
    ../../lichii/spotlight/style.cpp
    ../../lichii/spotlight/big_picture.cpp
    ../../lichii/spotlight/theme.cpp
    ../../lichii/spotlight/top_bar.cpp
    ../../lichii/spotlight/widgets.cpp
    ../../lichii/unpack_progress.cpp
    ../../lichii/updater/update_dialog.cpp
    ../../lichii/util/controller_navigation.cpp
    ../../lichii/util/limitable_input_dialog.cpp
    ../../../dist/qt_themes/lichii/spotlight.qrc
)
target_include_directories(qt_settings_tests PRIVATE ../..)
if(ENABLE_LSFG4)
    target_sources(qt_settings_tests PRIVATE
        ../../lichii/configuration/lsfg4_panel.cpp
        ../../lichii/configuration/lsfg4_steam.cpp
    )
endif()
target_link_libraries(qt_settings_tests PRIVATE
    common core qt_common frontend_common input_common video_core Qt6::Widgets Qt6::Concurrent Qt6::Test
    SDL3::SDL3 ${PLATFORM_LIBRARIES}
)
if(UNIX AND NOT APPLE)
    target_link_libraries(qt_settings_tests PRIVATE Qt6::DBus)
endif()
if(WIN32)
    target_link_libraries(qt_settings_tests PRIVATE dwmapi QuaZip::QuaZip)
endif()
if(NOT MSVC)
    target_compile_options(qt_settings_tests PRIVATE -Wno-unused-variable -Wno-missing-field-initializers)
endif()
add_test(NAME qt_settings COMMAND qt_settings_tests -platform offscreen)
add_test(NAME qt_settings_reply_fractional COMMAND qt_settings_tests -platform offscreen
    ReplyToAnAnswer ReplyThatIsNotSentStays NoReplyWithoutAnAnswer)
set_tests_properties(qt_settings_reply_fractional PROPERTIES ENVIRONMENT "QT_SCALE_FACTOR=1.5")

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(pc_trial_tests EXCLUDE_FROM_ALL pc_trial.cpp ../../lichii/pc_trial.cpp)
    target_include_directories(pc_trial_tests PRIVATE ../..)
    target_link_libraries(pc_trial_tests PRIVATE common qt_common frontend_common input_common
                          Qt6::Widgets ${PLATFORM_LIBRARIES})
endif()
