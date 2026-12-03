# AirDrop / AWDL on Intel AC 8265

This EFI enables native **AirDrop** (bidirectional send and receive) on the Yoga 920’s stock **Intel Dual Band Wireless-AC 8265** (`8086:24fd`, stock signed firmware `iwm-8265-36`, Bluetooth 4.2) under **macOS Tahoe 26.7.3 with full SIP**.

## How it works

1. **`ForbiddenItlwm.kext`** ([isaacmateosv/ForbiddenItlwm `iwm-8265-awdl`](https://github.com/isaacmateosv/ForbiddenItlwm/tree/iwm-8265-awdl), GPL-2.0):
   - Ports `hal_iwx`’s AWDL listener (`awdl0`), TX/RX data path, per-peer service-record merge, `-itlawdlawsync` Availability Window scheduling, and `sendGate` to `hal_iwm` for the Intel 8265.
   - Runs strictly on stock, unmodified Intel firmware (`iwm-8265-36`) and obeys the card’s static-NVM / LAR regulatory limits (`hal_iwm/iwm_lar.h` — no radar/DFS bypass, no TX power or SAR overrides).
   - Auto-latches AWDL off for the remainder of the boot on any firmware error or failed listener command.
2. **`BTLEAdvFixup.kext`** (with `-btleadv -btleadvlegacy`, replacing `IntelBTPatcher.kext`):
   - Translates macOS Tahoe’s Bluetooth 5.x multi-set LE advertising commands into time-sliced legacy advertising rotations for the 8265’s Bluetooth 4.2 controller, so nearby Apple devices detect the Yoga 920’s AirDrop BLE beacon.
3. **`Kernel > Quirks > PowerTimeoutKernelPanic = false`**:
   - Restores macOS Tahoe’s `net.link.generic.system.enable_netagent = 1` (clearing `net.filter_state = pf`), which Skywalk QUIC / AirDrop transport pacing expects.

## Channel behavior (regulatory)

The 8265’s factory NVM disables LAR, so the driver applies Linux’s static-NVM + `cfg80211` `GO_CONCURRENT` rule:

| Station Wi-Fi band / channel | AWDL mode & channel | Expected behavior |
|---|---|---|
| **5 GHz ch 149** | `same-channel` ch 149 | Best performance (~98–99% unicast ACK, fast discovery, full-speed bidirectional transfers) |
| **5 GHz U-NII-3 (ch 153 / 161)** | `two-channel` ch 149 (`share 64/128`) | Coexists via second PHY + binding + `TIME_QUOTA` split |
| **2.4 GHz (e.g. ch 1–11) or 5 GHz non-U-NII-3 (e.g. ch 36–48)** | `two-channel` ch 6 (`share 64/128`) | Legal fallback to ch 6; slower because modern iPhones spend less time on ch 6 |

> [!TIP]
> For the fastest, most reliable AirDrop transfers, connect to a **5 GHz U-NII-3** network (especially channel 149).

## Quick verification

```bash
sysctl net.link.generic.system.enable_netagent
ioreg -l -w0 -d1 | grep -E "ITLIwmAwdlMacActive|ITLIwmAwdlMode|ITLIwmAwdlMacChannel|ITLIwmAwdlMacLatched|ITLIwmFw"
ioreg -l -w0 -d1 | grep -E "BTLEAdvHookRouted|BTLEAdvLegacyMode"
```

Expected: `enable_netagent: 1`, `ITLIwmAwdlMacActive = Yes`, `ITLIwmAwdlMacLatched = No`, `BTLEAdvHookRouted = 1`, and no `ITLIwmFwErrors`.

## Instant rollback to stock `AirportItlwm`

Both `AirportItlwm.kext` and `IntelBTPatcher.kext` remain in `EFI/OC/Kexts/` (disabled) as a zero-copy fallback:
1. Disable `ForbiddenItlwm.kext` and `BTLEAdvFixup.kext` in `config.plist`.
2. Re-enable `AirportItlwm.kext` and `IntelBTPatcher.kext`.
3. Trim `boot-args` back to `shda-lang=en -nvmefaspm unfairgva=4`.
