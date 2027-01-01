#pragma once

// LCTECH rotary knob provisioning lifecycle.
//
// Owns HID discovery and the device lifecycle:
//  - startup enumeration, interface arrival/removal, USB reconnection,
//    system resume, and configuration changes all trigger provisioning;
//  - configuration writes run on a dedicated worker thread (never the UI
//    thread), are serialized per device, and use bounded retries with
//    100/250/500/1000 ms delays for transient device-not-ready conditions;
//  - stale attempts are cancelled when the device disappears, the
//    configuration is disabled/changed, or the provisioner stops;
//  - the HID handle is released as soon as an attempt finishes.
//
// There is no polling, no keyboard hook and no permanent handle.

#include <windows.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>

#include "../config/Config.h"
#include "KnobHidTransport.h"
#include "LctechProtocol.h"

namespace VirtualOverlay::Knob {

// Posted to the notification window whenever the status snapshot changes.
constexpr UINT WM_APP_KNOB_STATUS = WM_APP + 60;

enum class KnobProgramState {
    Disabled,       // integration switched off; no automatic programming
    Searching,      // enabled but no compatible device present
    Provisioning,   // configuration writes in progress
    Provisioned,    // last programming sequence completed (USB writes confirmed)
    Failed,         // retries exhausted or writes failed
};

struct KnobStatus {
    KnobProgramState state = KnobProgramState::Disabled;
    bool devicePresent = false;
    std::wstring detail;
    uint32_t provisionCount = 0;  // successful programming sequences
    uint64_t revision = 0;        // bumped on every change
};

class KnobProvisioner {
public:
    struct RetryDelays {
        std::array<unsigned, 4> ms{100, 250, 500, 1000};
    };

    // Production instance (Windows HID transport).
    KnobProvisioner();
    // Test seam: inject a transport and shorter retry delays.
    KnobProvisioner(std::unique_ptr<IHidTransport> transport, RetryDelays delays);
    ~KnobProvisioner();

    KnobProvisioner(const KnobProvisioner&) = delete;
    KnobProvisioner& operator=(const KnobProvisioner&) = delete;

    static KnobProvisioner& Instance();

    // Registers device notifications BEFORE the initial enumeration so no
    // arrival can be missed, then queues the startup scan.
    // notifyWindow may be null (tests): no notifications, no status posts.
    bool Start(HWND notifyWindow, const KnobConfig& config);
    void Stop();

    // Called when settings change (enable/disable or edited shortcuts).
    // Unchanged configuration is a no-op.
    void ApplyConfig(const KnobConfig& config);

    // Explicit user actions (settings buttons). Work regardless of the
    // enabled flag; automatic programming never happens while disabled.
    void RequestReapply();
    void RequestRestoreFactory();

    // Native device notification plumbing (called from the window proc).
    void OnDeviceChange(WPARAM wParam, LPARAM lParam);
    void OnDeviceArrival(const std::wstring& devicePath);
    void OnDeviceRemoval(const std::wstring& devicePath);
    void OnPowerResume();

    KnobStatus GetStatus() const;
    bool IsRunning() const;

private:
    enum class EventKind { Scan, Arrive, Remove, Reconfig, Reapply, Restore, Shutdown };
    struct Event {
        EventKind kind = EventKind::Scan;
        std::wstring path;
    };

    enum class AttemptResult { Ok, Failed, Skipped, Cancelled };
    enum class RetryOutcome { Retry, Cancelled, Exhausted };

    void WorkerLoop();
    void Enqueue(Event event, bool invalidateInFlight);
    void HandleEvent(const Event& event);
    void HandleScan(const KnobBindingSet* explicitBindings, const std::wstring* successDetail);
    void HandleArrival(const std::wstring& path);
    void HandleRemoval(const std::wstring& path);
    void HandleDisable();

    AttemptResult TryProvision(const std::wstring& path, const KnobBindingSet& bindings,
                               uint64_t epoch, std::wstring& failDetail);
    RetryOutcome WaitBeforeRetry(size_t attempt, uint64_t epoch, const std::wstring& path);
    bool IsCancelled(uint64_t epoch, const std::wstring& path) const;
    KnobBindingSet CurrentBindings() const;

    void PublishLocked();  // caller holds m_mutex
    void FlushNotify();

    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<Event> m_queue;
    std::thread m_thread;

    std::set<std::wstring> m_present;    // interface paths currently present
    std::set<std::wstring> m_matched;    // paths validated as the config interface
    std::set<std::wstring> m_handled;    // arrival paths already processed

    KnobConfig m_config;
    KnobStatus m_status;
    bool m_notifyPending = false;
    HWND m_notifyWnd = nullptr;
    bool m_running = false;
    bool m_stop = false;
    std::atomic<uint64_t> m_epoch{0};

    std::unique_ptr<IHidTransport> m_transport;
    RetryDelays m_delays;
    HDEVNOTIFY m_notifyHandle = nullptr;
};

}  // namespace VirtualOverlay::Knob
