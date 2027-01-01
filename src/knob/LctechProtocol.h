#pragma once

// LCTECH / LCKEY programmable rotary knob protocol encoder.
//
// The protocol below was experimentally validated against physical hardware
// (USB VID 0x1189 / PID 0x8890, product string "LCKEY") using WebHID.
// See docs/lctech-knob.md for the full protocol notes.
//
// This header is deliberately free of Win32 dependencies so the encoder can
// be unit-tested deterministically and independently of any transport.

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace VirtualOverlay::Knob {

// --- Device identity (validated hardware) -----------------------------------

constexpr uint16_t kLctechVendorId = 0x1189;
constexpr uint16_t kLctechProductId = 0x8890;
constexpr uint16_t kLctechUsagePage = 0xFF00;  // vendor-defined configuration interface
constexpr uint16_t kLctechUsage = 0x0001;
constexpr uint16_t kLctechOutputPayloadLength = 64;    // WebHID payload (report ID excluded)
constexpr uint16_t kLctechOutputReportNative = 65;     // native buffer: [report ID][64-byte payload]

// --- Protocol constants -----------------------------------------------------

enum BindingType : uint8_t {
    kBindingKeyboard = 0x01,
    kBindingMultimedia = 0x02,
    kBindingMouse = 0x03,
};

enum ActionSlot : uint8_t {
    kSlotCounterClockwise = 101,
    kSlotPush = 102,
    kSlotClockwise = 103,
};

// Function-key usages (HID Usage Tables, Keyboard/Keypad page). F13..F15 do
// nothing in Windows, which is why the knob is programmed with them.
constexpr uint8_t kKeyUsageF13 = 0x68;
constexpr uint8_t kKeyUsageF14 = 0x69;
constexpr uint8_t kKeyUsageF15 = 0x6A;

enum KeyboardModifier : uint8_t {
    kModCtrl = 0x01,
    kModShift = 0x02,
    kModAlt = 0x04,
    kModWin = 0x08,
};

// One binding as encoded into an output report payload.
// Payload layout (zero-based offsets):
//   0 type | 1 layer (always 1) | 2 slot | 3 reserved | 4 modifiers |
//   5 high byte (keyboard: reserved, 0) | 6 key usage | 7-63 zero
struct KnobBinding {
    uint8_t type = kBindingKeyboard;
    uint8_t slot = kSlotPush;
    uint8_t modifiers = 0;
    uint8_t high = 0;
    uint8_t key = 0;
};

using KnobPayload = std::array<uint8_t, kLctechOutputPayloadLength>;

// Deterministic 64-byte payload encoder. Every byte not written by the
// binding layout is zero.
KnobPayload EncodePayload(const KnobBinding& binding);

// Native (WriteFile-style) output report: leading report ID 0x00 followed by
// the 64-byte payload, zero-padded to the HID capability-reported buffer
// length. capabilityLength must be >= 65 (devices reporting a smaller output
// report are rejected as incompatible before this is called); smaller values
// are clamped to 65 so the payload is never truncated.
std::vector<uint8_t> EncodeOutputReport(const KnobBinding& binding, size_t capabilityLength);

// --- Binding sets ------------------------------------------------------------

struct KnobBindingSet {
    KnobBinding counterClockwise;
    KnobBinding push;
    KnobBinding clockwise;
};

// Physically validated Windows defaults (2026-12-31):
//   CCW -> Ctrl+Win+Left (previous virtual desktop)
//   Push -> Win+Shift+S (Snipping Tool)
//   CW  -> Ctrl+Win+Right (next virtual desktop)
//
// These are the shortcuts the *application* performs. They are no longer
// written to the knob itself - see KnobKeyBindings() below.
KnobBindingSet DefaultWindowsBindings();

// Bindings written to the knob: unused function keys with no modifiers.
//
// The knob's firmware does not reliably release modifier keys. Measured on
// hardware on 2027-01-01: after a press of the Win+Shift+S binding it kept
// re-sending the Win and Shift key-down reports every 31 ms and never sent a
// key-up, so Windows kept the modifiers held and auto-repeated the shortcut
// indefinitely. Releasing those keys from the host is not safe either, because
// releasing the Windows key completes a Win tap, which opens the Start menu.
//
// The knob is therefore never programmed with Win/Ctrl/Shift. It emits F13/F14/
// F15, which do nothing in Windows, and the application performs the configured
// shortcut when it sees one of them.
KnobBindingSet KnobKeyBindings();

// Factory-style multimedia bindings used by "Restore default bindings":
//   CCW -> Volume down, Push -> Mute, CW -> Volume up.
// Physically validated on our hardware on 2026-12-31 (all three actions).
// See docs/lctech-knob.md.
KnobBindingSet FactoryMediaBindings();

// --- Shortcut string parsing (config <-> HID usage) -------------------------

// Parses strings like "Ctrl+Win+Left" or "Win+Shift+S" into a modifier mask
// and a HID keyboard usage. Returns false when the string cannot be parsed.
bool ParseShortcut(const std::wstring& text, uint8_t& modifiers, uint8_t& keyUsage);

// Parses the same strings into the Windows virtual keys to press, in press
// order (modifiers first, the key last). Used to perform the shortcut from the
// application, which sends it as a clean press+release. Returns false when the
// string cannot be parsed.
bool ParseShortcutToVirtualKeys(const std::wstring& text, std::vector<uint16_t>& keys);

// --- Device validation ------------------------------------------------------

enum class DeviceCompatibility {
    Compatible,
    WrongVendorProduct,   // VID/PID is not the LCTECH knob (shared by other products)
    WrongProductString,   // VID/PID match but product string is not "LCKEY"
    WrongInterface,       // not the vendor-defined configuration interface
    CapabilityTooSmall,   // output report cannot hold report ID + 64-byte payload
};

// Validates everything the specification requires before any command is sent:
// VID, PID, product string, HID usage page/usage and output report capability.
// VID/PID alone is never sufficient.
DeviceCompatibility CheckDevice(uint16_t vendorId, uint16_t productId,
                                const std::wstring& product, uint16_t usagePage,
                                uint16_t usage, uint32_t outputReportLength);

DeviceCompatibility CheckDevice(uint16_t vendorId, uint16_t productId,
                                const std::wstring& product, uint16_t usagePage,
                                uint16_t usage, size_t outputReportLength);

const wchar_t* CompatibilityReason(DeviceCompatibility compat);

}  // namespace VirtualOverlay::Knob
