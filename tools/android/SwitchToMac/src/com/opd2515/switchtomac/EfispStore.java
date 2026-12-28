// SPDX-License-Identifier: BSD-2-Clause-Patent
package com.opd2515.switchtomac;

import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.util.Arrays;
import java.util.Locale;

/**
 * Pure binary implementation of SuperFbStore (gbl_root_canoe SuperFbStore.c & SuperFbEntries.c).
 *
 * Layout at the very end of /dev/block/by-name/efisp (3 MiB, 4096 B sector size):
 *   lastBlock = (efispSize / 4096) - 1
 *   lastBlock[0 .. 2047]    : untouched partition tail (preserved via RMW)
 *   lastBlock[2048 .. 3071] : Slot 0 (SFB_STORE_DEFAULT, 1024 B NUL-padded ASCII)
 *   lastBlock[3072 .. 4095] : Slot 1 (SFB_STORE_CUSTOM,  1024 B NUL-padded ASCII, preserved via RMW)
 *
 * Record format (SuperFbEntries.c):
 *   SFB1|<volume label>|<path on volume>|<description>
 */
public final class EfispStore {

    public static final int BLOCK_SIZE = 4096;
    public static final int STORE_BYTES = 2048;
    public static final int SLOT_BYTES = 1024;
    public static final int SLOT0_OFFSET = BLOCK_SIZE - STORE_BYTES;       // 2048
    public static final int SLOT1_OFFSET = BLOCK_SIZE - SLOT_BYTES;        // 3072
    public static final long MIN_PARTITION_BYTES = 1024L * 1024L;          // 1 MiB

    public static final String RECORD_MACOS = "SFB1||\\efisp\\UniXNU.efi|macOS 27.3";
    public static final String RECORD_ANDROID = "SFB1||\\efisp\\ABL_normal.efi|Normal Boot";

    private EfispStore() {}

    /**
     * Hard device gate (Redline #4): only permit efisp writes on OPPO Pad Mini (OPD2515 / OP6548L1).
     */
    public static boolean isSupportedDevice(String model, String device) {
        String m = (model == null) ? "" : model.trim().toUpperCase(Locale.ROOT);
        String d = (device == null) ? "" : device.trim().toUpperCase(Locale.ROOT);
        boolean modelOk = m.equals("OPD2515") || m.startsWith("OPD2515_") || m.startsWith("OPD2515 ");
        boolean deviceOk = d.equals("OP6548L1") || d.equals("OPD2515");
        return modelOk && deviceOk;
    }

    public static long computeLastBlockIndex(long efispSizeBytes) {
        if (efispSizeBytes < MIN_PARTITION_BYTES || (efispSizeBytes % BLOCK_SIZE) != 0) {
            throw new IllegalArgumentException(
                    "Invalid efisp partition size: " + efispSizeBytes + " (must be >= 1 MiB and 4096-aligned)");
        }
        return (efispSizeBytes / BLOCK_SIZE) - 1L;
    }

    public static boolean hasMzHeader(byte[] headerBytes) {
        return headerBytes != null && headerBytes.length >= 2
                && headerBytes[0] == (byte) 'M'
                && headerBytes[1] == (byte) 'Z';
    }

    /**
     * Exact match to SfbStoreRead() in SuperFbStore.c.
     */
    public static String parseSlot0(byte[] lastBlock4K) {
        if (lastBlock4K == null || lastBlock4K.length != BLOCK_SIZE) {
            throw new IllegalArgumentException("lastBlock4K must be exactly 4096 bytes");
        }
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < SLOT_BYTES; i++) {
            int ch = lastBlock4K[SLOT0_OFFSET + i] & 0xFF;
            if (ch == 0 || ch == '\r' || ch == '\n') {
                break;
            }
            if (ch < 0x20 || ch > 0x7E) {
                return "";
            }
            sb.append((char) ch);
        }
        return sb.toString();
    }

    /**
     * Human-readable summary of Slot 0 record.
     */
    public static String describeSlot0(String record) {
        if (record == null || record.isEmpty()) {
            return "未设置（开机默认走菜单首项）";
        }
        if (record.contains("UniXNU.efi")) {
            return "macOS 27.3 (" + record + ")";
        }
        if (record.contains("ABL_normal.efi")) {
            return "原厂安卓 Normal Boot (" + record + ")";
        }
        return record;
    }

    /**
     * Exact match to SfbStoreWrite(SFB_STORE_DEFAULT, record) in SuperFbStore.c.
     * Preserves bytes [0..2047] and Slot 1 [3072..4095] untouched.
     */
    public static byte[] writeSlot0(byte[] originalLastBlock4K, String asciiRecord) {
        if (originalLastBlock4K == null || originalLastBlock4K.length != BLOCK_SIZE) {
            throw new IllegalArgumentException("originalLastBlock4K must be exactly 4096 bytes");
        }
        validateRecord(asciiRecord);

        byte[] out = Arrays.copyOf(originalLastBlock4K, BLOCK_SIZE);
        Arrays.fill(out, SLOT0_OFFSET, SLOT0_OFFSET + SLOT_BYTES, (byte) 0);

        byte[] recBytes = asciiRecord.getBytes(StandardCharsets.US_ASCII);
        System.arraycopy(recBytes, 0, out, SLOT0_OFFSET, recBytes.length);
        return out;
    }

    public static void validateRecord(String asciiRecord) {
        if (asciiRecord == null || asciiRecord.isEmpty()) {
            throw new IllegalArgumentException("Record must not be empty");
        }
        byte[] bytes = asciiRecord.getBytes(StandardCharsets.US_ASCII);
        if (bytes.length >= SLOT_BYTES) {
            throw new IllegalArgumentException("Record too long: " + bytes.length);
        }
        for (int i = 0; i < asciiRecord.length(); i++) {
            char c = asciiRecord.charAt(i);
            if (c < 0x20 || c > 0x7E) {
                throw new IllegalArgumentException("Non-ASCII printable char in record at index " + i);
            }
        }
        String[] parts = asciiRecord.split("\\|", -1);
        if (parts.length != 4 || !"SFB1".equals(parts[0]) || !parts[2].startsWith("\\")) {
            throw new IllegalArgumentException("Invalid SFB1 record format: " + asciiRecord);
        }
    }

    public static String sha256Hex(byte[] data) {
        try {
            MessageDigest md = MessageDigest.getInstance("SHA-256");
            byte[] digest = md.digest(data);
            StringBuilder hex = new StringBuilder(digest.length * 2);
            for (byte b : digest) {
                hex.append(Character.forDigit((b >> 4) & 0xF, 16));
                hex.append(Character.forDigit(b & 0xF, 16));
            }
            return hex.toString();
        } catch (Exception e) {
            throw new RuntimeException(e);
        }
    }
}
