#include "KnobStuckKeyRepair.h"

#include "../utils/Logger.h"

#include <string>

namespace VirtualOverlay::Knob {

// ---------------------------------------------------------------------------
// StuckKeyTracker
// ---------------------------------------------------------------------------

StuckKeyTracker::StuckKeyTracker(uint32_t releaseAfterMs) : m_releaseAfterMs(releaseAfterMs) {}

StuckKeyTracker::TrackedKey* StuckKeyTracker::Find(uint16_t vkey) {
    for (auto& key : m_keys) {
        if (key.vkey == vkey) return &key;
    }
    return nullptr;
}

bool StuckKeyTracker::IsTracked(uint16_t vkey) const {
    for (const auto& key : m_keys) {
        if (key.vkey == vkey) return true;
    }
    return false;
}

bool StuckKeyTracker::IsStuck(uint16_t vkey) const {
    for (const auto& key : m_keys) {
        if (key.vkey == vkey) return key.repairing;
    }
    return false;
}

void StuckKeyTracker::Reset() {
    m_keys.clear();
}

void StuckKeyTracker::OnKeyEvent(uint16_t vkey, bool isDown, bool fromKnob, uint64_t nowMs) {
    // Only the knob's own keys are tracked. Anything typed on a real keyboard is
    // ignored completely, which is what makes it safe to release keys.
    if (!fromKnob || vkey == 0) return;

    TrackedKey* existing = Find(vkey);

    if (isDown) {
        if (existing) {
            // The device re-asserts a key it never released. That is not a new
            // press, so the original deadline is kept.
            existing->lastDownMs = nowMs;
            return;
        }
        m_keys.push_back(TrackedKey{vkey, nowMs, nowMs, false});
    } else if (existing) {
        // A real key-up: the device released the key itself, nothing to repair.
        m_keys.erase(m_keys.begin() + static_cast<std::ptrdiff_t>(existing - &m_keys[0]));
    }
}

size_t StuckKeyTracker::CollectStuckKeys(uint64_t nowMs, std::vector<uint16_t>& out) {
    const size_t before = out.size();
    for (auto& key : m_keys) {
        if (nowMs >= key.downAtMs && (nowMs - key.downAtMs) >= m_releaseAfterMs) {
            key.repairing = true;
            out.push_back(key.vkey);
        }
    }
    return out.size() - before;
}

// ---------------------------------------------------------------------------
// KnobStuckKeyRepair
// ---------------------------------------------------------------------------

namespace {

// INPUT must be exactly 40 bytes on x64 (type + padding + a 32-byte union), so
// the MOUSEINPUT member has to be present in the union for the size to be right.
struct RepairMouseInput {
    LONG dx;
    LONG dy;
    ULONG mouseData;
    ULONG dwFlags;
    ULONG time;
    ULONG_PTR dwExtraInfo;
};

struct RepairKeyboardInput {
    USHORT wVk;
    USHORT wScan;
    ULONG dwFlags;
    ULONG time;
    ULONG_PTR dwExtraInfo;
};

union RepairInputUnion {
    RepairMouseInput mi;
    RepairKeyboardInput ki;
};

struct RepairInput {
    DWORD type;
    RepairInputUnion u;
};

bool SendKey(uint16_t vkey, bool up) {
    RepairInput input = {};
    input.type = 1;  // INPUT_KEYBOARD
    input.u.ki.wVk = vkey;
    input.u.ki.dwFlags = up ? KEYEVENTF_KEYUP : 0;
    return SendInput(1, reinterpret_cast<INPUT*>(&input), sizeof(INPUT)) == 1;
}

uint64_t MonotonicMs() {
    return static_cast<uint64_t>(GetTickCount64());
}

std::string NarrowDeviceName(const wchar_t* wide) {
    if (!wide) return std::string();
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) return std::string();
    std::string out(static_cast<size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide, -1, &out[0], needed, nullptr, nullptr);
    return out;
}

// F24 is a valid virtual key that does nothing in Windows.
constexpr uint16_t kHarmlessKey = 0x87;  // VK_F24

}  // namespace

bool KnobStuckKeyRepair::ReleaseKeySafely(uint16_t vkey) {
    if (vkey == 0x5B || vkey == 0x5C) {
        // The Windows key: a plain key-up completes a Win tap and opens the
        // Start menu. Holding a harmless key down across the release makes it
        // part of a chord instead - verified on this machine.
        if (!SendKey(kHarmlessKey, false)) return false;
        const bool winUp = SendKey(vkey, true);
        const bool harmlessUp = SendKey(kHarmlessKey, true);
        return winUp && harmlessUp;
    }
    // Any other key: a key-up alone has no effect - it cannot type a character
    // or open a menu.
    return SendKey(vkey, true);
}

KnobStuckKeyRepair& KnobStuckKeyRepair::Instance() {
    static KnobStuckKeyRepair instance;
    return instance;
}

bool KnobStuckKeyRepair::RegisterRawInput() {
    RAWINPUTDEVICE rid = {};
    rid.usUsagePage = 0x01;  // generic desktop controls
    rid.usUsage = 0x06;      // keyboard
    rid.dwFlags = RIDEV_INPUTSINK;
    rid.hwndTarget = m_notifyWindow;

    if (!RegisterRawInputDevices(&rid, 1, sizeof(RAWINPUTDEVICE))) {
        LOG_WARN("Knob key repair: RegisterRawInputDevices failed (%lu) - stuck keys will not be repaired",
                 GetLastError());
        return false;
    }
    LOG_INFO("Knob key repair: watching keyboard raw input for the knob");
    return true;
}

void KnobStuckKeyRepair::UnregisterRawInput() {
    if (!m_registered) return;
    RAWINPUTDEVICE rid = {};
    rid.usUsagePage = 0x01;
    rid.usUsage = 0x06;
    rid.dwFlags = RIDEV_REMOVE;
    rid.hwndTarget = nullptr;
    RegisterRawInputDevices(&rid, 1, sizeof(RAWINPUTDEVICE));
    m_registered = false;
    LOG_INFO("Knob key repair: stopped watching keyboard raw input");
}

void KnobStuckKeyRepair::Start(HWND notifyWindow, bool enabled) {
    m_notifyWindow = notifyWindow;
    m_enabled = enabled;

    if (m_enabled && m_notifyWindow) {
        m_registered = RegisterRawInput();
        if (m_registered) {
            SetTimer(m_notifyWindow, TIMER_KNOB_KEY_REPAIR, 50, nullptr);
        }
    } else {
        UnregisterRawInput();
    }
}

void KnobStuckKeyRepair::Stop() {
    m_enabled = false;
    if (m_notifyWindow) {
        KillTimer(m_notifyWindow, TIMER_KNOB_KEY_REPAIR);
    }
    UnregisterRawInput();
    m_tracker.Reset();
}

void KnobStuckKeyRepair::SetEnabled(bool enabled) {
    if (enabled == m_enabled) return;
    m_enabled = enabled;
    if (m_enabled && m_notifyWindow) {
        m_registered = RegisterRawInput();
        if (m_registered) {
            SetTimer(m_notifyWindow, TIMER_KNOB_KEY_REPAIR, 50, nullptr);
        }
    } else {
        if (m_notifyWindow) {
            KillTimer(m_notifyWindow, TIMER_KNOB_KEY_REPAIR);
        }
        UnregisterRawInput();
        m_tracker.Reset();
    }
}

bool KnobStuckKeyRepair::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    UNREFERENCED_PARAMETER(wParam);

    if (msg != WM_INPUT || !m_enabled || !m_registered) return false;

    UINT size = 0;
    if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, nullptr, &size,
                        sizeof(RAWINPUTHEADER)) != 0 ||
        size == 0) {
        return true;
    }

    std::vector<BYTE> buffer(size);
    if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, buffer.data(), &size,
                        sizeof(RAWINPUTHEADER)) != size) {
        return true;
    }

    const auto* header = reinterpret_cast<const RAWINPUTHEADER*>(buffer.data());
    if (header->dwType != RIM_TYPEKEYBOARD) return true;

    // Identify the device that produced this event: only the knob's own keyboard
    // device is acted upon.
    UINT nameLength = 0;
    GetRawInputDeviceInfoW(header->hDevice, RIDI_DEVICENAME, nullptr, &nameLength);
    std::wstring deviceName;
    if (nameLength > 0) {
        std::vector<wchar_t> nameBuffer(nameLength + 1);
        UINT provided = nameLength;
        if (GetRawInputDeviceInfoW(header->hDevice, RIDI_DEVICENAME, nameBuffer.data(), &provided) !=
            static_cast<UINT>(-1)) {
            deviceName.assign(nameBuffer.data());
        }
    }

    const bool fromKnob = deviceName.find(L"VID_1189&PID_8890") != std::wstring::npos;

    const auto* keyboard = reinterpret_cast<const RAWKEYBOARD*>(buffer.data() + sizeof(RAWINPUTHEADER));
    const bool isDown = (keyboard->Flags & RI_KEY_BREAK) == 0;

    // Log the state transitions of the knob's own keys, so the log shows exactly
    // what the device sent.
    static uint16_t lastVKey = 0;
    static bool lastWasDown = false;
    if (fromKnob && (keyboard->VKey != lastVKey || isDown != lastWasDown)) {
        lastVKey = keyboard->VKey;
        lastWasDown = isDown;
        LOG_DEBUG("Knob key repair: key 0x%02X %s from %s", keyboard->VKey, isDown ? "down" : "up",
                  NarrowDeviceName(deviceName.c_str()).c_str());
    }

    m_tracker.OnKeyEvent(static_cast<uint16_t>(keyboard->VKey), isDown, fromKnob, MonotonicMs());
    return true;
}

void KnobStuckKeyRepair::OnTimer() {
    if (!m_enabled) return;

    const uint64_t now = MonotonicMs();

    // Heartbeat, once a minute. The timer wiring is easy to break (it was: the
    // WM_TIMER case was missing and the repair silently never ran), so the log
    // shows that this code is actually being called.
    static uint64_t lastHeartbeatMs = 0;
    if (now - lastHeartbeatMs >= 60000) {
        lastHeartbeatMs = now;
        LOG_DEBUG("Knob key repair: timer active (%u knob key(s) tracked)",
                  static_cast<unsigned>(m_tracker.TrackedCount()));
    }

    std::vector<uint16_t> stuck;
    m_tracker.CollectStuckKeys(now, stuck);
    if (stuck.empty()) return;

    // One log line per batch, not per key per tick: the repair repeats every tick
    // while the device keeps asserting the keys.
    static uint64_t lastLogMs = 0;
    if (now - lastLogMs >= 5000) {
        lastLogMs = now;
        for (uint16_t vkey : stuck) {
            LOG_WARN("Knob key repair: key 0x%02X was pressed by the knob and never released - releasing it",
                     vkey);
        }
    }

    for (uint16_t vkey : stuck) {
        if (!ReleaseKeySafely(vkey)) {
            LOG_WARN("Knob key repair: failed to release key 0x%02X (%lu)", vkey, GetLastError());
        }
    }
}

}  // namespace VirtualOverlay::Knob
