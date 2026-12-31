// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure zero-kernel-dependency sector geometry & 4 KiB RMW translation helpers for
// Opd2515EspBlockDevice (LUN0 p17 unixnu_esp).
// Shared directly between board/opd2515/package/Opd2515UfsBlockStorage.cpp and
// Gate C host unit test tests/esp_block_map_host_test.cpp.
#ifndef OPD2515_ESP_BLOCK_MAP_H
#define OPD2515_ESP_BLOCK_MAP_H

#include <stddef.h>
#include <stdint.h>

enum Opd2515EspIoStatus : uint32_t {
    kOpdEspIoOk = 0,
    kOpdEspIoBadArg = 1,
    kOpdEspIoNotWritable = 2,
    kOpdEspIoError = 3,
};

static inline uint16_t opd2515_esp_le16(const uint8_t *p)
{
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

static inline uint32_t opd2515_esp_le32(const uint8_t *p)
{
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

// Inspects block 0 of p17 unixnu_esp and returns the FAT32 BPB logical sector size
// (512 or phys_blk_bytes) so macOS FSKit msdos sees a block size matching the FAT32 BPB
// (Issue #384: avoids IOBlockStorageDriver alignment errors on 512 B/sector ESPs while
// keeping 4096 B/sector ESPs on the exact 1:1 fast path).
static inline uint32_t opd2515_esp_detect_logical_block_bytes(
    const uint8_t *blk0,
    size_t blk0_len,
    uint32_t phys_blk_bytes)
{
    if (!blk0 || blk0_len < 512u || phys_blk_bytes != 4096u) {
        return phys_blk_bytes;
    }
    if (blk0[510] != 0x55u || blk0[511] != 0xaau) {
        return phys_blk_bytes;
    }
    if (!((blk0[0] == 0xebu && blk0[2] == 0x90u) || blk0[0] == 0xe9u)) {
        return phys_blk_bytes;
    }
    const uint16_t byts_per_sec = opd2515_esp_le16(blk0 + 11);
    if (byts_per_sec != 512u && byts_per_sec != 4096u) {
        return phys_blk_bytes;
    }
    const uint8_t sec_per_clus = blk0[13];
    if (sec_per_clus == 0u || (sec_per_clus & (sec_per_clus - 1u)) != 0u) {
        return phys_blk_bytes;
    }
    const uint16_t rsvd_sec_cnt = opd2515_esp_le16(blk0 + 14);
    const uint8_t num_fats = blk0[16];
    const uint16_t root_ent_cnt = opd2515_esp_le16(blk0 + 17);
    const uint16_t tot_sec16 = opd2515_esp_le16(blk0 + 19);
    const uint16_t fat_sz16 = opd2515_esp_le16(blk0 + 22);
    const uint32_t tot_sec32 = opd2515_esp_le32(blk0 + 32);
    const uint32_t fat_sz32 = opd2515_esp_le32(blk0 + 36);
    if (rsvd_sec_cnt == 0u || num_fats == 0u || num_fats > 2u ||
        root_ent_cnt != 0u || tot_sec16 != 0u || fat_sz16 != 0u ||
        tot_sec32 == 0u || fat_sz32 == 0u) {
        return phys_blk_bytes;
    }
    if (blk0[82] != 'F' || blk0[83] != 'A' || blk0[84] != 'T' ||
        blk0[85] != '3' || blk0[86] != '2') {
        return phys_blk_bytes;
    }
    return static_cast<uint32_t>(byts_per_sec);
}

// Translates logical sector I/O (512 B or 4096 B) onto 4 KiB physical UFS blocks inside
// [0, totalPhysBlocks), performing read-modify-write for partial 4 KiB boundary writes
// and zero-overhead direct transfers for aligned 4 KiB blocks.
template <typename ReadPhysFn, typename WritePhysFn, typename RwActiveFn,
          typename ReadBufFn, typename WriteBufFn>
static inline Opd2515EspIoStatus opd2515_esp_transfer_sectors(
    bool is_write,
    uint64_t logical_block,
    uint64_t logical_count,
    uint64_t total_logical_blocks,
    uint32_t logical_block_bytes,
    uint32_t phys_block_bytes,
    uint32_t chunk_phys_blocks,
    uint8_t *bounce,
    ReadPhysFn &&read_phys,
    WritePhysFn &&write_phys,
    RwActiveFn &&rw_active,
    ReadBufFn &&read_client_buf,
    WriteBufFn &&write_client_buf,
    uint64_t *out_done_bytes)
{
    if (!out_done_bytes) {
        return kOpdEspIoBadArg;
    }
    *out_done_bytes = 0;

    if (!bounce || phys_block_bytes == 0u || logical_block_bytes == 0u ||
        (phys_block_bytes % logical_block_bytes) != 0u || chunk_phys_blocks == 0u ||
        chunk_phys_blocks > UINT32_MAX / phys_block_bytes) {
        return kOpdEspIoBadArg;
    }
    const uint32_t ratio = phys_block_bytes / logical_block_bytes;
    if (ratio == 0u || (total_logical_blocks % ratio) != 0u) {
        return kOpdEspIoBadArg;
    }
    if (logical_count == 0u || logical_block >= total_logical_blocks ||
        logical_count > total_logical_blocks - logical_block) {
        return kOpdEspIoBadArg;
    }
    if (logical_count > UINT64_MAX / logical_block_bytes) {
        return kOpdEspIoBadArg;
    }

    const uint64_t total_phys_blocks = total_logical_blocks / ratio;
    uint64_t done_sectors = 0;
    Opd2515EspIoStatus status = kOpdEspIoOk;

    while (done_sectors < logical_count) {
        const uint64_t cur_sector = logical_block + done_sectors;
        const uint64_t rem_sectors = logical_count - done_sectors;
        const uint64_t phys_lba = cur_sector / ratio;
        const uint32_t lead_in_phys = static_cast<uint32_t>(cur_sector % ratio);
        const uint64_t client_byte_off = done_sectors * logical_block_bytes;

        if (!is_write) {
            const uint64_t max_sectors = static_cast<uint64_t>(chunk_phys_blocks) * ratio - lead_in_phys;
            const uint64_t take_sectors = (rem_sectors > max_sectors) ? max_sectors : rem_sectors;
            const uint32_t phys_count = static_cast<uint32_t>((lead_in_phys + take_sectors + ratio - 1u) / ratio);
            if (phys_count == 0u || phys_count > chunk_phys_blocks ||
                phys_lba >= total_phys_blocks || phys_count > total_phys_blocks - phys_lba) {
                status = kOpdEspIoBadArg;
                break;
            }
            if (read_phys(phys_lba, phys_count, bounce) != 0) {
                status = kOpdEspIoError;
                break;
            }
            const uint32_t byte_off = lead_in_phys * logical_block_bytes;
            const uint32_t copy_bytes = static_cast<uint32_t>(take_sectors * logical_block_bytes);
            if (!write_client_buf(client_byte_off, bounce + byte_off, copy_bytes)) {
                status = kOpdEspIoError;
                break;
            }
            done_sectors += take_sectors;
        } else {
            if (!rw_active()) {
                status = kOpdEspIoNotWritable;
                break;
            }
            if (lead_in_phys != 0u || rem_sectors < ratio) {
                const uint64_t avail_in_block = static_cast<uint64_t>(ratio - lead_in_phys);
                const uint64_t take_sectors = (rem_sectors > avail_in_block) ? avail_in_block : rem_sectors;
                const uint32_t byte_off = lead_in_phys * logical_block_bytes;
                const uint32_t copy_bytes = static_cast<uint32_t>(take_sectors * logical_block_bytes);
                if (phys_lba >= total_phys_blocks) {
                    status = kOpdEspIoBadArg;
                    break;
                }
                if (read_phys(phys_lba, 1u, bounce) != 0) {
                    status = kOpdEspIoError;
                    break;
                }
                if (!read_client_buf(client_byte_off, bounce + byte_off, copy_bytes)) {
                    status = kOpdEspIoError;
                    break;
                }
                if (!rw_active()) {
                    status = kOpdEspIoNotWritable;
                    break;
                }
                if (write_phys(phys_lba, 1u, bounce) != 0) {
                    status = rw_active() ? kOpdEspIoError : kOpdEspIoNotWritable;
                    break;
                }
                done_sectors += take_sectors;
            } else {
                const uint64_t full_phys = rem_sectors / ratio;
                const uint32_t phys_count = (full_phys > chunk_phys_blocks)
                    ? chunk_phys_blocks
                    : static_cast<uint32_t>(full_phys);
                const uint64_t take_sectors = static_cast<uint64_t>(phys_count) * ratio;
                const uint32_t copy_bytes = phys_count * phys_block_bytes;
                if (phys_count == 0u || phys_lba >= total_phys_blocks ||
                    phys_count > total_phys_blocks - phys_lba) {
                    status = kOpdEspIoBadArg;
                    break;
                }
                if (!read_client_buf(client_byte_off, bounce, copy_bytes)) {
                    status = kOpdEspIoError;
                    break;
                }
                if (!rw_active()) {
                    status = kOpdEspIoNotWritable;
                    break;
                }
                if (write_phys(phys_lba, phys_count, bounce) != 0) {
                    status = rw_active() ? kOpdEspIoError : kOpdEspIoNotWritable;
                    break;
                }
                done_sectors += take_sectors;
            }
        }
    }

    *out_done_bytes = done_sectors * logical_block_bytes;
    return status;
}

#endif // OPD2515_ESP_BLOCK_MAP_H
