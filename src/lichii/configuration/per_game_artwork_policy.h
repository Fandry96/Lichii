// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <optional>
#include <string>

#include <QByteArray>
#include <QImage>
#include <QString>

#include "common/common_types.h"
#include "core/loader/loader.h"

namespace PerGameArtworkPolicy {

[[nodiscard]] inline constexpr bool ShouldUseControlMetadataFallbackIcon(
    Loader::FileType file_type) noexcept {
    return file_type != Loader::FileType::NUP && file_type != Loader::FileType::NX;
}

[[nodiscard]] inline constexpr bool IsArchiveIconFormat(bool is_nup, bool is_nx,
                                                          bool nx_tools_enabled) {
    return is_nup || (nx_tools_enabled && is_nx);
}

[[nodiscard]] inline constexpr bool DefaultSaveIconLocally(bool icon_in_file,
                                                           bool has_custom_icon) {
    return icon_in_file && has_custom_icon;
}

[[nodiscard]] inline constexpr bool ShouldWriteIconToArchive(bool icon_in_file,
                                                             bool save_icon_locally_checked) {
    return icon_in_file && !save_icon_locally_checked;
}

enum class SaveFailure {
    None,
    RemoveArtwork,
    SaveTitle,
    SaveArtwork,
};

struct MetadataSaveState {
    u64 title_id{};
    bool icon_in_file{};
    bool save_icon_locally_checked{};
    std::string original_title;
    std::string& initial_title;
    std::string new_title;
    bool& remove_custom_icon;
    bool& has_custom_icon;
    QImage& pending_custom_icon;
    std::optional<QByteArray>& archive_icon;
    bool& title_changed;
    std::optional<QString>& renamed_title;
};

struct MetadataSaveCallbacks {
    std::function<bool(u64)> remove_artwork;
    std::function<bool(u64, const std::string&)> save_title;
    std::function<bool(u64, const QImage&)> save_artwork;
    std::function<std::optional<QByteArray>(const QImage&)> encode_archive_icon;
    std::function<void()> on_artwork_changed;
    std::function<void()> on_reload_needed;
};

[[nodiscard]] inline SaveFailure CommitCustomMetadata(const MetadataSaveState& state,
                                                      const MetadataSaveCallbacks& callbacks) {
    if (state.remove_custom_icon) {
        if (!callbacks.remove_artwork(state.title_id)) {
            return SaveFailure::RemoveArtwork;
        }
        state.remove_custom_icon = false;
        state.has_custom_icon = false;
        if (callbacks.on_artwork_changed) {
            callbacks.on_artwork_changed();
        }
    }
    if (state.title_id != 0 && state.new_title != state.initial_title) {
        // Save the title before committing a picked icon so a title-save failure preserves
        // pending_custom_icon for retry whether the user switches between local and archive saving.
        const std::string custom_title =
            state.new_title == state.original_title ? std::string{} : state.new_title;
        if (!callbacks.save_title(state.title_id, custom_title)) {
            return SaveFailure::SaveTitle;
        }
        state.initial_title = state.new_title;
        state.title_changed = true;
        const std::string shown = custom_title.empty() ? state.original_title : custom_title;
        if (shown.empty()) {
            state.renamed_title.reset();
            if (callbacks.on_reload_needed) {
                callbacks.on_reload_needed();
            }
        } else {
            state.renamed_title = QString::fromStdString(shown);
        }
    }
    if (!state.pending_custom_icon.isNull() &&
        ShouldWriteIconToArchive(state.icon_in_file, state.save_icon_locally_checked)) {
        auto encoded = callbacks.encode_archive_icon
                           ? callbacks.encode_archive_icon(state.pending_custom_icon)
                           : std::nullopt;
        if (!encoded.has_value() || encoded->isEmpty()) {
            return SaveFailure::SaveArtwork;
        }
        state.archive_icon = std::move(encoded);
        state.pending_custom_icon = {};
    } else if (!state.pending_custom_icon.isNull()) {
        if (!callbacks.save_artwork(state.title_id, state.pending_custom_icon)) {
            return SaveFailure::SaveArtwork;
        }
        state.pending_custom_icon = {};
        state.archive_icon.reset();
        state.has_custom_icon = true;
        if (callbacks.on_artwork_changed) {
            callbacks.on_artwork_changed();
        }
    }
    return SaveFailure::None;
}

} // namespace PerGameArtworkPolicy
