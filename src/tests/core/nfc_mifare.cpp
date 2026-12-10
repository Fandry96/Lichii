// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <memory>
#include <type_traits>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/fs/file.h"
#include "common/fs/path_util.h"
#include "common/input.h"
#include "common/scope_exit.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/service/kernel_helpers.h"
#include "core/hle/service/nfc/common/device.h"
#include "core/hle/service/nfc/common/device_manager.h"
#include "core/hle/service/nfc/nfc_result.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "hid_core/hid_types.h"
#include "input_common/drivers/virtual_amiibo.h"
#include "input_common/input_poller.h"
#include "tests/audio_core/sysmix_test_context.h"
#include "tests/common/temp_dir.h"

namespace {

constexpr std::size_t kMifare1kSize = 0x400;
constexpr std::size_t kBlockSize = 0x10;

std::vector<u8> MakeMifareImage(u8 seed) {
    std::vector<u8> data(kMifare1kSize);
    for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<u8>((i * 13 + seed) & 0xFFU);
    }
    return data;
}

std::vector<u8> ReadFileBytes(const std::filesystem::path& path) {
    const Common::FS::IOFile file{path, Common::FS::FileAccessMode::Read,
                                  Common::FS::FileType::BinaryFile};
    REQUIRE(file.IsOpen());
    std::vector<u8> out(file.GetSize());
    REQUIRE(file.Read(out) == out.size());
    return out;
}

struct ScopedVirtualAmiibo {
    std::shared_ptr<InputCommon::VirtualAmiibo> engine;

    ScopedVirtualAmiibo()
        : engine{std::make_shared<InputCommon::VirtualAmiibo>("virtual_amiibo")} {
        Common::Input::RegisterInputFactory(engine->GetEngineName(),
                                            std::make_shared<InputCommon::InputFactory>(engine));
        Common::Input::RegisterOutputFactory(engine->GetEngineName(),
                                             std::make_shared<InputCommon::OutputFactory>(engine));
    }

    ~ScopedVirtualAmiibo() {
        Common::Input::UnregisterInputFactory(engine->GetEngineName());
        Common::Input::UnregisterOutputFactory(engine->GetEngineName());
    }
};

TEST_CASE("NfcDevice ReadMifare and WriteMifare handle 18-block Creation Crystal batches",
          "[core][nfc][mifare]") {
    ScopedVirtualAmiibo virtual_amiibo;
    SysmixTests::Context context;

    auto* controller = context.system.HIDCore().GetEmulatedController(Core::HID::NpadIdType::Player1);
    REQUIRE(controller != nullptr);
    controller->SetNpadStyleIndex(Core::HID::NpadStyleIndex::Fullkey);
    controller->ReloadFromSettings();
    controller->Connect();

    Service::KernelHelpers::ServiceContext service_context{context.system, "nfc:mf:u"};
    auto* availability_event = service_context.CreateEvent("NfcTest:Availability");
    SCOPE_EXIT {
        service_context.CloseEvent(availability_event);
    };

    Tests::TempDir temp{"nfc-mifare-device"};
    const auto crystal_path = temp.Path() / "creation_crystal.sky";
    const auto initial = MakeMifareImage(0x41);
    {
        const Common::FS::IOFile file{crystal_path, Common::FS::FileAccessMode::Write,
                                      Common::FS::FileType::BinaryFile};
        REQUIRE(file.IsOpen());
        REQUIRE(file.Write(initial) == initial.size());
        REQUIRE(file.Flush());
    }

    Service::NFC::NfcDevice device{Core::HID::NpadIdType::Player1, context.system, service_context,
                                   availability_event};
    device.Initialize();
    REQUIRE(device.GetCurrentState() == Service::NFC::DeviceState::Initialized);
    REQUIRE(device.StartDetection(Service::NFC::NfcProtocol::All).IsSuccess());
    REQUIRE(virtual_amiibo.engine->LoadAmiibo(Common::FS::PathToUTF8String(crystal_path)) ==
            InputCommon::VirtualAmiibo::Info::Success);
    REQUIRE(device.GetCurrentState() == Service::NFC::DeviceState::TagFound);

    // 1. Read 18 blocks (exceeds 16-entry Joy-Con batch size; matches Creation Crystal read).
    constexpr std::size_t kBatchBlocks = 18;
    std::vector<Service::NFC::MifareReadBlockParameter> read_params(kBatchBlocks);
    for (std::size_t i = 0; i < kBatchBlocks; ++i) {
        read_params[i].sector_number = static_cast<u8>(i + 4);
        read_params[i].sector_key.command = Service::NFC::MifareCmd::Read;
        read_params[i].sector_key.unknown = 1;
    }
    std::vector<Service::NFC::MifareReadBlockData> read_out(kBatchBlocks);
    REQUIRE(device.ReadMifare(read_params, read_out).IsSuccess());
    for (std::size_t i = 0; i < kBatchBlocks; ++i) {
        CHECK(read_out[i].sector_number == static_cast<u8>(i + 4));
        CHECK(std::memcmp(read_out[i].data.data(), initial.data() + (i + 4) * kBlockSize,
                          kBlockSize) == 0);
    }

    // 2. Write 18 full 16-byte blocks (verifies >16 chunking AND full 16-byte copy, not 6 bytes).
    std::vector<Service::NFC::MifareWriteBlockParameter> write_params(kBatchBlocks);
    for (std::size_t i = 0; i < kBatchBlocks; ++i) {
        write_params[i].sector_number = static_cast<u8>(i + 4);
        write_params[i].sector_key.command = Service::NFC::MifareCmd::Write;
        write_params[i].sector_key.unknown = 1;
        for (std::size_t b = 0; b < kBlockSize; ++b) {
            write_params[i].data[b] = static_cast<u8>((i * 17 + b + 3) & 0xFFU);
        }
    }
    REQUIRE(device.WriteMifare(write_params).IsSuccess());

    // Read back via NfcDevice and verify all 16 bytes of all 18 blocks match.
    std::vector<Service::NFC::MifareReadBlockData> verify_out(kBatchBlocks);
    REQUIRE(device.ReadMifare(read_params, verify_out).IsSuccess());
    for (std::size_t i = 0; i < kBatchBlocks; ++i) {
        CHECK(verify_out[i].data == write_params[i].data);
    }

    // Verify full 16-byte writes persisted to the .sky file on disk with no leftover temp files.
    const auto persisted = ReadFileBytes(crystal_path);
    REQUIRE(persisted.size() == kMifare1kSize);
    for (std::size_t i = 0; i < kBatchBlocks; ++i) {
        CHECK(std::memcmp(persisted.data() + (i + 4) * kBlockSize, write_params[i].data.data(),
                          kBlockSize) == 0);
    }
    for (const auto& entry : std::filesystem::directory_iterator(temp.Path())) {
        CHECK(entry.path() == crystal_path);
    }

    // 2b. Sparse >16 ReadMifare preserves exact output indices around MifareCmd::None holes.
    constexpr std::size_t kSparseCount = 19;
    std::vector<Service::NFC::MifareReadBlockParameter> sparse_params(kSparseCount);
    for (std::size_t i = 0; i < kSparseCount; ++i) {
        sparse_params[i].sector_key.unknown = 1;
        if (i == 2 || i == 17) {
            sparse_params[i].sector_key.command = Service::NFC::MifareCmd::None;
            continue;
        }
        sparse_params[i].sector_number = static_cast<u8>(i + 4);
        sparse_params[i].sector_key.command = Service::NFC::MifareCmd::Read;
    }
    std::vector<Service::NFC::MifareReadBlockData> sparse_out(kSparseCount);
    REQUIRE(device.ReadMifare(sparse_params, sparse_out).IsSuccess());
    CHECK(sparse_out[2].sector_number == 0);
    CHECK(sparse_out[17].sector_number == 0);
    CHECK(sparse_out[18].sector_number == static_cast<u8>(18 + 4));
    CHECK(std::memcmp(sparse_out[18].data.data(), persisted.data() + (18 + 4) * kBlockSize,
                      kBlockSize) == 0);

    // 2c. Multi-batch (>16) WriteMifare with an invalid later block fails atomically without
    // modifying earlier blocks in memory or on disk.
    std::vector<Service::NFC::MifareWriteBlockParameter> atomic_fail_params(kBatchBlocks);
    for (std::size_t i = 0; i < kBatchBlocks; ++i) {
        atomic_fail_params[i].sector_number = (i == kBatchBlocks - 1) ? 64 : static_cast<u8>(i + 4);
        atomic_fail_params[i].sector_key.command = Service::NFC::MifareCmd::Write;
        atomic_fail_params[i].sector_key.unknown = 1;
        atomic_fail_params[i].data.fill(0xCC);
    }
    CHECK(device.WriteMifare(atomic_fail_params) == Service::NFC::ResultMifareError288);
    CHECK(ReadFileBytes(crystal_path) == persisted);
    std::vector<Service::NFC::MifareReadBlockData> after_fail_out(kBatchBlocks);
    REQUIRE(device.ReadMifare(read_params, after_fail_out).IsSuccess());
    for (std::size_t i = 0; i < kBatchBlocks; ++i) {
        CHECK(after_fail_out[i].data == write_params[i].data);
    }

    // 3. Reject empty, oversized (> MaxMifareCommands), and short output buffers.
    CHECK(device.ReadMifare({}, read_out) == Service::NFC::ResultInvalidArgument);
    CHECK(device.ReadMifare(read_params, std::span{read_out}.first(kBatchBlocks - 1)) ==
          Service::NFC::ResultInvalidArgument);
    std::vector<Service::NFC::MifareReadBlockParameter> too_many(
        Service::NFC::MaxMifareCommands + 1);
    std::vector<Service::NFC::MifareReadBlockData> too_many_out(
        Service::NFC::MaxMifareCommands + 1);
    CHECK(device.ReadMifare(too_many, too_many_out) == Service::NFC::ResultInvalidArgument);
    CHECK(device.WriteMifare({}) == Service::NFC::ResultInvalidArgument);

    // 4. Finalizing while TagFound stops detection and releases the NFC handle cleanly.
    device.Finalize();
    CHECK(device.GetCurrentState() == Service::NFC::DeviceState::Unavailable);
    CHECK(virtual_amiibo.engine->GetCurrentState() == InputCommon::VirtualAmiibo::State::Disabled);
}

TEST_CASE("NfcDevice repeated Initialize/TagFound/Finalize cycles leave clean state",
          "[core][nfc][mifare]") {
    static_assert(!std::is_copy_assignable_v<Service::NFC::DeviceManager>,
                  "DeviceManager must hold ServiceContext by reference, not value");

    ScopedVirtualAmiibo virtual_amiibo;
    SysmixTests::Context context;

    auto* controller = context.system.HIDCore().GetEmulatedController(Core::HID::NpadIdType::Player1);
    REQUIRE(controller != nullptr);
    controller->SetNpadStyleIndex(Core::HID::NpadStyleIndex::Fullkey);
    controller->ReloadFromSettings();
    controller->Connect();

    Service::KernelHelpers::ServiceContext service_context{context.system, "nfc:mf:u"};
    auto* availability_event = service_context.CreateEvent("NfcTest:RepeatAvailability");
    SCOPE_EXIT {
        service_context.CloseEvent(availability_event);
    };

    auto tag = MakeMifareImage(0x55);
    Service::NFC::NfcDevice device{Core::HID::NpadIdType::Player1, context.system, service_context,
                                   availability_event};
    for (int i = 0; i < 4; ++i) {
        device.Initialize();
        REQUIRE(device.GetCurrentState() == Service::NFC::DeviceState::Initialized);
        REQUIRE(device.StartDetection(Service::NFC::NfcProtocol::All).IsSuccess());
        REQUIRE(virtual_amiibo.engine->LoadAmiibo(std::span<u8>{tag}) ==
                InputCommon::VirtualAmiibo::Info::Success);
        REQUIRE(device.GetCurrentState() == Service::NFC::DeviceState::TagFound);
        device.Finalize();
        CHECK(device.GetCurrentState() == Service::NFC::DeviceState::Unavailable);
        CHECK(virtual_amiibo.engine->GetCurrentState() ==
              InputCommon::VirtualAmiibo::State::Disabled);
    }
}

} // namespace
