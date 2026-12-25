# OPDAudioX — Native macOS ARM64 Userspace Port of Stock OplusAudioX

> **100% open-source macOS userspace loader & CoreAudio HAL bridge** (`BSD-2-Clause-Patent`), zero proprietary binaries committed. Dynamically loads the user's own Android ARM64 `liboplus_audiox.so` + `libMNN.so` + `SPK_*_lvl*.bin` + `SPAT_AUDIOX_ROOMMODEL_*_SPK.bin` natively on macOS ARM64 (zero emulation, full NEON + `NEON_OPT_FFT_FLOAT`) and feeds directly into the closed-loop TFA9866 Smart PA (`OPPO Pad Mini Speakers`).

## Architecture

```text
macOS Apps (Music / Safari / QuickTime / IINA / afplay)
  │
  ▼  48 kHz stereo Float32 + macOS Volume/Mute
OPDAudioX.driver  (/Library/Audio/Plug-Ins/HAL/OPDAudioX.driver)
  │  Lock-free shared-memory ring (/tmp/opd-audiox-shm.v1) — zero ELF/locks in coreaudiod
  ▼
opd-audioxd  (/usr/local/bin/opd-audioxd, LaunchDaemon org.unixnu.opd-audioxd)
  │  AArch64 ELF64 loader + Bionic→Darwin ABI shim + TPIDR_EL0→TPIDRRO_EL0 canary bridge
  │  Runs user-supplied liboplus_audiox.so + libMNN.so (480-frame / 10 ms Q31 blocks)
  │  Auto-selects SPK_<SCENE>_lvl<1..5>.bin + SPAT_AUDIOX_ROOMMODEL_{MUSIC,MOVIE}_SPK.bin
  │  Mirrors macOS Volume +/- & Mute to hardware Speaker; stops AudioUnit on idle (0% CPU)
  ▼
OPPO Pad Mini Speakers (Opd2515AudioDevice → ADSP SpeakerBoost 7.0 Closed-Loop Smart PA → Dual TFA9866)
```

## Runtime Files (User-Supplied from Own OPD2515 Android)

Place your own extracted files under `/Users/macos/Library/Firmware/audiox/`:
- `lib64/libMNN.so`
- `lib64/liboplus_audiox.so`
- `etc/audio/audiox_param/SPK_{COMMON,MOVIE,MUSIC,GAME1,GAME2,VOICE}_lvl{1..5}.bin`
- `etc/spatializer/SPAT_AUDIOX_ROOMMODEL_{MUSIC,MOVIE}_SPK.bin`

## Build & Install

```bash
make -C tools/tablet/OPDAudioX all
bash tools/tablet/OPDAudioX/install.sh
```

To uninstall cleanly:
```bash
bash tools/tablet/OPDAudioX/install.sh --uninstall
```

## Live Control CLI (`opd-audiox-ctl`)

```bash
opd-audiox-ctl status                              # live scene, vol_lvl, blocks_ok, underruns, avg_us
opd-audiox-ctl scene music                         # music | movie | common | game1 | game2 | voice
opd-audiox-ctl bypass on                           # instant A/B bypass ON (pass-through)
opd-audiox-ctl bypass off                          # instant A/B bypass OFF (OplusAudioX active)
opd-audiox-ctl select-audiox                       # set macOS default output -> OplusAudioX
opd-audiox-ctl select-raw                          # set macOS default output -> raw Speaker
```
