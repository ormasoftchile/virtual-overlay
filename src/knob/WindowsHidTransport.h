#pragma once

// Windows HID transport (SetupDi enumeration + hid.dll capabilities + WriteFile).

#include "KnobHidTransport.h"

namespace VirtualOverlay::Knob {

class WindowsHidTransport : public IHidTransport {
public:
    WindowsHidTransport() = default;
    ~WindowsHidTransport() override = default;

    std::vector<HidDeviceDescriptor> Enumerate() override;
    std::unique_ptr<IHidConnection> Open(const HidDeviceDescriptor& descriptor) override;
    void GetInterfaceGuid(GUID& guid) const override;
};

}  // namespace VirtualOverlay::Knob
