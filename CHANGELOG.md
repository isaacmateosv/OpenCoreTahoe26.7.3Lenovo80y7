# Changelog

How this EFI reached its current state on macOS Tahoe 26.7.3 (25G342). Each entry was verified on the hardware before the next one was made.

## 2026-12-23: auto-brightness keeps your level

- **Fixed in `tools/autobright`** ([details](docs/auto-brightness.md)):
  - Plugging in or unplugging the charger was taken for your own adjustment, because macOS dims the screen on battery by itself. That was behind more than half of the adjustments logged in one week.
  - One press of a brightness key during a fade was undone, and a level set right after a lamp went on drifted away.
  - Your offset was carried over to very different light. A level you set is now kept while the light is similar; in other light the plain curve applies. Over 90 logged adjustments that is 17 points off on average instead of 21.
  - A shadow of 1-4 s over the sensor dimmed the screen by 10-24 points for up to 10 s. Now it does nothing.
  - Started in daylight with last night's level, the screen stayed dark. Now it starts from the curve.
  - 2026-12-24: the screen no longer gets brighter because the room got darker (set to 0 %, it went up to 23 % when the lights went off), or the reverse.
- **Lighter:** 0.08 % of one core instead of 0.48 %.
- **Corrected:** macOS's own auto-brightness does run here, on the fake 300 lux. Feeding it the real light would need root and would be further off than the agent. ([details](docs/auto-brightness.md#why-the-real-light-isnt-passed-on-to-macos))
- Added `tools/tests/autobright-test.c`: 76 checks against a simulated screen, sensor, charger and clock.
- Verified on the Yoga: start, fades, a key press during a fade, screen off and on, CPU use, and the charger (unplugged 31 % → 24 %, plugged in again 31 %, neither taken for your adjustment).

## 2026-12-02: native AirDrop on Intel AC 8265, Skywalk QUIC fix, ACPI cleanup

- **AirDrop / AWDL:** Switched Wi-Fi from `AirportItlwm.kext` to `ForbiddenItlwm.kext` (`iwm-8265-awdl` v19, GPL-2.0) and Bluetooth from `IntelBTPatcher.kext` to `BTLEAdvFixup.kext` (`-btleadv -btleadvlegacy`), keeping both old kexts disabled in `EFI/OC/Kexts/` for one-toggle rollback. Bidirectional send and receive verified on stock signed `iwm-8265-36` firmware with static-NVM / LAR regulatory gating intact. ([guide](docs/airdrop.md))
- **Skywalk QUIC / NetAgent:** Disabled `Kernel > Quirks > PowerTimeoutKernelPanic` so macOS Tahoe keeps `net.link.generic.system.enable_netagent = 1` instead of falling back to `pf`.
- **ACPI & boot cleanup:** Disabled dead `SSDT-HPET.aml` and the 5 no-op ACPI patches (0 matches on this BIOS), set `Misc > Debug > Target = 0`, and regenerated `docs/configuration.md`.
- **Fingerprint companion:** Updated README to link [yoga920-fingerprint-macos](https://github.com/isaacmateosv/yoga920-fingerprint-macos) v0.4.0 (native Touch ID–style app, RootSIFT + orientation-checked RANSAC, 14 macOS admin dialogs, Keychain Quick Vault & `yogafp-askpass`).

## 2026-11-20: full SIP, MusicGVA, auto-brightness, Windows-safe patches

- **SIP fully on** (`csr-active-config 00000000`), `AMFIPass.kext` disabled, boot-args `-amfipassbeta` and `ipc_control_port_options=0` removed. ([details](docs/configuration.md#security-posture))
- **Apple Music:** `musicfix` retired (launch constraints under full SIP). New `MusicGVA.kext` + `unfairgva=4`: Music plays and every other app keeps hardware video decoding (H.264/HEVC 60/60 frames verified). ([details](docs/apple-music.md))
- **Automatic brightness** from the real light sensor, switched by System Settings: `tools/autobright`. ([details](docs/auto-brightness.md))
- **Sensor hub:** hinge angle and light measured with `tools/hubsensor`; Wacom AES pen works as a pointer (no pressure yet). ([details](docs/sensors-and-pen.md))
- **Windows dual boot:** IRQ binary patches replaced by macOS-only `SSDT-IRQFIX`, `SSDT-YOGAPM` guarded by `_OSI("Darwin")`, AudioDxe `--restore-nosnoop`. ([details](docs/configuration.md#windows-dual-boot))

## 2026-11-15: FileVault, display note

- **FileVault works.** Added `UEFI > ProtocolOverrides > AppleSmcIo` and `HashServices` (`FirmwareVolume`, `KeySupport`, `ProvideConsoleGop` and `UIScale` were already set). Verified: Apple's unlock screen worked with the internal keyboard, and encryption resumed after the restart. On this machine System Settings shows "Encryption finished" too early, and encryption only runs on AC power. ([guide](docs/filevault.md))
- **Display:** corrected the advice to stay at 1920 × 1080. "Larger Text" sizes measured no heavier, slightly lighter in fact; only "More Space" sizes add GPU work.

## 2026-11-15: first public release

**Touchscreen sleep**
- Fixed the 180 s sleep panic ("Suspected bundle: com.alexandred.VoodooI2CHID"): the touchscreen's `_PS3` power cut raced VoodooI2CHID's sleep command. The first fix renamed `TPD0._PS3` to `XPS3`. The final fix, `SSDT-YOGAPM.aml`, runs the original power cut 2 s later, which also cures the wake freeze the first fix caused. ([details](docs/touchscreen-sleep.md))

**Lid**
- Honest lid state on wake: the DSDT `_WAK` patch `If (IGDS)` → `If (LWOP)`, so lid-shut timer wakes stay dark. ([details](docs/lid.md#honest-lid-state-on-wake))

**Auto-rotate**
- Re-enabled the ITE8353 sensor hub, and removed VoodooI2CHID's "Sensor Hub Event Driver" personality.
- Added `tools/autorotate`: a polling reader with 0 interrupts/s, toggled by one Shortcut. ([details](docs/auto-rotate.md))

**Apple Music**
- Added `tools/musicfix`, which works around the FairPlay `-15842` failure on Intel graphics. Songs and Dolby Atmos play. ([details](docs/apple-music.md))
- Documented that protected video (Apple TV shows, music videos, Safari DRM) can't play on this hardware.

**Config and tools**
- Removed `shikigva=80` from the boot-args; it is inert on macOS 11+.
- Added `tools/install-tools.sh`: one command builds and installs the tools and imports the Shortcut.

## 2026-11-14

- Disabled `SSDT-I2C-SPOOF.aml`. Its fake `TPDX` device powered the touchscreen off twice on every sleep and once hung a sleep.
- Added `LidWatch.kext` and `SSDT-LIDW.aml`, a watchdog that replays lid events the EC loses. ([details](docs/lid.md))
- Tested WhateverGreen `rps-control` and rejected it: it made GPU load while animating higher and animations glitchier.

## 2026-11-13

- First confirmed-working EFI on Tahoe 26.7.3.
- **Trackpad:** VoodooRMI 1.4.4 "Yoga 920 patch 1" (F12 overread boot-panic fix, configurable palm cutoff) and RMII2C "wake fix 2", which ends the post-wake interrupt storm. ([details](docs/trackpad.md))
- **Graphics:** iGPU `framebuffer-unifiedmem` for 2048 MB of VRAM; display at native 2×.
- **CPU:** CPUFriend 1.3.0 with EPP 0x40, for single-core turbo of 2.87 → 3.72 GHz. ([details](docs/cpu-performance.md))
- **Audio:** SimpleHDA + AppleALC layout 21, because Tahoe removed AppleHDA.
- **Sleep:** the profile with no hibernation and a 15-minute battery sleep. ([details](docs/post-install.md#sleep-profile))
