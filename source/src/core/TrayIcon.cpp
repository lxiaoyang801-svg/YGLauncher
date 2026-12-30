#include "core/TrayIcon.h"

namespace sonic {

TrayIcon::TrayIcon() {
    m_taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");
}

TrayIcon::~TrayIcon() {
    Destroy();
    if (m_icon) {
        DestroyIcon(m_icon);
        m_icon = nullptr;
    }
}

HICON TrayIcon::CreateDefaultAppIcon() {
    // 统一从 YGLauncher.exe 内嵌图标资源 (ID=101, resources/app.ico) 加载，按当前屏幕 DPI 匹配精确尺寸帧（16/20/24/32）
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    int cx = GetSystemMetrics(SM_CXSMICON);
    int cy = GetSystemMetrics(SM_CYSMICON);
    HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
    if (hUser32) {
        using GetDpiForSystemFn = UINT(WINAPI*)();
        using GetSystemMetricsForDpiFn = int(WINAPI*)(int, UINT);
        auto fnDpi = reinterpret_cast<GetDpiForSystemFn>(GetProcAddress(hUser32, "GetDpiForSystem"));
        auto fnMetrics = reinterpret_cast<GetSystemMetricsForDpiFn>(GetProcAddress(hUser32, "GetSystemMetricsForDpi"));
        if (fnDpi && fnMetrics) {
            UINT dpi = fnDpi();
            if (dpi >= 96) {
                cx = fnMetrics(SM_CXSMICON, dpi);
                cy = fnMetrics(SM_CYSMICON, dpi);
            }
        }
    }
    HICON hIcon = static_cast<HICON>(LoadImageW(
        hInst, MAKEINTRESOURCEW(101), IMAGE_ICON,
        cx, cy, LR_DEFAULTCOLOR));
    if (hIcon) return hIcon;
    return LoadIconW(nullptr, IDI_APPLICATION);
}

bool TrayIcon::Create(HWND ownerHwnd, const std::wstring& tooltip) {
    m_hwnd = ownerHwnd;
    m_tooltip = tooltip;
    if (!m_icon) {
        m_icon = CreateDefaultAppIcon();
    }

    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = m_hwnd;
    nid.uID = kTrayIconId;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = kTrayCallbackMsg;
    nid.hIcon = m_icon;
    wcsncpy_s(nid.szTip, m_tooltip.c_str(), _TRUNCATE);

    m_created = Shell_NotifyIconW(NIM_ADD, &nid) == TRUE;
    return m_created;
}

void TrayIcon::UpdateTooltip(const std::wstring& tooltip) {
    m_tooltip = tooltip;
    if (!m_created || !m_hwnd) return;
    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = m_hwnd;
    nid.uID = kTrayIconId;
    nid.uFlags = NIF_TIP;
    wcsncpy_s(nid.szTip, m_tooltip.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void TrayIcon::Recreate() {
    if (!m_hwnd) return;
    m_created = false;
    Create(m_hwnd, m_tooltip);
}

void TrayIcon::Destroy() {
    if (!m_created || !m_hwnd) return;
    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = m_hwnd;
    nid.uID = kTrayIconId;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    m_created = false;
}

} // namespace sonic
