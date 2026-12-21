// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/fs/file.h"
#include "common/fs/path_util.h"
#include "common/input.h"
#include "common/scope_exit.h"
#include "common/settings_input.h"
#include "core/hle/ipc.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/service/kernel_helpers.h"
#include "core/hle/service/nfc/common/device.h"
#include "core/hle/service/nfc/common/device_manager.h"
#include "core/hle/service/nfc/mifare_result.h"
#include "core/hle/service/nfc/mifare_types.h"
#include "core/hle/service/nfc/nfc_interface.h"
#include "core/hle/service/nfc/nfc_result.h"
#include "core/hle/service/server_manager.h"
#include "core/hle/service/set/system_settings_server.h"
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

TEST_CASE("NfcInterface Mifare backend translates errors and validates IPC buffers",
          "[core][nfc][mifare]") {
    ScopedVirtualAmiibo virtual_amiibo;
    SysmixTests::Context context;

    auto* controller = context.system.HIDCore().GetEmulatedController(Core::HID::NpadIdType::Player1);
    REQUIRE(controller != nullptr);
    controller->SetNpadStyleIndex(Core::HID::NpadStyleIndex::Fullkey);
    controller->ReloadFromSettings();
    controller->Connect();

    auto& kernel = context.system.Kernel();
    Kernel::KThread client{kernel};
    Kernel::KAutoObject::Create(&client);
    REQUIRE(Kernel::KThread::InitializeDummyThread(context.system, &client, &*context.process)
                .IsSuccess());
    SCOPE_EXIT {
        context.process->UnregisterThread(kernel, &client);
        context.process->Close(kernel);
        kernel.UnregisterKernelObject(&client);
    };

    Service::ServerManager server{context.system};
    server.SkipLoop();
    auto manager = std::make_shared<Service::SessionRequestManager>(kernel, server);

    auto set_sys = std::make_shared<Service::Set::ISystemSettingsServer>(context.system);
    REQUIRE(set_sys->SetNfcEnableFlag(true).IsSuccess());

    Service::NFC::NfcInterface iface{context.system, "NFC::MFIUser",
                                     Service::NFC::BackendType::Mifare, set_sys};

    constexpr u64 InAddress = SysmixTests::Context::Base;
    constexpr u64 OutAddress = SysmixTests::Context::Base + 0x1000;
    u8* const out_bytes = context.backing + 0x1000;

    const auto invoke = [&](auto fn, std::span<const u32> raw, std::span<const u8> in_data,
                            std::optional<u32> in_size_override, std::optional<u32> out_size) {
        if (!in_data.empty()) {
            std::copy(in_data.begin(), in_data.end(), context.backing);
        }
        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
        IPC::CommandHeader header{};
        header.type.Assign(IPC::CommandType::Request);
        const u32 num_a = in_size_override.has_value() ? 1U : 0U;
        const u32 num_b = out_size.has_value() ? 1U : 0U;
        header.num_buf_a_descriptors.Assign(num_a);
        header.num_buf_b_descriptors.Assign(num_b);
        const std::size_t desc_words = 2 + (num_a + num_b) * 3;
        const std::size_t padded_words = (desc_words + 3) & ~std::size_t{3};
        const std::size_t pad = padded_words - desc_words;
        header.data_size.Assign(static_cast<u32>(pad + 4 + raw.size()));
        std::memcpy(words.data(), &header, sizeof(header));

        std::size_t offset = 2;
        const auto write_desc = [&](u32 size, u64 addr) {
            IPC::BufferDescriptorABW desc{};
            desc.size_bits_0_31 = size;
            desc.address_bits_0_31 = static_cast<u32>(addr);
            std::memcpy(words.data() + offset, &desc, sizeof(desc));
            offset += 3;
        };
        if (in_size_override.has_value()) {
            write_desc(*in_size_override, InAddress);
        }
        if (out_size.has_value()) {
            write_desc(*out_size, OutAddress);
        }
        words[padded_words] = 0x49434653;     // SFCI
        std::copy(raw.begin(), raw.end(), words.begin() + padded_words + 4);

        Service::HLERequestContext req{kernel, context.Memory(), nullptr, &client};
        req.SetSessionRequestManager(manager);
        REQUIRE(req.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
        (iface.*fn)(req);
        REQUIRE(req.CommandBuffer()[4] == 0x4f434653); // SFCO
        return Result{req.CommandBuffer()[6]};
    };

    const auto make_handle_words = [](u64 handle) {
        return std::array<u32, 2>{static_cast<u32>(handle), static_cast<u32>(handle >> 32)};
    };

    // Uninitialized ListDevices translates ResultNfcNotInitialized -> Mifare::ResultNfcDisabled.
    CHECK(invoke(&Service::NFC::NfcInterface::ListDevices, {}, {}, std::nullopt,
                 static_cast<u32>(sizeof(u64) * 8)) == Service::NFC::Mifare::ResultNfcDisabled);

    // Initialize + valid ListDevices succeeds; 0-capacity ListDevices rejects cleanly.
    REQUIRE(invoke(&Service::NFC::NfcInterface::Initialize, {}, {}, std::nullopt, std::nullopt)
                .IsSuccess());
    CHECK(invoke(&Service::NFC::NfcInterface::ListDevices, {}, {}, std::nullopt, 0U) ==
          Service::NFC::Mifare::ResultInvalidArgument);

    std::fill_n(out_bytes, sizeof(u64) * 8, u8{0xFF});
    REQUIRE(invoke(&Service::NFC::NfcInterface::ListDevices, {}, {}, std::nullopt,
                 static_cast<u32>(sizeof(u64) * 8))
                .IsSuccess());
    u64 device_handle = UINT64_MAX;
    std::memcpy(&device_handle, out_bytes, sizeof(device_handle));
    REQUIRE(device_handle == static_cast<u64>(Core::HID::NpadIdType::Player1));

    const auto handle_words = make_handle_words(device_handle);

    // ReadMifare / WriteMifare reject empty and >MaxMifareCommands counts in MIFARE error module.
    CHECK(invoke(&Service::NFC::NfcInterface::ReadMifare, handle_words, {}, 0U,
                 static_cast<u32>(sizeof(Service::NFC::MifareReadBlockData))) ==
          Service::NFC::Mifare::ResultInvalidArgument);
    CHECK(invoke(&Service::NFC::NfcInterface::ReadMifare, handle_words, {},
                 static_cast<u32>((Service::NFC::MaxMifareCommands + 1) *
                                  sizeof(Service::NFC::MifareReadBlockParameter)),
                 static_cast<u32>((Service::NFC::MaxMifareCommands + 1) *
                                  sizeof(Service::NFC::MifareReadBlockData))) ==
          Service::NFC::Mifare::ResultInvalidArgument);
    CHECK(invoke(&Service::NFC::NfcInterface::WriteMifare, handle_words, {}, 0U, std::nullopt) ==
          Service::NFC::Mifare::ResultInvalidArgument);
    CHECK(invoke(&Service::NFC::NfcInterface::WriteMifare, handle_words, {},
                 static_cast<u32>((Service::NFC::MaxMifareCommands + 1) *
                                  sizeof(Service::NFC::MifareWriteBlockParameter)),
                 std::nullopt) == Service::NFC::Mifare::ResultInvalidArgument);

    // Start detection, tap MIFARE tag, and verify out-of-range write translates ResultMifareError288
    // -> Mifare::ResultNotAMifare across the BackendType::Mifare boundary.
    REQUIRE(invoke(&Service::NFC::NfcInterface::StartDetection, handle_words, {}, std::nullopt,
                   std::nullopt)
                .IsSuccess());
    auto tag = MakeMifareImage(0x61);
    REQUIRE(virtual_amiibo.engine->LoadAmiibo(std::span<u8>{tag}) ==
            InputCommon::VirtualAmiibo::Info::Success);

    Service::NFC::MifareWriteBlockParameter bad_write{};
    bad_write.sector_number = 64;
    bad_write.sector_key.command = Service::NFC::MifareCmd::Write;
    bad_write.sector_key.unknown = 1;
    bad_write.data.fill(0xAB);
    std::array<u8, sizeof(bad_write)> bad_write_bytes{};
    std::memcpy(bad_write_bytes.data(), &bad_write, sizeof(bad_write));
    CHECK(invoke(&Service::NFC::NfcInterface::WriteMifare, handle_words, bad_write_bytes,
                 static_cast<u32>(bad_write_bytes.size()),
                 std::nullopt) == Service::NFC::Mifare::ResultNotAMifare);

    REQUIRE(invoke(&Service::NFC::NfcInterface::Finalize, {}, {}, std::nullopt, std::nullopt)
                .IsSuccess());
}

TEST_CASE("NfcDevice multi-batch ReadMifare surfaces tag-removed on physical mid-read swap and stays thread-safe",
          "[core][nfc][mifare]") {
    // 1. Simulate a physical Joy-Con driver detecting a tag UUID change across an 18-block
    // (>16-block multi-batch) ReadMifare and returning Common::Input::NfcState::AmiiboRemoved.
    class SwapMidReadOutputFactory final : public Common::Input::Factory<Common::Input::OutputDevice> {
    public:
        class Device final : public Common::Input::OutputDevice {
        public:
            using Common::Input::OutputDevice::ReadMifareData;
            Common::Input::NfcState SupportsNfc() const override {
                return Common::Input::NfcState::Success;
            }
            Common::Input::NfcState StartNfcPolling() override {
                return Common::Input::NfcState::Success;
            }
            Common::Input::NfcState StopNfcPolling() override {
                return Common::Input::NfcState::Success;
            }
            Common::Input::NfcState ReadMifareData(
                std::span<const Common::Input::MifareData> requests,
                std::span<Common::Input::MifareData> out_data) override {
                if (requests.size() > 16) {
                    // Simulate torn first batch that MUST NOT leak to caller when batch 2 sees UUID swap.
                    if (!out_data.empty()) {
                        out_data[0].command = requests[0].command;
                        out_data[0].sector = requests[0].sector;
                        out_data[0].data.fill(0xDE);
                    }
                    return Common::Input::NfcState::AmiiboRemoved;
                }
                return Common::Input::NfcState::NotSupported;
            }
        };

        std::unique_ptr<Common::Input::OutputDevice> Create(const Common::ParamPackage&) override {
            return std::make_unique<Device>();
        }
    };

    ScopedVirtualAmiibo virtual_amiibo;
    Common::Input::RegisterOutputFactory("mock_joycon_swap",
                                         std::make_shared<SwapMidReadOutputFactory>());
    SCOPE_EXIT {
        Common::Input::UnregisterOutputFactory("mock_joycon_swap");
    };

    SysmixTests::Context context;
    auto* controller =
        context.system.HIDCore().GetEmulatedController(Core::HID::NpadIdType::Player1);
    REQUIRE(controller != nullptr);
    controller->SetNpadStyleIndex(Core::HID::NpadStyleIndex::Fullkey);
    controller->ReloadFromSettings();
    Common::ParamPackage mock_joycon_param;
    mock_joycon_param.Set("engine", "mock_joycon_swap");
    controller->SetButtonParam(Settings::NativeButton::A, mock_joycon_param);
    controller->Connect();

    Service::KernelHelpers::ServiceContext service_context{context.system, "nfc:mf:u"};
    auto* availability_event = service_context.CreateEvent("NfcTest:SwapAvailability");
    SCOPE_EXIT {
        service_context.CloseEvent(availability_event);
    };

    Service::NFC::NfcDevice device{Core::HID::NpadIdType::Player1, context.system, service_context,
                                   availability_event};
    device.Initialize();
    REQUIRE(device.StartDetection(Service::NFC::NfcProtocol::All).IsSuccess());

    auto fig_a = MakeMifareImage(0x21);
    REQUIRE(virtual_amiibo.engine->LoadAmiibo(std::span<u8>{fig_a}) ==
            InputCommon::VirtualAmiibo::Info::Success);
    REQUIRE(device.GetCurrentState() == Service::NFC::DeviceState::TagFound);

    std::vector<Service::NFC::MifareReadBlockParameter> read_18(18);
    for (std::size_t i = 0; i < read_18.size(); ++i) {
        read_18[i].sector_number = static_cast<u8>(i + 4);
        read_18[i].sector_key.command = Service::NFC::MifareCmd::Read;
        read_18[i].sector_key.unknown = 1;
    }
    std::vector<Service::NFC::MifareReadBlockData> out_18(18);
    CHECK(device.ReadMifare(read_18, out_18) == Service::NFC::ResultTagRemoved);
    // Output buffer must remain untouched (zero torn blocks from figure 1).
    for (const auto& entry : out_18) {
        CHECK(entry.sector_number == 0);
        CHECK(std::all_of(entry.data.begin(), entry.data.end(), [](u8 b) { return b == 0; }));
    }

    // Close the Part 1 tag, remove the mock physical controller, and stress concurrent UI
    // LoadAmiibo/CloseAmiibo vs HLE StartDetection/GetTagInfo/ReadMifare without deadlock or torn
    // data.
    REQUIRE(virtual_amiibo.engine->CloseAmiibo() == InputCommon::VirtualAmiibo::Info::Success);
    controller->SetButtonParam(Settings::NativeButton::A, Common::ParamPackage{});
    for (std::size_t block = 0; block < 64; ++block) {
        std::fill_n(fig_a.data() + block * kBlockSize, kBlockSize, u8{0x3C});
    }
    auto fig_b = MakeMifareImage(0x00);
    for (std::size_t block = 0; block < 64; ++block) {
        std::fill_n(fig_b.data() + block * kBlockSize, kBlockSize, u8{0xC3});
    }

    std::atomic<std::size_t> hle_ops{0};
    std::atomic<bool> stop{false};
    std::atomic<bool> saw_torn{false};

    std::thread hle_thread([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            (void)device.StartDetection(Service::NFC::NfcProtocol::All);
            Service::NFC::TagInfo info{};
            (void)device.GetTagInfo(info);
            std::vector<Service::NFC::MifareReadBlockData> mt_out(18);
            if (device.ReadMifare(read_18, mt_out).IsSuccess()) {
                const u8 expected = mt_out[0].data[0];
                if (expected != 0x3C && expected != 0xC3) {
                    saw_torn.store(true, std::memory_order_relaxed);
                }
                for (const auto& blk : mt_out) {
                    for (const u8 b : blk.data) {
                        if (b != expected) {
                            saw_torn.store(true, std::memory_order_relaxed);
                        }
                    }
                }
            }
            hle_ops.fetch_add(1, std::memory_order_release);
            std::this_thread::yield();
        }
    });

    while (hle_ops.load(std::memory_order_acquire) == 0) {
        std::this_thread::yield();
    }

    for (int iter = 0; iter < 64; ++iter) {
        auto& img = (iter % 2 == 0) ? fig_a : fig_b;
        (void)virtual_amiibo.engine->LoadAmiibo(std::span<u8>{img});
        std::this_thread::yield();
        (void)virtual_amiibo.engine->CloseAmiibo();
    }

    stop.store(true, std::memory_order_relaxed);
    hle_thread.join();
    device.Finalize();
    CHECK_FALSE(saw_torn.load());
}

} // namespace
