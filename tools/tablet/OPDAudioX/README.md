# OPDAudioX — Native macOS ARM64 Userspace Port of Stock OplusAudioX

OPDAudioX links [MNN 2.9.2](https://github.com/alibaba/MNN/tree/2.9.2) statically for macOS ARM64 and loads the speaker DSP and presets from your own tablet. MNN is an Apache-2.0 dependency. Keep the upstream license and applicable third-party notices with any redistributed binaries.

The Android MNN build uses register `x18`, which [Apple reserves on ARM64](https://developer.apple.com/documentation/xcode/writing-arm64-code-for-apple-platforms). The daemon and CLI ignore any extracted `libMNN.so`. The native bridge supports the MNN imports used by the tested OPD2515 AudioX version `0x25122401`.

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
  │  Runs user-supplied liboplus_audiox.so + native MNN (480-frame / 10 ms Q31 blocks)
  │  Auto-selects SPK_<SCENE>_lvl<1..5>.bin + SPAT_AUDIOX_ROOMMODEL_{MUSIC,MOVIE}_SPK.bin
  │  Mirrors macOS Volume +/- & Mute to hardware Speaker; stops AudioUnit on idle (0% CPU)
  ▼
OPPO Pad Mini Speakers (Opd2515AudioDevice → ADSP SpeakerBoost 7.0 Closed-Loop Smart PA → Dual TFA9866)
```

## Runtime Files (User-Supplied from Own OPD2515 Android)

Place your own extracted files under `/Users/macos/Library/Firmware/audiox/`:
- `lib64/liboplus_audiox.so`
- `etc/audio/audiox_param/SPK_{COMMON,MOVIE,MUSIC,GAME1,GAME2,VOICE}_lvl{1..5}.bin`
- `etc/spatializer/SPAT_AUDIOX_ROOMMODEL_{MUSIC,MOVIE}_SPK.bin`

## Build & Install

Use an Apple Silicon Mac with Xcode command line tools and CMake. The first build downloads the pinned MNN source archive and checks its SHA-256 before extraction. For offline builds, pass `MNN_ARCHIVE=/absolute/path/to/MNN-2.9.2.tar.gz` to make. The archive must match the GitHub tag tarball specified in the Makefile.

```bash
make -C tools/tablet/OPDAudioX all
```

For an offline DSP smoke test, set `FW_DIR` to the directory containing `lib64/` and `etc/`. This processes synthetic input in memory without starting CoreAudio. It checks all six scenes, including the game2 volume 14 → 15 transition, 8,000 consecutive movie blocks, and recovery after a failed preset load. Switching presets rebuilds the DSP object because the previous preset can close the AIDE model. Within one preset, volume updates reuse the object.

```bash
make -C tools/tablet/OPDAudioX test-runtime FW_DIR=/absolute/path/to/audiox
```

Run installation only on the target tablet. It restarts CoreAudio. When building on a Mac, copy the installation script and its adjacent build products and launch plist to the tablet first.

```bash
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

## Live equalizer on OPD2515

Use the audio settings in OPDTouchControl with matching opd-audioxd and opd-audiox-ctl.
With no valid saved record the default is **场景＋EQ** with the built-in
**ColorOS 调音校准** gains (0 0 0 0 0 0 0 -10 -6 -3 dB).
This is an empirical speaker adjustment, not full ColorOS equivalence.
Explicit saved settings take precedence, including stock and independent EQ.
Legacy startup overrides --tuning-profile stock and warm are still accepted.

- **Stock** uses the original vendor DSP and its six scenes.
- **Warm** uses the ten gains from PR #331 via Scene + EQ. Old warm records
  migrate in memory. Both built-ins leave the selected scene and user library intact.
- **Custom** replaces the vendor DSP with a 48 kHz stereo ten-band local EQ.
  Drag a band from -12 to +12 dB (31 Hz to 16 kHz), or set all bands to zero.
  The solver accounts for filter overlap and reserves automatic headroom.
  No hardware gain/register changes.
- **Scene + EQ** (`native`) replaces only the vendor GEQ while retaining the
  selected scene's dynamic compression, spatial room model and speaker
  calibration. Uses the exported native GEQ update API only for verified
  DSP version `0x25122401`; unsupported builds leave stock DSP usable.
  The same ten gains are reapplied after every scene/volume-level preset
  reload. Returning to Stock reloads the untouched vendor preset.
  Positive gain reserves corresponding DSP gain headroom; the scene's
  remaining frequency-dependent processing still affects the final response.
- Volume is fixed to responsive with the existing native dB safety fallback.
  Status reports eq_volume_curve=responsive and volume_mapping=warm when
  effective, or volume_mapping=stock if conversion is unavailable. Mute and
  full scale remain unchanged. Legacy v1 stock curve tokens are accepted and
  normalized on use. This can increase perceived loudness below full scale.
- User presets are named, saved, updated or removed in the app;
  import/export uses versioned JSON containing the configuration and curve.
  Presets are local to the current macOS user, while the selected live profile
  is a system-wide AudioX setting.
- The virtual OplusAudioX speaker must be selected and effect bypass disabled
  for EQ to be heard. Bypass remains exact pass-through, and raw speaker audio
  does not pass through the EQ. The daemon still mirrors virtual volume
  and mute to the physical speaker on startup and volume changes, even
  when another output is selected. Review this default before deployment.

CLI examples (no restart between changes):
```sh
opd-audiox-ctl tuning stock responsive
opd-audiox-ctl tuning warm responsive
opd-audiox-ctl tuning custom responsive 0.5 2 0 -0.5 1 -3 -5.5 -8.5 -9 -8
opd-audiox-ctl tuning native responsive 0.5 2 0 -0.5 1 -3 -5.5 -8.5 -9 -8
opd-audiox-ctl scene movie
opd-audiox-ctl status
```

The installer creates the root-owned directory and a staff-writable regular
file at `/Library/Application Support/OPDAudioX/tuning.conf` without replacing
an existing configuration. Reads and writes are bounded and locked independently
of the scene/bypass file. Invalid records never replace the current valid tuning;
an invalid or missing startup record falls back to the launch default. The
daemon computes coefficients and validates them outside the real-time callback,
publishes a single immutable update via a release/acquire mailbox, and
crossfades local EQ/profile changes over 40 ms without stopping its AudioUnit. Native GEQ updates are performed under the existing non-RT engine lock through the vendor update API. Rapid
slider changes coalesce; no allocation, coefficient solver or new mutex is used
on the render thread. The original stock DSP trylock behavior is retained.

Native runtime coverage (using only local extracted firmware):
`make test-native-geq FW_DIR="$HOME/Library/Firmware/audiox"`.

### Default music treble cut for OPD2515

`music-treble-cut.conf` mirrors the compiled v1 defaults for the native GEQ
and responsive volume curve. The file itself is only a test fixture. It targets
the speaker path on 16.0.10.501(CN01) / macOS port v0.5.5, AudioX 0x25122401.
It replaces the current ten gains. Save your current profile, curve and
gains first. Pause playback and mute both outputs at zero before changing
settings. Responsive maps a 50% slider to about 77% physical scalar here.

For rollback, restore the previous daemon and controller together with the
original tuning.conf bytes. Replaying an older record through the new controller
would normalize its curve and warm mode.

Run `make test-native-geq FW_DIR="$HOME/Library/Firmware/audiox"` to check
the record and actual vendor response against music index 12 offline.

#### Measurement limits

* E2. From 50% to 75% on the stock curve the speaker's CoreAudio conversion
  changed from −31 to −16 dB. The offline Float32 engine change was −0.724 dB
  (music indices 8 and 12, levels 3 and 4). The predicted +14.276 dB matches
  +14.135 dB at the microphone within 0.15 dB. ColorOS changed by +10.037 dB.
  See `opd_audioxd.c` (volume mirroring and configure_for_tuning) and
  `audiox_engine.c` (audiox_engine_process_f32_480). A fixed loss or different
  Android gain schedule remains possible.
* E3. At 75% stock curve, comparing music, same-route DSP bypass and music
  with these GEQ gains, mean absolute error at 3.15, 4, 5, 6.3 and 8 kHz
  was 8.11, 7.44 and 1.40 dB respectively against ColorOS 75%. Cutting
  treble also lowered recorded RMS by 5.38 dB. The 400 Hz deficit remained
  about 7 dB. No bass boost was applied.
* E1. At 50%, changing both curve and GEQ reduced that error from 8.31 to
  1.03 dB and the RMS deficit from 11.69 to 2.21 dB. Responsive 75% was
  not measured. The 25% repeat failed the 2 dB stability check.
* These are relative results at one microphone position, using the central
  four seconds of the high-level dual-mono multitone. Each band required
  two or more common tones with at least 12 dB SNR in every take in its
  comparison. Each response was normalized by its valid 500–2000 Hz median.
  Stereo imaging, Android scene, spatial processing and amplifier scheduling
  are unresolved. This preset does not establish acoustic equivalence.
