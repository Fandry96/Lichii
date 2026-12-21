// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <limits>
#include <random>
#include <string_view>
#include <fmt/format.h>
#include <fmt/ranges.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "common/fs/file.h"
#include "common/fs/fs.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "input_common/drivers/virtual_amiibo.h"

namespace InputCommon {
namespace {

bool WriteFileAtomically(const std::string& path, std::span<const u8> data) {
    static std::atomic<u64> temp_counter{0};
    std::filesystem::path target_path{Common::FS::ToU8String(path)};

    // Preserve symlinks by updating the resolved target file rather than replacing the link.
    std::error_code ec;
    if (std::filesystem::is_symlink(target_path, ec) && !ec) {
        const auto resolved = std::filesystem::canonical(target_path, ec);
        if (ec || resolved.empty()) {
            return false;
        }
        target_path = resolved;
    }

    const auto parent_dir =
        target_path.has_parent_path() ? target_path.parent_path() : std::filesystem::path{"."};
    std::random_device rd;
    const u64 random_seed = (static_cast<u64>(rd()) << 32) ^ static_cast<u64>(rd());
    std::filesystem::path temp_path;
    constexpr int MaxCreateAttempts = 64;

#ifdef _WIN32
    HANDLE handle = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < MaxCreateAttempts; ++attempt) {
        temp_path =
            parent_dir / Common::FS::ToU8String(fmt::format(
                             ".lichii-nfc-{:016x}-{}.tmp",
                             random_seed ^ static_cast<u64>(attempt), ++temp_counter));
        handle = CreateFileW(temp_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle != INVALID_HANDLE_VALUE) {
            break;
        }
        if (GetLastError() != ERROR_FILE_EXISTS) {
            return false;
        }
    }
    if (handle == INVALID_HANDLE_VALUE) {
        return false;
    }

    const auto cleanup_temp = [&] { std::filesystem::remove(temp_path, ec); };
    bool ok = true;
    std::size_t total_written = 0;
    while (total_written < data.size()) {
        const DWORD chunk = static_cast<DWORD>(
            std::min<std::size_t>(data.size() - total_written, std::numeric_limits<DWORD>::max()));
        DWORD written = 0;
        if (WriteFile(handle, data.data() + total_written, chunk, &written, nullptr) == 0 ||
            written == 0) {
            ok = false;
            break;
        }
        total_written += written;
    }
    if (ok && FlushFileBuffers(handle) == 0) {
        ok = false;
    }
    if (CloseHandle(handle) == 0) {
        ok = false;
    }
    if (!ok) {
        cleanup_temp();
        return false;
    }
    if (MoveFileExW(temp_path.c_str(), target_path.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
        cleanup_temp();
        return false;
    }
#else
    struct stat target_stat{};
    const bool had_target = (::stat(target_path.c_str(), &target_stat) == 0);
    if (had_target) {
        // Reject read-only files (including when running as root in CI containers where open()
        // bypasses 0444 mode bits) without truncating existing writable targets.
        if ((target_stat.st_mode & 0222) == 0) {
            return false;
        }
        int check_fd = -1;
        do {
            check_fd = ::open(target_path.c_str(), O_WRONLY);
        } while (check_fd < 0 && errno == EINTR);
        if (check_fd < 0) {
            return false;
        }
        ::close(check_fd);
    }
    const mode_t target_mode = had_target ? (target_stat.st_mode & 0777) : 0644;

    int fd = -1;
    for (int attempt = 0; attempt < MaxCreateAttempts; ++attempt) {
        temp_path =
            parent_dir / Common::FS::ToU8String(fmt::format(
                             ".lichii-nfc-{:016x}-{}.tmp",
                             random_seed ^ static_cast<u64>(attempt), ++temp_counter));
        fd = ::open(temp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd >= 0) {
            break;
        }
        if (errno != EEXIST) {
            return false;
        }
    }
    if (fd < 0) {
        return false;
    }

    const auto cleanup_temp = [&] { std::filesystem::remove(temp_path, ec); };
    bool ok = true;
    std::size_t total_written = 0;
    while (total_written < data.size()) {
        const ssize_t written =
            ::write(fd, data.data() + total_written, data.size() - total_written);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            ok = false;
            break;
        }
        if (written == 0) {
            ok = false;
            break;
        }
        total_written += static_cast<std::size_t>(written);
    }
    if (ok && ::fchmod(fd, target_mode) != 0) {
        ok = false;
    }
    if (ok && ::fsync(fd) != 0) {
        ok = false;
    }
    if (::close(fd) != 0) {
        ok = false;
    }
    if (!ok) {
        cleanup_temp();
        return false;
    }
    std::filesystem::rename(temp_path, target_path, ec);
    if (ec) {
        cleanup_temp();
        return false;
    }
    // Sync the containing directory so the atomic rename is durable across power loss. Because
    // the target file is already replaced on disk, log any post-rename directory fsync error
    // rather than failing after the replacement has already taken effect.
    const int dir_fd = ::open(parent_dir.c_str(), O_RDONLY | O_DIRECTORY);
    if (dir_fd >= 0) {
        if (::fsync(dir_fd) != 0 && errno != EINVAL && errno != EROFS) {
            LOG_WARNING(Service_NFC, "Failed to fsync NFC directory after rename (errno={})",
                        errno);
        }
        ::close(dir_fd);
    } else {
        LOG_WARNING(Service_NFC, "Failed to open NFC directory for fsync after rename (errno={})",
                    errno);
    }
#endif
    return true;
}

} // namespace
constexpr PadIdentifier identifier = {
    .guid = Common::UUID{},
    .port = 0,
    .pad = 0,
};

VirtualAmiibo::VirtualAmiibo(std::string input_engine_) : InputEngine(std::move(input_engine_)) {}

VirtualAmiibo::~VirtualAmiibo() = default;

Common::Input::DriverResult VirtualAmiibo::SetPollingMode(
    [[maybe_unused]] const PadIdentifier& identifier_,
    const Common::Input::PollingMode polling_mode_) {
    std::optional<Common::Input::NfcStatus> pending_notify;
    Common::Input::DriverResult result = Common::Input::DriverResult::NotSupported;
    {
        std::scoped_lock lock{mutex};
        polling_mode = polling_mode_;

        switch (polling_mode) {
        case Common::Input::PollingMode::NFC:
            state = State::Initialized;
            result = Common::Input::DriverResult::Success;
            break;
        default:
            if (state == State::TagNearby) {
                CloseAmiiboLocked(pending_notify);
            }
            state = State::Disabled;
            result = Common::Input::DriverResult::NotSupported;
            break;
        }
    }
    if (pending_notify.has_value()) {
        SetNfc(identifier, *pending_notify);
    }
    return result;
}

Common::Input::PollingMode VirtualAmiibo::GetPollingMode(
    [[maybe_unused]] const PadIdentifier& identifier_) const {
    std::scoped_lock lock{mutex};
    return polling_mode;
}

Common::Input::NfcState VirtualAmiibo::SupportsNfc(
    [[maybe_unused]] const PadIdentifier& identifier_) const {
    return Common::Input::NfcState::Success;
}
Common::Input::NfcState VirtualAmiibo::StartNfcPolling(const PadIdentifier& identifier_) {
    (void)identifier_;
    std::scoped_lock lock{mutex};
    if (state != State::Initialized) {
        return Common::Input::NfcState::WrongDeviceState;
    }
    state = State::WaitingForAmiibo;
    return Common::Input::NfcState::Success;
}

Common::Input::NfcState VirtualAmiibo::StopNfcPolling(const PadIdentifier& identifier_) {
    (void)identifier_;
    std::optional<Common::Input::NfcStatus> pending_notify;
    {
        std::scoped_lock lock{mutex};
        if (state == State::Disabled) {
            return Common::Input::NfcState::WrongDeviceState;
        }
        if (state == State::TagNearby) {
            CloseAmiiboLocked(pending_notify);
        }
        state = State::Initialized;
    }
    if (pending_notify.has_value()) {
        SetNfc(identifier, *pending_notify);
    }
    return Common::Input::NfcState::Success;
}

Common::Input::NfcState VirtualAmiibo::ReadAmiiboData(const PadIdentifier& identifier_,
                                                      std::vector<u8>& out_data) {
    (void)identifier_;
    std::scoped_lock lock{mutex};
    if (state != State::TagNearby) {
        return Common::Input::NfcState::WrongDeviceState;
    }

    if (status.tag_type != 1U << 1) {
        return Common::Input::NfcState::InvalidTagType;
    }

    out_data = nfc_data;
    return Common::Input::NfcState::Success;
}

Common::Input::NfcState VirtualAmiibo::WriteNfcData(
    [[maybe_unused]] const PadIdentifier& identifier_, const std::vector<u8>& data) {
    std::scoped_lock lock{mutex};
    if (file_path.empty()) {
        LOG_ERROR(Service_NFP, "Error writing to file");
        return Common::Input::NfcState::WriteFailed;
    }

    std::vector<u8> disk_payload = data;
    if (data.size() == AmiiboSize) {
        const Common::FS::IOFile existing{file_path, Common::FS::FileAccessMode::Read,
                                          Common::FS::FileType::BinaryFile};
        if (!existing.IsOpen()) {
            LOG_ERROR(Service_NFP, "Could not inspect existing amiibo file before writing");
            return Common::Input::NfcState::WriteFailed;
        }
        const u64 existing_size = existing.GetSize();
        if (existing_size == 0) {
            LOG_ERROR(Service_NFP, "Could not determine existing amiibo file size before writing");
            return Common::Input::NfcState::WriteFailed;
        }
        if (existing_size == AmiiboSizeWithSignature) {
            constexpr std::size_t TrailerSize = AmiiboSizeWithSignature - AmiiboSize;
            std::vector<u8> trailer(TrailerSize);
            if (!existing.Seek(static_cast<s64>(AmiiboSize)) ||
                existing.Read(trailer) != TrailerSize) {
                LOG_ERROR(Service_NFP, "Error preserving amiibo signature trailer");
                return Common::Input::NfcState::WriteFailed;
            }
            disk_payload.insert(disk_payload.end(), trailer.begin(), trailer.end());
        }
    }

    if (!WriteFileAtomically(file_path, disk_payload)) {
        LOG_ERROR(Service_NFP, "Error writing to file");
        return Common::Input::NfcState::WriteFailed;
    }

    nfc_data = data;

    return Common::Input::NfcState::Success;
}

Common::Input::NfcState VirtualAmiibo::ReadMifareData(const PadIdentifier& identifier_,
                                                      const Common::Input::MifareRequest& request,
                                                      Common::Input::MifareRequest& out_data) {
    return ReadMifareData(identifier_, std::span<const Common::Input::MifareData>{request.data},
                          std::span<Common::Input::MifareData>{out_data.data});
}

Common::Input::NfcState VirtualAmiibo::ReadMifareData(
    const PadIdentifier& identifier_, std::span<const Common::Input::MifareData> requests,
    std::span<Common::Input::MifareData> out_data) {
    (void)identifier_;
    if (out_data.size() < requests.size()) {
        return Common::Input::NfcState::WriteFailed;
    }

    std::scoped_lock lock{mutex};
    if (state != State::TagNearby) {
        return Common::Input::NfcState::WrongDeviceState;
    }

    if (status.tag_type != 1U << 6) {
        return Common::Input::NfcState::InvalidTagType;
    }

    for (std::size_t i = 0; i < requests.size(); i++) {
        if (requests[i].command == 0) {
            continue;
        }
        out_data[i].command = requests[i].command;
        out_data[i].sector = requests[i].sector;

        const std::size_t sector_index =
            static_cast<std::size_t>(requests[i].sector) * sizeof(Common::Input::MifareData::data);

        if (nfc_data.size() < sector_index + sizeof(Common::Input::MifareData::data)) {
            return Common::Input::NfcState::WriteFailed;
        }

        // Ignore the sector key as we don't support it
        memcpy(out_data[i].data.data(), nfc_data.data() + sector_index,
               sizeof(Common::Input::MifareData::data));
    }

    return Common::Input::NfcState::Success;
}

Common::Input::NfcState VirtualAmiibo::WriteMifareData(
    const PadIdentifier& identifier_, const Common::Input::MifareRequest& request) {
    return WriteMifareData(identifier_, std::span<const Common::Input::MifareData>{request.data});
}

Common::Input::NfcState VirtualAmiibo::WriteMifareData(
    const PadIdentifier& identifier_, std::span<const Common::Input::MifareData> commands) {
    (void)identifier_;
    std::scoped_lock lock{mutex};
    if (state != State::TagNearby) {
        return Common::Input::NfcState::WrongDeviceState;
    }

    if (status.tag_type != 1U << 6) {
        return Common::Input::NfcState::InvalidTagType;
    }

    constexpr std::size_t BlockSize = sizeof(Common::Input::MifareData::data);
    const std::size_t block_count = nfc_data.size() / BlockSize;
    std::vector<u8> updated = nfc_data;
    bool wrote_any = false;

    for (const auto& cmd : commands) {
        if (cmd.command == 0) {
            continue;
        }

        if (static_cast<std::size_t>(cmd.sector) >= block_count) {
            return Common::Input::NfcState::WriteFailed;
        }

        const std::size_t sector_index = static_cast<std::size_t>(cmd.sector) * BlockSize;

        // Ignore the sector key as we don't support it
        memcpy(updated.data() + sector_index, cmd.data.data(), BlockSize);
        wrote_any = true;
    }

    if (!wrote_any) {
        return Common::Input::NfcState::Success;
    }

    if (!file_path.empty() && !WriteFileAtomically(file_path, updated)) {
        LOG_ERROR(Service_NFC, "Error atomically writing MIFARE data to file");
        return Common::Input::NfcState::WriteFailed;
    }

    nfc_data = std::move(updated);
    return Common::Input::NfcState::Success;
}

VirtualAmiibo::State VirtualAmiibo::GetCurrentState() const {
    std::scoped_lock lock{mutex};
    return state;
}

VirtualAmiibo::State VirtualAmiibo::GetAmiiboState() const {
    return GetCurrentState();
}

VirtualAmiibo::Info VirtualAmiibo::LoadAmiibo(const std::string& filename) {
    const Common::FS::IOFile nfc_file{filename, Common::FS::FileAccessMode::Read,
                                      Common::FS::FileType::BinaryFile};
    std::vector<u8> data{};

    if (!nfc_file.IsOpen()) {
        return Info::UnableToLoad;
    }

    switch (nfc_file.GetSize()) {
    case AmiiboSize:
    case AmiiboSizeWithoutPassword:
    case AmiiboSizeWithSignature:
        data.resize(AmiiboSize);
        if (nfc_file.Read(data) < AmiiboSizeWithoutPassword) {
            return Info::NotAnAmiibo;
        }
        break;
    case MifareSize:
        data.resize(MifareSize);
        if (nfc_file.Read(data) < MifareSize) {
            return Info::NotAnAmiibo;
        }
        break;
    default:
        return Info::NotAnAmiibo;
    }

    const std::string_view contents{reinterpret_cast<const char*>(data.data()), data.size()};
    if (contents.starts_with("Filetype: Flipper NFC device")) {
        return Info::NotAnAmiibo;
    }

    return LoadAmiiboData(data, filename);
}

VirtualAmiibo::Info VirtualAmiibo::LoadAmiibo(std::span<u8> data) {
    return LoadAmiiboData(data, {});
}

VirtualAmiibo::Info VirtualAmiibo::LoadAmiiboData(std::span<u8> data,
                                                  const std::string& next_file_path) {
    Common::Input::NfcStatus notify{};
    {
        std::scoped_lock lock{mutex};
        if (state != State::WaitingForAmiibo) {
            return Info::WrongDeviceState;
        }

        switch (data.size_bytes()) {
        case AmiiboSize:
        case AmiiboSizeWithoutPassword:
        case AmiiboSizeWithSignature:
            nfc_data.assign(AmiiboSize, 0);
            status.tag_type = 1U << 1;
            status.uuid_length = 7;
            break;
        case MifareSize:
            nfc_data.assign(MifareSize, 0);
            status.tag_type = 1U << 6;
            status.uuid_length = 4;
            break;
        default:
            return Info::NotAnAmiibo;
        }

        file_path = next_file_path;
        status.uuid = {};
        status.protocol = 1;
        state = State::TagNearby;
        status.state = Common::Input::NfcState::NewAmiibo;
        // The optional signature follows the tag payload and is not stored.
        std::memcpy(nfc_data.data(), data.data(), (std::min)(data.size_bytes(), nfc_data.size()));
        std::memcpy(status.uuid.data(), nfc_data.data(), status.uuid_length);
        notify = status;
    }
    SetNfc(identifier, notify);
    return Info::Success;
}

VirtualAmiibo::Info VirtualAmiibo::ReloadAmiibo() {
    std::optional<Common::Input::NfcStatus> notify;
    std::string path_copy;
    {
        std::scoped_lock lock{mutex};
        if (state == State::TagNearby) {
            notify = status;
        } else {
            path_copy = file_path;
        }
    }
    if (notify.has_value()) {
        SetNfc(identifier, *notify);
        return Info::Success;
    }

    return LoadAmiibo(path_copy);
}

void VirtualAmiibo::CloseAmiiboLocked(std::optional<Common::Input::NfcStatus>& pending_notify) {
    if (state != State::TagNearby) {
        return;
    }
    state = State::WaitingForAmiibo;
    status.state = Common::Input::NfcState::AmiiboRemoved;
    pending_notify = status;
    status.tag_type = 0;
}

VirtualAmiibo::Info VirtualAmiibo::CloseAmiibo() {
    std::optional<Common::Input::NfcStatus> pending_notify;
    {
        std::scoped_lock lock{mutex};
        if (state != State::TagNearby) {
            return Info::Success;
        }
        CloseAmiiboLocked(pending_notify);
    }
    if (pending_notify.has_value()) {
        SetNfc(identifier, *pending_notify);
    }
    return Info::Success;
}

std::string VirtualAmiibo::GetLastFilePath() const {
    std::scoped_lock lock{mutex};
    return file_path;
}

} // namespace InputCommon
