#include "WindowsHidTransport.h"

#include <hidsdi.h>
#include <hidclass.h>
#include <setupapi.h>

#include <cstring>
#include <vector>

#include "../utils/Logger.h"
#include "LctechProtocol.h"

#pragma comment(lib, "hid.lib")
#pragma comment(lib, "setupapi.lib")

namespace VirtualOverlay::Knob {

namespace {

class WindowsHidConnection : public IHidConnection {
public:
    WindowsHidConnection(HANDLE handle, uint32_t reportLength)
        : m_handle(handle), m_reportLength(reportLength) {}

    ~WindowsHidConnection() override {
        if (m_handle && m_handle != INVALID_HANDLE_VALUE) {
            CloseHandle(m_handle);  // never keep a permanent handle
            m_handle = nullptr;
        }
    }

    bool WriteReport(const uint8_t* data, size_t length) override {
        if (!m_handle || length != m_reportLength) return false;
        DWORD written = 0;
        if (!WriteFile(m_handle, data, static_cast<DWORD>(length), &written, nullptr)) {
            return false;
        }
        return written == length;
    }

private:
    HANDLE m_handle = nullptr;
    uint32_t m_reportLength = 0;
};

}  // namespace

void WindowsHidTransport::GetInterfaceGuid(GUID& guid) const {
    HidD_GetHidGuid(&guid);
}

std::vector<HidDeviceDescriptor> WindowsHidTransport::Enumerate() {
    std::vector<HidDeviceDescriptor> result;

    GUID guid{};
    HidD_GetHidGuid(&guid);

    HDEVINFO devs = SetupDiGetClassDevsW(&guid, nullptr, nullptr,
                                         DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devs == INVALID_HANDLE_VALUE) {
        LOG_WARN("Knob HID enumeration failed: %lu", GetLastError());
        return result;
    }

    SP_DEVICE_INTERFACE_DATA ifd{};
    ifd.cbSize = sizeof(ifd);

    for (DWORD index = 0; SetupDiEnumDeviceInterfaces(devs, nullptr, &guid, index, &ifd); ++index) {
        DWORD needed = 0;
        SetupDiGetDeviceInterfaceDetailW(devs, &ifd, nullptr, 0, &needed, nullptr);
        if (needed == 0) continue;

        std::vector<BYTE> buffer(needed);
        auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buffer.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(devs, &ifd, detail, needed, nullptr, nullptr)) {
            continue;
        }

        HidDeviceDescriptor descriptor;
        descriptor.devicePath = detail->DevicePath;

        // Open with zero desired access: enough to query attributes, product
        // string and HID capabilities without contending for the interface.
        HANDLE handle = CreateFileW(descriptor.devicePath.c_str(), 0,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                    OPEN_EXISTING, 0, nullptr);
        if (handle == INVALID_HANDLE_VALUE) continue;

        HIDD_ATTRIBUTES attributes{};
        attributes.Size = sizeof(attributes);
        if (HidD_GetAttributes(handle, &attributes)) {
            descriptor.vendorId = attributes.VendorID;
            descriptor.productId = attributes.ProductID;
        }

        // Query HID capabilities through the preparsed-data handle.
        PHIDP_PREPARSED_DATA preparsed = nullptr;
        if (HidD_GetPreparsedData(handle, &preparsed) && preparsed) {
            HIDP_CAPS caps{};
            if (HidP_GetCaps(preparsed, &caps) == HIDP_STATUS_SUCCESS) {
                descriptor.usagePage = caps.UsagePage;
                descriptor.usage = caps.Usage;
                descriptor.outputReportLength = caps.OutputReportByteLength;
            }
            HidD_FreePreparsedData(preparsed);
        }

        wchar_t product[128] = {};
        if (HidD_GetProductString(handle, product, sizeof(product))) {
            descriptor.product = product;
        }

        CloseHandle(handle);
        result.push_back(std::move(descriptor));
    }

    SetupDiDestroyDeviceInfoList(devs);
    return result;
}

std::unique_ptr<IHidConnection> WindowsHidTransport::Open(const HidDeviceDescriptor& descriptor) {
    if (descriptor.outputReportLength < kLctechOutputReportNative) {
        return nullptr;
    }
    HANDLE handle = CreateFileW(descriptor.devicePath.c_str(), GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                OPEN_EXISTING, 0, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        LOG_DEBUG("Knob config interface open failed: %lu", GetLastError());
        return nullptr;
    }
    return std::make_unique<WindowsHidConnection>(handle, descriptor.outputReportLength);
}

}  // namespace VirtualOverlay::Knob
