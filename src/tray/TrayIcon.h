#pragma once

#include <windows.h>
#include <shellapi.h>
#include <functional>
#include <string>

namespace VirtualOverlay {

// Custom messages for tray icon lifecycle and callbacks
constexpr UINT WM_APP_INIT_TRAY = WM_APP + 1;
constexpr UINT WM_TRAYICON = WM_USER + 300;
constexpr UINT TIMER_TRAY_RETRY = 200;
constexpr UINT TIMER_TRAY_PROMOTE = 201;

// Menu item IDs
constexpr UINT IDM_TRAY_SETTINGS = 1001;
constexpr UINT IDM_TRAY_ABOUT = 1002;
constexpr UINT IDM_TRAY_EXIT = 1003;
constexpr UINT IDM_TRAY_AUTOSTART = 1004;
// Per-monitor flip items use IDM_TRAY_FLIP_BASE + monitor index.
constexpr UINT IDM_TRAY_FLIP_BASE = 1100;
constexpr UINT IDM_TRAY_FLIP_MAX = 32;

// Presenter menu item IDs
constexpr UINT IDM_TRAY_PRES_TOGGLE = 1200;
constexpr UINT IDM_TRAY_PRES_PAUSE  = 1201;
constexpr UINT IDM_TRAY_PRES_RESET  = 1202;
constexpr UINT IDM_TRAY_PRES_PASTE  = 1203;
constexpr UINT IDM_TRAY_PRES_LOAD   = 1204;
constexpr UINT IDM_TRAY_PRES_MIC_BASE = 1220;
constexpr UINT IDM_TRAY_PRES_MIC_MAX  = 32;

// Tray icon manager
class TrayIcon {
public:
    static TrayIcon& Instance();

    // Lifecycle
    bool Init(HINSTANCE hInstance, HWND hParentWnd);
    void Shutdown();
    bool IsInitialized() const { return m_initialized; }

    // Show/hide tray icon
    void Show();
    void Hide();
    void Restore();
    void OnRetryTimer();
    void OnPromoteTimer();
    bool IsVisible() const { return m_visible; }

    // Resolves the ExecutablePath stored by Explorer under
    // HKCU\Control Panel\NotifyIconSettings to a plain path. Installed
    // applications are stored in known-folder GUID form, e.g.
    // "{6D809377-6AF0-444B-8957-A3773F02200E}\VirtualOverlay\virtual-overlay.exe",
    // while a development build is stored as a literal path. Both forms must be
    // resolved before they can be compared. Returns false when the value cannot
    // be resolved.
    static bool ResolveNotifyIconExecutablePath(const std::wstring& stored, std::wstring& resolved);

    // Update tooltip
    void SetTooltip(const wchar_t* tooltip);

    // Handle tray message (called from WndProc)
    void HandleMessage(WPARAM wParam, LPARAM lParam);

    // Callbacks
    using MenuCallback = std::function<void()>;
    using FlipCallback = std::function<void(const std::wstring&)>;
    using FlipStateQuery = std::function<bool(const std::wstring&)>;
    void SetSettingsCallback(MenuCallback callback) { m_onSettings = callback; }
    void SetAboutCallback(MenuCallback callback) { m_onAbout = callback; }
    void SetExitCallback(MenuCallback callback) { m_onExit = callback; }
    void SetFlipToggleCallback(FlipCallback callback) { m_onFlipToggle = callback; }
    void SetFlipStateQuery(FlipStateQuery callback) { m_isFlipped = callback; }

private:
    TrayIcon();
    ~TrayIcon();
    TrayIcon(const TrayIcon&) = delete;
    TrayIcon& operator=(const TrayIcon&) = delete;

    // Show context menu
    bool AddIcon();
    void ShowContextMenu();
    void BuildContextMenu();

    // Auto-start helpers
    bool IsAutoStartEnabled();
    void SetAutoStart(bool enable);

    // Members
    HINSTANCE m_hInstance = nullptr;
    HWND m_hParentWnd = nullptr;
    NOTIFYICONDATAW m_nid = {};
    HMENU m_hMenu = nullptr;
    bool m_initialized = false;
    bool m_visible = false;
    static constexpr int MAX_TRAY_RETRIES = 10;
    static constexpr UINT TRAY_RETRY_INTERVAL_MS = 1000;
    // Once the quick retries are exhausted the icon is still retried, just far
    // less often. The notification area may simply not be ready yet (autostart
    // at logon, slow shell start), and giving up permanently leaves the user
    // with no icon for the rest of the session.
    static constexpr UINT TRAY_RETRY_SLOW_INTERVAL_MS = 30000;
    static constexpr int MAX_PROMOTE_RETRIES = 10;
    int m_addRetryCount = 0;
    int m_promoteRetryCount = 0;

    // Callbacks
    MenuCallback m_onSettings;
    MenuCallback m_onAbout;
    MenuCallback m_onExit;
    FlipCallback m_onFlipToggle;
    FlipStateQuery m_isFlipped;
};

}  // namespace VirtualOverlay
