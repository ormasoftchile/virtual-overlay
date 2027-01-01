#pragma once

// Repairs keys that the knob's firmware leaves pressed down.
//
// The defect (measured on this hardware, 2027-01-01): after a dial press the
// device sends the key-down reports but sometimes never sends the matching
// key-up. Win, Shift and S then stay held down, Windows auto-repeats the
// shortcut, and the Snipping Tool overlay keeps reappearing - it comes back
// right after the user takes a screenshot, Esc only closes the current one, and
// only pressing the dial again (which produces a real key-up) stops it.
//
// Once in that state the device also re-sends the modifier key-down reports
// every ~31 ms (969 Shift and 969 Win reports in 30 seconds), so releasing a key
// once is not enough - it is pressed again immediately.
//
// Releasing the keys from the host IS safe, but only one way (measured on this
// machine):
//
//   * a plain key-up for S, Shift or Ctrl has no effect at all - it cannot type
//     a character or open a menu;
//   * a plain key-up for the WINDOWS key completes a Win tap and opens the Start
//     menu. Wrapping the release in another key press (F24, which does nothing
//     in Windows) makes it part of a chord, and the Start menu does not open.
//     Verified on this machine: "Win-up while F24 held" left the Start menu
//     closed, "naive Win-down then Win-up" opened it.
//
// Raw input events carry the device they came from, so only keys pressed by the
// knob's own keyboard device are ever touched.

#include <cstdint>
#include <vector>

#include <windows.h>

namespace VirtualOverlay::Knob {

// Timer driving the repair. The device re-asserts a stuck key every ~31 ms, so
// the check has to run faster than that.
constexpr UINT TIMER_KNOB_KEY_REPAIR = 202;

// --- Pure state machine -----------------------------------------------------

class StuckKeyTracker {
public:
    // A healthy dial press on this hardware measures ~155 ms, so a key still
    // down after this long has lost its key-up.
    static constexpr uint32_t kDefaultReleaseAfterMs = 1500;

    StuckKeyTracker(uint32_t releaseAfterMs = kDefaultReleaseAfterMs);

    void SetReleaseAfterMs(uint32_t ms) { m_releaseAfterMs = ms; }
    uint32_t ReleaseAfterMs() const { return m_releaseAfterMs; }

    // nowMs: monotonic milliseconds. fromKnob: the event came from the knob's own
    // keyboard device.
    void OnKeyEvent(uint16_t vkey, bool isDown, bool fromKnob, uint64_t nowMs);

    // Appends every key that has been down from the knob for at least
    // ReleaseAfterMs. The key stays tracked (the device may re-assert it), so it
    // is reported again on the next call while it remains stuck.
    size_t CollectStuckKeys(uint64_t nowMs, std::vector<uint16_t>& out);

    bool IsTracked(uint16_t vkey) const;
    bool IsStuck(uint16_t vkey) const;
    size_t TrackedCount() const { return m_keys.size(); }
    void Reset();

private:
    struct TrackedKey {
        uint16_t vkey;
        uint64_t downAtMs;
        uint64_t lastDownMs;
        bool repairing;
    };

    TrackedKey* Find(uint16_t vkey);

    std::vector<TrackedKey> m_keys;
    uint32_t m_releaseAfterMs;
};

// --- Raw input integration --------------------------------------------------

class KnobStuckKeyRepair {
public:
    static KnobStuckKeyRepair& Instance();

    // Registers/unregisters keyboard raw input for the main window. Safe to call
    // repeatedly; disabling stops tracking and releases nothing.
    void Start(HWND notifyWindow, bool enabled);
    void Stop();
    void SetEnabled(bool enabled);
    bool IsEnabled() const { return m_enabled; }

    // Called from the main window procedure. Returns true when the message was
    // a WM_INPUT and has been consumed.
    bool HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    // Called from the repair timer (TIMER_KNOB_KEY_REPAIR).
    void OnTimer();

    // Releases one key without side effects. Exposed for the unit tests.
    static bool ReleaseKeySafely(uint16_t vkey);

private:
    KnobStuckKeyRepair() = default;

    bool RegisterRawInput();
    void UnregisterRawInput();

    HWND m_notifyWindow = nullptr;
    bool m_enabled = false;
    bool m_registered = false;
    StuckKeyTracker m_tracker;
};

}  // namespace VirtualOverlay::Knob
