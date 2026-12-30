#pragma once

#include <windows.h>
#include <shellapi.h>
#include <string>

namespace sonic {

// 系统托盘图标管理：支持资源管理器重启（TaskbarCreated）后自动重建
class TrayIcon {
public:
    static constexpr UINT kTrayCallbackMsg = WM_APP + 101;
    static constexpr UINT kTrayIconId = 1;

    TrayIcon();
    ~TrayIcon();

    bool Create(HWND ownerHwnd, const std::wstring& tooltip);
    void UpdateTooltip(const std::wstring& tooltip);
    void Recreate(); // 收到 TaskbarCreated 时调用
    void Destroy();

    UINT GetTaskbarCreatedMessage() const { return m_taskbarCreatedMsg; }
    HICON GetAppIcon() const { return m_icon; }

private:
    HICON CreateDefaultAppIcon();

    HWND m_hwnd = nullptr;
    HICON m_icon = nullptr;
    std::wstring m_tooltip;
    UINT m_taskbarCreatedMsg = 0;
    bool m_created = false;
};

} // namespace sonic
