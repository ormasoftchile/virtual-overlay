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

// Physically validated Windows defaults:
//   CCW -> Ctrl+Win+Left (previous virtual desktop)
//   Push -> Win+Shift+S (Snipping Tool)
//   CW  -> Ctrl+Win+Right (next virtual desktop)
KnobBindingSet DefaultWindowsBindings();

// Factory-style multimedia bindings used by "Restore default bindings":
//   CCW -> Volume down, Push -> Mute, CW -> Volume up.
// IMPORTANT: these payload prefixes come from reference documentation and
// have NOT been physically validated on our hardware. See docs/lctech-knob.md.
KnobBindingSet FactoryMediaBindings();

// --- Shortcut string parsing (config <-> HID usage) -------------------------

// Parses strings like "Ctrl+Win+Left" or "Win+Shift+S" into a modifier mask
// and a HID keyboard usage. Returns false when the string cannot be parsed.
bool ParseShortcut(const std::wstring& text, uint8_t& modifiers, uint8_t& keyUsage);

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
