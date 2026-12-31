#include "KnobProvisioner.h"

#include <dbt.h>

#include <algorithm>
#include <chrono>
#include <optional>

#include "../utils/Logger.h"
#include "WindowsHidTransport.h"

namespace VirtualOverlay::Knob {

namespace {

bool PathsEqual(const std::wstring& a, const std::wstring& b) {
    return _wcsicmp(a.c_str(), b.c_str()) == 0;
}

std::wstring ToLowerCopy(std::wstring text) {
    std::transform(text.begin(), text.end(), text.begin(), ::towlower);
    return text;
}

}  // namespace

KnobProvisioner& KnobProvisioner::Instance() {
    static KnobProvisioner instance;
    return instance;
}

KnobProvisioner::KnobProvisioner()
    : KnobProvisioner(std::make_unique<WindowsHidTransport>(), RetryDelays{}) {}

KnobProvisioner::KnobProvisioner(std::unique_ptr<IHidTransport> transport, RetryDelays delays)
    : m_transport(std::move(transport)), m_delays(delays) {}

KnobProvisioner::~KnobProvisioner() {
    Stop();
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

bool KnobProvisioner::Start(HWND notifyWindow, const KnobConfig& config) {
    const bool startEnabled = config.enabled;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_running) return true;
        m_running = true;
        m_stop = false;
        m_config = config;
        m_notifyWnd = notifyWindow;
        m_present.clear();
        m_matched.clear();
        m_handled.clear();
        m_queue.clear();
        m_status = KnobStatus{};
        m_status.state = config.enabled ? KnobProgramState::Searching : KnobProgramState::Disabled;
        m_status.detail = config.enabled ? L"Starting device scan" : L"Integration disabled";
        PublishLocked();
    }
    FlushNotify();

    // Register for HID interface arrival/removal BEFORE the initial
    // enumeration so an interface appearing in between cannot be missed.
    if (notifyWindow) {
        GUID guid{};
        m_transport->GetInterfaceGuid(guid);
        DEV_BROADCAST_DEVICEINTERFACE_W filter{};
        filter.dbcc_size = sizeof(filter);
        filter.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
        filter.dbcc_classguid = guid;
        m_notifyHandle = RegisterDeviceNotificationW(notifyWindow, &filter,
                                                    DEVICE_NOTIFY_WINDOW_HANDLE);
        if (!m_notifyHandle) {
            LOG_WARN("Knob device notification registration failed: %lu", GetLastError());
        }
    }

    m_thread = std::thread(&KnobProvisioner::WorkerLoop, this);
    Enqueue(Event{EventKind::Scan, {}}, true);
    LOG_INFO("Knob provisioner started (enabled: %s)", startEnabled ? "true" : "false");
    return true;
}

void KnobProvisioner::Stop() {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_running) return;
        m_stop = true;
        ++m_epoch;  // cancel any in-flight attempt or retry wait
    }
    m_cv.notify_all();
    if (m_thread.joinable()) {
        m_thread.join();
    }

    if (m_notifyHandle) {
        UnregisterDeviceNotification(m_notifyHandle);
        m_notifyHandle = nullptr;
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_queue.clear();
        m_present.clear();
        m_matched.clear();
        m_handled.clear();
        m_status = KnobStatus{};
        m_status.detail = L"Stopped";
        m_running = false;
        m_notifyWnd = nullptr;
        PublishLocked();
    }
    FlushNotify();
    LOG_INFO("Knob provisioner stopped");
}

void KnobProvisioner::ApplyConfig(const KnobConfig& config) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        changed = !(config == m_config);
        m_config = config;
    }
    if (!changed || !IsRunning()) return;
    Enqueue(Event{EventKind::Reconfig, {}}, true);
}

void KnobProvisioner::RequestReapply() {
    if (!IsRunning()) return;
    Enqueue(Event{EventKind::Reapply, {}}, true);
}

void KnobProvisioner::RequestRestoreFactory() {
    if (!IsRunning()) return;
    Enqueue(Event{EventKind::Restore, {}}, true);
}

void KnobProvisioner::OnPowerResume() {
    if (!IsRunning()) return;
    LOG_INFO("Knob provisioner: system resume, rescanning");
    Enqueue(Event{EventKind::Scan, {}}, true);
}

bool KnobProvisioner::IsRunning() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_running;
}

// ---------------------------------------------------------------------------
// Device notifications
// ---------------------------------------------------------------------------

void KnobProvisioner::OnDeviceChange(WPARAM wParam, LPARAM lParam) {
    if (wParam != DBT_DEVICEARRIVAL && wParam != DBT_DEVICEREMOVECOMPLETE) return;
    if (!lParam) return;

    const auto* header = reinterpret_cast<const DEV_BROADCAST_HDR*>(lParam);
    if (header->dbch_devicetype != DBT_DEVTYP_DEVICEINTERFACE) return;
    if (header->dbch_size < offsetof(DEV_BROADCAST_DEVICEINTERFACE_W, dbcc_name) + sizeof(wchar_t)) {
        return;
    }

    const auto* device = reinterpret_cast<const DEV_BROADCAST_DEVICEINTERFACE_W*>(lParam);
    const std::wstring path = device->dbcc_name;
    if (wParam == DBT_DEVICEARRIVAL) {
        OnDeviceArrival(path);
    } else {
        OnDeviceRemoval(path);
    }
}

void KnobProvisioner::OnDeviceArrival(const std::wstring& devicePath) {
    if (!IsRunning() || devicePath.empty()) return;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_present.insert(devicePath).second) {
            // Newly seen interface: queue an arrival event.
            m_queue.push_back(Event{EventKind::Arrive, devicePath});
        }
        // Duplicate arrival notifications (composite devices emit one per
        // interface, and re-enumeration can repeat them) are dropped here.
    }
    m_cv.notify_all();
}

void KnobProvisioner::OnDeviceRemoval(const std::wstring& devicePath) {
    if (!IsRunning() || devicePath.empty()) return;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_present.erase(devicePath);  // immediately invalidates in-flight attempts
        m_queue.push_back(Event{EventKind::Remove, devicePath});
    }
    m_cv.notify_all();  // wake retry waits so stale work aborts promptly
}

// ---------------------------------------------------------------------------
// Worker thread
// ---------------------------------------------------------------------------

void KnobProvisioner::WorkerLoop() {
    for (;;) {
        Event event;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_cv.wait(lock, [this] { return m_stop || !m_queue.empty(); });
            if (m_stop) break;
            event = m_queue.front();
            m_queue.pop_front();
        }
        HandleEvent(event);
    }
}

void KnobProvisioner::Enqueue(Event event, bool invalidateInFlight) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_running || m_stop) return;
        if (invalidateInFlight) ++m_epoch;
        m_queue.push_back(std::move(event));
    }
    m_cv.notify_all();
}

void KnobProvisioner::HandleEvent(const Event& event) {
    switch (event.kind) {
        case EventKind::Scan:
            HandleScan(nullptr, nullptr);
            break;
        case EventKind::Arrive:
            HandleArrival(event.path);
            break;
        case EventKind::Remove:
            HandleRemoval(event.path);
            break;
        case EventKind::Reconfig: {
            bool enabled = false;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                enabled = m_config.enabled;
            }
            if (enabled) {
                HandleScan(nullptr, nullptr);
            } else {
                HandleDisable();
            }
            break;
        }
        case EventKind::Reapply: {
            const std::wstring detail = L"Configured bindings reapplied (USB writes confirmed)";
            KnobBindingSet bindings = CurrentBindings();
            HandleScan(&bindings, &detail);
            break;
        }
        case EventKind::Restore: {
            const std::wstring detail =
                L"Factory media bindings written (payloads not yet hardware-validated)";
            KnobBindingSet bindings = FactoryMediaBindings();
            HandleScan(&bindings, &detail);
            break;
        }
        case EventKind::Shutdown:
            break;
    }
    FlushNotify();
}

KnobBindingSet KnobProvisioner::CurrentBindings() const {
    KnobConfig config;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        config = m_config;
    }
    const KnobBindingSet defaults = DefaultWindowsBindings();
    KnobBindingSet set = defaults;
    uint8_t mods = 0, key = 0;
    if (ParseShortcut(config.counterClockwise, mods, key)) {
        set.counterClockwise.modifiers = mods;
        set.counterClockwise.key = key;
    } else {
        LOG_WARN("Knob: unparseable CCW shortcut '%ws', using default",
                 config.counterClockwise.c_str());
    }
    if (ParseShortcut(config.push, mods, key)) {
        set.push.modifiers = mods;
        set.push.key = key;
    } else {
        LOG_WARN("Knob: unparseable push shortcut '%ws', using default", config.push.c_str());
    }
    if (ParseShortcut(config.clockwise, mods, key)) {
        set.clockwise.modifiers = mods;
        set.clockwise.key = key;
    } else {
        LOG_WARN("Knob: unparseable CW shortcut '%ws', using default", config.clockwise.c_str());
    }
    return set;
}

// ---------------------------------------------------------------------------
// Provisioning
// ---------------------------------------------------------------------------

void KnobProvisioner::HandleScan(const KnobBindingSet* explicitBindings,
                                 const std::wstring* successDetail) {
    const auto descriptors = m_transport->Enumerate();

    std::vector<HidDeviceDescriptor> matches;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_present.clear();
        m_matched.clear();
        m_handled.clear();
        for (const auto& descriptor : descriptors) {
            m_present.insert(descriptor.devicePath);
            m_handled.insert(descriptor.devicePath);
            if (CheckDevice(descriptor.vendorId, descriptor.productId, descriptor.product,
                            descriptor.usagePage, descriptor.usage,
                            descriptor.outputReportLength) == DeviceCompatibility::Compatible) {
                m_matched.insert(descriptor.devicePath);
                matches.push_back(descriptor);
            }
        }
        m_status.devicePresent = !matches.empty();
    }

    const bool explicitAction = explicitBindings != nullptr;
    bool enabled = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        enabled = m_config.enabled;
    }

    if (!enabled && !explicitAction) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_status.state = KnobProgramState::Disabled;
        m_status.detail = m_status.devicePresent
                              ? L"Device connected; automatic programming is off"
                              : L"Integration disabled";
        PublishLocked();
        return;
    }

    if (matches.empty()) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_status.state = enabled ? KnobProgramState::Searching : KnobProgramState::Disabled;
        m_status.detail = L"Device not found";
        PublishLocked();
        return;
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_status.state = KnobProgramState::Provisioning;
        m_status.detail = L"Writing configuration reports";
        PublishLocked();
    }

    const KnobBindingSet bindings =
        explicitBindings ? *explicitBindings : CurrentBindings();
    const uint64_t epoch = m_epoch.load();

    bool allOk = true;
    bool cancelled = false;
    std::wstring failDetail;
    for (const auto& match : matches) {
        std::wstring detail;
        const AttemptResult result = TryProvision(match.devicePath, bindings, epoch, detail);
        if (result == AttemptResult::Cancelled) {
            cancelled = true;
            break;
        }
        if (result == AttemptResult::Failed) {
            allOk = false;
            if (failDetail.empty()) failDetail = detail;
        }
    }
    if (cancelled) return;  // the cancelling event will set the final state

    std::lock_guard<std::mutex> lock(m_mutex);
    if (allOk) {
        m_status.state = KnobProgramState::Provisioned;
        m_status.detail = successDetail ? *successDetail
                                        : L"Configured (3 USB writes confirmed; no readback)";
        ++m_status.provisionCount;
    } else {
        m_status.state = KnobProgramState::Failed;
        m_status.detail = failDetail.empty() ? L"Programming failed" : failDetail;
    }
    PublishLocked();
}

void KnobProvisioner::HandleArrival(const std::wstring& path) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_present.insert(path);  // heal any scan/enumeration race
        if (m_handled.count(path)) return;  // duplicate notification
        m_handled.insert(path);
    }

    bool enabled = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        enabled = m_config.enabled;
    }

    if (!enabled) {
        // Report presence only; never open or write while disabled.
        const auto descriptors = m_transport->Enumerate();
        for (const auto& descriptor : descriptors) {
            if (!PathsEqual(descriptor.devicePath, path)) continue;
            if (CheckDevice(descriptor.vendorId, descriptor.productId, descriptor.product,
                            descriptor.usagePage, descriptor.usage,
                            descriptor.outputReportLength) == DeviceCompatibility::Compatible) {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_matched.insert(path);
                m_status.devicePresent = true;
                m_status.state = KnobProgramState::Disabled;
                m_status.detail = L"Device connected; automatic programming is off";
                PublishLocked();
            }
            break;
        }
        return;
    }

    std::wstring failDetail;
    const KnobBindingSet bindings = CurrentBindings();
    const uint64_t epoch = m_epoch.load();
    const AttemptResult result = TryProvision(path, bindings, epoch, failDetail);

    std::lock_guard<std::mutex> lock(m_mutex);
    if (result == AttemptResult::Ok) {
        m_status.state = KnobProgramState::Provisioned;
        m_status.detail = L"Configured (3 USB writes confirmed; no readback)";
        ++m_status.provisionCount;
        PublishLocked();
    } else if (result == AttemptResult::Failed) {
        m_status.state = KnobProgramState::Failed;
        m_status.detail = failDetail.empty() ? L"Programming failed" : failDetail;
        PublishLocked();
    }
    // Skipped (not our interface) and Cancelled (device gone / config
    // changed): leave the status to the event that caused it.
}

void KnobProvisioner::HandleRemoval(const std::wstring& path) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const bool wasMatched = m_matched.erase(path) > 0;
    m_handled.erase(path);
    if (!wasMatched) {
        PublishLocked();  // presence bookkeeping may still have changed
        return;
    }
    m_status.devicePresent = !m_matched.empty();
    if (!m_config.enabled) {
        m_status.state = KnobProgramState::Disabled;
        m_status.detail = L"Integration disabled";
    } else if (m_status.state == KnobProgramState::Provisioned ||
               m_status.state == KnobProgramState::Provisioning) {
        m_status.state = KnobProgramState::Searching;
        m_status.detail = L"Device removed";
    }
    PublishLocked();
}

void KnobProvisioner::HandleDisable() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_status.state = KnobProgramState::Disabled;
    m_status.detail = L"Integration disabled; no automatic programming";
    PublishLocked();
}

KnobProvisioner::AttemptResult KnobProvisioner::TryProvision(const std::wstring& path,
                                                             const KnobBindingSet& bindings,
                                                             uint64_t epoch,
                                                             std::wstring& failDetail) {
    for (size_t attempt = 0;; ++attempt) {
        if (IsCancelled(epoch, path)) return AttemptResult::Cancelled;

        // Resolve the interface path to a validated descriptor. The device
        // may not be ready yet right after a KVM switch, so a missing entry
        // is retried with bounded delays.
        std::optional<HidDeviceDescriptor> descriptor;
        const auto descriptors = m_transport->Enumerate();
        for (const auto& candidate : descriptors) {
            if (PathsEqual(candidate.devicePath, path)) {
                descriptor = candidate;
                break;
            }
        }
        if (!descriptor) {
            failDetail = L"Configuration interface not ready";
            const RetryOutcome outcome = WaitBeforeRetry(attempt, epoch, path);
            if (outcome == RetryOutcome::Cancelled) return AttemptResult::Cancelled;
            if (outcome == RetryOutcome::Exhausted) return AttemptResult::Failed;
            continue;
        }

        const DeviceCompatibility compat =
            CheckDevice(descriptor->vendorId, descriptor->productId, descriptor->product,
                        descriptor->usagePage, descriptor->usage,
                        descriptor->outputReportLength);
        if (compat != DeviceCompatibility::Compatible) {
            // Another interface of the same composite device (or an unrelated
            // product): never send commands, never report a failure.
            return AttemptResult::Skipped;
        }

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_matched.insert(path);
            m_status.devicePresent = true;
            if (m_status.state != KnobProgramState::Provisioning) {
                m_status.state = KnobProgramState::Provisioning;
                m_status.detail = L"Writing configuration reports";
                PublishLocked();
            }
        }

        auto connection = m_transport->Open(*descriptor);
        if (!connection) {
            failDetail = L"Could not open configuration interface";
            const RetryOutcome outcome = WaitBeforeRetry(attempt, epoch, path);
            if (outcome == RetryOutcome::Cancelled) return AttemptResult::Cancelled;
            if (outcome == RetryOutcome::Exhausted) return AttemptResult::Failed;
            continue;
        }

        bool writesOk = true;
        const KnobBinding* sequence[] = {&bindings.counterClockwise, &bindings.push,
                                         &bindings.clockwise};
        for (const KnobBinding* binding : sequence) {
            const std::vector<uint8_t> report =
                EncodeOutputReport(*binding, descriptor->outputReportLength);
            if (report.empty() || !connection->WriteReport(report.data(), report.size())) {
                writesOk = false;
                failDetail = L"Output report write failed";
                break;
            }
            if (IsCancelled(epoch, path)) {
                connection.reset();  // release the handle before aborting
                return AttemptResult::Cancelled;
            }
        }
        connection.reset();  // never keep a permanent handle after programming

        if (writesOk) return AttemptResult::Ok;

        const RetryOutcome outcome = WaitBeforeRetry(attempt, epoch, path);
        if (outcome == RetryOutcome::Cancelled) return AttemptResult::Cancelled;
        if (outcome == RetryOutcome::Exhausted) return AttemptResult::Failed;
    }
}

KnobProvisioner::RetryOutcome KnobProvisioner::WaitBeforeRetry(size_t attempt, uint64_t epoch,
                                                               const std::wstring& path) {
    if (attempt >= m_delays.ms.size()) return RetryOutcome::Exhausted;
    std::unique_lock<std::mutex> lock(m_mutex);
    const bool interrupted = m_cv.wait_for(
        lock, std::chrono::milliseconds(m_delays.ms[attempt]), [this, epoch, &path] {
            return m_stop || m_epoch.load() != epoch ||
                   m_present.find(path) == m_present.end();
        });
    return interrupted ? RetryOutcome::Cancelled : RetryOutcome::Retry;
}

bool KnobProvisioner::IsCancelled(uint64_t epoch, const std::wstring& path) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_stop || m_epoch.load() != epoch || m_present.find(path) == m_present.end();
}

// ---------------------------------------------------------------------------
// Status
// ---------------------------------------------------------------------------

void KnobProvisioner::PublishLocked() {
    ++m_status.revision;
    m_notifyPending = true;
}

void KnobProvisioner::FlushNotify() {
    HWND window = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_notifyPending) return;
        m_notifyPending = false;
        window = m_notifyWnd;
    }
    if (window) PostMessageW(window, WM_APP_KNOB_STATUS, 0, 0);
}

KnobStatus KnobProvisioner::GetStatus() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_status;
}

}  // namespace VirtualOverlay::Knob
