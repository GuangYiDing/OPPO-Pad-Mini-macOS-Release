// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C real-source C++ host unit test for board/opd2515/package/Opd2515EspBlockMap.h
// (Issue #384: 512 B/sector and 4096 B/sector FAT32 ESP sector alignment & 4 KiB RMW).

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "../board/opd2515/package/Opd2515EspBlockMap.h"

static void expect(bool cond, const char *msg)
{
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        std::abort();
    }
}

static void test_bpb_sector_size_detection()
{
    // Exact 96-byte FAT32 BPB captured from real OPD2515 p17 unixnu_esp in Issue #384
    // (0x0B..0x0C = 0x00 0x02 => 512 B/sector, 0x0D = 0x08 => 4096 B cluster, "FAT32   ")
    static const uint8_t kIssue384Prefix[96] = {
        0xeb, 0x58, 0x90, 0x42, 0x53, 0x44, 0x20, 0x20, 0x34, 0x2e, 0x34, 0x00, 0x02, 0x08, 0x20, 0x00,
        0x02, 0x00, 0x00, 0x00, 0x00, 0xf0, 0x00, 0x00, 0x20, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x10, 0x00, 0xfe, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00,
        0x01, 0x00, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x29, 0x0f, 0x1c, 0x9c, 0x4b, 0x55, 0x4e, 0x49, 0x58, 0x4e, 0x55, 0x5f, 0x45, 0x53,
        0x50, 0x20, 0x46, 0x41, 0x54, 0x33, 0x32, 0x20, 0x20, 0x20, 0xfa, 0x31, 0xc0, 0x8e, 0xd0, 0xbc,
    };

    uint8_t blk512[4096] = {};
    std::memcpy(blk512, kIssue384Prefix, sizeof(kIssue384Prefix));
    blk512[510] = 0x55;
    blk512[511] = 0xaa;
    expect(opd2515_esp_detect_logical_block_bytes(blk512, sizeof(blk512), 4096u) == 512u,
           "Issue #384 512 B/sector FAT32 BPB must detect 512 B logical blocks");

    // Standard 4096 B/sector FAT32 BPB (docs/DUALBOOT_GUIDE.md `mkfs.fat -F 32 -S 4096`)
    uint8_t blk4096[4096] = {};
    std::memcpy(blk4096, blk512, sizeof(blk4096));
    blk4096[11] = 0x00;
    blk4096[12] = 0x10; // 4096
    blk4096[13] = 0x01; // 1 sector/cluster
    expect(opd2515_esp_detect_logical_block_bytes(blk4096, sizeof(blk4096), 4096u) == 4096u,
           "4096 B/sector FAT32 BPB must stay on 4096 B 1:1 path");

    // Invalid signature / non-FAT32 / bad sector size must safely fall back to phys_blk_bytes
    uint8_t bad[4096] = {};
    std::memcpy(bad, blk512, sizeof(bad));
    bad[510] = 0x00;
    expect(opd2515_esp_detect_logical_block_bytes(bad, sizeof(bad), 4096u) == 4096u,
           "invalid BPB magic must fall back to 4096 B");

    std::memcpy(bad, blk512, sizeof(bad));
    bad[11] = 0x00;
    bad[12] = 0x04; // 1024 B/sector (unsupported)
    expect(opd2515_esp_detect_logical_block_bytes(bad, sizeof(bad), 4096u) == 4096u,
           "unsupported BPB sector size must fall back to 4096 B");

    expect(opd2515_esp_detect_logical_block_bytes(nullptr, 0, 4096u) == 4096u,
           "null blk0 must fall back to 4096 B");
}

static void test_4096_direct_passthrough()
{
    constexpr uint32_t kPhysBlk = 4096u;
    constexpr uint32_t kChunk = 4u;
    constexpr uint64_t kPhysTotal = 16u;

    std::vector<uint8_t> disk(kPhysTotal * kPhysBlk);
    for (size_t i = 0; i < disk.size(); ++i) disk[i] = static_cast<uint8_t>((i * 13 + 7) & 0xff);
    std::vector<uint8_t> bounce(kChunk * kPhysBlk, 0);

    uint32_t physReads = 0, physWrites = 0;
    auto readPhys = [&](uint64_t lba, uint32_t cnt, void *dst) -> int {
        expect(lba + cnt <= kPhysTotal, "4K readPhys bounds");
        ++physReads;
        std::memcpy(dst, disk.data() + lba * kPhysBlk, static_cast<size_t>(cnt) * kPhysBlk);
        return 0;
    };
    auto writePhys = [&](uint64_t lba, uint32_t cnt, const void *src) -> int {
        expect(lba + cnt <= kPhysTotal, "4K writePhys bounds");
        ++physWrites;
        std::memcpy(disk.data() + lba * kPhysBlk, src, static_cast<size_t>(cnt) * kPhysBlk);
        return 0;
    };

    // Write 6 blocks (exceeding kChunk=4 -> 2 chunks, ZERO extra reads!)
    std::vector<uint8_t> payload(6 * kPhysBlk, 0xA5);
    uint64_t done = 0;
    auto st = opd2515_esp_transfer_sectors(
        true, 3, 6, kPhysTotal, kPhysBlk, kPhysBlk, kChunk, bounce.data(),
        readPhys, writePhys, [] { return true; },
        [&](uint64_t off, void *dst, uint32_t len) { std::memcpy(dst, payload.data() + off, len); return true; },
        [&](uint64_t, const void *, uint32_t) { return false; },
        &done);
    expect(st == kOpdEspIoOk && done == 6 * kPhysBlk, "4K write ok");
    expect(physReads == 0 && physWrites == 2, "4K write must do zero RMW reads and 2 chunk writes");

    // Read back 6 blocks
    std::vector<uint8_t> got(6 * kPhysBlk, 0);
    st = opd2515_esp_transfer_sectors(
        false, 3, 6, kPhysTotal, kPhysBlk, kPhysBlk, kChunk, bounce.data(),
        readPhys, writePhys, [] { return false; },
        [&](uint64_t, void *, uint32_t) { return false; },
        [&](uint64_t off, const void *src, uint32_t len) { std::memcpy(got.data() + off, src, len); return true; },
        &done);
    expect(st == kOpdEspIoOk && done == 6 * kPhysBlk && got == payload, "4K readback matches");
}

static void test_512_sector_rmw_and_boundaries()
{
    constexpr uint32_t kPhysBlk = 4096u;
    constexpr uint32_t kLogBlk = 512u;
    constexpr uint32_t kChunk = 4u;   // 16 KiB bounce = 32 logical sectors
    constexpr uint64_t kPhysTotal = 20u;
    constexpr uint64_t kLogTotal = kPhysTotal * (kPhysBlk / kLogBlk); // 160 logical sectors

    std::vector<uint8_t> disk(kPhysTotal * kPhysBlk);
    for (size_t i = 0; i < disk.size(); ++i) disk[i] = static_cast<uint8_t>((i * 31 + 17) & 0xff);
    std::vector<uint8_t> expected = disk;
    std::vector<uint8_t> bounce(kChunk * kPhysBlk, 0);

    auto readPhys = [&](uint64_t lba, uint32_t cnt, void *dst) -> int {
        expect(cnt >= 1 && cnt <= kChunk && lba + cnt <= kPhysTotal, "512->4K readPhys bounds");
        std::memcpy(dst, disk.data() + lba * kPhysBlk, static_cast<size_t>(cnt) * kPhysBlk);
        return 0;
    };
    auto writePhys = [&](uint64_t lba, uint32_t cnt, const void *src) -> int {
        expect(cnt >= 1 && cnt <= kChunk && lba + cnt <= kPhysTotal, "512->4K writePhys bounds");
        std::memcpy(disk.data() + lba * kPhysBlk, src, static_cast<size_t>(cnt) * kPhysBlk);
        return 0;
    };

    auto verifyWriteAndRead = [&](uint64_t startSec, uint64_t countSec, uint8_t tag) {
        std::vector<uint8_t> wbuf(countSec * kLogBlk);
        for (size_t i = 0; i < wbuf.size(); ++i) wbuf[i] = static_cast<uint8_t>((tag + i * 7) & 0xff);

        uint64_t done = 0;
        auto st = opd2515_esp_transfer_sectors(
            true, startSec, countSec, kLogTotal, kLogBlk, kPhysBlk, kChunk, bounce.data(),
            readPhys, writePhys, [] { return true; },
            [&](uint64_t off, void *dst, uint32_t len) { std::memcpy(dst, wbuf.data() + off, len); return true; },
            [&](uint64_t, const void *, uint32_t) { return false; },
            &done);
        expect(st == kOpdEspIoOk && done == countSec * kLogBlk, "512B write ok");
        std::memcpy(expected.data() + startSec * kLogBlk, wbuf.data(), wbuf.size());
        expect(disk == expected, "backing 4K store matches reference byte-for-byte after 512B RMW write");

        std::vector<uint8_t> rbuf(countSec * kLogBlk, 0);
        st = opd2515_esp_transfer_sectors(
            false, startSec, countSec, kLogTotal, kLogBlk, kPhysBlk, kChunk, bounce.data(),
            readPhys, writePhys, [] { return false; },
            [&](uint64_t, void *, uint32_t) { return false; },
            [&](uint64_t off, const void *src, uint32_t len) { std::memcpy(rbuf.data() + off, src, len); return true; },
            &done);
        expect(st == kOpdEspIoOk && done == countSec * kLogBlk && rbuf == wbuf, "512B readback exact");
    };

    // 1. Single unaligned 512B sector in the middle of physical block 0 (preserves other 7 sectors!)
    verifyWriteAndRead(3, 1, 0x11);
    // 2. Unaligned write crossing physical block boundary (sectors 6..10)
    verifyWriteAndRead(6, 5, 0x22);
    // 3. Multi-chunk (> kChunk*8 = 32 sectors) unaligned head + aligned middle + unaligned tail
    verifyWriteAndRead(11, 55, 0x33);
    // 4. Last sector of the partition (boundary check!)
    verifyWriteAndRead(kLogTotal - 1, 1, 0x44);
    // 5. Unaligned read across multiple chunks starting at sector 5
    {
        const uint64_t cnt = 43;
        std::vector<uint8_t> rbuf(cnt * kLogBlk, 0);
        uint64_t done = 0;
        auto st = opd2515_esp_transfer_sectors(
            false, 5, cnt, kLogTotal, kLogBlk, kPhysBlk, kChunk, bounce.data(),
            readPhys, writePhys, [] { return false; },
            [&](uint64_t, void *, uint32_t) { return false; },
            [&](uint64_t off, const void *src, uint32_t len) { std::memcpy(rbuf.data() + off, src, len); return true; },
            &done);
        expect(st == kOpdEspIoOk && done == cnt * kLogBlk, "multi-chunk unaligned read ok");
        expect(std::memcmp(rbuf.data(), expected.data() + 5 * kLogBlk, rbuf.size()) == 0,
               "multi-chunk unaligned read matches reference");
    }

    // 6. Mid-write lease expiry MUST halt immediately with kOpdEspIoNotWritable
    {
        int writesSeen = 0;
        int rwCalls = 0;
        std::vector<uint8_t> wbuf(20 * kLogBlk, 0xEE);
        uint64_t done = 0;
        auto st = opd2515_esp_transfer_sectors(
            true, 5, 20, kLogTotal, kLogBlk, kPhysBlk, kChunk, bounce.data(),
            readPhys,
            [&](uint64_t lba, uint32_t cnt, const void *src) -> int {
                ++writesSeen;
                return writePhys(lba, cnt, src);
            },
            [&]() -> bool {
                // Allow first partial head block (2 checks), expire before middle full block
                return (++rwCalls) <= 2;
            },
            [&](uint64_t off, void *dst, uint32_t len) { std::memcpy(dst, wbuf.data() + off, len); return true; },
            [&](uint64_t, const void *, uint32_t) { return false; },
            &done);
        expect(st == kOpdEspIoNotWritable, "mid-write lease expiry must return kOpdEspIoNotWritable");
        expect(writesSeen == 1 && done == 3 * kLogBlk, "must stop right after lease expires");
    }

    // 7. Fail-closed bounds & overflow checks (ZERO physical I/O!)
    {
        bool touched = false;
        auto forbid = [&](uint64_t, uint32_t, auto *) -> int { touched = true; return -1; };
        uint64_t done = 999;
        auto st1 = opd2515_esp_transfer_sectors(
            false, kLogTotal, 1, kLogTotal, kLogBlk, kPhysBlk, kChunk, bounce.data(),
            forbid, forbid, [] { return true; },
            [](uint64_t, void *, uint32_t) { return true; },
            [](uint64_t, const void *, uint32_t) { return true; },
            &done);
        expect(st1 == kOpdEspIoBadArg && done == 0 && !touched, "OOB start sector must fail closed");

        auto st2 = opd2515_esp_transfer_sectors(
            false, kLogTotal - 2, 3, kLogTotal, kLogBlk, kPhysBlk, kChunk, bounce.data(),
            forbid, forbid, [] { return true; },
            [](uint64_t, void *, uint32_t) { return true; },
            [](uint64_t, const void *, uint32_t) { return true; },
            &done);
        expect(st2 == kOpdEspIoBadArg && done == 0 && !touched, "OOB count must fail closed");

        auto st3 = opd2515_esp_transfer_sectors(
            false, 0, 0, kLogTotal, kLogBlk, kPhysBlk, kChunk, bounce.data(),
            forbid, forbid, [] { return true; },
            [](uint64_t, void *, uint32_t) { return true; },
            [](uint64_t, const void *, uint32_t) { return true; },
            &done);
        expect(st3 == kOpdEspIoBadArg && done == 0 && !touched, "zero count must fail closed");

        // chunk_phys_blocks * phys_block_bytes overflow (> UINT32_MAX) must fail closed
        auto st4 = opd2515_esp_transfer_sectors(
            false, 0, 1, kLogTotal, kLogBlk, kPhysBlk, (UINT32_MAX / kPhysBlk) + 1u, bounce.data(),
            forbid, forbid, [] { return true; },
            [](uint64_t, void *, uint32_t) { return true; },
            [](uint64_t, const void *, uint32_t) { return true; },
            &done);
        expect(st4 == kOpdEspIoBadArg && done == 0 && !touched, "chunk overflow must fail closed");
    }

    // 8. Error path tests: read_phys failure, client buffer failure during RMW (must NEVER write_phys),
    //    and write_phys failure with rw_active=true (kOpdEspIoError) vs rw_active=false (kOpdEspIoNotWritable).
    {
        std::vector<uint8_t> wbuf(4 * kLogBlk, 0xCC);
        uint64_t done = 0;

        // 8a. read_phys fails during RMW head -> kOpdEspIoError, write_phys NEVER called
        bool wrote = false;
        auto stR = opd2515_esp_transfer_sectors(
            true, 3, 2, kLogTotal, kLogBlk, kPhysBlk, kChunk, bounce.data(),
            [](uint64_t, uint32_t, void *) -> int { return -1; },
            [&](uint64_t, uint32_t, const void *) -> int { wrote = true; return 0; },
            [] { return true; },
            [&](uint64_t off, void *dst, uint32_t len) { std::memcpy(dst, wbuf.data() + off, len); return true; },
            [](uint64_t, const void *, uint32_t) { return false; },
            &done);
        expect(stR == kOpdEspIoError && done == 0 && !wrote, "RMW read_phys failure must abort before write_phys");

        // 8b. read_client_buf fails during RMW -> kOpdEspIoError, write_phys NEVER called
        wrote = false;
        auto stC = opd2515_esp_transfer_sectors(
            true, 3, 2, kLogTotal, kLogBlk, kPhysBlk, kChunk, bounce.data(),
            readPhys,
            [&](uint64_t, uint32_t, const void *) -> int { wrote = true; return 0; },
            [] { return true; },
            [](uint64_t, void *, uint32_t) { return false; },
            [](uint64_t, const void *, uint32_t) { return false; },
            &done);
        expect(stC == kOpdEspIoError && done == 0 && !wrote, "client read failure during RMW must never call write_phys");

        // 8c. write_client_buf fails during read -> kOpdEspIoError
        auto stWC = opd2515_esp_transfer_sectors(
            false, 3, 2, kLogTotal, kLogBlk, kPhysBlk, kChunk, bounce.data(),
            readPhys, writePhys, [] { return false; },
            [](uint64_t, void *, uint32_t) { return false; },
            [](uint64_t, const void *, uint32_t) { return false; },
            &done);
        expect(stWC == kOpdEspIoError && done == 0, "client write failure during read must return kOpdEspIoError");

        // 8d. write_phys fails while rw_active stays true -> kOpdEspIoError
        auto stW1 = opd2515_esp_transfer_sectors(
            true, 3, 2, kLogTotal, kLogBlk, kPhysBlk, kChunk, bounce.data(),
            readPhys,
            [](uint64_t, uint32_t, const void *) -> int { return -1; },
            [] { return true; },
            [&](uint64_t off, void *dst, uint32_t len) { std::memcpy(dst, wbuf.data() + off, len); return true; },
            [](uint64_t, const void *, uint32_t) { return false; },
            &done);
        expect(stW1 == kOpdEspIoError && done == 0, "write_phys I/O failure with lease active -> kOpdEspIoError");

        // 8e. write_phys fails because lease expired concurrently -> kOpdEspIoNotWritable
        int activeCalls = 0;
        auto stW2 = opd2515_esp_transfer_sectors(
            true, 3, 2, kLogTotal, kLogBlk, kPhysBlk, kChunk, bounce.data(),
            readPhys,
            [](uint64_t, uint32_t, const void *) -> int { return -1; },
            [&]() -> bool { return (++activeCalls) <= 2; }, // true before write_phys, false on error classification
            [&](uint64_t off, void *dst, uint32_t len) { std::memcpy(dst, wbuf.data() + off, len); return true; },
            [](uint64_t, const void *, uint32_t) { return false; },
            &done);
        expect(stW2 == kOpdEspIoNotWritable && done == 0, "write_phys failure after concurrent lease expiry -> kOpdEspIoNotWritable");
    }
}

int main()
{
    test_bpb_sector_size_detection();
    test_4096_direct_passthrough();
    test_512_sector_rmw_and_boundaries();
    std::printf("PASS: esp_block_map_host_test (3/3 suites: BPB 512/4096 detection, 4K passthrough, 512B RMW + lease expiry + bounds)\n");
    return 0;
}
