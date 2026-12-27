# SwitchToMac (Android Companion App for OPD2515 Dual-Boot)

Lightweight, zero-dependency native Android app (KernelSU / Magisk Root) that lets OPPO Pad Mini (`OPD2515`) dual-boot users switch from ColorOS 16 directly into native macOS 27.3 with **zero physical button presses** — even if the previous boot was Android via the SuperFb Boot Menu.

## How It Works

Instead of modifying `BDS.efi` or any boot/system partition, `SwitchToMac` follows the exact `SuperFbStore` (`gbl_root_canoe`) tail-store contract on `/dev/block/by-name/efisp`:

1. **Pre-flight safety checks**:
   - Verifies Root (`uid=0`), `/dev/block/by-name/efisp` size (`>= 1 MiB`, 4096-byte aligned) and `MZ` PE/EFI header at block 0;
   - Verifies `/dev/block/by-name/unixnu_esp` (`p17`), `/mnt/vendor/persist/efisp/UniXNU.efi`, and `ABL_normal.efi` exist.
2. **Safe 4096-byte Read-Modify-Write (RMW)**:
   - Reads the last 4096-byte block of `efisp` (`lastBlock = efispSize / 4096 - 1`);
   - Preserves bytes `[0..2047]` and Slot 1 (`SFB_STORE_CUSTOM`, `[3072..4095]`) untouched;
   - Updates only Slot 0 (`SFB_STORE_DEFAULT`, `[2048..3071]`) to `SFB1||\efisp\UniXNU.efi|macOS 27.3` (NUL-padded).
3. **Mandatory SHA-256 Readback Verification**:
   - Writes the modified 4096-byte block with `conv=notrunc` + `sync`;
   - Reads back the exact block and verifies SHA-256 matches 100% before invoking `svc power reboot || reboot`.

## Build & Unit Test

```bash
# Run host unit tests (Java 11+)
mkdir -p /tmp/stm-test && javac --release 11 -d /tmp/stm-test \
  src/com/opd2515/switchtomac/EfispStore.java test/EfispStoreTest.java
java -cp /tmp/stm-test EfispStoreTest

# Build & sign APK (requires Android SDK build-tools 35.0.0 & platform android-35)
bash build.sh
adb install -r SwitchToMac.apk
```
