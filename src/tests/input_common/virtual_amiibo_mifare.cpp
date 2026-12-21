// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#endif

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

TEST_CASE("VirtualAmiibo preserves preexisting .tmp files and 572-byte amiibo trailers",
          "[input_common][nfc][mifare]") {
    Tests::TempDir temp{"virtual-amiibo-preserve"};

    // 1. Preexisting .tmp.1 sentinel file must not be overwritten or deleted by atomic save.
    const auto crystal_path = WriteTempFile(temp.Path(), "crystal.sky", MakeMifareImage(0x44));
    const std::vector<u8> sentinel_bytes = {'S', 'E', 'N', 'T', 'I', 'N', 'E', 'L'};
    const auto sentinel_path = WriteTempFile(temp.Path(), "crystal.sky.tmp.1", sentinel_bytes);

    InputCommon::VirtualAmiibo mifare{"virtual_amiibo_sentinel"};
    StartPolling(mifare);
    REQUIRE(mifare.LoadAmiibo(Common::FS::PathToUTF8String(crystal_path)) ==
            InputCommon::VirtualAmiibo::Info::Success);
    Common::Input::MifareRequest req{};
    req.data[0].command = 0xA0;
    req.data[0].sector = 4;
    req.data[0].data.fill(0xAB);
    REQUIRE(mifare.WriteMifareData(kPad, req) == Common::Input::NfcState::Success);
    CHECK(ReadFileBytes(sentinel_path) == sentinel_bytes);

    // 2. Writing 540 bytes to a 572-byte signed amiibo dump preserves its 32-byte trailer.
    constexpr std::size_t kAmiiboSize = 0x21C;
    constexpr std::size_t kSignedAmiiboSize = 0x23C;
    std::vector<u8> signed_dump(kSignedAmiiboSize, 0x10);
    for (std::size_t i = kAmiiboSize; i < kSignedAmiiboSize; ++i) {
        signed_dump[i] = static_cast<u8>(0xC0 + (i - kAmiiboSize));
    }
    const auto amiibo_path = WriteTempFile(temp.Path(), "signed_amiibo.bin", signed_dump);
    InputCommon::VirtualAmiibo signed_amiibo{"virtual_amiibo_signed"};
    StartPolling(signed_amiibo);
    REQUIRE(signed_amiibo.LoadAmiibo(Common::FS::PathToUTF8String(amiibo_path)) ==
            InputCommon::VirtualAmiibo::Info::Success);
    std::vector<u8> updated_payload(kAmiiboSize, 0x5A);
    REQUIRE(signed_amiibo.WriteNfcData(kPad, updated_payload) == Common::Input::NfcState::Success);
    const auto persisted_signed = ReadFileBytes(amiibo_path);
    REQUIRE(persisted_signed.size() == kSignedAmiiboSize);
    CHECK(std::memcmp(persisted_signed.data(), updated_payload.data(), kAmiiboSize) == 0);
    CHECK(std::memcmp(persisted_signed.data() + kAmiiboSize, signed_dump.data() + kAmiiboSize,
                      kSignedAmiiboSize - kAmiiboSize) == 0);

    // 2b. If the backing signed amiibo file cannot be inspected (removed/unreadable), WriteNfcData
    // fails rather than writing a truncated 540-byte replacement.
    REQUIRE(std::filesystem::remove(amiibo_path));
    CHECK(signed_amiibo.WriteNfcData(kPad, updated_payload) == Common::Input::NfcState::WriteFailed);
    CHECK_FALSE(std::filesystem::exists(amiibo_path));

#ifndef _WIN32
    // 2c. Long (240-byte) dump basenames stay under NAME_MAX=255 because the sibling temp name is
    // short and independent of the dump basename.
    const std::string long_name = std::string(236, 'a') + ".sky";
    const auto long_path = WriteTempFile(temp.Path(), long_name.c_str(), MakeMifareImage(0x66));
    InputCommon::VirtualAmiibo long_amiibo{"virtual_amiibo_long"};
    StartPolling(long_amiibo);
    REQUIRE(long_amiibo.LoadAmiibo(Common::FS::PathToUTF8String(long_path)) ==
            InputCommon::VirtualAmiibo::Info::Success);
    REQUIRE(long_amiibo.WriteMifareData(kPad, req) == Common::Input::NfcState::Success);
    const auto long_after = ReadFileBytes(long_path);
    CHECK(std::memcmp(long_after.data() + 4 * kBlockSize, req.data[0].data.data(), kBlockSize) == 0);
#endif

#ifndef _WIN32
    // 3. On POSIX, writing through a symlink updates the target and keeps the symlink intact.
    const auto target_path = WriteTempFile(temp.Path(), "real_crystal.sky", MakeMifareImage(0x55));
    REQUIRE(::chmod(target_path.c_str(), 0644) == 0);
    const auto link_path = temp.Path() / "linked_crystal.sky";
    std::filesystem::create_symlink(target_path, link_path);
    InputCommon::VirtualAmiibo sym_amiibo{"virtual_amiibo_symlink"};
    StartPolling(sym_amiibo);
    REQUIRE(sym_amiibo.LoadAmiibo(Common::FS::PathToUTF8String(link_path)) ==
            InputCommon::VirtualAmiibo::Info::Success);
    REQUIRE(sym_amiibo.WriteMifareData(kPad, req) == Common::Input::NfcState::Success);
    CHECK(std::filesystem::is_symlink(link_path));
    struct stat target_stat{};
    REQUIRE(::stat(target_path.c_str(), &target_stat) == 0);
    CHECK((target_stat.st_mode & 0777) == 0644);
    const auto target_after = ReadFileBytes(target_path);
    CHECK(std::memcmp(target_after.data() + 4 * kBlockSize, req.data[0].data.data(), kBlockSize) ==
          0);
#endif
}

TEST_CASE("VirtualAmiibo span loads clamp 572-byte signed amiibos and zero 532-byte tails",
          "[input_common][nfc][mifare]") {
    constexpr std::size_t kAmiiboSize = 0x21C;
    constexpr std::size_t kAmiiboNoPasswordSize = 0x214;
    constexpr std::size_t kSignedAmiiboSize = 0x23C;

    InputCommon::VirtualAmiibo amiibo{"virtual_amiibo_span_bounds"};
    StartPolling(amiibo);

    // First load a 1024-byte MIFARE tag filled with 0xFE so the internal vector grows to 0x400
    // with non-zero trailing bytes.
    auto mifare = MakeMifareImage(0xFE);
    std::fill(mifare.begin(), mifare.end(), u8{0xFE});
    REQUIRE(amiibo.LoadAmiibo(std::span<u8>{mifare}) == InputCommon::VirtualAmiibo::Info::Success);
    REQUIRE(amiibo.CloseAmiibo() == InputCommon::VirtualAmiibo::Info::Success);

    // Loading a 532-byte passwordless amiibo must zero [0x214..0x21C) instead of keeping MIFARE tail.
    std::vector<u8> short_amiibo(kAmiiboNoPasswordSize, 0x33);
    REQUIRE(amiibo.LoadAmiibo(std::span<u8>{short_amiibo}) ==
            InputCommon::VirtualAmiibo::Info::Success);
    std::vector<u8> read_short;
    REQUIRE(amiibo.ReadAmiiboData(kPad, read_short) == Common::Input::NfcState::Success);
    REQUIRE(read_short.size() == kAmiiboSize);
    CHECK(std::all_of(read_short.begin(), read_short.begin() + kAmiiboNoPasswordSize,
                      [](u8 b) { return b == 0x33; }));
    CHECK(std::all_of(read_short.begin() + kAmiiboNoPasswordSize, read_short.end(),
                      [](u8 b) { return b == 0x00; }));
    REQUIRE(amiibo.CloseAmiibo() == InputCommon::VirtualAmiibo::Info::Success);

    // Loading a 572-byte signed amiibo via span must clamp to 0x21C without heap overflow.
    std::vector<u8> signed_amiibo(kSignedAmiiboSize, 0x7A);
    std::fill(signed_amiibo.begin() + kAmiiboSize, signed_amiibo.end(), u8{0xEE});
    REQUIRE(amiibo.LoadAmiibo(std::span<u8>{signed_amiibo}) ==
            InputCommon::VirtualAmiibo::Info::Success);
    std::vector<u8> read_signed;
    REQUIRE(amiibo.ReadAmiiboData(kPad, read_signed) == Common::Input::NfcState::Success);
    CHECK(read_signed == std::vector<u8>(kAmiiboSize, 0x7A));
}

TEST_CASE("Empty-span WriteMifareData respects base NotSupported and WrongDeviceState contracts",
          "[input_common][nfc][mifare]") {
    auto null_out = Common::Input::CreateOutputDeviceFromString("engine:null");
    REQUIRE(null_out != nullptr);
    CHECK(null_out->WriteMifareData(std::span<const Common::Input::MifareData>{}) ==
          Common::Input::NfcState::NotSupported);

    InputCommon::VirtualAmiibo idle_amiibo{"virtual_amiibo_empty_span"};
    CHECK(idle_amiibo.WriteMifareData(kPad, std::span<const Common::Input::MifareData>{}) ==
          Common::Input::NfcState::WrongDeviceState);
}

TEST_CASE("VirtualAmiibo synchronizes concurrent UI LoadAmiibo/CloseAmiibo against HLE MIFARE I/O",
          "[input_common][nfc][mifare]") {
    Tests::TempDir temp{"virtual-amiibo-mt"};
    auto fig_a = MakeMifareImage(0x00);
    auto fig_b = MakeMifareImage(0x00);
    for (std::size_t block = 0; block < 64; ++block) {
        std::fill_n(fig_a.data() + block * kBlockSize, kBlockSize, u8{0xA5});
        std::fill_n(fig_b.data() + block * kBlockSize, kBlockSize, u8{0x5A});
    }
    const auto file_a = WriteTempFile(temp.Path(), "fig_a.sky", fig_a);
    const auto utf8_a = Common::FS::PathToUTF8String(file_a);

    InputCommon::VirtualAmiibo amiibo{"virtual_amiibo_mt"};
    StartPolling(amiibo);

    // Register an NFC callback that re-enters VirtualAmiibo getters and MIFARE reads to prove
    // SetNfc(...) is never invoked while VirtualAmiibo::mutex is held.
    std::atomic<std::size_t> callback_invocations{0};
    std::atomic<bool> saw_torn_block{false};
    const int cb_key = amiibo.SetCallback(InputCommon::InputIdentifier{
        .identifier = kPad,
        .type = EngineInputType::Nfc,
        .index = 0,
        .callback =
            InputCommon::UpdateCallback{
                .on_change =
                    [&] {
                        (void)amiibo.GetAmiiboState();
                        (void)amiibo.GetPollingMode(kPad);
                        (void)amiibo.GetLastFilePath();
                        Common::Input::MifareRequest cb_req{};
                        cb_req.data[0].command = 0x30;
                        cb_req.data[0].sector = 4;
                        Common::Input::MifareRequest cb_out{};
                        const auto st = amiibo.ReadMifareData(kPad, cb_req, cb_out);
                        if (st == Common::Input::NfcState::Success) {
                            const u8 first = cb_out.data[0].data[0];
                            if (first != 0xA5 && first != 0x5A) {
                                saw_torn_block.store(true, std::memory_order_relaxed);
                            }
                        }
                        callback_invocations.fetch_add(1, std::memory_order_relaxed);
                    },
            },
    });

    std::atomic<bool> stop{false};
    std::atomic<std::size_t> hle_ops{0};

    std::thread hle_worker([&] {
        std::vector<Common::Input::MifareData> multi_read(18);
        for (std::size_t i = 0; i < multi_read.size(); ++i) {
            multi_read[i].command = 0x30;
            multi_read[i].sector = static_cast<u8>(i + 4);
        }
        std::vector<Common::Input::MifareData> multi_out(multi_read.size());

        Common::Input::MifareData single_write{};
        single_write.command = 0xA0;
        single_write.sector = 60;

        std::size_t iter_count = 0;
        std::size_t writes_done = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            const auto read_res = amiibo.ReadMifareData(kPad, multi_read, multi_out);
            if (read_res == Common::Input::NfcState::Success) {
                const u8 expected = multi_out[0].data[0];
                if (expected != 0xA5 && expected != 0x5A) {
                    saw_torn_block.store(true, std::memory_order_relaxed);
                }
                for (const auto& blk : multi_out) {
                    for (const u8 byte : blk.data) {
                        if (byte != expected) {
                            saw_torn_block.store(true, std::memory_order_relaxed);
                        }
                    }
                }
                if ((iter_count++ & 0x7U) == 0 && writes_done < 16) {
                    single_write.data.fill(expected);
                    if (amiibo.WriteMifareData(
                            kPad, std::span<const Common::Input::MifareData>{&single_write, 1}) ==
                        Common::Input::NfcState::Success) {
                        ++writes_done;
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

    for (int iter = 0; iter < 48; ++iter) {
        if ((iter % 3) == 0) {
            (void)amiibo.LoadAmiibo(utf8_a);
        } else if ((iter % 3) == 1) {
            (void)amiibo.LoadAmiibo(std::span<u8>{fig_b});
        } else {
            (void)amiibo.LoadAmiibo(std::span<u8>{fig_a});
        }
        std::this_thread::yield();
        (void)amiibo.ReloadAmiibo();
        (void)amiibo.CloseAmiibo();
    }

    stop.store(true, std::memory_order_relaxed);
    hle_worker.join();
    amiibo.DeleteCallback(cb_key);

    CHECK(callback_invocations.load() > 0);
    CHECK(hle_ops.load(std::memory_order_acquire) > 0);
    CHECK_FALSE(saw_torn_block.load());
}

#ifndef _WIN32
TEST_CASE("VirtualAmiibo preserves POSIX 0444 read-only protection and 0644 mode",
          "[input_common][nfc][mifare]") {
    Tests::TempDir temp{"virtual-amiibo-posix-perms"};
    const auto initial = MakeMifareImage(0x88);
    const auto ro_path = WriteTempFile(temp.Path(), "readonly.sky", initial);
    const auto utf8_path = Common::FS::PathToUTF8String(ro_path);

    REQUIRE(::chmod(ro_path.c_str(), 0444) == 0);

    InputCommon::VirtualAmiibo amiibo{"virtual_amiibo_ro"};
    StartPolling(amiibo);
    REQUIRE(amiibo.LoadAmiibo(utf8_path) == InputCommon::VirtualAmiibo::Info::Success);

    Common::Input::MifareRequest write_req{};
    write_req.data[0].command = 0xA0;
    write_req.data[0].sector = 4;
    write_req.data[0].data.fill(0xCD);

    CHECK(amiibo.WriteMifareData(kPad, write_req) == Common::Input::NfcState::WriteFailed);
    CHECK(amiibo.WriteNfcData(kPad, MakeMifareImage(0x99)) == Common::Input::NfcState::WriteFailed);

    struct stat ro_stat{};
    REQUIRE(::stat(ro_path.c_str(), &ro_stat) == 0);
    CHECK((ro_stat.st_mode & 0777) == 0444);
    CHECK(ReadFileBytes(ro_path) == initial);

    REQUIRE(::chmod(ro_path.c_str(), 0644) == 0);
    REQUIRE(amiibo.WriteMifareData(kPad, write_req) == Common::Input::NfcState::Success);

    struct stat rw_stat{};
    REQUIRE(::stat(ro_path.c_str(), &rw_stat) == 0);
    CHECK((rw_stat.st_mode & 0777) == 0644);
    const auto after = ReadFileBytes(ro_path);
    REQUIRE(after.size() == kMifare1kSize);
    CHECK(std::memcmp(after.data() + 4 * kBlockSize, write_req.data[0].data.data(), kBlockSize) ==
          0);
}
#endif

} // namespace
