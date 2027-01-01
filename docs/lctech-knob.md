# LCTECH / LCKEY Programmable Rotary Knob

Virtual Overlay can configure a compatible USB rotary knob as a physical
virtual desktop controller. After configuration the knob generates native
keyboard shortcuts on its own — no hooks, no polling, no background service.

The configuration is **volatile** (lost on USB power removal) and Virtual
Overlay owns it: the configuration is automatically re-applied on startup,
device arrival, USB reconnection, system resume and settings changes. Frequent
KVM switching is the primary use case.

## Validated hardware

| Property | Value |
| --- | --- |
| Product | https://es.aliexpress.com/item/1005012943717606.html (LCTECH) |
| Product string | `LCKEY` |
| USB VID / PID | `0x1189` / `0x8890` (USB revision `0x0100`, serial `LC_KEY`) |
| PCB | SmartKeyBoard_EC11 / 303SMARKE12 |
| Interfaces | MI_00 keyboard, **MI_01 vendor config**, MI_03 mouse, MI_04 consumer |
| Config interface | Usage Page `0xFF00`, Usage `0x0001`, output report ID 0, 64-byte payload |

**The VID/PID pair is shared by multiple incompatible products.** Every
command is only sent after validating VID, PID, product string, HID usage
page/usage *and* the output report capability (`CheckDevice()` in
`src/knob/LctechProtocol.cpp`). VID/PID alone is never sufficient.

## Protocol (experimentally validated)

Each binding is an independent 64-byte output report. All unspecified bytes
are zero. Payload layout (zero-based offsets):

| Offset | Meaning |
| --- | --- |
| 0 | Binding type (`0x01` keyboard, `0x02` multimedia, `0x03` mouse) |
| 1 | Layer — always `1` |
| 2 | Action slot: `101` counter-clockwise, `102` push, `103` clockwise |
| 3 | Reserved, zero |
| 4 | Keyboard modifier mask (`0x01` Ctrl, `0x02` Shift, `0x04` Alt, `0x08` Win) |
| 5 | High byte (keyboard bindings: zero) |
| 6 | Keyboard HID usage |
| 7–63 | Zero |

Native Windows HID APIs prepend the report ID byte, so the buffer written via
`WriteFile` is **65 bytes**: `[0x00 report ID][64-byte payload]`, zero-padded
to the length reported by the HID capabilities (`OutputReportByteLength`).
The payload is never shifted or truncated.

### Default Windows bindings written to the knob (physically validated 2026-12-31)

| Action | Shortcut | Payload prefix |
| --- | --- | --- |
| Counter-clockwise | Ctrl+Win+Left (previous virtual desktop) | `01 01 65 00 09 00 50` |
| Push | Win+Shift+S (Snipping Tool) | `01 01 66 00 0A 00 16` |
| Clockwise | Ctrl+Win+Right (next virtual desktop) | `01 01 67 00 09 00 4F` |

All three were confirmed working on the physical device; no commit command is
required — configuration takes effect immediately.

> **Note on "unused keys" (tested and rejected, 2027-01-01).** Writing F13/F14/F15
> instead of these shortcuts was tried as a way to make the firmware defect below
> harmless. The device accepted the USB writes and then emitted **nothing at
> all** — a raw-input capture while the dial was used showed the user's own
> keyboard sending events but the knob never sending a single one. The firmware
> only accepts ordinary key usages; the function-key range is silently ignored.

## Firmware defect: the knob does not release modifier keys

Measured on the physical device on 2027-01-01, from the application's raw-input
log while a user pressed the push button. This is why `KnobStuckKeyRepair` exists.

1. A press of the `Win+Shift+S` binding sends the key-down reports but
   **never sends the key-up**. Win, Shift and S stay held down, Windows
   auto-repeats the shortcut, and the Snipping Tool overlay keeps reappearing -
   it comes back right after the user takes a screenshot, Esc only closes the
   current one, and only pressing the dial again (which produces a real key-up)
   stops it.
2. Once the device is in that state it **re-asserts the modifier key-down
   reports every ~31 ms** (measured: 969 Shift-down and 969 Win-down reports in
   30 seconds). Releasing a key once is therefore not enough - the device presses
   it again immediately.

### Releasing a stuck key is safe, but only one way

Measured on this machine (2027-01-01), both strategies run from a verified-clean
desktop state:

| Strategy | Result |
| --- | --- |
| Win-down, then plain Win-up | **Start menu opened** - a Win tap |
| Win-down, then F24-down, Win-up, F24-up | **Start menu stayed closed** |

So a stuck Windows key can be released without side effects as long as a harmless
key (F24, which does nothing in Windows) is held down across the release: Windows
then treats it as part of a chord rather than a tap. A plain key-up for S, Shift
or Ctrl needs no such care - it cannot type a character or open a menu.

`KnobStuckKeyRepair` uses exactly that: it releases a knob key that has been down
without a key-up for 1.5 s, wrapping the Windows key release in F24, and keeps
releasing it every 50 ms while the device keeps re-asserting it. Only keys that
came from the knob's own keyboard device are ever touched.

### Restore-default (factory media) bindings (hardware-validated 2026-12-31)

"Restore factory media keys" writes the reference multimedia payloads:

| Action | Payload prefix |
| --- | --- |
| Volume down | `02 01 65 00 00 01 00` |
| Mute | `02 01 66 00 10 00 00` |
| Volume up | `02 01 67 00 80 00 00` |

Confirmed on the physical device on 2026-12-31: counter-clockwise = volume
down, push = mute, clockwise = volume up. No factory-reset command is issued;
the payloads are written like any other binding.

## Device lifecycle

Provisioning is triggered by: Virtual Overlay startup, HID interface arrival,
USB reconnection, system resume, and configuration being enabled or changed.

Windows implementation (`src/knob/KnobProvisioner.cpp`):

- `RegisterDeviceNotification` (HID interface GUID) is registered **before**
  the initial enumeration, so no arrival can be missed; events arrive as
  `WM_DEVICECHANGE` on the main window.
- All provisioning runs on a dedicated worker thread (never the UI thread),
  which serializes writes per device by construction.
- Duplicate arrival notifications from composite interfaces are deduplicated.
- Transient device-not-ready conditions retry with bounded delays of
  100/250/500/1000 ms (5 attempts total), then report `Failed`.
- Stale attempts are cancelled when the device disappears, the configuration
  is disabled/changed, or the app stops (epoch + presence checks inside every
  retry wait).
- The HID handle is opened only for programming and released immediately
  afterwards; there is no permanent handle, no polling, no keyboard hook, no
  service, no admin rights and no custom driver.
- Status is reported via `WM_APP_KNOB_STATUS`; the settings page shows
  connection and programming status. No notifications are shown on KVM switch.

**Verification scope:** the protocol only confirms successful USB writes —
there is no readback, so the UI says "USB writes confirmed; no readback".

## Architecture / files

| File | Responsibility |
| --- | --- |
| `src/knob/LctechProtocol.h/.cpp` | Deterministic, transport-independent protocol encoder + device validation + shortcut parsing (unit tested byte-for-byte) |
| `src/knob/KnobHidTransport.h` | `IHidTransport` / `IHidConnection` abstraction (discovery + write) |
| `src/knob/WindowsHidTransport.h/.cpp` | Windows implementation (SetupDi enumeration, hid.dll capabilities, `WriteFile`) |
| `src/knob/KnobProvisioner.h/.cpp` | Device lifecycle, worker thread, retries, cancellation, status |
| `src/knob/KnobStuckKeyRepair.h/.cpp` | Watches raw input for the knob's own keyboard device and releases keys the firmware left pressed (the Windows key release is wrapped in a harmless key press so it cannot open the Start menu); `StuckKeyTracker` is the unit-tested state machine |
| `src/config/Config.h/.cpp` | `KnobConfig` (opt-in flag + three shortcut strings) persistence |
| `src/settings/SettingsPages.*`, `SettingsWindow.*` | "Knob" settings tab: enable, statuses, Reapply, Restore, editable shortcuts |
| `src/App.*`, `src/main.cpp` | Wiring: startup, `WM_DEVICECHANGE`, `WM_POWERBROADCAST`, `WM_INPUT`, status message |

Integration is opt-in: nothing is written to the hardware until the user
enables the checkbox. After that, reconnections are fully automatic.

## Platform notes

Windows is implemented. The repository currently has no macOS target; the
platform boundary for a future port is `IHidTransport` plus the notification
source. Proposed (unvalidated) macOS bindings: CCW Ctrl+Left, CW Ctrl+Right,
push Cmd+Shift+4.

## Testing

`virtual-overlay-tests --knob-only` (CTest name `knob`) runs the suite in
`tests/KnobTests.cpp` entirely against a fake HID transport — no hardware is
opened. It covers byte-exact encoding, report-ID/zero padding, incompatible
device rejection, startup with/without device, arrival/removal, duplicate
notifications, rapid KVM switching, transient open/write failures, partial
failures, cancellation, prompt stop, handle disposal, disabled integration,
resume and `WM_DEVICECHANGE` parsing.

Physical acceptance testing is documented separately in
`docs/lctech-knob-acceptance.md`; all 8 steps were performed by the owner on
physical hardware on 2026-12-31 and the observed results are recorded there.
No physical test is claimed as passed without hardware evidence.
