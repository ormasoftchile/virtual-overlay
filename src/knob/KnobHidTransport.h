#pragma once

// Platform HID transport abstraction for the LCTECH rotary knob.
//
// HID discovery / device lifecycle (KnobProvisioner) talks to hardware only
// through this interface, so lifecycle tests can substitute a fake transport
// and no test ever touches real hardware.

#include <windows.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace VirtualOverlay::Knob {

// One HID interface as discovered during enumeration, with the identity and
// capability data required for validation.
struct HidDeviceDescriptor {
    std::wstring devicePath;           // CreateFile-compatible interface path
    uint16_t vendorId = 0;
    uint16_t productId = 0;
    uint16_t usagePage = 0;
    uint16_t usage = 0;
    uint32_t outputReportLength = 0;   // HID capability-reported length (includes report ID)
    std::wstring product;              // product string
};

// An open connection used for the (short-lived) provisioning writes.
class IHidConnection {
public:
    virtual ~IHidConnection() = default;

    // Writes one output report. `length` equals the capability-reported
    // output report length; `data` starts with the report ID byte.
    // Returns true only when the whole report was accepted by the driver.
    virtual bool WriteReport(const uint8_t* data, size_t length) = 0;
};

class IHidTransport {
public:
    virtual ~IHidTransport() = default;

    // Enumerates all present HID interfaces together with their identity and
    // capability data. May return fewer entries while a device is still
    // becoming ready; callers retry.
    virtual std::vector<HidDeviceDescriptor> Enumerate() = 0;

    // Opens the configuration interface for writing. Returns nullptr when the
    // device is not ready, has disappeared, or access is denied; callers
    // treat this as a transient condition and retry with bounded delays.
    virtual std::unique_ptr<IHidConnection> Open(const HidDeviceDescriptor& descriptor) = 0;

    // Interface class GUID used for arrival/removal notifications.
    virtual void GetInterfaceGuid(GUID& guid) const = 0;
};

}  // namespace VirtualOverlay::Knob
