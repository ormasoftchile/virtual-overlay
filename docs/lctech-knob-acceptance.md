# LCTECH Rotary Knob — Manual Acceptance Checklist

Physical validation is performed by the owner on real hardware. Record the
date, USB port/KVM port and result for each step. **Do not mark a step as
passed without physical evidence** (observed behaviour on the device).

Prerequisites: Windows PC, Virtual Overlay built and running, LCTECH knob
(product string `LCKEY`, VID `0x1189`/PID `0x8890`) connected through the
usual KVM.

| # | Step | Expected result | Pass |
| --- | --- | --- | --- |
| 1 | Open Settings → **Knob** tab with the knob already connected. Enable "LCTECH rotary knob", press **Apply**. | Status shows "knob connected"; within ~250 ms programming status shows "configured (USB writes confirmed; no readback)". | ☑ |
| 2 | Verify all three physical actions: turn CCW, press, turn CW. | CCW = previous virtual desktop; push = Snipping Tool (Win+Shift+S); CW = next virtual desktop. | ☑ |
| 3 | Unplug the knob, wait 2 s, reconnect **without restarting VO**. | Status returns to "device not found" then "configured" automatically; all three actions work again. | ☑ |
| 4 | Perform ten consecutive KVM switching cycles (switch away, switch back). | Knob works after every return, no restart, no manual action, no error dialogs. | ☑ |
| 5 | During/after the cycles, confirm automatic recovery each time (watch the Knob tab status). | Programming status returns to "configured" after each return; no lingering "failed" state. | ☑ |
| 6 | Use the ordinary keyboard volume keys / media keys while the integration is enabled. | Volume up/down/mute behave normally — VO does not intercept multimedia events. | ☑ |
| 7 | Put the PC to sleep, resume, then check the knob (and repeat one KVM switch). | After resume the knob is reprogrammed automatically and all three actions work. | ☑ |
| 8 | Disable integration (Apply), then click **Restore factory media keys**. | No further automatic programming on reconnect; knob performs factory volume down / mute / volume up (observed behaviour recorded below). Re-enable + Apply to return to the desktop shortcuts. | ☑ |

Additional checks (optional but recommended):

- Verify status text when the knob is plugged in *while disabled*: connection
  shows connected, programming stays "disabled", no writes occur.
- Edit one shortcut (e.g. push → `Ctrl+Shift+P`), Apply, **Reapply
  configuration**, confirm the new shortcut fires natively.
- Confirm the log (`%LOCALAPPDATA%\VirtualOverlay\logs`) shows provisioning
  lines and no repeated failures during the ten KVM cycles.

## Recorded results

| Field | Value |
| --- | --- |
| Date | 2026-12-31 |
| Build | commit `853b188`, Release configuration |
| USB / KVM port | not recorded |
| Steps passed | 8 of 8 |

Observed behaviour (owner, on physical hardware):

| # | Observed |
| --- | --- |
| 1 | Enable + Apply → connection "knob connected", programming "configured (USB writes confirmed; no readback)". |
| 2 | CCW = previous virtual desktop, push = Snipping Tool, CW = next virtual desktop — all three correct. |
| 3 | Unplugged ~2 s, reconnected without restarting VO → status returned to "configured" and the actions worked again. |
| 4 | Ten consecutive KVM switch cycles → the knob worked after every return, with no restart and no error dialogs. |
| 5 | Programming status returned to "configured" after each return; no lingering "failed" state. |
| 6 | Ordinary volume/mute keys behaved normally while the integration was enabled. |
| 7 | Sleep → resume → the knob was reprogrammed automatically, then one further KVM switch cycle also worked. |
| 8 | Restore factory → CCW = volume down, push = mute, CW = volume up, exactly as intended. **First hardware validation of the factory payloads.** The owner then reapplied the configuration and the desktop shortcuts returned, so the return path of step 8 is also confirmed. |

Step 8's restore leaves the knob in factory media-key mode at that point in the
procedure; re-enabling + Apply (or **Reapply configuration**) puts the desktop
shortcuts back. Note that Virtual Overlay cannot read the knob's configuration
back — the protocol has no readback — so the app only ever reports what it last
successfully wrote.

Known limitations to be aware of during testing (see `docs/lctech-knob.md`):

- Confirmation is USB-write success only — there is no readback verification.
- Configuration is volatile by design and is lost on USB power removal; a
  machine that does not run Virtual Overlay leaves the knob in whatever state
  it last had (factory media keys after a power cycle).
- The proposed macOS bindings (see `docs/lctech-knob.md`) remain unvalidated —
  out of scope for this feature.
