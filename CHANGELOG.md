# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [1.4.2] - 2027-01-01

### Fixed
- **The rotary knob could leave keys pressed down** - After a dial press the
  device sometimes sends the key-down reports but never the matching key-up, so
  Win, Shift and S stay held, Windows auto-repeats the shortcut and the Snipping
  Tool overlay keeps reappearing (it returns right after a screenshot, Esc only
  closes the current one, and only pressing the dial again stops it). Once stuck
  the device also re-sends the modifier key-down reports every ~31 ms, so
  releasing a key once is not enough. Virtual Overlay now watches raw input for
  the knob's own keyboard device and releases any key that has been down without
  a key-up for 1.5 s, and keeps releasing it while the device re-asserts it.
  Only keys from the knob's device are touched, so normal typing is never
  affected.
  The Windows key needs care here and this was measured on hardware rather than
  assumed: a plain Win key-up completes a Win tap and opens the Start menu,
  which then swallowed the knob's dial presses as typed letters. The release is
  therefore wrapped in a harmless key press (F24), which makes it part of a
  chord - verified on the reporting machine, where the naive release opened the
  Start menu and the wrapped one did not.
- **The repair silently did nothing** - The timer that drives the repair was
  never handled in the main window's message loop, so the detection ran but the
  release never happened and the keys stayed pressed even after the dial was
  unplugged. The timer is now wired, logs a heartbeat once a minute, and the
  test suite fails if the wiring is broken again.

### Notes
- Programming the knob with unused function keys (F13/F14/F15) was tried as an
  alternative and rejected: the device accepted the USB writes and then emitted
  nothing at all, so the shortcuts remain written to the knob as before. The
  findings, including the measurements, are documented in `docs/lctech-knob.md`.

## [1.4.1] - 2027-01-01

### Fixed
- **Tray icon missing from the taskbar** - Installed builds were never promoted
  out of the Windows 11 hidden-icon overflow. Explorer records a tray icon's
  executable under `HKCU\Control Panel\NotifyIconSettings` in known-folder GUID
  form for installed applications
  (`{6D809377-6AF0-444B-8957-A3773F02200E}\VirtualOverlay\virtual-overlay.exe`) but
  as a literal path for development builds, and only the literal form was ever
  compared - so `IsPromoted` was never written for an installed executable and
  Windows 11 kept the icon in the overflow. The stored path is now resolved
  before comparing, every matching entry is promoted, promotion is retried for a
  moment (Explorer creates the entry lazily) and stops as soon as it succeeds,
  the icon is never given up on when the shell is not ready yet, and it is
  restored after an Explorer restart.
- **No "launch after install" option** - Setup now offers **Launch Virtual
  Overlay** on the completion page, checked by default, and starts the
  application through ShellExecute. The previous launch action used
  CreateProcess, which Windows rejects for a `uiAccess="true"` executable
  (ERROR_ELEVATION_REQUIRED, "The requested operation requires elevation"), so
  it silently did nothing. The installer also gains a real setup wizard - the
  MSI previously had no dialog set at all, because the `ui:WixUI` reference only
  existed in the deprecated `Product.wxs`.

## [1.4.0] - 2026-12-31

### Added
- **LCTECH rotary knob support** - New Settings → **Knob** tab programs a
  compatible USB rotary knob (product `LCKEY`, VID `0x1189`/PID `0x8890`) as a
  physical virtual-desktop controller: turn counter-clockwise for the previous
  desktop, push for the Snipping Tool, turn clockwise for the next desktop. The
  device configuration is volatile, so Virtual Overlay re-applies it on startup,
  USB reconnect, system resume and settings changes - the intended use is a knob
  that loses its bindings on every KVM switch. Opt-in and disabled by default,
  with editable shortcuts, live connection/programming status, explicit
  *Reapply* and *Restore factory* actions, and a 33-test suite that runs against
  a fake HID transport (no hardware needed). Protocol notes and the manual
  acceptance checklist live in `docs/lctech-knob.md` and
  `docs/lctech-knob-acceptance.md`; all 8 physical acceptance steps passed on
  2026-12-31, including the factory media-key payloads (volume down / mute /
  volume up).

## [1.1.0] - 2026-10-13

### Added
- **Teleprompter screen flip** - Native flip support (FlipManager with inversion
  hook plus mouse mirroring) for teleprompter/mirror displays, and KVM display
  switch handling fixes for the teleprompter mirror and watermark overlay.

## [1.3.1] - 2026-11-04

### Fixed
- **Keyboard shortcuts** - Remapped hotkeys that collided with Visual Studio Code
  defaults so they no longer hijack editor shortcuts: presenter toggle moved from
  `Ctrl+Shift+P` to `Ctrl+Shift_Y`, settings hotkey moved from
  `Ctrl+Shift+O` to `Ctrl+Shift_Q`, and flip toggle moved from
  `Ctrl+Shift_F` to `Ctrl+Shift_R`. Existing installs migrate
  automatically to the new bindings on next launch.

## [1.3.0] - 2026-10-29

### Added
- **Sticky Dodge Option** - New "Sticky dodge" setting lets the user choose
  whether the watermark returns to its original position after dodging the
  cursor or holds the dodged position until the pointer hits the overlay again.

## [1.2.0] - 2026-10-29

### Added
- **Per-monitor watermark opt-out** - Per-screen checkboxes on the Overlay
  settings page ("Show watermark on these screens") keep the overlay and
  watermark off specific monitors. While the overlay's target screen is opted
  out it stays hidden and reappears automatically on a screen that allows it.

### Changed
- Per-monitor feature toggles (flip and watermark opt-out) now live in a unified
  `monitors` registry in `config.json`
  (`"monitors": { "<screen-id>": { "flip": true, "overlay": false } }`).
  Legacy `flip.monitors` arrays are migrated automatically on load and are no
  longer written.
- When the cursor is on a mirrored (flipped) teleprompter screen, the watermark
  now hides instead of relocating to the primary monitor. Mirrored non-primary
  screens never show the watermark (MirrorWindow would capture and re-render it
  mirrored); the primary keeps it, as before.

## [1.0.0] - 2026-02-05

### Added
- **Watermark Mode** - Always-visible transparent overlay showing desktop name
- **Notification Mode** - Brief popup when switching virtual desktops
- **Customizable Appearance**
  - Position (corners, center, top/bottom)
  - Text color picker
  - Opacity slider (0-100%)
  - Font size slider
- **Dodge Mode** - Overlay moves to opposite side when cursor approaches
  - Horizontal dodge for corner positions
  - Vertical dodge for center positions
  - Multi-monitor aware (stays on same monitor during dodge)
- **Keyboard Shortcut** - Ctrl+Shift+D to toggle overlay visibility
- **Desktop Names** - Reads custom names from Windows Settings
- **Multi-Monitor Support** - Works with cursor, primary, or all monitors
- **Settings UI** - Full settings dialog with live preview
- **System Tray** - Minimize to tray with context menu
- **MSI Installer** - Per-user installation, no admin required
- **Windows Startup** - Optional auto-start with Windows

### Technical
- Direct2D rendering with per-pixel alpha transparency
- Polling fallback for Windows 11 24H2+ COM API compatibility
- WiX 5 installer
- GitHub Actions CI/CD pipeline

### Compatibility
- Windows 10 (1803+)
- Windows 11 (all versions including 24H2 preview builds)

[Unreleased]: https://github.com/ormasoftchile/virtual-overlay/compare/v1.4.2...HEAD
[1.4.2]: https://github.com/ormasoftchile/virtual-overlay/releases/tag/v1.4.2
[1.4.1]: https://github.com/ormasoftchile/virtual-overlay/releases/tag/v1.4.1
[1.4.0]: https://github.com/ormasoftchile/virtual-overlay/releases/tag/v1.4.0
[1.3.1]: https://github.com/ormasoftchile/virtual-overlay/releases/tag/v1.3.1
[1.3.0]: https://github.com/ormasoftchile/virtual-overlay/releases/tag/v1.3.0
[1.2.0]: https://github.com/ormasoftchile/virtual-overlay/releases/tag/v1.2.0
[1.1.0]: https://github.com/ormasoftchile/virtual-overlay/releases/tag/v1.1.0
[1.0.0]: https://github.com/ormasoftchile/virtual-overlay/releases/tag/v1.0.0
