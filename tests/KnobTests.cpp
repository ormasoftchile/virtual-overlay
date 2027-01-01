// Deterministic unit & integration tests for the LCTECH rotary knob.
// Covers:
// 1. Protocol encoder (EncodePayload / EncodeOutputReport): byte layout, report
//    ID handling, capability clamping, validated default & reference bindings.
// 2. Shortcut parsing (ParseShortcut) and device validation (CheckDevice).
// 3. KnobProvisioner lifecycle against a fake HID transport: startup scan,
//    arrival/removal, enable/disable, bounded retries (open and write),
//    partial failures across devices, handle disposal, cancellation,
//    rapid KVM switching, system resume, WM_DEVICECHANGE parsing,
//    reapply/restore, stop/restart and status notifications.
// 4. Knob settings persistence (Config round-trip, opt-in defaults).
//
// No test touches real hardware: every provisioning path goes through the
// injected FakeHidTransport.

#include <windows.h>
#include <dbt.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <fstream>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../src/config/Config.h"
#include "../src/knob/KnobHidTransport.h"
#include "../src/knob/KnobProvisioner.h"
#include "../src/knob/KnobStuckKeyRepair.h"
#include "../src/knob/LctechProtocol.h"
#include "KnobTests.h"

namespace fs = std::filesystem;
using namespace VirtualOverlay;
using namespace VirtualOverlay::Knob;

// Shared pass/fail tallies. g_passed is defined in the runner
// (PresenterTests.cpp); knob passes are counted into it directly.
extern int g_passed;

// Knob-suite tally. Failures are counted here (not in the runner's g_failed):
// the runner does `g_failed += RunKnobTests()`, so returning this delta is what
// keeps the total correct. Passes go straight into the shared g_passed.
static int g_knobFailed = 0;

#define EXPECT_TRUE(cond, msg)                                                        \
    do {                                                                              \
        if (!(cond)) {                                                                \
            std::printf("  [FAIL] %s:%d: %s\n", __FILE__, __LINE__, (msg));           \
            g_knobFailed++;                                                           \
            return;                                                                   \
        }                                                                             \
    } while (0)

#define EXPECT_EQ(actual, expected, msg)                                              \
    do {                                                                              \
        auto _a = (actual);                                                           \
        auto _e = (expected);                                                         \
        if (!(_a == _e)) {                                                            \
            std::printf("  [FAIL] %s:%d: %s\n", __FILE__, __LINE__, (msg));           \
            g_knobFailed++;                                                           \
            return;                                                                   \
        }                                                                             \
    } while (0)

static void RunKnobTest(const char* name, void (*fn)()) {
    const int beforeFail = g_knobFailed;
    fn();
    if (g_knobFailed == beforeFail) {
        g_passed++;
        std::printf("  [PASS] %s\n", name);
    }
}

namespace {

// Generous polling budget: provisioning runs on a worker thread, tests only
// ever wait for observable state.
constexpr int kTimeoutMs = 5000;

constexpr const wchar_t* kKnobPath =
    LR"(\\?\hid#vid_1189&pid_8890&mi_01#8&1a2b3c4d&0&0000#{4d1e55b2-f16f-11cf-9926-00805f7aa55})";
constexpr const wchar_t* kSecondKnobPath =
    LR"(\\?\hid#vid_1189&pid_8890&mi_02#8&1a2b3c4d&0&0001#{4d1e55b2-f16f-11cf-9926-00805f7aa55})";

// ---------------------------------------------------------------------------
// Fake HID transport (thread-safe: enumerated and written from the worker)
// ---------------------------------------------------------------------------

class FakeHidTransport;

class FakeConnection : public IHidConnection {
public:
    FakeConnection(FakeHidTransport& owner, std::wstring path)
        : m_owner(owner), m_path(std::move(path)) {}
    ~FakeConnection() override;

    bool WriteReport(const uint8_t* data, size_t length) override;

private:
    FakeHidTransport& m_owner;
    std::wstring m_path;
};

class FakeHidTransport : public IHidTransport {
public:
    std::vector<HidDeviceDescriptor> Enumerate() override {
        std::lock_guard<std::mutex> lock(m_mutex);
        ++m_enumerateCount;
        return m_devices;
    }

    std::unique_ptr<IHidConnection> Open(const HidDeviceDescriptor& descriptor) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        ++m_openCount;
        if (m_openAlwaysFails) return nullptr;
        if (m_openFailures > 0) {
            --m_openFailures;
            return nullptr;
        }
        ++m_liveConnections;
        return std::make_unique<FakeConnection>(*this, descriptor.devicePath);
    }

    void GetInterfaceGuid(GUID& guid) const override {
        // GUID of the HID device interface class, as returned by
        // HidD_GetHidGuid(): {4d1e55b2-f16f-11cf-88cb-001111000030}.
        guid = GUID{0x4d1e55b2, 0xf16f, 0x11cf, {0x88, 0xcb, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30}};
    }

    // --- test controls -----------------------------------------------------
    void SetDevices(std::vector<HidDeviceDescriptor> devices) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_devices = std::move(devices);
    }
    void SetOpenFailures(int count) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_openFailures = count;
    }
    void SetOpenAlwaysFails(bool fail) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_openAlwaysFails = fail;
    }
    // Per-device write failures: used for transient retries and for the
    // partial-failure case where one of two knobs cannot be written.
    void SetWriteFailures(const std::wstring& path, int count) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_writeFailures[path] = count;
    }
    void SetWriteAlwaysFails(const std::wstring& path, bool fail) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_writeAlwaysFails[path] = fail;
    }

    // --- observable state --------------------------------------------------
    int OpenCount() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_openCount;
    }
    int EnumerateCount() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_enumerateCount;
    }
    // Connections still open right now: must be 0 outside an attempt, which is
    // how "the handle is released as soon as an attempt finishes" is asserted.
    int LiveConnections() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_liveConnections;
    }
    size_t WriteCount() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_writes.size();
    }
    std::vector<std::vector<uint8_t>> Writes() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_writes;
    }

    // Called from FakeConnection's destructor (worker thread).
    void OnConnectionClosed() {
        std::lock_guard<std::mutex> lock(m_mutex);
        --m_liveConnections;
    }

private:
    friend class FakeConnection;

    bool RecordWrite(const std::wstring& path, const uint8_t* data, size_t length) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_writeAlwaysFails.count(path) && m_writeAlwaysFails.at(path)) return false;
        auto pending = m_writeFailures.find(path);
        if (pending != m_writeFailures.end() && pending->second > 0) {
            --pending->second;
            return false;
        }
        m_writes.emplace_back(data, data + length);
        return true;
    }

    mutable std::mutex m_mutex;
    std::vector<HidDeviceDescriptor> m_devices;
    std::vector<std::vector<uint8_t>> m_writes;
    std::map<std::wstring, int> m_writeFailures;
    std::map<std::wstring, bool> m_writeAlwaysFails;
    int m_openCount = 0;
    int m_enumerateCount = 0;
    int m_openFailures = 0;
    int m_liveConnections = 0;
    bool m_openAlwaysFails = false;
};

FakeConnection::~FakeConnection() { m_owner.OnConnectionClosed(); }

bool FakeConnection::WriteReport(const uint8_t* data, size_t length) {
    return m_owner.RecordWrite(m_path, data, length);
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

// Short retry delays so failure paths finish in milliseconds.
KnobProvisioner::RetryDelays FastDelays() {
    KnobProvisioner::RetryDelays delays;
    delays.ms = {1, 1, 1, 1};
    return delays;
}

HidDeviceDescriptor MakeKnobDescriptor(const std::wstring& path = kKnobPath) {
    HidDeviceDescriptor descriptor;
    descriptor.devicePath = path;
    descriptor.vendorId = kLctechVendorId;
    descriptor.productId = kLctechProductId;
    descriptor.usagePage = kLctechUsagePage;
    descriptor.usage = kLctechUsage;
    descriptor.outputReportLength = kLctechOutputReportNative;
    descriptor.product = L"LCKEY";
    return descriptor;
}

// A HID interface of the same physical device that is NOT the configuration
// interface (mouse consumer interface): same VID/PID/product, wrong usage.
HidDeviceDescriptor MakeCompositeSibling(const std::wstring& path) {
    HidDeviceDescriptor descriptor = MakeKnobDescriptor(path);
    descriptor.usagePage = 0x0001;
    descriptor.usage = 0x02;
    descriptor.outputReportLength = 8;
    return descriptor;
}

// An unrelated device that shares nothing with the knob.
HidDeviceDescriptor MakeForeignDescriptor(const std::wstring& path) {
    HidDeviceDescriptor descriptor;
    descriptor.devicePath = path;
    descriptor.vendorId = 0x046D;
    descriptor.productId = 0xC52B;
    descriptor.usagePage = 0x0001;
    descriptor.usage = 0x06;
    descriptor.outputReportLength = 8;
    descriptor.product = L"USB Optical Mouse";
    return descriptor;
}

KnobConfig EnabledKnobConfig() {
    KnobConfig config;
    config.enabled = true;
    return config;
}

bool WaitFor(const std::function<bool()>& predicate, int timeoutMs = kTimeoutMs) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;) {
        if (predicate()) return true;
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

bool WaitForStatus(const KnobProvisioner& provisioner,
                   const std::function<bool(const KnobStatus&)>& predicate,
                   int timeoutMs = kTimeoutMs) {
    return WaitFor([&] { return predicate(provisioner.GetStatus()); }, timeoutMs);
}

// Asserts that a condition holds now AND keeps holding for `durationMs`:
// used to prove that nothing further happens (no extra writes, no extra
// retries) instead of checking a value that is already true.
bool StableFor(const std::function<bool()>& predicate, int durationMs) {
    if (!WaitFor(predicate, kTimeoutMs)) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(durationMs));
    return predicate();
}

// An output report is exactly the report ID plus the encoded payload.
bool ReportMatches(const std::vector<uint8_t>& report, const KnobBinding& binding) {
    const KnobPayload payload = EncodePayload(binding);
    if (report.size() != kLctechOutputReportNative) return false;
    if (report[0] != 0x00) return false;
    return std::equal(payload.begin(), payload.end(), report.begin() + 1);
}

bool ReportsMatch(const std::vector<std::vector<uint8_t>>& writes, size_t offset,
                  const KnobBindingSet& bindings) {
    if (writes.size() < offset + 3) return false;
    return ReportMatches(writes[offset], bindings.counterClockwise) &&
           ReportMatches(writes[offset + 1], bindings.push) &&
           ReportMatches(writes[offset + 2], bindings.clockwise);
}

// Printed when a report comparison fails so the diff is visible in the log.
void DumpReports(const char* label, const std::vector<std::vector<uint8_t>>& writes) {
    std::printf("    %s: %zu report(s)\n", label, writes.size());
    for (size_t i = 0; i < writes.size(); ++i) {
        std::printf("      [%zu]", i);
        for (uint8_t byte : writes[i]) std::printf(" %02X", byte);
        std::printf("\n");
    }
}

// Builds the buffer exactly as WM_DEVICECHANGE delivers a device-interface
// notification: one contiguous block whose dbch_size covers the path string.
std::vector<uint8_t> MakeDeviceInterfaceMessage(const std::wstring& path) {
    const size_t nameOffset = offsetof(DEV_BROADCAST_DEVICEINTERFACE_W, dbcc_name);
    const size_t nameBytes = (path.size() + 1) * sizeof(wchar_t);
    std::vector<uint8_t> buffer(nameOffset + nameBytes);

    DEV_BROADCAST_DEVICEINTERFACE_W header{};
    header.dbcc_size = static_cast<DWORD>(buffer.size());
    header.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
    header.dbcc_classguid = GUID{};
    std::memcpy(buffer.data(), &header, nameOffset);
    std::memcpy(buffer.data() + nameOffset, path.c_str(), nameBytes);
    return buffer;
}

}  // namespace

// =============================================================================
// 1. Protocol encoder
// =============================================================================

static void TestEncodePayloadLayoutAndZeroFill() {
    const KnobBinding binding{kBindingKeyboard, kSlotCounterClockwise,
                              static_cast<uint8_t>(kModCtrl | kModWin), 0, 0x50};
    const KnobPayload payload = EncodePayload(binding);

    EXPECT_EQ(payload[0], uint8_t(kBindingKeyboard), "payload starts with the binding type");
    EXPECT_EQ(payload[1], uint8_t(1), "layer is fixed to 1 by the validated protocol");
    EXPECT_EQ(payload[2], uint8_t(kSlotCounterClockwise), "payload carries the action slot");
    EXPECT_EQ(payload[3], uint8_t(0), "reserved byte stays zero");
    EXPECT_EQ(payload[4], uint8_t(0x09), "Ctrl|Win modifier mask is encoded");
    EXPECT_EQ(payload[5], uint8_t(0), "keyboard high byte stays zero");
    EXPECT_EQ(payload[6], uint8_t(0x50), "HID usage of the key is encoded");

    bool trailingZero = true;
    for (size_t i = 7; i < payload.size(); ++i) {
        if (payload[i] != 0) trailingZero = false;
    }
    EXPECT_TRUE(trailingZero, "bytes 7..63 stay zero");
}

static void TestEncodeOutputReportReportIdAndClamping() {
    const KnobBinding binding = DefaultWindowsBindings().push;
    const KnobPayload payload = EncodePayload(binding);

    const std::vector<uint8_t> native = EncodeOutputReport(binding, kLctechOutputReportNative);
    EXPECT_EQ(native.size(), size_t(kLctechOutputReportNative), "report matches the capability length");
    EXPECT_EQ(native[0], uint8_t(0), "leading report ID is 0x00");
    EXPECT_TRUE(std::equal(payload.begin(), payload.end(), native.begin() + 1),
                "payload follows the report ID");

    const std::vector<uint8_t> padded = EncodeOutputReport(binding, 128);
    EXPECT_EQ(padded.size(), size_t(128), "report is padded up to a larger capability");
    EXPECT_TRUE(std::all_of(padded.begin() + 1 + kLctechOutputPayloadLength, padded.end(),
                            [](uint8_t byte) { return byte == 0; }),
                "padding after the payload is zero-filled");

    const std::vector<uint8_t> clamped = EncodeOutputReport(binding, 32);
    EXPECT_EQ(clamped.size(), size_t(kLctechOutputReportNative),
              "capability below 65 is clamped instead of truncating the payload");
    EXPECT_EQ(clamped[64], payload[63], "last payload byte survives the clamp");
}

static void TestDefaultWindowsBindingsMatchValidatedShortcuts() {
    const KnobBindingSet set = DefaultWindowsBindings();

    EXPECT_EQ(set.counterClockwise.type, uint8_t(kBindingKeyboard), "CCW is a keyboard binding");
    EXPECT_EQ(set.counterClockwise.slot, uint8_t(kSlotCounterClockwise), "CCW uses slot 101");
    EXPECT_EQ(set.counterClockwise.modifiers, uint8_t(kModCtrl | kModWin), "CCW is Ctrl+Win");
    EXPECT_EQ(set.counterClockwise.key, uint8_t(0x50), "CCW is the Left arrow (previous desktop)");

    EXPECT_EQ(set.push.slot, uint8_t(kSlotPush), "push uses slot 102");
    EXPECT_EQ(set.push.modifiers, uint8_t(kModShift | kModWin), "push is Win+Shift");
    EXPECT_EQ(set.push.key, uint8_t(0x16), "push is S (Snipping Tool)");

    EXPECT_EQ(set.clockwise.slot, uint8_t(kSlotClockwise), "CW uses slot 103");
    EXPECT_EQ(set.clockwise.modifiers, uint8_t(kModCtrl | kModWin), "CW is Ctrl+Win");
    EXPECT_EQ(set.clockwise.key, uint8_t(0x4F), "CW is the Right arrow (next desktop)");
}

static void TestFactoryMediaBindingsMatchReferencePayloads() {
    const KnobBindingSet set = FactoryMediaBindings();
    EXPECT_EQ(set.counterClockwise.type, uint8_t(kBindingMultimedia), "volume down is multimedia");
    EXPECT_EQ(set.push.type, uint8_t(kBindingMultimedia), "mute is multimedia");
    EXPECT_EQ(set.clockwise.type, uint8_t(kBindingMultimedia), "volume up is multimedia");

    // Reference payloads (docs/lctech-knob.md): 02 01 <slot> 00 <flags> ...
    const KnobPayload down = EncodePayload(set.counterClockwise);
    EXPECT_EQ(down[2], uint8_t(kSlotCounterClockwise), "volume down keeps slot 101");
    EXPECT_EQ(down[4], uint8_t(0x00), "volume down flags");
    EXPECT_EQ(down[5], uint8_t(0x01), "volume down direction byte");

    const KnobPayload mute = EncodePayload(set.push);
    EXPECT_EQ(mute[2], uint8_t(kSlotPush), "mute keeps slot 102");
    EXPECT_EQ(mute[4], uint8_t(0x10), "mute flag byte");

    const KnobPayload up = EncodePayload(set.clockwise);
    EXPECT_EQ(up[2], uint8_t(kSlotClockwise), "volume up keeps slot 103");
    EXPECT_EQ(up[4], uint8_t(0x80), "volume up direction byte");
}

static void TestParseShortcutAcceptsValidBindings() {
    uint8_t mods = 0, key = 0;

    EXPECT_TRUE(ParseShortcut(L"Ctrl+Win+Left", mods, key), "virtual desktop chord parses");
    EXPECT_EQ(mods, uint8_t(kModCtrl | kModWin), "Ctrl+Win modifier mask");
    EXPECT_EQ(key, uint8_t(0x50), "Left arrow usage");

    EXPECT_TRUE(ParseShortcut(L"Win+Shift+S", mods, key), "Snipping Tool chord parses");
    EXPECT_EQ(mods, uint8_t(kModShift | kModWin), "Win+Shift modifier mask");
    EXPECT_EQ(key, uint8_t(0x16), "S usage");

    EXPECT_TRUE(ParseShortcut(L"  ctrl + win + right ", mods, key), "case and spacing tolerant");
    EXPECT_EQ(key, uint8_t(0x4F), "Right arrow usage");

    EXPECT_TRUE(ParseShortcut(L"a", mods, key), "bare letter key parses");
    EXPECT_EQ(mods, uint8_t(0), "bare key has no modifiers");
    EXPECT_EQ(key, uint8_t(0x04), "lower-case letter usage");

    EXPECT_TRUE(ParseShortcut(L"F5", mods, key), "function key parses");
    EXPECT_EQ(key, uint8_t(0x3E), "F5 usage");

    EXPECT_TRUE(ParseShortcut(L"Alt+Space", mods, key), "Alt chord parses");
    EXPECT_EQ(mods, uint8_t(kModAlt), "Alt modifier mask");
    EXPECT_EQ(key, uint8_t(0x2C), "Space usage");

    EXPECT_TRUE(ParseShortcut(L"Windows+PageDown", mods, key), "Windows alias and named key parse");
    EXPECT_EQ(mods, uint8_t(kModWin), "Windows alias maps to the Win modifier");
    EXPECT_EQ(key, uint8_t(0x4E), "PageDown usage");
}

static void TestParseShortcutRejectsInvalidBindings() {
    uint8_t mods = 0, key = 0;

    EXPECT_TRUE(!ParseShortcut(L"", mods, key), "empty string is rejected");
    EXPECT_TRUE(!ParseShortcut(L"Ctrl", mods, key), "modifier-only string is rejected");
    EXPECT_TRUE(!ParseShortcut(L"Ctrl+Bogus", mods, key), "unknown key is rejected");
    EXPECT_TRUE(!ParseShortcut(L"A+B", mods, key), "two non-modifier keys are rejected");
    EXPECT_TRUE(!ParseShortcut(L"Ctrl+Ctrl+A", mods, key), "duplicate modifier is rejected");
    EXPECT_TRUE(!ParseShortcut(L"F13", mods, key), "function key beyond F12 is rejected");
    EXPECT_TRUE(!ParseShortcut(L"12", mods, key), "two digit keys are rejected");
    EXPECT_TRUE(!ParseShortcut(L"Ctrl+", mods, key), "trailing separator without a key is rejected");
}

static void TestCheckDeviceValidatesEveryRequirement() {
    EXPECT_TRUE(CheckDevice(kLctechVendorId, kLctechProductId, L"LCKEY", kLctechUsagePage,
                            kLctechUsage, uint32_t(kLctechOutputReportNative)) ==
                    DeviceCompatibility::Compatible,
                "fully valid device is accepted");
    EXPECT_TRUE(CheckDevice(0x1234, kLctechProductId, L"LCKEY", kLctechUsagePage, kLctechUsage,
                            uint32_t(kLctechOutputReportNative)) ==
                    DeviceCompatibility::WrongVendorProduct,
                "foreign vendor ID is rejected");
    EXPECT_TRUE(CheckDevice(kLctechVendorId, 0x1234, L"LCKEY", kLctechUsagePage, kLctechUsage,
                            uint32_t(kLctechOutputReportNative)) ==
                    DeviceCompatibility::WrongVendorProduct,
                "foreign product ID is rejected");
    EXPECT_TRUE(CheckDevice(kLctechVendorId, kLctechProductId, L"Other Device", kLctechUsagePage,
                            kLctechUsage, uint32_t(kLctechOutputReportNative)) ==
                    DeviceCompatibility::WrongProductString,
                "VID/PID shared with another product is rejected");
    EXPECT_TRUE(CheckDevice(kLctechVendorId, kLctechProductId, L"LCKEY Knob", kLctechUsagePage,
                            kLctechUsage, uint32_t(kLctechOutputReportNative)) ==
                    DeviceCompatibility::Compatible,
                "product string containing LCKEY is accepted");
    EXPECT_TRUE(CheckDevice(kLctechVendorId, kLctechProductId, L"LCKEY", 0x0001, kLctechUsage,
                            uint32_t(kLctechOutputReportNative)) ==
                    DeviceCompatibility::WrongInterface,
                "non-vendor usage page is rejected");
    EXPECT_TRUE(CheckDevice(kLctechVendorId, kLctechProductId, L"LCKEY", kLctechUsagePage, 0x0002,
                            uint32_t(kLctechOutputReportNative)) ==
                    DeviceCompatibility::WrongInterface,
                "wrong usage is rejected");
    EXPECT_TRUE(CheckDevice(kLctechVendorId, kLctechProductId, L"LCKEY", kLctechUsagePage,
                            kLctechUsage, uint32_t(64)) ==
                    DeviceCompatibility::CapabilityTooSmall,
                "64-byte output report cannot hold report ID plus payload");
    EXPECT_TRUE(CheckDevice(kLctechVendorId, kLctechProductId, L"LCKEY", kLctechUsagePage,
                            kLctechUsage, uint32_t(65)) ==
                    DeviceCompatibility::Compatible,
                "65-byte output report is accepted");

    // size_t overload used by the transport layer.
    EXPECT_TRUE(CheckDevice(kLctechVendorId, kLctechProductId, L"LCKEY", kLctechUsagePage,
                            kLctechUsage, size_t(65)) == DeviceCompatibility::Compatible,
                "size_t overload accepts a valid capability length");
    EXPECT_TRUE(CheckDevice(kLctechVendorId, kLctechProductId, L"LCKEY", kLctechUsagePage,
                            kLctechUsage, size_t(0x100000000ULL)) ==
                    DeviceCompatibility::CapabilityTooSmall,
                "size_t overload rejects lengths beyond the 32-bit capability range");

    EXPECT_TRUE(std::wstring(CompatibilityReason(DeviceCompatibility::Compatible)) == L"compatible",
                "compatibility reason strings are populated");
    EXPECT_TRUE(std::wstring(CompatibilityReason(DeviceCompatibility::WrongInterface)) ==
                    L"not the vendor configuration interface",
                "incompatibility reason explains the interface mismatch");
}

// =============================================================================
// 2. KnobProvisioner lifecycle (fake transport)
// =============================================================================

static void TestDisabledIntegrationNeverTouchesHardware() {
    auto transport = std::make_unique<FakeHidTransport>();
    FakeHidTransport* fake = transport.get();
    fake->SetDevices({MakeKnobDescriptor()});

    const KnobConfig config;  // enabled == false: explicit opt-in
    KnobProvisioner provisioner(std::move(transport), FastDelays());
    EXPECT_TRUE(provisioner.Start(nullptr, config), "disabled provisioner starts");

    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.detail ==
                           std::wstring(L"Device connected; automatic programming is off");
                }),
                "startup scan reports the connected device without programming it");

    const KnobStatus status = provisioner.GetStatus();
    EXPECT_EQ(status.state, KnobProgramState::Disabled, "integration stays disabled");
    EXPECT_EQ(status.devicePresent, true, "presence is still reported while disabled");
    EXPECT_EQ(fake->OpenCount(), 0, "no handle is opened while disabled");
    EXPECT_EQ(fake->WriteCount(), size_t(0), "no output report is written while disabled");

    // Arrival while disabled: presence only, still no writes.
    fake->SetDevices({});
    provisioner.OnDeviceRemoval(kKnobPath);
    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.devicePresent == false;
                }),
                "removal clears presence while disabled");
    fake->SetDevices({MakeKnobDescriptor()});
    provisioner.OnDeviceArrival(kKnobPath);
    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.devicePresent == true;
                }),
                "arrival while disabled still reports presence");
    EXPECT_TRUE(StableFor([&] { return fake->WriteCount() == 0; }, 150),
                "arrival while disabled writes nothing");
    EXPECT_EQ(provisioner.GetStatus().state, KnobProgramState::Disabled,
              "arrival while disabled keeps the disabled state");

    provisioner.Stop();
}

static void TestStartupScanProvisionsConnectedKnob() {
    auto transport = std::make_unique<FakeHidTransport>();
    FakeHidTransport* fake = transport.get();
    fake->SetDevices({MakeKnobDescriptor()});

    KnobProvisioner provisioner(std::move(transport), FastDelays());
    EXPECT_TRUE(provisioner.Start(nullptr, EnabledKnobConfig()), "enabled provisioner starts");

    EXPECT_TRUE(WaitForStatus(provisioner,
                              [](const KnobStatus& status) {
                                  return status.state == KnobProgramState::Provisioned;
                              }),
                "connected knob is provisioned during the startup scan");

    const KnobStatus status = provisioner.GetStatus();
    EXPECT_EQ(fake->OpenCount(), 1, "the configuration interface is opened exactly once");
    EXPECT_EQ(fake->WriteCount(), size_t(3), "one output report per action slot");
    EXPECT_TRUE(status.detail.find(L"3 USB writes confirmed") != std::wstring::npos,
                "status states that the writes were confirmed");
    EXPECT_EQ(status.provisionCount, 1u, "one programming sequence recorded");
    EXPECT_EQ(status.devicePresent, true, "device presence is tracked");

    const auto writes = fake->Writes();
    EXPECT_TRUE(ReportsMatch(writes, 0, DefaultWindowsBindings()),
                "the validated default bindings were written in slot order");

    provisioner.Stop();
}

static void TestCompositeDeviceOnlyOpensConfigurationInterface() {
    auto transport = std::make_unique<FakeHidTransport>();
    FakeHidTransport* fake = transport.get();
    // Same physical device: a sibling HID interface with the same VID/PID and
    // product string must never be opened, plus an unrelated device.
    fake->SetDevices({MakeCompositeSibling(kKnobPath + std::wstring(L"_mouse")),
                      MakeKnobDescriptor(),
                      MakeForeignDescriptor(L"\\\\?\\hid#vid_046d&pid_c52b#6&111&0&0000")});

    KnobProvisioner provisioner(std::move(transport), FastDelays());
    EXPECT_TRUE(provisioner.Start(nullptr, EnabledKnobConfig()), "provisioner starts");

    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.state == KnobProgramState::Provisioned;
                }),
                "only the configuration interface is provisioned");
    EXPECT_EQ(fake->OpenCount(), 1, "sibling and foreign interfaces are never opened");
    EXPECT_EQ(fake->WriteCount(), size_t(3), "exactly one sequence of writes");

    provisioner.Stop();
}

static void TestUnrelatedDeviceIsNotTreatedAsTheKnob() {
    auto transport = std::make_unique<FakeHidTransport>();
    FakeHidTransport* fake = transport.get();
    fake->SetDevices({MakeForeignDescriptor(L"\\\\?\\hid#vid_046d&pid_c52b#6&111&0&0000")});

    KnobProvisioner provisioner(std::move(transport), FastDelays());
    EXPECT_TRUE(provisioner.Start(nullptr, EnabledKnobConfig()), "provisioner starts");

    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.state == KnobProgramState::Searching &&
                           status.detail == std::wstring(L"Device not found");
                }),
                "no compatible knob means the provisioner keeps searching");
    EXPECT_EQ(fake->OpenCount(), 0, "an unrelated HID device is never opened");
    EXPECT_EQ(fake->WriteCount(), size_t(0), "an unrelated HID device is never written to");

    provisioner.Stop();
}

static void TestConfiguredShortcutsAreWrittenToTheKnob() {
    auto transport = std::make_unique<FakeHidTransport>();
    FakeHidTransport* fake = transport.get();
    fake->SetDevices({MakeKnobDescriptor()});

    KnobConfig config = EnabledKnobConfig();
    config.counterClockwise = L"Ctrl+Shift+P";
    config.push = L"Alt+F4";
    config.clockwise = L"Win+Down";

    KnobProvisioner provisioner(std::move(transport), FastDelays());
    EXPECT_TRUE(provisioner.Start(nullptr, config), "provisioner starts with edited shortcuts");

    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.state == KnobProgramState::Provisioned;
                }),
                "knob is provisioned with the edited shortcuts");

    // HID usages: A=0x04 so P=0x13, F4=0x3A+3=0x3D, Down=0x51.
    KnobBindingSet expected;
    expected.counterClockwise = KnobBinding{kBindingKeyboard, kSlotCounterClockwise,
                                            static_cast<uint8_t>(kModCtrl | kModShift), 0, 0x13};
    expected.push = KnobBinding{kBindingKeyboard, kSlotPush,
                                static_cast<uint8_t>(kModAlt), 0, 0x3D};
    expected.clockwise = KnobBinding{kBindingKeyboard, kSlotClockwise,
                                     static_cast<uint8_t>(kModWin), 0, 0x51};

    const auto writes = fake->Writes();
    if (!ReportsMatch(writes, 0, expected)) DumpReports("configured writes", writes);
    EXPECT_TRUE(ReportsMatch(writes, 0, expected),
                "each report carries the configured chord, not the defaults");

    provisioner.Stop();
}

static void TestUnparseableShortcutFallsBackToDefault() {
    auto transport = std::make_unique<FakeHidTransport>();
    FakeHidTransport* fake = transport.get();
    fake->SetDevices({MakeKnobDescriptor()});

    KnobConfig config = EnabledKnobConfig();
    config.counterClockwise = L"Ctrl+NotAKey";  // invalid: keep the default binding

    KnobProvisioner provisioner(std::move(transport), FastDelays());
    EXPECT_TRUE(provisioner.Start(nullptr, config), "provisioner starts with an invalid chord");

    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.state == KnobProgramState::Provisioned;
                }),
                "an unparseable chord does not block provisioning");

    const auto writes = fake->Writes();
    EXPECT_EQ(fake->WriteCount(), size_t(3), "one sequence was written");
    EXPECT_TRUE(ReportMatches(writes[0], DefaultWindowsBindings().counterClockwise),
                "invalid chord falls back to the validated default");
    EXPECT_TRUE(ReportMatches(writes[1], DefaultWindowsBindings().push),
                "untouched chords keep their configured values");

    provisioner.Stop();
}

static void TestTransientOpenFailuresAreRetriedThenSucceed() {
    auto transport = std::make_unique<FakeHidTransport>();
    FakeHidTransport* fake = transport.get();
    fake->SetDevices({MakeKnobDescriptor()});
    fake->SetOpenFailures(2);  // device not ready twice, ready on the third try

    KnobProvisioner provisioner(std::move(transport), FastDelays());
    EXPECT_TRUE(provisioner.Start(nullptr, EnabledKnobConfig()), "provisioner starts");

    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.state == KnobProgramState::Provisioned;
                }),
                "provisioning succeeds after transient open failures");
    EXPECT_EQ(fake->OpenCount(), 3, "the bounded retry schedule was honoured");
    EXPECT_EQ(fake->WriteCount(), size_t(3), "writes happen only after a successful open");

    provisioner.Stop();
}

static void TestPersistentOpenFailureExhaustsRetriesAndFails() {
    auto transport = std::make_unique<FakeHidTransport>();
    FakeHidTransport* fake = transport.get();
    fake->SetDevices({MakeKnobDescriptor()});
    fake->SetOpenAlwaysFails(true);

    KnobProvisioner provisioner(std::move(transport), FastDelays());
    EXPECT_TRUE(provisioner.Start(nullptr, EnabledKnobConfig()), "provisioner starts");

    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.state == KnobProgramState::Failed;
                }),
                "retry exhaustion is reported as a failure");
    const KnobStatus status = provisioner.GetStatus();
    EXPECT_TRUE(status.detail.find(L"Could not open configuration interface") !=
                    std::wstring::npos,
                "failure detail names the failing step");
    EXPECT_EQ(fake->OpenCount(), 5, "one attempt plus the four bounded retries");
    EXPECT_EQ(fake->WriteCount(), size_t(0), "nothing is written without an open handle");

    const int opensAfterFailure = fake->OpenCount();
    EXPECT_TRUE(StableFor([&] { return fake->OpenCount() == opensAfterFailure; }, 300),
                "no further attempts happen after the failure");

    provisioner.Stop();
}

static void TestRemovalDuringRetryCancelsProvisioning() {
    auto transport = std::make_unique<FakeHidTransport>();
    FakeHidTransport* fake = transport.get();
    fake->SetDevices({MakeKnobDescriptor()});
    fake->SetOpenAlwaysFails(true);

    KnobProvisioner::RetryDelays delays;
    delays.ms = {200, 200, 200, 200};  // long enough to remove mid-retry
    KnobProvisioner provisioner(std::move(transport), delays);
    EXPECT_TRUE(provisioner.Start(nullptr, EnabledKnobConfig()), "provisioner starts");

    EXPECT_TRUE(WaitFor([&] { return fake->OpenCount() >= 1; }), "first attempt is made");
    provisioner.OnDeviceRemoval(kKnobPath);

    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.state == KnobProgramState::Searching &&
                           status.detail == std::wstring(L"Device removed");
                }),
                "removal aborts the in-flight attempt and reports the device as gone");
    EXPECT_EQ(provisioner.GetStatus().devicePresent, false, "presence is cleared on removal");

    const int opensAtRemoval = fake->OpenCount();
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    EXPECT_EQ(fake->OpenCount(), opensAtRemoval,
              "no retry is attempted after the device disappeared");

    provisioner.Stop();
}

static void TestArrivalProvisionsNewDeviceAndIgnoresDuplicates() {
    auto transport = std::make_unique<FakeHidTransport>();
    FakeHidTransport* fake = transport.get();
    fake->SetDevices({});  // nothing connected at startup

    KnobProvisioner provisioner(std::move(transport), FastDelays());
    EXPECT_TRUE(provisioner.Start(nullptr, EnabledKnobConfig()), "provisioner starts");

    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.detail == std::wstring(L"Device not found");
                }),
                "startup scan finds nothing");

    fake->SetDevices({MakeKnobDescriptor()});
    provisioner.OnDeviceArrival(kKnobPath);
    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.state == KnobProgramState::Provisioned;
                }),
                "the arriving knob is provisioned");
    EXPECT_EQ(fake->OpenCount(), 1, "the arriving interface is opened once");
    EXPECT_EQ(fake->WriteCount(), size_t(3), "one sequence is written for the arrival");

    // Composite devices repeat arrival notifications for the same interface.
    provisioner.OnDeviceArrival(kKnobPath);
    EXPECT_TRUE(StableFor([&] { return fake->OpenCount() == 1; }, 250),
                "duplicate arrival notifications are dropped");

    provisioner.Stop();
}

static void TestRemovalAfterProvisioningReturnsToSearching() {
    auto transport = std::make_unique<FakeHidTransport>();
    FakeHidTransport* fake = transport.get();
    fake->SetDevices({MakeKnobDescriptor()});

    KnobProvisioner provisioner(std::move(transport), FastDelays());
    EXPECT_TRUE(provisioner.Start(nullptr, EnabledKnobConfig()), "provisioner starts");
    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.state == KnobProgramState::Provisioned;
                }),
                "knob is provisioned");

    provisioner.OnDeviceRemoval(kKnobPath);
    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.state == KnobProgramState::Searching &&
                           status.detail == std::wstring(L"Device removed");
                }),
                "removal returns the provisioner to the searching state");

    provisioner.Stop();
}

static void TestMultipleKnobsAreAllProvisioned() {
    auto transport = std::make_unique<FakeHidTransport>();
    FakeHidTransport* fake = transport.get();
    fake->SetDevices({MakeKnobDescriptor(), MakeKnobDescriptor(kSecondKnobPath)});

    KnobProvisioner provisioner(std::move(transport), FastDelays());
    EXPECT_TRUE(provisioner.Start(nullptr, EnabledKnobConfig()), "provisioner starts");

    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.state == KnobProgramState::Provisioned;
                }),
                "both knobs are provisioned in one scan");
    EXPECT_EQ(fake->OpenCount(), 2, "each compatible interface is opened once");
    EXPECT_EQ(fake->WriteCount(), size_t(6), "three writes per device");

    provisioner.Stop();
}

static void TestApplyConfigReprovisionsOnlyWhenItChanged() {
    auto transport = std::make_unique<FakeHidTransport>();
    FakeHidTransport* fake = transport.get();
    fake->SetDevices({MakeKnobDescriptor()});

    KnobConfig config = EnabledKnobConfig();
    KnobProvisioner provisioner(std::move(transport), FastDelays());
    EXPECT_TRUE(provisioner.Start(nullptr, config), "provisioner starts");
    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.state == KnobProgramState::Provisioned;
                }),
                "initial provisioning completes");
    EXPECT_EQ(fake->WriteCount(), size_t(3), "one sequence for the initial provisioning");

    const uint64_t revisionBefore = provisioner.GetStatus().revision;
    provisioner.ApplyConfig(config);  // unchanged: must be a no-op
    EXPECT_TRUE(StableFor([&] { return fake->WriteCount() == 3; }, 250),
                "an unchanged configuration triggers no extra writes");
    EXPECT_EQ(provisioner.GetStatus().revision, revisionBefore,
              "an unchanged configuration publishes no new status");

    KnobConfig changed = config;
    changed.push = L"Alt+Tab";
    provisioner.ApplyConfig(changed);
    EXPECT_TRUE(WaitFor([&] { return fake->WriteCount() == 6; }),
                "an edited configuration is re-provisioned");
    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.state == KnobProgramState::Provisioned &&
                           status.provisionCount == 2;
                }),
                "the second sequence is recorded");
    EXPECT_TRUE(provisioner.GetStatus().revision > revisionBefore,
                "status revisions increase with each change");

    const auto writes = fake->Writes();
    KnobBinding expectedPush{kBindingKeyboard, kSlotPush,
                             static_cast<uint8_t>(kModAlt), 0, 0x2B};
    EXPECT_TRUE(ReportMatches(writes[4], expectedPush), "the edited chord was written");

    provisioner.Stop();
}

static void TestDisableStopsAutomaticProgrammingAndReenablingResumes() {
    auto transport = std::make_unique<FakeHidTransport>();
    FakeHidTransport* fake = transport.get();
    fake->SetDevices({MakeKnobDescriptor()});

    KnobConfig config = EnabledKnobConfig();
    KnobProvisioner provisioner(std::move(transport), FastDelays());
    EXPECT_TRUE(provisioner.Start(nullptr, config), "provisioner starts");
    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.state == KnobProgramState::Provisioned;
                }),
                "initial provisioning completes");
    EXPECT_EQ(fake->WriteCount(), size_t(3), "one sequence before disabling");

    KnobConfig disabled = config;
    disabled.enabled = false;
    provisioner.ApplyConfig(disabled);
    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.state == KnobProgramState::Disabled &&
                           status.detail == std::wstring(
                               L"Integration disabled; no automatic programming");
                }),
                "disabling publishes the disabled state");
    EXPECT_TRUE(StableFor([&] { return fake->WriteCount() == 3; }, 250),
                "disabling writes nothing more");
    EXPECT_EQ(provisioner.GetStatus().devicePresent, true,
              "presence stays visible while disabled");

    provisioner.ApplyConfig(config);  // re-enable
    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.state == KnobProgramState::Provisioned &&
                           status.provisionCount == 2;
                }),
                "re-enabling provisions the knob again");
    EXPECT_EQ(fake->WriteCount(), size_t(6), "three writes for the re-enabled provisioning");

    provisioner.Stop();
}

static void TestReapplyRewritesTheCurrentBindings() {
    auto transport = std::make_unique<FakeHidTransport>();
    FakeHidTransport* fake = transport.get();
    fake->SetDevices({MakeKnobDescriptor()});

    KnobProvisioner provisioner(std::move(transport), FastDelays());
    EXPECT_TRUE(provisioner.Start(nullptr, EnabledKnobConfig()), "provisioner starts");
    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.state == KnobProgramState::Provisioned;
                }),
                "initial provisioning completes");

    provisioner.RequestReapply();
    EXPECT_TRUE(WaitFor([&] { return fake->WriteCount() == 6; }),
                "reapply writes the bindings again");
    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.provisionCount == 2;
                }),
                "reapply records a new programming sequence");
    EXPECT_TRUE(ReportsMatch(fake->Writes(), 3, DefaultWindowsBindings()),
                "reapply writes the current (default) bindings");

    provisioner.Stop();
}

static void TestRestoreFactoryWritesMediaPayloads() {
    auto transport = std::make_unique<FakeHidTransport>();
    FakeHidTransport* fake = transport.get();
    fake->SetDevices({MakeKnobDescriptor()});

    KnobProvisioner provisioner(std::move(transport), FastDelays());
    EXPECT_TRUE(provisioner.Start(nullptr, EnabledKnobConfig()), "provisioner starts");
    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.state == KnobProgramState::Provisioned;
                }),
                "initial provisioning completes");

    provisioner.RequestRestoreFactory();
    EXPECT_TRUE(WaitFor([&] { return fake->WriteCount() == 6; }),
                "restore writes a full sequence");
    EXPECT_TRUE(ReportsMatch(fake->Writes(), 3, FactoryMediaBindings()),
                "restore writes the factory media bindings");
    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.detail == std::wstring(
                        L"Factory media bindings written (volume down / mute / volume up)");
                }),
                "status names the factory bindings that were written");

    provisioner.Stop();
}

static void TestStopClearsStateAndAllowsRestart() {
    auto transport = std::make_unique<FakeHidTransport>();
    FakeHidTransport* fake = transport.get();
    fake->SetDevices({MakeKnobDescriptor()});

    KnobProvisioner provisioner(std::move(transport), FastDelays());
    EXPECT_TRUE(provisioner.Start(nullptr, EnabledKnobConfig()), "provisioner starts");
    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.state == KnobProgramState::Provisioned;
                }),
                "initial provisioning completes");

    provisioner.Stop();
    EXPECT_EQ(provisioner.IsRunning(), false, "the worker stops");
    const KnobStatus stopped = provisioner.GetStatus();
    EXPECT_EQ(stopped.detail, std::wstring(L"Stopped"), "status reports the stopped state");
    EXPECT_EQ(stopped.devicePresent, false, "presence is cleared on stop");

    // Requests after Stop are ignored, never queued against a dead worker.
    provisioner.RequestReapply();
    EXPECT_TRUE(StableFor([&] { return fake->WriteCount() == 3; }, 250),
                "requests after stop do not reach the hardware");

    EXPECT_TRUE(provisioner.Start(nullptr, EnabledKnobConfig()), "provisioner restarts");
    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.state == KnobProgramState::Provisioned &&
                           status.provisionCount == 1;
                }),
                "a restarted provisioner provisions again from a clean status");
    EXPECT_EQ(fake->WriteCount(), size_t(6), "the restart performs a fresh sequence");

    provisioner.Stop();
}

static void TestTransientWriteFailureIsRetriedThenSucceed() {
    auto transport = std::make_unique<FakeHidTransport>();
    FakeHidTransport* fake = transport.get();
    fake->SetDevices({MakeKnobDescriptor()});
    // The first two attempts die on the first output report (device still
    // waking up after a KVM switch); the third one goes through.
    fake->SetWriteFailures(kKnobPath, 2);

    KnobProvisioner provisioner(std::move(transport), FastDelays());
    EXPECT_TRUE(provisioner.Start(nullptr, EnabledKnobConfig()), "provisioner starts");

    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.state == KnobProgramState::Provisioned;
                }),
                "provisioning succeeds after transient write failures");
    EXPECT_EQ(fake->OpenCount(), 3, "each failed write caused a fresh open");
    EXPECT_EQ(fake->WriteCount(), size_t(3), "only the successful attempt recorded writes");

    provisioner.Stop();
}

static void TestPersistentWriteFailureExhaustsRetriesAndFails() {
    auto transport = std::make_unique<FakeHidTransport>();
    FakeHidTransport* fake = transport.get();
    fake->SetDevices({MakeKnobDescriptor()});
    fake->SetWriteAlwaysFails(kKnobPath, true);

    KnobProvisioner provisioner(std::move(transport), FastDelays());
    EXPECT_TRUE(provisioner.Start(nullptr, EnabledKnobConfig()), "provisioner starts");

    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.state == KnobProgramState::Failed;
                }),
                "retry exhaustion is reported as a failure");
    EXPECT_TRUE(provisioner.GetStatus().detail.find(L"Output report write failed") !=
                    std::wstring::npos,
                "failure detail names the failing step");
    EXPECT_EQ(fake->OpenCount(), 5, "one attempt plus the four bounded retries");
    EXPECT_EQ(fake->WriteCount(), size_t(0), "failed writes are never recorded as data");
    EXPECT_EQ(fake->LiveConnections(), 0, "the handle is released after every attempt");

    provisioner.Stop();
}

// One of two identical knobs refuses to be written: the working one must still
// be programmed, and the failure must still be reported.
static void TestPartialProgrammingFailureKeepsTheWorkingDevice() {
    auto transport = std::make_unique<FakeHidTransport>();
    FakeHidTransport* fake = transport.get();
    fake->SetDevices({MakeKnobDescriptor(), MakeKnobDescriptor(kSecondKnobPath)});
    fake->SetWriteAlwaysFails(kSecondKnobPath, true);

    KnobProvisioner provisioner(std::move(transport), FastDelays());
    EXPECT_TRUE(provisioner.Start(nullptr, EnabledKnobConfig()), "provisioner starts");

    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.state == KnobProgramState::Failed;
                }),
                "a single failing device fails the scan");
    EXPECT_TRUE(provisioner.GetStatus().detail.find(L"Output report write failed") !=
                    std::wstring::npos,
                "the failure detail comes from the failing device");
    EXPECT_EQ(fake->WriteCount(), size_t(3), "the healthy knob was still programmed");
    EXPECT_EQ(fake->LiveConnections(), 0, "both handles are released");

    provisioner.Stop();
}

// Programming must not leak handles: the connection lives only for the length
// of one attempt, on both the success and the failure path.
static void TestConnectionHandleIsReleasedAfterEveryAttempt() {
    {
        auto transport = std::make_unique<FakeHidTransport>();
        FakeHidTransport* fake = transport.get();
        fake->SetDevices({MakeKnobDescriptor()});

        KnobProvisioner provisioner(std::move(transport), FastDelays());
        EXPECT_TRUE(provisioner.Start(nullptr, EnabledKnobConfig()), "provisioner starts");
        EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                        return status.state == KnobProgramState::Provisioned;
                    }),
                    "provisioning succeeds");
        EXPECT_EQ(fake->LiveConnections(), 0, "no handle survives a successful attempt");

        provisioner.Stop();
        EXPECT_EQ(fake->LiveConnections(), 0, "stopping releases everything");
    }
    {
        auto transport = std::make_unique<FakeHidTransport>();
        FakeHidTransport* fake = transport.get();
        fake->SetDevices({MakeKnobDescriptor()});
        fake->SetOpenAlwaysFails(true);

        KnobProvisioner provisioner(std::move(transport), FastDelays());
        EXPECT_TRUE(provisioner.Start(nullptr, EnabledKnobConfig()), "provisioner starts");
        EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                        return status.state == KnobProgramState::Failed;
                    }),
                    "the failure is reported");
        EXPECT_EQ(fake->LiveConnections(), 0, "no handle survives a failed attempt");

        provisioner.Stop();
    }
}

// The primary use case: the knob loses power on every KVM switch and must be
// reprogrammed on every switch back, without accumulating failures.
static void TestRapidKvmSwitchingReprovisionsEveryCycle() {
    auto transport = std::make_unique<FakeHidTransport>();
    FakeHidTransport* fake = transport.get();
    fake->SetDevices({MakeKnobDescriptor()});

    KnobProvisioner provisioner(std::move(transport), FastDelays());
    EXPECT_TRUE(provisioner.Start(nullptr, EnabledKnobConfig()), "provisioner starts");
    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.state == KnobProgramState::Provisioned;
                }),
                "the knob is provisioned at startup");
    EXPECT_EQ(fake->WriteCount(), size_t(3), "one sequence at startup");

    for (int cycle = 1; cycle <= 5; ++cycle) {
        fake->SetDevices({});  // KVM switch: the knob drops off the bus
        provisioner.OnDeviceRemoval(kKnobPath);
        EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                        return status.state == KnobProgramState::Searching &&
                               status.detail == std::wstring(L"Device removed");
                    }),
                    "removal is observed during the KVM switch");

        fake->SetDevices({MakeKnobDescriptor()});  // switched back
        provisioner.OnDeviceArrival(kKnobPath);
        EXPECT_TRUE(WaitForStatus(provisioner, [cycle](const KnobStatus& status) {
                        return status.state == KnobProgramState::Provisioned &&
                               status.provisionCount ==
                                   static_cast<uint32_t>(cycle + 1);
                    }),
                    "the knob is reprogrammed after every switch back");
    }

    EXPECT_EQ(fake->WriteCount(), size_t(18), "six provisioning sequences in total");
    EXPECT_EQ(provisioner.GetStatus().state, KnobProgramState::Provisioned,
              "still configured after the last switch");
    EXPECT_EQ(fake->LiveConnections(), 0, "no handle is held between switches");

    provisioner.Stop();
}

// Waking from sleep invalidates the volatile configuration: the provisioner
// must reprogram the device without any USB event.
static void TestPowerResumeReprovisionsTheDevice() {
    auto transport = std::make_unique<FakeHidTransport>();
    FakeHidTransport* fake = transport.get();
    fake->SetDevices({MakeKnobDescriptor()});

    KnobProvisioner provisioner(std::move(transport), FastDelays());
    EXPECT_TRUE(provisioner.Start(nullptr, EnabledKnobConfig()), "provisioner starts");
    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.state == KnobProgramState::Provisioned;
                }),
                "provisioned before the resume");

    provisioner.OnPowerResume();
    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.state == KnobProgramState::Provisioned &&
                           status.provisionCount == 2;
                }),
                "resume triggers a fresh programming sequence");
    EXPECT_EQ(fake->WriteCount(), size_t(6), "the resume rewrites all three bindings");

    provisioner.Stop();
}

// WM_DEVICECHANGE payloads must be validated before the path is read: wrong
// device types, truncated headers and unknown paths must never reach the
// hardware, while a well-formed message must.
static void TestDeviceChangeMessagesAreParsedBeforeProvisioning() {
    auto transport = std::make_unique<FakeHidTransport>();
    FakeHidTransport* fake = transport.get();
    fake->SetDevices({});  // nothing connected yet

    KnobProvisioner provisioner(std::move(transport), FastDelays());
    EXPECT_TRUE(provisioner.Start(nullptr, EnabledKnobConfig()), "provisioner starts");
    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.detail == std::wstring(L"Device not found");
                }),
                "startup scan finds nothing");

    // (a) A volume notification: dropped on the device type alone.
    {
        std::vector<uint8_t> buffer(sizeof(DEV_BROADCAST_VOLUME));
        auto* volume = reinterpret_cast<DEV_BROADCAST_VOLUME*>(buffer.data());
        volume->dbcv_size = static_cast<DWORD>(buffer.size());
        volume->dbcv_devicetype = DBT_DEVTYP_VOLUME;
        provisioner.OnDeviceChange(DBT_DEVICEARRIVAL, reinterpret_cast<LPARAM>(buffer.data()));
    }
    // (b) An interface message cut off before the path: dropped on the size.
    {
        std::vector<uint8_t> buffer(offsetof(DEV_BROADCAST_DEVICEINTERFACE_W, dbcc_name));
        auto* header = reinterpret_cast<DEV_BROADCAST_DEVICEINTERFACE_W*>(buffer.data());
        header->dbcc_size = static_cast<DWORD>(buffer.size());
        header->dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
        provisioner.OnDeviceChange(DBT_DEVICEARRIVAL, reinterpret_cast<LPARAM>(buffer.data()));
    }
    EXPECT_TRUE(StableFor([&] { return fake->WriteCount() == 0; }, 250),
                "malformed messages never reach the hardware");
    EXPECT_EQ(provisioner.GetStatus().detail, std::wstring(L"Device not found"),
              "malformed messages leave the status alone");

    // (c) A well-formed arrival whose device is not actually there: the path is
    // parsed all the way to a programming attempt, which then fails because the
    // device is not on the bus.
    {
        auto message = MakeDeviceInterfaceMessage(kKnobPath);
        provisioner.OnDeviceChange(DBT_DEVICEARRIVAL, reinterpret_cast<LPARAM>(message.data()));
    }
    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.state == KnobProgramState::Failed &&
                           status.detail == std::wstring(L"Configuration interface not ready");
                }),
                "a well-formed message is parsed all the way to an attempt");
    EXPECT_EQ(fake->WriteCount(), size_t(0), "nothing is written without a device");

    // The device appears, but the repeated notification must be dropped.
    fake->SetDevices({MakeKnobDescriptor()});
    {
        auto message = MakeDeviceInterfaceMessage(kKnobPath);
        provisioner.OnDeviceChange(DBT_DEVICEARRIVAL, reinterpret_cast<LPARAM>(message.data()));
    }
    EXPECT_TRUE(StableFor([&] { return fake->WriteCount() == 0; }, 250),
                "the duplicate arrival notification is dropped");
    EXPECT_EQ(provisioner.GetStatus().state, KnobProgramState::Failed,
              "the duplicate leaves the status untouched");

    // (d) The removal message clears the record, so the next arrival with the
    // device present provisions it.
    {
        auto message = MakeDeviceInterfaceMessage(kKnobPath);
        provisioner.OnDeviceChange(DBT_DEVICEREMOVECOMPLETE,
                                   reinterpret_cast<LPARAM>(message.data()));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));  // let the worker drain
    {
        auto message = MakeDeviceInterfaceMessage(kKnobPath);
        provisioner.OnDeviceChange(DBT_DEVICEARRIVAL, reinterpret_cast<LPARAM>(message.data()));
    }
    EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                    return status.state == KnobProgramState::Provisioned;
                }),
                "a well-formed arrival provisions the device");
    EXPECT_EQ(fake->WriteCount(), size_t(3), "exactly one sequence for the valid message");

    provisioner.Stop();
}

// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// Stuck-key repair (keys the knob's firmware leaves pressed down)
//
// The defect, measured on this hardware on 2027-01-01: after a dial press the
// device sends the key-down reports but sometimes never sends the matching
// key-up, so Win, Shift and S stay held down, Windows auto-repeats the shortcut
// and the Snipping Tool overlay keeps reappearing. Once in that state the device
// re-sends the modifier key-down reports every ~31 ms, so a key has to be
// released again on every check while it stays stuck.
//
// Releasing the keys is safe, but only one way (verified on this machine): a
// plain key-up for S/Shift/Ctrl has no effect, while a plain key-up for the
// Windows key completes a Win tap and opens the Start menu - wrapping the Win
// release in a harmless key press (F24) prevents that.
// ---------------------------------------------------------------------------

static void TestStuckKeyTrackerDetectsAKeyTheKnobNeverReleased() {
    StuckKeyTracker tracker;
    EXPECT_EQ(tracker.ReleaseAfterMs(), 1500u, "default release threshold");

    tracker.OnKeyEvent(0x53 /* S */, true, true, 1000);
    EXPECT_EQ(tracker.TrackedCount(), size_t(1), "a knob key-down is tracked");

    std::vector<uint16_t> stuck;
    EXPECT_EQ(tracker.CollectStuckKeys(1100, stuck), size_t(0), "not stuck before the threshold");
    EXPECT_TRUE(!tracker.IsStuck(0x53), "not marked stuck before the threshold");

    EXPECT_EQ(tracker.CollectStuckKeys(2600, stuck), size_t(1), "stuck once the threshold passed");
    EXPECT_EQ(stuck[0], uint16_t(0x53), "the stuck key is reported");
    EXPECT_TRUE(tracker.IsStuck(0x53), "marked as stuck");
}

// The device re-asserts a key it never released every ~31 ms, so the key must be
// reported again on every check for as long as it stays stuck.
static void TestStuckKeyTrackerKeepsReportingAKeyWhileItStaysStuck() {
    StuckKeyTracker tracker;
    tracker.OnKeyEvent(0x5B /* Win */, true, true, 0);

    std::vector<uint16_t> stuck;
    EXPECT_EQ(tracker.CollectStuckKeys(1500, stuck), size_t(1), "the key is stuck after the threshold");

    for (uint64_t t = 1550; t <= 2000; t += 50) {
        tracker.OnKeyEvent(0x5B, true, true, t);  // the device re-asserts it
        stuck.clear();
        EXPECT_EQ(tracker.CollectStuckKeys(t, stuck), size_t(1),
                  "a stuck key is reported again on every check");
    }
}

// The safety property: keys from a real keyboard are never tracked or released.
static void TestStuckKeyTrackerIgnoresRealKeyboardInput() {
    StuckKeyTracker tracker;
    tracker.OnKeyEvent(0x53, true, false, 1000);      // real keyboard, held
    tracker.OnKeyEvent(0x5B /* Win */, true, false, 1000);
    tracker.OnKeyEvent(0x10 /* Shift */, true, false, 1000);
    EXPECT_EQ(tracker.TrackedCount(), size_t(0), "real keyboard input is never tracked");

    std::vector<uint16_t> stuck;
    EXPECT_EQ(tracker.CollectStuckKeys(100000, stuck), size_t(0),
              "nothing from a real keyboard is ever released");
}

// A healthy dial press (down, then up ~155 ms later) must never be repaired.
static void TestStuckKeyTrackerClearsKeysTheDeviceReleased() {
    StuckKeyTracker tracker;
    tracker.OnKeyEvent(0x5B, true, true, 0);
    tracker.OnKeyEvent(0xA0, true, true, 0);
    tracker.OnKeyEvent(0x53, true, true, 0);
    tracker.OnKeyEvent(0x5B, false, true, 155);
    tracker.OnKeyEvent(0xA0, false, true, 155);
    tracker.OnKeyEvent(0x53, false, true, 155);
    EXPECT_EQ(tracker.TrackedCount(), size_t(0), "a healthy press leaves nothing tracked");

    std::vector<uint16_t> stuck;
    EXPECT_EQ(tracker.CollectStuckKeys(100000, stuck), size_t(0),
              "a healthy press is never repaired");
}

// A repeated key-down for a key that is already down is the device re-asserting
// it, not a new press: the original deadline must be kept.
static void TestStuckKeyTrackerReassertionDoesNotPostponeTheDeadline() {
    StuckKeyTracker tracker;
    tracker.OnKeyEvent(0x5B, true, true, 0);
    for (uint64_t t = 33; t <= 1000; t += 33) {
        tracker.OnKeyEvent(0x5B, true, true, t);
    }
    EXPECT_EQ(tracker.TrackedCount(), size_t(1), "re-assertions do not create new entries");

    std::vector<uint16_t> stuck;
    EXPECT_EQ(tracker.CollectStuckKeys(1500, stuck), size_t(1),
              "the deadline runs from the first key-down, not the last re-assertion");
    EXPECT_EQ(stuck[0], uint16_t(0x5B), "the stuck key is reported");
}

// ---------------------------------------------------------------------------
// Wiring regression guard
//
// The repair silently did nothing at all because main.cpp never handled
// TIMER_KNOB_KEY_REPAIR: the timer fired, but nothing ever called OnTimer().
// These source-level checks make that class of bug fail the test suite instead
// of shipping.
// ---------------------------------------------------------------------------

// Locates a source file relative to this test file, which works whatever the
// working directory is when the test executable runs.
static std::string SourcePath(const char* fileName) {
    const std::string here = __FILE__;  // .../tests/KnobTests.cpp
    const size_t pos = here.find_last_of("/\\");
    const std::string testsDir = (pos == std::string::npos) ? std::string() : here.substr(0, pos + 1);
    return testsDir + "../src/" + fileName;
}

static std::string ReadSourceFile(const char* fileName) {
    std::ifstream file(SourcePath(fileName), std::ios::binary);
    if (!file) return std::string();
    return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

static void TestTheKnobRepairTimerIsWiredIntoTheMessageLoop() {
    const std::string source = ReadSourceFile("main.cpp");
    EXPECT_TRUE(!source.empty(), "main.cpp is readable");

    // The WM_TIMER handler must route the repair timer to OnTimer().
    EXPECT_TRUE(source.find("TIMER_KNOB_KEY_REPAIR") != std::string::npos,
                "main.cpp handles TIMER_KNOB_KEY_REPAIR");
    EXPECT_TRUE(source.find("KnobStuckKeyRepair::Instance().OnTimer()") != std::string::npos,
                "the repair timer actually calls OnTimer()");

    // The bridge must be fed raw input, or nothing is ever detected.
    EXPECT_TRUE(source.find("KnobStuckKeyRepair::Instance().HandleMessage") != std::string::npos,
                "WM_INPUT is routed to the repair");

    // App.cpp must start and stop it with the knob integration.
    const std::string appSource = ReadSourceFile("App.cpp");
    EXPECT_TRUE(appSource.find("KnobStuckKeyRepair::Instance().Start") != std::string::npos,
                "the repair is started at application startup");
    EXPECT_TRUE(appSource.find("KnobStuckKeyRepair::Instance().Stop") != std::string::npos,
                "the repair is stopped at shutdown");
}

// The repair must never release a key without going through the safe path: a
// plain key-up for the Windows key opens the Start menu (measured on hardware).
static void TestTheWinKeyIsAlwaysReleasedThroughTheSafePath() {
    const std::string source = ReadSourceFile("knob/KnobStuckKeyRepair.cpp");
    EXPECT_TRUE(!source.empty(), "KnobStuckKeyRepair.cpp is readable");

    EXPECT_TRUE(source.find("ReleaseKeySafely") != std::string::npos,
                "keys are released through ReleaseKeySafely");
    EXPECT_TRUE(source.find("kHarmlessKey") != std::string::npos,
                "the Windows key release is wrapped in a harmless key press");
    EXPECT_TRUE(source.find("KEYEVENTF_KEYUP") != std::string::npos,
                "releases send a key-up event");
}

// Status notifications
// ---------------------------------------------------------------------------

namespace {

int g_statusMessages = 0;

LRESULT CALLBACK StatusTestWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_APP_KNOB_STATUS) {
        ++g_statusMessages;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool PumpUntil(const std::function<bool()>& predicate, int timeoutMs = kTimeoutMs) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;) {
        if (predicate()) return true;
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (std::chrono::steady_clock::now() >= deadline) return predicate();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

}  // namespace

static void TestStatusChangesArePostedToTheNotifyWindow() {
    auto transport = std::make_unique<FakeHidTransport>();
    FakeHidTransport* fake = transport.get();
    fake->SetDevices({MakeKnobDescriptor()});

    g_statusMessages = 0;
    WNDCLASSW wc{};
    wc.lpfnWndProc = StatusTestWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"VoKnobStatusTestWindow";
    EXPECT_TRUE(RegisterClassW(&wc) != 0, "status test window class registers");

    HWND window = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE,
                                  nullptr, wc.hInstance, nullptr);
    EXPECT_TRUE(window != nullptr, "message-only window is created");

    {
        KnobProvisioner provisioner(std::move(transport), FastDelays());
        EXPECT_TRUE(provisioner.Start(window, EnabledKnobConfig()),
                    "provisioner starts with a notification window");
        EXPECT_TRUE(PumpUntil([] { return g_statusMessages > 0; }),
                    "status changes are posted to the notification window");
        EXPECT_TRUE(WaitForStatus(provisioner, [](const KnobStatus& status) {
                        return status.state == KnobProgramState::Provisioned;
                    }),
                    "provisioning completes while messages are pumped");
        provisioner.Stop();
    }

    DestroyWindow(window);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
}

// =============================================================================
// 3. Settings persistence
// =============================================================================

static void TestKnobConfigPersistenceRoundTrip() {
    fs::path tmpCfg = fs::temp_directory_path() / L"vo_knob_test_config.json";
    fs::remove(tmpCfg);

    auto& cfg = Config::Instance();
    cfg.Reset();
    EXPECT_EQ(cfg.Get().knob.enabled, false, "knob integration is opt-in by default");
    EXPECT_EQ(cfg.Get().knob.counterClockwise, std::wstring(L"Ctrl+Win+Left"),
              "default CCW binding is the previous virtual desktop");
    EXPECT_EQ(cfg.Get().knob.push, std::wstring(L"Win+Shift+S"), "default push binding");
    EXPECT_EQ(cfg.Get().knob.clockwise, std::wstring(L"Ctrl+Win+Right"),
              "default CW binding is the next virtual desktop");

    auto& mut = cfg.GetMutable().knob;
    mut.enabled = true;
    mut.counterClockwise = L"Ctrl+Shift+P";
    mut.push = L"Alt+F4";
    mut.clockwise = L"Win+Down";

    EXPECT_TRUE(cfg.Save(tmpCfg.wstring()), "knob settings are saved");
    cfg.Reset();
    EXPECT_TRUE(cfg.Load(tmpCfg.wstring()), "knob settings are loaded");

    const auto& loaded = cfg.Get().knob;
    EXPECT_EQ(loaded.enabled, true, "enabled persisted");
    EXPECT_EQ(loaded.counterClockwise, std::wstring(L"Ctrl+Shift+P"), "CCW chord persisted");
    EXPECT_EQ(loaded.push, std::wstring(L"Alt+F4"), "push chord persisted");
    EXPECT_EQ(loaded.clockwise, std::wstring(L"Win+Down"), "CW chord persisted");

    // A config written before the knob section existed keeps the defaults.
    fs::path legacyCfg = fs::temp_directory_path() / L"vo_knob_legacy_config.json";
    {
        std::ofstream file(legacyCfg);
        file << R"({"$schema":"virtual-overlay-config-v1","general":{"startWithWindows":false}})";
    }
    cfg.Reset();
    EXPECT_TRUE(cfg.Load(legacyCfg.wstring()), "legacy config without a knob section loads");
    EXPECT_EQ(cfg.Get().knob.enabled, false, "legacy config keeps the knob opt-out default");
    EXPECT_EQ(cfg.Get().knob.counterClockwise, std::wstring(L"Ctrl+Win+Left"),
              "legacy config keeps the default CCW binding");

    cfg.Reset();
    fs::remove(tmpCfg);
    fs::remove(fs::path(tmpCfg.wstring() + L".bak"));
    fs::remove(legacyCfg);
    fs::remove(fs::path(legacyCfg.wstring() + L".bak"));
}

// =============================================================================

int RunKnobTests() {
    g_knobFailed = 0;

    RunKnobTest("Knob payload encoding, report IDs and capability clamping",
                TestEncodeOutputReportReportIdAndClamping);
    RunKnobTest("Knob payload byte layout and zero fill",
                TestEncodePayloadLayoutAndZeroFill);
    RunKnobTest("Default Windows bindings match the validated shortcuts",
                TestDefaultWindowsBindingsMatchValidatedShortcuts);
    RunKnobTest("Factory media bindings match the reference payloads",
                TestFactoryMediaBindingsMatchReferencePayloads);
    RunKnobTest("Shortcut parsing accepts the supported chords",
                TestParseShortcutAcceptsValidBindings);
    RunKnobTest("Shortcut parsing rejects malformed chords",
                TestParseShortcutRejectsInvalidBindings);
    RunKnobTest("Device validation requires VID/PID, product, interface and capability",
                TestCheckDeviceValidatesEveryRequirement);

    RunKnobTest("Disabled integration never touches hardware",
                TestDisabledIntegrationNeverTouchesHardware);
    RunKnobTest("Startup scan provisions the connected knob",
                TestStartupScanProvisionsConnectedKnob);
    RunKnobTest("Only the vendor configuration interface is opened",
                TestCompositeDeviceOnlyOpensConfigurationInterface);
    RunKnobTest("Unrelated HID devices are ignored",
                TestUnrelatedDeviceIsNotTreatedAsTheKnob);
    RunKnobTest("The knob is never given the configured chord, only unused keys",
                TestConfiguredShortcutsAreWrittenToTheKnob);
    RunKnobTest("An unparseable chord does not change what the knob receives",
                TestUnparseableShortcutFallsBackToDefault);
    RunKnobTest("Transient open failures are retried then succeed",
                TestTransientOpenFailuresAreRetriedThenSucceed);
    RunKnobTest("Persistent open failure exhausts retries and fails",
                TestPersistentOpenFailureExhaustsRetriesAndFails);
    RunKnobTest("Device removal cancels an in-flight provisioning attempt",
                TestRemovalDuringRetryCancelsProvisioning);
    RunKnobTest("Device arrival provisions the knob and drops duplicates",
                TestArrivalProvisionsNewDeviceAndIgnoresDuplicates);
    RunKnobTest("Removal after provisioning returns to searching",
                TestRemovalAfterProvisioningReturnsToSearching);
    RunKnobTest("Every compatible knob is provisioned",
                TestMultipleKnobsAreAllProvisioned);
    RunKnobTest("ApplyConfig re-provisions only when the configuration changed",
                TestApplyConfigReprovisionsOnlyWhenItChanged);
    RunKnobTest("Disabling stops programming and re-enabling resumes it",
                TestDisableStopsAutomaticProgrammingAndReenablingResumes);
    RunKnobTest("Reapply rewrites the current bindings",
                TestReapplyRewritesTheCurrentBindings);
    RunKnobTest("Restore writes the factory media bindings",
                TestRestoreFactoryWritesMediaPayloads);
    RunKnobTest("Stop clears state and a restart provisions again",
                TestStopClearsStateAndAllowsRestart);
    RunKnobTest("Transient write failures are retried then succeed",
                TestTransientWriteFailureIsRetriedThenSucceed);
    RunKnobTest("Persistent write failure exhausts retries and fails",
                TestPersistentWriteFailureExhaustsRetriesAndFails);
    RunKnobTest("A failing device does not stop the healthy one being programmed",
                TestPartialProgrammingFailureKeepsTheWorkingDevice);
    RunKnobTest("The connection handle is released after every attempt",
                TestConnectionHandleIsReleasedAfterEveryAttempt);
    RunKnobTest("Every KVM switch reprograms the knob",
                TestRapidKvmSwitchingReprovisionsEveryCycle);
    RunKnobTest("System resume reprograms the knob",
                TestPowerResumeReprovisionsTheDevice);
    RunKnobTest("WM_DEVICECHANGE messages are validated before provisioning",
                TestDeviceChangeMessagesAreParsedBeforeProvisioning);
    RunKnobTest("Status changes are posted to the notification window",
                TestStatusChangesArePostedToTheNotifyWindow);
    RunKnobTest("A key the knob never released is detected",
                TestStuckKeyTrackerDetectsAKeyTheKnobNeverReleased);
    RunKnobTest("A stuck key is reported on every check while it stays stuck",
                TestStuckKeyTrackerKeepsReportingAKeyWhileItStaysStuck);
    RunKnobTest("Stuck key repair never touches real keyboard input",
                TestStuckKeyTrackerIgnoresRealKeyboardInput);
    RunKnobTest("A healthy dial press is never repaired",
                TestStuckKeyTrackerClearsKeysTheDeviceReleased);
    RunKnobTest("Re-assertion does not postpone the stuck key deadline",
                TestStuckKeyTrackerReassertionDoesNotPostponeTheDeadline);
    RunKnobTest("The repair timer is wired into the message loop",
                TestTheKnobRepairTimerIsWiredIntoTheMessageLoop);
    RunKnobTest("The Windows key is only released through the safe path",
                TestTheWinKeyIsAlwaysReleasedThroughTheSafePath);
    RunKnobTest("Knob settings persist and default when absent",
                TestKnobConfigPersistenceRoundTrip);

    // The runner adds this to its own failure tally, so report only the
    // failures this suite contributed.
    return g_knobFailed;
}
