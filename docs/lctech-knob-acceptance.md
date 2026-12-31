# LCTECH Rotary Knob — Manual Acceptance Checklist

Physical validation is performed by the owner on real hardware. Record the
date, USB port/KVM port and result for each step. **Do not mark a step as
passed without physical evidence** (observed behaviour on the device).

Prerequisites: Windows PC, Virtual Overlay built and running, LCTECH knob
(product string `LCKEY`, VID `0x1189`/PID `0x8890`) connected through the
usual KVM.

| # | Step | Expected result | Pass |
| --- | --- | --- | --- |
| 1 | Open Settings → **Knob** tab with the knob already connected. Enable "LCTECH rotary knob", press **Apply**. | Status shows "knob connected"; within ~250 ms programming status shows "configured (USB writes confirmed; no readback)". | ☐ |
| 2 | Verify all three physical actions: turn CCW, press, turn CW. | CCW = previous virtual desktop; push = Snipping Tool (Win+Shift+S); CW = next virtual desktop. | ☐ |
| 3 | Unplug the knob, wait 2 s, reconnect **without restarting VO**. | Status returns to "device not found" then "configured" automatically; all three actions work again. | ☐ |
| 4 | Perform ten consecutive KVM switching cycles (switch away, switch back). | Knob works after every return, no restart, no manual action, no error dialogs. | ☐ |
| 5 | During/after the cycles, confirm automatic recovery each time (watch the Knob tab status). | Programming status returns to "configured" after each return; no lingering "failed" state. | ☐ |
| 6 | Use the ordinary keyboard volume keys / media keys while the integration is enabled. | Volume up/down/mute behave normally — VO does not intercept multimedia events. | ☐ |
| 7 | Put the PC to sleep, resume, then check the knob (and repeat one KVM switch). | After resume the knob is reprogrammed automatically and all three actions work. | ☐ |
| 8 | Disable integration (Apply), then click **Restore factory media keys**. | No further automatic programming on reconnect; knob performs factory volume down / mute / volume up (payloads not yet hardware-validated — record actual observed behaviour). Re-enable + Apply to return to the desktop shortcuts. | ☐ |

Additional checks (optional but recommended):

- Verify status text when the knob is plugged in *while disabled*: connection
  shows connected, programming stays "disabled", no writes occur.
- Edit one shortcut (e.g. push → `Ctrl+Shift+P`), Apply, **Reapply
  configuration**, confirm the new shortcut fires natively.
- Confirm the log (`%LOCALAPPDATA%\VirtualOverlay\logs`) shows provisioning
  lines and no repeated failures during the ten KVM cycles.

Known limitations to be aware of during testing (see `docs/lctech-knob.md`):

- Confirmation is USB-write success only — there is no readback verification.
- Restore-default payloads are documented but not hardware-validated; record
  whether volume down / mute / volume up actually behave as expected.
- Configuration is volatile by design and is lost on USB power removal.
