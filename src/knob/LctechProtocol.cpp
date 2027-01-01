#include "LctechProtocol.h"

#include <algorithm>
#include <cwctype>

namespace VirtualOverlay::Knob {

KnobPayload EncodePayload(const KnobBinding& binding) {
    KnobPayload payload{};  // value-initialised to all zeros
    payload[0] = binding.type;
    payload[1] = 1;  // layer, fixed to 1 per validated protocol
    payload[2] = binding.slot;
    payload[3] = 0;  // reserved
    payload[4] = binding.modifiers;
    payload[5] = binding.high;
    payload[6] = binding.key;
    // Bytes 7..63 stay zero.
    return payload;
}

std::vector<uint8_t> EncodeOutputReport(const KnobBinding& binding, size_t capabilityLength) {
    const size_t length = std::max(capabilityLength, static_cast<size_t>(kLctechOutputReportNative));
    std::vector<uint8_t> report(length, 0);  // report ID 0 + payload + zero padding
    const KnobPayload payload = EncodePayload(binding);
    report[0] = 0x00;  // report ID
    std::copy(payload.begin(), payload.end(), report.begin() + 1);
    return report;
}

KnobBindingSet DefaultWindowsBindings() {
    KnobBindingSet set;
    // Ctrl + Win + Left  -> previous virtual desktop (physically validated)
    set.counterClockwise = KnobBinding{kBindingKeyboard, kSlotCounterClockwise,
                                       static_cast<uint8_t>(kModCtrl | kModWin), 0, 0x50};
    // Win + Shift + S -> Snipping Tool (physically validated)
    set.push = KnobBinding{kBindingKeyboard, kSlotPush,
                           static_cast<uint8_t>(kModShift | kModWin), 0, 0x16};
    // Ctrl + Win + Right -> next virtual desktop (physically validated)
    set.clockwise = KnobBinding{kBindingKeyboard, kSlotClockwise,
                                static_cast<uint8_t>(kModCtrl | kModWin), 0, 0x4F};
    return set;
}

KnobBindingSet KnobKeyBindings() {
    KnobBindingSet set;
    // Unused function keys, no modifiers: a stuck key here cannot open a menu,
    // type a character or auto-repeat anything into Windows.
    set.counterClockwise = KnobBinding{kBindingKeyboard, kSlotCounterClockwise, 0, 0, kKeyUsageF14};
    set.push = KnobBinding{kBindingKeyboard, kSlotPush, 0, 0, kKeyUsageF13};
    set.clockwise = KnobBinding{kBindingKeyboard, kSlotClockwise, 0, 0, kKeyUsageF15};
    return set;
}

KnobBindingSet FactoryMediaBindings() {
    KnobBindingSet set;
    // Volume down: 02 01 65 00 00 01 00 ... (NOT physically validated)
    set.counterClockwise = KnobBinding{kBindingMultimedia, kSlotCounterClockwise, 0x00, 0x01, 0x00};
    // Mute:        02 01 66 00 10 00 00 ... (NOT physically validated)
    set.push = KnobBinding{kBindingMultimedia, kSlotPush, 0x10, 0x00, 0x00};
    // Volume up:   02 01 67 00 80 00 00 ... (NOT physically validated)
    set.clockwise = KnobBinding{kBindingMultimedia, kSlotClockwise, 0x80, 0x00, 0x00};
    return set;
}

namespace {

bool KeyUsageFromToken(const std::wstring& token, uint8_t& usage) {
    if (token.empty()) return false;

    if (token.size() == 1) {
        const wchar_t c = token[0];
        if (c >= L'A' && c <= L'Z') { usage = static_cast<uint8_t>(0x04 + (c - L'A')); return true; }
        if (c >= L'a' && c <= L'z') { usage = static_cast<uint8_t>(0x04 + (c - L'a')); return true; }
        if (c >= L'1' && c <= L'9') { usage = static_cast<uint8_t>(0x1E + (c - L'1')); return true; }
        if (c == L'0') { usage = 0x27; return true; }
        return false;
    }

    std::wstring key = token;
    std::transform(key.begin(), key.end(), key.begin(), ::towlower);

    if (key.rfind(L"f", 0) == 0 && key.size() >= 2 && key.size() <= 3) {
        int fn = 0;
        for (size_t i = 1; i < key.size(); ++i) {
            if (!iswdigit(key[i])) return false;
            fn = fn * 10 + (key[i] - L'0');
        }
        if (fn >= 1 && fn <= 12) { usage = static_cast<uint8_t>(0x3A + (fn - 1)); return true; }
        return false;
    }

    if (key == L"left") { usage = 0x50; return true; }
    if (key == L"right") { usage = 0x4F; return true; }
    if (key == L"up") { usage = 0x52; return true; }
    if (key == L"down") { usage = 0x51; return true; }
    if (key == L"enter" || key == L"return") { usage = 0x28; return true; }
    if (key == L"escape" || key == L"esc") { usage = 0x29; return true; }
    if (key == L"backspace") { usage = 0x2A; return true; }
    if (key == L"tab") { usage = 0x2B; return true; }
    if (key == L"space") { usage = 0x2C; return true; }
    if (key == L"home") { usage = 0x4A; return true; }
    if (key == L"pageup") { usage = 0x4B; return true; }
    if (key == L"delete" || key == L"del") { usage = 0x4C; return true; }
    if (key == L"end") { usage = 0x4D; return true; }
    if (key == L"pagedown") { usage = 0x4E; return true; }
    if (key == L"insert" || key == L"ins") { usage = 0x49; return true; }
    return false;
}

bool ModifierFromToken(const std::wstring& token, uint8_t& modifier) {
    std::wstring key = token;
    std::transform(key.begin(), key.end(), key.begin(), ::towlower);
    if (key == L"ctrl" || key == L"control") { modifier = kModCtrl; return true; }
    if (key == L"shift") { modifier = kModShift; return true; }
    if (key == L"alt") { modifier = kModAlt; return true; }
    if (key == L"win" || key == L"windows" || key == L"cmd" || key == L"command" || key == L"meta") {
        modifier = kModWin;
        return true;
    }
    return false;
}

std::wstring Trim(std::wstring text) {
    while (!text.empty() && iswspace(text.front())) text.erase(0, 1);
    while (!text.empty() && iswspace(text.back())) text.pop_back();
    return text;
}

}  // namespace

bool ParseShortcut(const std::wstring& text, uint8_t& modifiers, uint8_t& keyUsage) {
    modifiers = 0;
    keyUsage = 0;
    if (text.empty()) return false;

    bool haveKey = false;
    std::wstring remaining = text;
    while (!remaining.empty()) {
        size_t pos = remaining.find(L'+');
        std::wstring token;
        if (pos != std::wstring::npos) {
            token = Trim(remaining.substr(0, pos));
            remaining = remaining.substr(pos + 1);
        } else {
            token = Trim(remaining);
            remaining.clear();
        }
        if (token.empty()) continue;

        uint8_t mod = 0;
        if (ModifierFromToken(token, mod)) {
            if (modifiers & mod) return false;  // duplicate modifier
            modifiers = static_cast<uint8_t>(modifiers | mod);
            continue;
        }
        if (haveKey) return false;  // more than one non-modifier key
        if (!KeyUsageFromToken(token, keyUsage)) return false;
        haveKey = true;
    }
    return haveKey;
}

namespace {

// Maps a HID keyboard usage (Keyboard/Keypad page) to a Windows virtual key.
// Covers the keys ParseShortcut accepts.
bool VirtualKeyFromHidUsage(uint8_t usage, uint16_t& vkey) {
    if (usage >= 0x04 && usage <= 0x1D) {          // A..Z
        vkey = static_cast<uint16_t>(0x41 + (usage - 0x04));
        return true;
    }
    if (usage >= 0x1E && usage <= 0x26) {          // 1..9
        vkey = static_cast<uint16_t>(0x31 + (usage - 0x1E));
        return true;
    }
    if (usage == 0x27) { vkey = 0x30; return true; }  // 0
    if (usage >= 0x3A && usage <= 0x45) {          // F1..F12
        vkey = static_cast<uint16_t>(0x70 + (usage - 0x3A));
        return true;
    }

    switch (usage) {
        case 0x28: vkey = 0x0D; return true;  // Enter
        case 0x29: vkey = 0x1B; return true;  // Escape
        case 0x2A: vkey = 0x08; return true;  // Backspace
        case 0x2B: vkey = 0x09; return true;  // Tab
        case 0x2C: vkey = 0x20; return true;  // Space
        case 0x49: vkey = 0x2D; return true;  // Insert
        case 0x4A: vkey = 0x24; return true;  // Home
        case 0x4B: vkey = 0x21; return true;  // PageUp
        case 0x4C: vkey = 0x2E; return true;  // Delete
        case 0x4D: vkey = 0x23; return true;  // End
        case 0x4E: vkey = 0x22; return true;  // PageDown
        case 0x4F: vkey = 0x27; return true;  // Right
        case 0x50: vkey = 0x25; return true;  // Left
        case 0x51: vkey = 0x28; return true;  // Down
        case 0x52: vkey = 0x26; return true;  // Up
        default: break;
    }
    return false;
}

}  // namespace

bool ParseShortcutToVirtualKeys(const std::wstring& text, std::vector<uint16_t>& keys) {
    keys.clear();

    uint8_t modifiers = 0;
    uint8_t keyUsage = 0;
    if (!ParseShortcut(text, modifiers, keyUsage)) return false;

    // Press order matters: modifiers first, then the key.
    if (modifiers & kModCtrl) keys.push_back(0x11);   // VK_CONTROL
    if (modifiers & kModShift) keys.push_back(0x10);  // VK_SHIFT
    if (modifiers & kModAlt) keys.push_back(0x12);    // VK_MENU
    if (modifiers & kModWin) keys.push_back(0x5B);    // VK_LWIN

    uint16_t keyVKey = 0;
    if (!VirtualKeyFromHidUsage(keyUsage, keyVKey)) {
        keys.clear();
        return false;
    }
    keys.push_back(keyVKey);
    return true;
}

DeviceCompatibility CheckDevice(uint16_t vendorId, uint16_t productId,
                                const std::wstring& product, uint16_t usagePage,
                                uint16_t usage, uint32_t outputReportLength) {
    if (vendorId != kLctechVendorId || productId != kLctechProductId) {
        return DeviceCompatibility::WrongVendorProduct;
    }
    // The VID/PID pair is shared by multiple incompatible products: the
    // product string and interface must match as well.
    std::wstring lowered = product;
    std::transform(lowered.begin(), lowered.end(), lowered.begin(), ::towlower);
    if (lowered.find(L"lckey") == std::wstring::npos) {
        return DeviceCompatibility::WrongProductString;
    }
    if (usagePage != kLctechUsagePage || usage != kLctechUsage) {
        return DeviceCompatibility::WrongInterface;
    }
    if (outputReportLength < kLctechOutputReportNative) {
        return DeviceCompatibility::CapabilityTooSmall;
    }
    return DeviceCompatibility::Compatible;
}

DeviceCompatibility CheckDevice(uint16_t vendorId, uint16_t productId,
                                const std::wstring& product, uint16_t usagePage,
                                uint16_t usage, size_t outputReportLength) {
    if (outputReportLength > 0xFFFFFFFFu) return DeviceCompatibility::CapabilityTooSmall;
    return CheckDevice(vendorId, productId, product, usagePage, usage,
                       static_cast<uint32_t>(outputReportLength));
}

const wchar_t* CompatibilityReason(DeviceCompatibility compat) {
    switch (compat) {
        case DeviceCompatibility::Compatible: return L"compatible";
        case DeviceCompatibility::WrongVendorProduct: return L"VID/PID is not the LCTECH knob";
        case DeviceCompatibility::WrongProductString: return L"product string is not LCKEY";
        case DeviceCompatibility::WrongInterface: return L"not the vendor configuration interface";
        case DeviceCompatibility::CapabilityTooSmall: return L"output report too small";
    }
    return L"unknown";
}

}  // namespace VirtualOverlay::Knob
