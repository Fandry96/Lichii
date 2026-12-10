// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <filesystem>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/fs/file.h"
#include "common/fs/path_util.h"
#include "common/input.h"
#include "input_common/drivers/virtual_amiibo.h"
#include "tests/common/temp_dir.h"

namespace {

constexpr PadIdentifier kPad{};
constexpr std::size_t kMifare1kSize = 0x400;
constexpr std::size_t kBlockSize = 0x10;

std::vector<u8> MakeMifareImage(u8 seed) {
    std::vector<u8> data(kMifare1kSize);
    for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<u8>((i * 7 + seed) & 0xFFU);
    }
    return data;
}

std::filesystem::path WriteTempFile(const std::filesystem::path& dir, const char* name,
                                    const std::vector<u8>& bytes) {
    const auto path = dir / name;
    const Common::FS::IOFile file{path, Common::FS::FileAccessMode::Write,
                                  Common::FS::FileType::BinaryFile};
    REQUIRE(file.IsOpen());
    REQUIRE(file.Write(bytes) == bytes.size());
    REQUIRE(file.Flush());
    return path;
}

std::vector<u8> ReadFileBytes(const std::filesystem::path& path) {
    const Common::FS::IOFile file{path, Common::FS::FileAccessMode::Read,
                                  Common::FS::FileType::BinaryFile};
    REQUIRE(file.IsOpen());
    std::vector<u8> out(file.GetSize());
    REQUIRE(file.Read(out) == out.size());
    return out;
}

void StartPolling(InputCommon::VirtualAmiibo& amiibo) {
    amiibo.PreSetController(kPad);
    REQUIRE(amiibo.SetPollingMode(kPad, Common::Input::PollingMode::NFC) ==
            Common::Input::DriverResult::Success);
    REQUIRE(amiibo.StartNfcPolling(kPad) == Common::Input::NfcState::Success);
}

TEST_CASE("VirtualAmiibo loads .bin, .dump, and .sky MIFARE 1K files and persists writes",
          "[input_common][nfc][mifare]") {
    Tests::TempDir temp{"virtual-amiibo-mifare"};

    for (const char* name : {"crystal.bin", "crystal.dump", "crystal.sky"}) {
        CAPTURE(name);
        const auto initial = MakeMifareImage(0x11);
        const auto path = WriteTempFile(temp.Path(), name, initial);
        const auto utf8_path = Common::FS::PathToUTF8String(path);

        InputCommon::VirtualAmiibo amiibo{"virtual_amiibo_test"};
        StartPolling(amiibo);
        REQUIRE(amiibo.LoadAmiibo(utf8_path) == InputCommon::VirtualAmiibo::Info::Success);
        CHECK(amiibo.GetLastFilePath() == utf8_path);

        // Write two distinct 16-byte blocks (Creation Crystal sectors).
        Common::Input::MifareRequest write_req{};
        write_req.data[0].command = 0xA0;
        write_req.data[0].sector = 4;
        write_req.data[0].data = {0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
                                  0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F};
        write_req.data[1].command = 0xA0;
        write_req.data[1].sector = 63;
        write_req.data[1].data = {0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7,
                                  0xA8, 0xA9, 0xAA, 0xAB, 0xAC, 0xAD, 0xAE, 0xAF};

        REQUIRE(amiibo.WriteMifareData(kPad, write_req) == Common::Input::NfcState::Success);

        // Verify persisted bytes on disk directly.
        const auto disk = ReadFileBytes(path);
        REQUIRE(disk.size() == kMifare1kSize);
        CHECK(std::memcmp(disk.data() + 4 * kBlockSize, write_req.data[0].data.data(),
                          kBlockSize) == 0);
        CHECK(std::memcmp(disk.data() + 63 * kBlockSize, write_req.data[1].data.data(),
                          kBlockSize) == 0);

        // Reload into a fresh VirtualAmiibo and verify ReadMifareData sees the persisted blocks.
        InputCommon::VirtualAmiibo reloaded{"virtual_amiibo_reloaded"};
        StartPolling(reloaded);
        REQUIRE(reloaded.LoadAmiibo(utf8_path) == InputCommon::VirtualAmiibo::Info::Success);
        Common::Input::MifareRequest read_req{};
        read_req.data[0].command = 0x30;
        read_req.data[0].sector = 4;
        read_req.data[1].command = 0x30;
        read_req.data[1].sector = 63;
        Common::Input::MifareRequest read_out{};
        REQUIRE(reloaded.ReadMifareData(kPad, read_req, read_out) ==
                Common::Input::NfcState::Success);
        CHECK(read_out.data[0].data == write_req.data[0].data);
        CHECK(read_out.data[1].data == write_req.data[1].data);
    }
}

TEST_CASE("VirtualAmiibo WriteMifareData fails atomically on out-of-bounds block",
          "[input_common][nfc][mifare]") {
    Tests::TempDir temp{"virtual-amiibo-atomic"};
    const auto initial = MakeMifareImage(0x22);
    const auto path = WriteTempFile(temp.Path(), "crystal.sky", initial);
    const auto utf8_path = Common::FS::PathToUTF8String(path);

    InputCommon::VirtualAmiibo amiibo{"virtual_amiibo_atomic"};
    StartPolling(amiibo);
    REQUIRE(amiibo.LoadAmiibo(utf8_path) == InputCommon::VirtualAmiibo::Info::Success);

    // Block 4 is valid, block 64 is out-of-bounds for MIFARE 1K: neither RAM nor disk may mutate.
    Common::Input::MifareRequest bad_req{};
    bad_req.data[0].command = 0xA0;
    bad_req.data[0].sector = 4;
    bad_req.data[0].data.fill(0xEE);
    bad_req.data[1].command = 0xA0;
    bad_req.data[1].sector = 64;
    bad_req.data[1].data.fill(0xDD);

    CHECK(amiibo.WriteMifareData(kPad, bad_req) == Common::Input::NfcState::WriteFailed);
    CHECK(ReadFileBytes(path) == initial);

    Common::Input::MifareRequest read_req{};
    read_req.data[0].command = 0x30;
    read_req.data[0].sector = 4;
    Common::Input::MifareRequest read_out{};
    REQUIRE(amiibo.ReadMifareData(kPad, read_req, read_out) == Common::Input::NfcState::Success);
    CHECK(std::memcmp(read_out.data[0].data.data(), initial.data() + 4 * kBlockSize, kBlockSize) ==
          0);
}

TEST_CASE("VirtualAmiibo span load clears prior file_path and supports repeated figure swaps",
          "[input_common][nfc][mifare]") {
    Tests::TempDir temp{"virtual-amiibo-swap"};
    const auto file_initial = MakeMifareImage(0x33);
    const auto path = WriteTempFile(temp.Path(), "prior.dump", file_initial);
    const auto utf8_path = Common::FS::PathToUTF8String(path);

    InputCommon::VirtualAmiibo amiibo{"virtual_amiibo_swap"};
    StartPolling(amiibo);
    REQUIRE(amiibo.LoadAmiibo(utf8_path) == InputCommon::VirtualAmiibo::Info::Success);
    REQUIRE(amiibo.CloseAmiibo() == InputCommon::VirtualAmiibo::Info::Success);

    // Loading an in-memory span must clear file_path so subsequent writes do not touch prior.dump.
    auto span_bytes = MakeMifareImage(0x77);
    REQUIRE(amiibo.LoadAmiibo(std::span<u8>{span_bytes}) ==
            InputCommon::VirtualAmiibo::Info::Success);
    CHECK(amiibo.GetLastFilePath().empty());

    Common::Input::MifareRequest write_req{};
    write_req.data[0].command = 0xA0;
    write_req.data[0].sector = 8;
    write_req.data[0].data.fill(0x99);
    REQUIRE(amiibo.WriteMifareData(kPad, write_req) == Common::Input::NfcState::Success);
    CHECK(ReadFileBytes(path) == file_initial);
    REQUIRE(amiibo.CloseAmiibo() == InputCommon::VirtualAmiibo::Info::Success);

    // Swap figures 64 times cleanly.
    for (u8 i = 0; i < 64; ++i) {
        auto img = MakeMifareImage(i);
        REQUIRE(amiibo.LoadAmiibo(std::span<u8>{img}) == InputCommon::VirtualAmiibo::Info::Success);
        CHECK(amiibo.GetCurrentState() == InputCommon::VirtualAmiibo::State::TagNearby);
        REQUIRE(amiibo.CloseAmiibo() == InputCommon::VirtualAmiibo::Info::Success);
        CHECK(amiibo.GetCurrentState() == InputCommon::VirtualAmiibo::State::WaitingForAmiibo);
    }
}

} // namespace
