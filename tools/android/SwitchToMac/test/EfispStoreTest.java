// SPDX-License-Identifier: BSD-2-Clause-Patent
import com.opd2515.switchtomac.EfispStore;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;

public class EfispStoreTest {
    public static void main(String[] args) {
        // 1. Device gate tests (Redline #4: OPD2515 / OP6548L1 only)
        if (!EfispStore.isSupportedDevice("OPD2515", "OP6548L1")) throw new AssertionError("OPD2515/OP6548L1 rejected");
        if (!EfispStore.isSupportedDevice("opd2515", "op6548l1")) throw new AssertionError("lowercase OPD2515 rejected");
        if (!EfispStore.isSupportedDevice("OPD2515", "OPD2515")) throw new AssertionError("OPD2515/OPD2515 rejected");
        if (EfispStore.isSupportedDevice("OPD2516", "OP6548L1")) throw new AssertionError("OPD2516 accepted");
        if (EfispStore.isSupportedDevice("OPD2515", "other")) throw new AssertionError("unknown device accepted");
        if (EfispStore.isSupportedDevice("Pixel 9", "tokay")) throw new AssertionError("non-OPPO device accepted");
        if (EfispStore.isSupportedDevice(null, "OP6548L1")) throw new AssertionError("null model accepted");
        if (EfispStore.isSupportedDevice("OPD2515", "")) throw new AssertionError("empty device accepted");

        // 2. Partition block calculation & MZ header checks
        assertEq(767L, EfispStore.computeLastBlockIndex(3145728L), "lastBlock for 3MiB");
        expectThrows(() -> EfispStore.computeLastBlockIndex(512L * 1024L), "size < 1MiB");
        expectThrows(() -> EfispStore.computeLastBlockIndex(3145729L), "unaligned size");

        if (!EfispStore.hasMzHeader(new byte[]{'M', 'Z', 0, 0})) throw new AssertionError("MZ failed");
        if (EfispStore.hasMzHeader(new byte[]{0, 0, 0, 0})) throw new AssertionError("bad MZ accepted");

        // 3. SuperFbStore RMW preservation & round-trip tests
        byte[] orig = new byte[4096];
        for (int i = 0; i < 2048; i++) orig[i] = (byte) ((i * 31 + 7) & 0xFF);
        byte[] slot1 = "SFB1||\\efisp\\custom.efi|Custom".getBytes(StandardCharsets.US_ASCII);
        System.arraycopy(slot1, 0, orig, 3072, slot1.length);
        byte[] oldSlot0 = EfispStore.RECORD_ANDROID.getBytes(StandardCharsets.US_ASCII);
        System.arraycopy(oldSlot0, 0, orig, 2048, oldSlot0.length);

        assertEq(EfispStore.RECORD_ANDROID, EfispStore.parseSlot0(orig), "parse Android slot0");

        byte[] updated = EfispStore.writeSlot0(orig, EfispStore.RECORD_MACOS);
        assertEq(EfispStore.RECORD_MACOS, EfispStore.parseSlot0(updated), "parse macOS slot0");

        for (int i = 0; i < 2048; i++) {
            if (updated[i] != orig[i]) throw new AssertionError("Prefix corrupted at " + i);
        }
        for (int i = 2048 + EfispStore.RECORD_MACOS.length(); i < 3072; i++) {
            if (updated[i] != 0) throw new AssertionError("Slot 0 not NUL-padded at " + i);
        }
        for (int i = 3072; i < 4096; i++) {
            if (updated[i] != orig[i]) throw new AssertionError("Slot 1 corrupted at " + i);
        }

        byte[] back = EfispStore.writeSlot0(updated, EfispStore.RECORD_ANDROID);
        if (!Arrays.equals(orig, back)) throw new AssertionError("Round-trip mismatch");

        expectThrows(() -> EfispStore.writeSlot0(orig, "BAD||\\efisp\\UniXNU.efi|x"), "bad tag");
        expectThrows(() -> EfispStore.writeSlot0(orig, "SFB1||relative.efi|x"), "non-absolute path");

        System.out.println("ALL_EFISP_STORE_TESTS_PASSED");
    }

    private static void assertEq(Object exp, Object act, String msg) {
        if (!exp.equals(act)) throw new AssertionError(msg + ": expected=" + exp + " actual=" + act);
    }

    private static void expectThrows(Runnable r, String msg) {
        try { r.run(); } catch (IllegalArgumentException expected) { return; }
        throw new AssertionError("Expected exception for: " + msg);
    }
}
