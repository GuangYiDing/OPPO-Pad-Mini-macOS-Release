# External keyboard `Fn+\`` → `Esc`

Optional macOS HID remapping for compact external keyboards whose firmware
turns the top-left grave/tilde key into a different consumer key while `Fn` is
held.

## Captured behavior

For the **COOSTART-OP8.8** Bluetooth keyboard (Hailuck Inc., VID `0x21CE`,
PID `0xB907`):

| Input | HID usage |
| --- | --- |
| Top-left key alone | Keyboard page `0x07`, usage `0x35` (` Grave Accent`) |
| `Fn` + top-left key | Consumer page `0x0C`, usage `0x223` (`AC Home`) |

The keyboard descriptor has no separate `Fn` usage or modifier bit; the `Fn`
layer is implemented in keyboard firmware and emits a distinct Consumer usage.
That usage can be remapped at the macOS HID event-system layer without a kernel
driver or event-tap app.

## Install

Run on the OPD2515 tablet as the console user with administrator privileges:

```sh
cd tools/tablet/opd-keyboard-fn-esc
sudo ./install.sh install
```

The installer places:

- `/usr/local/libexec/opd-keyboard-fn-esc`
- `/Library/LaunchAgents/org.unixnu.opd-keyboard-fn-esc.plist`

The agent runs at login and every 15 seconds. It only writes the mapping when
the matching VID/PID device is present and the mapping is not already applied,
so Bluetooth reconnects are handled without changing mappings for other
keyboards.

## Status and removal

```sh
sudo ./install.sh status
sudo ./install.sh remove
```

`remove` unloads the agent, deletes the installed files, and clears the mapping
for the known device when it is connected.

## Manual equivalent

```sh
hidutil property \
  --matching '{"VendorID":0x21ce,"ProductID":0xb907}' \
  --set '{"UserKeyMapping":[{"HIDKeyboardModifierMappingSrc":0xC00000223,"HIDKeyboardModifierMappingDst":0x700000029}]}'
```

`0xC00000223` encodes Consumer page `0x0C` / usage `0x223`;
`0x700000029` encodes Keyboard page `0x07` / usage `0x29` (`Esc`).

## Notes and limitations

- The mapping is scoped to this VID/PID and does not affect other keyboards.
- `hidutil` stores one `UserKeyMapping` array per matched device. This helper
  replaces that array with the single Esc mapping while installed and clears it
  on removal; if you have other custom HID mappings for the same VID/PID, merge
  them manually before using this tool.
- This is a user/session HID mapping. The LaunchAgent includes `Aqua` and
  `LoginWindow` session types, but pre-login behavior on the custom OPDUnlock
  screen should be verified separately. For guaranteed pre-login coverage, use
  the keyboard vendor's firmware configurator if one exists.
- If another keyboard model has the same issue, add a row to `DEVICES` in
  `opd-keyboard-fn-esc.sh` and extend `tests/test_opd_keyboard_fn_esc.py`.
