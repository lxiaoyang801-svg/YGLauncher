#include "ui/SettingsWindow.h"
#include "core/ShellHelper.h"
#include "ui/Dialogs.h"
#include "ui/Theme.h"

#include <d2d1.h>
#include <dwrite.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <windowsx.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>

#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMWCP_ROUND
#define DWMWCP_ROUND 2
#endif
#ifndef WM_DPICHANGED
#define WM_DPICHANGED 0x02E0
#endif

namespace sonic {

using Microsoft::WRL::ComPtr;

namespace {

constexpr const wchar_t* kSettingsWndClass = L"YGLauncherSettingsCenter";
constexpr int kTitleEditCtrlId = 4101;
constexpr float kWndW = 500.0f;
constexpr float kWndH = 600.0f;
constexpr float kHeaderH = 40.0f;
constexpr float kNavBarH = 38.0f;
constexpr float kBodyTop = kHeaderH + kNavBarH;

enum CtrlId : int {
    kCtrlNone = 0,
    kCtrlToggleHotkey,
    kCtrlAutoStart,
    kCtrlRunAsAdmin,
    kCtrlAlwaysOnTop,
    kCtrlHideOnFullscreen,
    kCtrlAutoDockHide,
    kCtrlSnapToEdge,

    kCtrlSliderOpacity,
    kCtrlThemeMode,       // param: 0/1/2
    kCtrlGroupPos,        // param: 0/1
    kCtrlResetGeometry,
    kCtrlIconSize,        // param: 0/1/2/3
    kCtrlSliderSpacing,
    kCtrlViewMode,        // param: 0/1
    kCtrlPickBgImage,
    kCtrlClearBgImage,
    kCtrlSliderBgBlur,
    kCtrlSliderBgOpacity,
    kCtrlSortMode,        // param: 0/1/2

    kCtrlDoubleClick,
    kCtrlHideAfterLaunch,
    kCtrlHoverSwitchGroup,

    kCtrlImportPlugin,
    kCtrlReloadPlugins,
    kCtrlOpenPluginsDir,
    kCtrlPluginDisplayMode, // param: 0=图标+名称, 1=仅图标, 2=不显示
    kCtrlPluginToggleEnable,// param: plugin index（启用/禁用插件）
    kCtrlPluginToggleShow,  // param: plugin index（一键切换显示/隐藏）
    kCtrlPluginEditMeta,    // param: plugin index（插件设置：名称与图标）
    kCtrlPluginHotkey,      // param: plugin index
    kCtrlPluginClearHk,     // param: plugin index
    kCtrlPluginUninstall,   // param: plugin index

    kCtrlExportConfig,
    kCtrlImportConfig,
    kCtrlOpenDataDir,
    kCtrlResetAllSettings
};

D2D1_COLOR_F Hex(uint32_t rgb, float a = 1.0f) {
    return D2D1::ColorF(
        static_cast<float>((rgb >> 16) & 0xFF) / 255.0f,
        static_cast<float>((rgb >> 8) & 0xFF) / 255.0f,
        static_cast<float>(rgb & 0xFF) / 255.0f, a);
}

bool PtInD2D(float x, float y, const D2D1_RECT_F& r) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

} // namespace

struct SettingsWindow::D2DState {
    ComPtr<ID2D1Factory> factory;
    ComPtr<IDWriteFactory> dwrite;
    ComPtr<ID2D1HwndRenderTarget> rt;
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<IDWriteTextFormat> fmtHeader;
    ComPtr<IDWriteTextFormat> fmtNav;
    ComPtr<IDWriteTextFormat> fmtSection;
    ComPtr<IDWriteTextFormat> fmtLabel;
    ComPtr<IDWriteTextFormat> fmtSub;
    ComPtr<IDWriteTextFormat> fmtBtn;

    bool Ensure(HWND hwnd, UINT dpi) {
        if (rt) return true;
        if (!factory) {
            if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.GetAddressOf()))) return false;
        }
        if (!dwrite) {
            if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                           reinterpret_cast<IUnknown**>(dwrite.GetAddressOf())))) return false;
            auto mk = [&](float sz, DWRITE_FONT_WEIGHT wt, DWRITE_TEXT_ALIGNMENT al, ComPtr<IDWriteTextFormat>& out) {
                dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, wt,
                                         DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                         sz, L"zh-CN", &out);
                if (out) {
                    out->SetTextAlignment(al);
                    out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                    ComPtr<IDWriteInlineObject> ell;
                    if (SUCCEEDED(dwrite->CreateEllipsisTrimmingSign(out.Get(), &ell))) {
                        DWRITE_TRIMMING tr = { DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
                        out->SetTrimming(&tr, ell.Get());
                    }
                }
            };
            mk(14.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, fmtHeader);
            mk(13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER,  fmtNav);
            mk(13.0f, DWRITE_FONT_WEIGHT_BOLD,      DWRITE_TEXT_ALIGNMENT_LEADING, fmtSection);
            mk(12.5f, DWRITE_FONT_WEIGHT_NORMAL,    DWRITE_TEXT_ALIGNMENT_LEADING, fmtLabel);
            mk(11.0f, DWRITE_FONT_WEIGHT_NORMAL,    DWRITE_TEXT_ALIGNMENT_LEADING, fmtSub);
            mk(11.5f, DWRITE_FONT_WEIGHT_MEDIUM,    DWRITE_TEXT_ALIGNMENT_CENTER,  fmtBtn);
        }

        RECT rc = {};
        GetClientRect(hwnd, &rc);
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE);
        props.dpiX = static_cast<float>(dpi);
        props.dpiY = static_cast<float>(dpi);
        if (FAILED(factory->CreateHwndRenderTarget(
                props,
                D2D1::HwndRenderTargetProperties(hwnd, D2D1::SizeU(
                    std::max<UINT32>(1, rc.right - rc.left),
                    std::max<UINT32>(1, rc.bottom - rc.top))),
                &rt))) {
            return false;
        }
        rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
        rt->CreateSolidColorBrush(Hex(0x000000), &brush);
        return true;
    }

    void Discard() {
        brush.Reset();
        rt.Reset();
    }
};

SettingsWindow::SettingsWindow() : m_d2d(new D2DState()) {}

SettingsWindow::~SettingsWindow() {
    Close();
    if (m_editFont) {
        DeleteObject(m_editFont);
        m_editFont = nullptr;
    }
    delete m_d2d;
    m_d2d = nullptr;
}

UINT SettingsWindow::QueryDpi(HWND hwnd) const {
    HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
    if (hUser32 && hwnd) {
        using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
        auto fn = reinterpret_cast<GetDpiForWindowFn>(GetProcAddress(hUser32, "GetDpiForWindow"));
        if (fn) {
            UINT d = fn(hwnd);
            if (d >= 96) return d;
        }
    }
    HDC hdc = GetDC(nullptr);
    UINT d = static_cast<UINT>(GetDeviceCaps(hdc, LOGPIXELSY));
    ReleaseDC(nullptr, hdc);
    return d >= 96 ? d : 96;
}

void SettingsWindow::OpenOrFocus(HWND ownerHwnd, AppConfig* config, PluginManager* plugins, const Callbacks& cb) {
    m_owner = ownerHwnd;
    m_config = config;
    m_plugins = plugins;
    m_cb = cb;
    m_autoStart = ShellHelper::IsAutoStartEnabled();
    m_recordingMode = 0;

    if (m_hwnd && IsWindow(m_hwnd)) {
        if (m_titleEdit && m_config) {
            SetWindowTextW(m_titleEdit, m_config->appTitle.c_str());
        }
        ApplyOpacity();
        RebuildLayout();
        if (IsIconic(m_hwnd)) ShowWindow(m_hwnd, SW_RESTORE);
        // 若当前窗口不在任意屏幕工作区内，自动居中找回
        RECT curRc = {};
        GetWindowRect(m_hwnd, &curRc);
        HMONITOR hMon = MonitorFromRect(&curRc, MONITOR_DEFAULTTONULL);
        if (!hMon) {
            RECT work = {};
            SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
            int w = curRc.right - curRc.left;
            int h = curRc.bottom - curRc.top;
            int nx = work.left + ((work.right - work.left) - w) / 2;
            int ny = work.top + ((work.bottom - work.top) - h) / 2;
            SetWindowPos(m_hwnd, HWND_TOPMOST, nx, ny, 0, 0, SWP_NOSIZE | SWP_SHOWWINDOW);
        } else {
            SetWindowPos(m_hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        }
        ShowWindow(m_hwnd, SW_SHOW);
        SetForegroundWindow(m_hwnd);
        InvalidateRect(m_hwnd, nullptr, FALSE);
        return;
    }

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc = {};
    if (!GetClassInfoExW(hInst, kSettingsWndClass, &wc)) {
        wc.cbSize = sizeof(wc);
        wc.style = CS_DROPSHADOW;
        wc.lpfnWndProc = &SettingsWindow::StaticWndProc;
        wc.hInstance = hInst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kSettingsWndClass;
        RegisterClassExW(&wc);
    }

    m_dpi = QueryDpi(ownerHwnd);
    int wPx = static_cast<int>(std::round(DipToPx(kWndW)));
    int hPx = static_cast<int>(std::round(DipToPx(kWndH)));

    RECT work = {};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int xPx = work.left + ((work.right - work.left) - wPx) / 2;
    int yPx = work.top + ((work.bottom - work.top) - hPx) / 2;
    if (ownerHwnd && IsWindowVisible(ownerHwnd)) {
        RECT orc = {};
        GetWindowRect(ownerHwnd, &orc);
        // 仅当主窗口处于屏幕工作区可见范围内时才贴着主窗口放置，否则居中
        if (orc.right > work.left + 40 && orc.left < work.right - 40 &&
            orc.bottom > work.top + 40 && orc.top < work.bottom - 40) {
            if (orc.right + 16 + wPx <= work.right) {
                xPx = orc.right + 16;
                yPx = std::clamp(static_cast<int>(orc.top), static_cast<int>(work.top), static_cast<int>(work.bottom - hPx));
            } else if (orc.left - 16 - wPx >= work.left) {
                xPx = orc.left - 16 - wPx;
                yPx = std::clamp(static_cast<int>(orc.top), static_cast<int>(work.top), static_cast<int>(work.bottom - hPx));
            }
        }
    }

    // WS_EX_TOOLWINDOW 不出现在任务栏；owner 传 nullptr 避免主窗口隐藏到托盘时连带隐藏设置窗口
    m_hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        kSettingsWndClass, L"设置",
        WS_POPUP | WS_CLIPCHILDREN | WS_VISIBLE,
        xPx, yPx, wPx, hPx,
        nullptr, nullptr, hInst, this);
    if (m_hwnd) {
        SetForegroundWindow(m_hwnd);
    }
}

void SettingsWindow::ApplyOpacity() {
    if (!m_hwnd || !m_config) return;
    BYTE alpha = static_cast<BYTE>(std::clamp(m_config->windowOpacity, 40, 100) * 255 / 100);
    LONG_PTR exStyle = GetWindowLongPtrW(m_hwnd, GWL_EXSTYLE);
    if (alpha < 255) {
        if (!(exStyle & WS_EX_LAYERED)) {
            SetWindowLongPtrW(m_hwnd, GWL_EXSTYLE, exStyle | WS_EX_LAYERED);
        }
        SetLayeredWindowAttributes(m_hwnd, 0, alpha, LWA_ALPHA);
    } else if (exStyle & WS_EX_LAYERED) {
        SetLayeredWindowAttributes(m_hwnd, 0, 255, LWA_ALPHA);
        SetWindowLongPtrW(m_hwnd, GWL_EXSTYLE, exStyle & ~WS_EX_LAYERED);
    }
}

void SettingsWindow::RefreshView() {
    if (!m_hwnd || !IsWindow(m_hwnd)) return;
    ApplyOpacity();
    if (m_titleEdit && m_config) {
        int len = GetWindowTextLengthW(m_titleEdit);
        std::wstring cur(len, L'\0');
        if (len > 0) GetWindowTextW(m_titleEdit, &cur[0], len + 1);
        if (cur != m_config->appTitle) {
            SetWindowTextW(m_titleEdit, m_config->appTitle.c_str());
        }
    }
    RebuildLayout();
    InvalidateRect(m_hwnd, nullptr, FALSE);
    if (m_titleEdit) InvalidateRect(m_titleEdit, nullptr, TRUE);
}

void SettingsWindow::Close() {
    if (m_hwnd && IsWindow(m_hwnd)) {
        DestroyWindow(m_hwnd);
    }
    m_hwnd = nullptr;
    m_titleEdit = nullptr;
    if (m_d2d) m_d2d->Discard();
    SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
}

void SettingsWindow::RebuildLayout() {
    m_controls.clear();
    m_rcClose = D2D1::RectF(kWndW - 38.0f, 6.0f, kWndW - 8.0f, 34.0f);

    float navW = (kWndW - 24.0f) / 5.0f;
    for (int i = 0; i < 5; ++i) {
        m_rcNav[i] = D2D1::RectF(12.0f + i * navW + 3.0f, kHeaderH + 5.0f,
                                 12.0f + (i + 1) * navW - 3.0f, kHeaderH + kNavBarH - 5.0f);
    }

    float y = 12.0f;
    const float rightEdge = kWndW - 24.0f;
    const float rowH = 38.0f;

    auto addToggle = [&](int id, float rowY) {
        m_controls.push_back({ id, 0, D2D1::RectF(rightEdge - 42.0f, rowY + 8.0f, rightEdge, rowY + 30.0f) });
    };
    auto addSegments = [&](int id, int count, float segW, float rowY) {
        float totalW = count * segW + (count - 1) * 4.0f;
        float sx = rightEdge - totalW;
        for (int i = 0; i < count; ++i) {
            m_controls.push_back({ id, i, D2D1::RectF(sx + i * (segW + 4.0f), rowY + 5.0f,
                                                      sx + i * (segW + 4.0f) + segW, rowY + 31.0f) });
        }
    };
    auto addSlider = [&](int id, float rowY) {
        m_controls.push_back({ id, 0, D2D1::RectF(rightEdge - 190.0f, rowY + 8.0f, rightEdge - 42.0f, rowY + 30.0f) });
    };

    // ==================== 0. 基础 ====================
    m_sectionY[0] = y;
    y += 30.0f;
    // 呼出快捷键
    m_controls.push_back({ kCtrlToggleHotkey, 0, D2D1::RectF(rightEdge - 150.0f, y + 5.0f, rightEdge, y + 31.0f) });
    y += rowH;
    addToggle(kCtrlAutoStart, y);        y += rowH;
    addToggle(kCtrlRunAsAdmin, y);       y += rowH;
    addToggle(kCtrlAlwaysOnTop, y);      y += rowH;
    addToggle(kCtrlHideOnFullscreen, y); y += rowH;
    addToggle(kCtrlAutoDockHide, y);     y += rowH;
    addToggle(kCtrlSnapToEdge, y);       y += rowH + 14.0f;

    // ==================== 1. 界面 ====================
    m_sectionY[1] = y;
    y += 30.0f;
    // 自定义标题输入框（与上方“呼出快捷键”保持一致的圆角尺寸）
    m_rcTitleEditContent = D2D1::RectF(rightEdge - 150.0f, y + 5.0f, rightEdge, y + 31.0f);
    y += rowH;
    // 界面透明度
    addSlider(kCtrlSliderOpacity, y);    y += rowH;
    // 界面风格（浅色/深色/跟随系统）
    addSegments(kCtrlThemeMode, 3, 66.0f, y); y += rowH;
    // 分组显示（上方/左侧）
    addSegments(kCtrlGroupPos, 2, 66.0f, y);  y += rowH;
    // 界面恢复
    m_controls.push_back({ kCtrlResetGeometry, 0, D2D1::RectF(rightEdge - 130.0f, y + 5.0f, rightEdge, y + 31.0f) });
    y += rowH;
    // 图标大小（小/标准/大/超大）
    addSegments(kCtrlIconSize, 4, 48.0f, y);  y += rowH;
    // 项目间距
    addSlider(kCtrlSliderSpacing, y);    y += rowH;
    // 展示方式（平铺/列表）
    addSegments(kCtrlViewMode, 2, 66.0f, y);  y += rowH;
    // 皮肤背景（选择图片 + 清除）
    m_controls.push_back({ kCtrlPickBgImage,  0, D2D1::RectF(rightEdge - 146.0f, y + 5.0f, rightEdge - 66.0f, y + 31.0f) });
    m_controls.push_back({ kCtrlClearBgImage, 0, D2D1::RectF(rightEdge - 60.0f,  y + 5.0f, rightEdge,         y + 31.0f) });
    y += rowH;
    // 背景模糊度 & 背景透明度
    addSlider(kCtrlSliderBgBlur, y);     y += rowH;
    addSlider(kCtrlSliderBgOpacity, y);  y += rowH;
    // 项目排序（拖动/名称/启动次数）
    addSegments(kCtrlSortMode, 3, 68.0f, y);  y += rowH + 14.0f;

    // ==================== 2. 操作 ====================
    m_sectionY[2] = y;
    y += 30.0f;
    addToggle(kCtrlDoubleClick, y);      y += rowH;
    addToggle(kCtrlHideAfterLaunch, y);  y += rowH;
    addToggle(kCtrlHoverSwitchGroup, y); y += rowH + 14.0f;

    // ==================== 3. 插件 ====================
    m_sectionY[3] = y;
    y += 30.0f;
    // 插件栏显示方式（图标+名称 / 仅图标 / 不显示）
    addSegments(kCtrlPluginDisplayMode, 3, 68.0f, y);
    y += rowH;
    m_controls.push_back({ kCtrlImportPlugin,   0, D2D1::RectF(20.0f,  y + 4.0f, 118.0f, y + 30.0f) });
    m_controls.push_back({ kCtrlReloadPlugins,  0, D2D1::RectF(126.0f, y + 4.0f, 224.0f, y + 30.0f) });
    m_controls.push_back({ kCtrlOpenPluginsDir, 0, D2D1::RectF(232.0f, y + 4.0f, 330.0f, y + 30.0f) });
    y += rowH + 6.0f;

    m_pluginControls.clear();
    constexpr float kPluginRowH = 38.0f;
    constexpr float kMaxPluginListH = 196.0f; // 最多约 5 行，超出后出现独立下拉滚动条
    if (m_plugins && !m_plugins->Entries().empty()) {
        const auto& entries = m_plugins->Entries();
        m_pluginContentH = static_cast<float>(entries.size()) * kPluginRowH + 8.0f;
        float boxH = std::min(kMaxPluginListH, m_pluginContentH);
        m_rcPluginListContent = D2D1::RectF(20.0f, y, rightEdge, y + boxH);
        float btnRight = (m_pluginContentH > boxH + 1.0f) ? (rightEdge - 14.0f) : (rightEdge - 6.0f);
        float iy = 4.0f;
        for (size_t i = 0; i < entries.size(); ++i) {
            int idx = static_cast<int>(i);
            m_pluginControls.push_back({ kCtrlPluginToggleShow,   idx, D2D1::RectF(btnRight - 278.0f, iy + 6.0f, btnRight - 238.0f, iy + 30.0f) });
            m_pluginControls.push_back({ kCtrlPluginEditMeta,     idx, D2D1::RectF(btnRight - 234.0f, iy + 6.0f, btnRight - 196.0f, iy + 30.0f) });
            m_pluginControls.push_back({ kCtrlPluginHotkey,       idx, D2D1::RectF(btnRight - 192.0f, iy + 6.0f, btnRight - 110.0f, iy + 30.0f) });
            m_pluginControls.push_back({ kCtrlPluginClearHk,      idx, D2D1::RectF(btnRight - 106.0f, iy + 6.0f, btnRight - 88.0f,  iy + 30.0f) });
            m_pluginControls.push_back({ kCtrlPluginToggleEnable, idx, D2D1::RectF(btnRight - 84.0f,  iy + 6.0f, btnRight - 44.0f,  iy + 30.0f) });
            m_pluginControls.push_back({ kCtrlPluginUninstall,    idx, D2D1::RectF(btnRight - 40.0f,  iy + 6.0f, btnRight,          iy + 30.0f) });
            iy += kPluginRowH;
        }
        float maxPlugScroll = std::max(0.0f, m_pluginContentH - boxH);
        if (m_pluginScrollY < 0.0f) m_pluginScrollY = 0.0f;
        if (m_pluginScrollY > maxPlugScroll) m_pluginScrollY = maxPlugScroll;
        y += boxH;
    } else {
        m_pluginContentH = 0.0f;
        m_pluginScrollY = 0.0f;
        m_rcPluginListContent = {};
        y += 32.0f;
    }
    y += 14.0f;

    // ==================== 4. 配置 ====================
    m_sectionY[4] = y;
    y += 30.0f;
    m_controls.push_back({ kCtrlExportConfig,     0, D2D1::RectF(20.0f,  y + 4.0f, 122.0f, y + 32.0f) });
    m_controls.push_back({ kCtrlImportConfig,     0, D2D1::RectF(130.0f, y + 4.0f, 232.0f, y + 32.0f) });
    m_controls.push_back({ kCtrlOpenDataDir,      0, D2D1::RectF(240.0f, y + 4.0f, 352.0f, y + 32.0f) });
    m_controls.push_back({ kCtrlResetAllSettings, 0, D2D1::RectF(360.0f, y + 4.0f, rightEdge, y + 32.0f) });
    y += 82.0f; // 预留底部版本号展示区

    m_contentHeight = y;
    ClampScroll();
    UpdateTitleEditPosition();
}

void SettingsWindow::ClampScroll() {
    float viewH = kWndH - kBodyTop;
    float maxScroll = std::max(0.0f, m_contentHeight - viewH);
    if (m_scrollY < 0.0f) m_scrollY = 0.0f;
    if (m_scrollY > maxScroll) m_scrollY = maxScroll;

    // 根据当前滚动位置自动高亮顶部对应锚点分组
    int active = 0;
    for (int i = 0; i < 5; ++i) {
        if (m_scrollY + 30.0f >= m_sectionY[i]) active = i;
    }
    m_activeNav = active;
}

void SettingsWindow::UpdateTitleEditPosition() {
    if (!m_titleEdit) return;
    float topScreen = kBodyTop + m_rcTitleEditContent.top - m_scrollY;
    float botScreen = kBodyTop + m_rcTitleEditContent.bottom - m_scrollY;
    if (topScreen < kBodyTop + 2.0f || botScreen > kWndH - 2.0f) {
        ShowWindow(m_titleEdit, SW_HIDE);
    } else {
        // 内嵌在圆角框内部（留出圆角边距，无直角灰框）
        MoveWindow(m_titleEdit,
                   static_cast<int>(DipToPx(m_rcTitleEditContent.left + 8.0f)),
                   static_cast<int>(DipToPx(topScreen + 4.0f)),
                   static_cast<int>(DipToPx((m_rcTitleEditContent.right - m_rcTitleEditContent.left) - 16.0f)),
                   static_cast<int>(DipToPx((m_rcTitleEditContent.bottom - m_rcTitleEditContent.top) - 8.0f)),
                   TRUE);
        ShowWindow(m_titleEdit, SW_SHOW);
    }
}

void SettingsWindow::OnPaint() {
    PAINTSTRUCT ps = {};
    BeginPaint(m_hwnd, &ps);
    if (!m_config || !m_d2d->Ensure(m_hwnd, m_dpi)) {
        EndPaint(m_hwnd, &ps);
        return;
    }

    ThemePalette pal = Theme::Resolve(m_config->themeMode);
    auto* rt = m_d2d->rt.Get();
    auto* br = m_d2d->brush.Get();

    rt->BeginDraw();
    rt->Clear(Hex(pal.windowBg));

    // 1. 顶部标题栏
    br->SetColor(Hex(pal.barBg));
    rt->FillRectangle(D2D1::RectF(0, 0, kWndW, kHeaderH), br);
    br->SetColor(Hex(pal.textPrimary));
    const wchar_t* title = L"设置";
    rt->DrawTextW(title, static_cast<UINT32>(wcslen(title)), m_d2d->fmtHeader.Get(),
                  D2D1::RectF(16, 0, kWndW - 50, kHeaderH), br);

    if (m_hoverClose) {
        br->SetColor(Hex(0xE81123));
        rt->FillRoundedRectangle(D2D1::RoundedRect(m_rcClose, 5, 5), br);
    }
    float cx = (m_rcClose.left + m_rcClose.right) * 0.5f;
    float cy = (m_rcClose.top + m_rcClose.bottom) * 0.5f;
    br->SetColor(Hex(m_hoverClose ? 0xFFFFFF : pal.textSecondary));
    rt->DrawLine(D2D1::Point2F(cx - 4.5f, cy - 4.5f), D2D1::Point2F(cx + 4.5f, cy + 4.5f), br, 1.4f);
    rt->DrawLine(D2D1::Point2F(cx + 4.5f, cy - 4.5f), D2D1::Point2F(cx - 4.5f, cy + 4.5f), br, 1.4f);

    // 2. 顶部 5 大锚点导航栏
    br->SetColor(Hex(pal.barBg));
    rt->FillRectangle(D2D1::RectF(0, kHeaderH, kWndW, kBodyTop), br);
    const wchar_t* navNames[5] = { L"基础", L"界面", L"操作", L"插件", L"配置" };
    for (int i = 0; i < 5; ++i) {
        bool active = (m_activeNav == i);
        bool hovered = (m_hoverNav == i);
        if (active || hovered) {
            br->SetColor(Hex(active ? pal.selectedBg : pal.hoverBg));
            rt->FillRoundedRectangle(D2D1::RoundedRect(m_rcNav[i], 6, 6), br);
        }
        br->SetColor(Hex(active ? pal.accent : pal.textSecondary));
        rt->DrawTextW(navNames[i], static_cast<UINT32>(wcslen(navNames[i])),
                      m_d2d->fmtNav.Get(), m_rcNav[i], br);
    }
    br->SetColor(Hex(pal.divider));
    rt->DrawLine(D2D1::Point2F(0, kBodyTop - 0.5f), D2D1::Point2F(kWndW, kBodyTop - 0.5f), br, 1.0f);

    // 3. 可滚动内容区
    rt->PushAxisAlignedClip(D2D1::RectF(0, kBodyTop, kWndW, kWndH), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    auto toScreen = [&](const D2D1_RECT_F& r) {
        return D2D1::RectF(r.left, kBodyTop + r.top - m_scrollY, r.right, kBodyTop + r.bottom - m_scrollY);
    };
    auto drawSection = [&](int idx, const wchar_t* name) {
        float sy = kBodyTop + m_sectionY[idx] - m_scrollY;
        if (sy + 30 < kBodyTop || sy > kWndH) return;
        br->SetColor(Hex(pal.accent));
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(18, sy + 7, 21.5f, sy + 21), 1.5f, 1.5f), br);
        br->SetColor(Hex(pal.textPrimary));
        rt->DrawTextW(name, static_cast<UINT32>(wcslen(name)), m_d2d->fmtSection.Get(),
                      D2D1::RectF(28, sy, kWndW - 20, sy + 28), br);
    };
    auto drawRowText = [&](float contentY, const wchar_t* label) {
        float sy = kBodyTop + contentY - m_scrollY;
        if (sy + 38 < kBodyTop || sy > kWndH) return;
        br->SetColor(Hex(pal.textPrimary));
        rt->DrawTextW(label, static_cast<UINT32>(wcslen(label)), m_d2d->fmtLabel.Get(),
                      D2D1::RectF(20, sy, 260, sy + 36), br);
        br->SetColor(Hex(pal.divider));
        rt->DrawLine(D2D1::Point2F(20, sy + 37.5f), D2D1::Point2F(kWndW - 24, sy + 37.5f), br, 0.7f);
    };
    auto findCtrl = [&](int id, int param = 0) -> D2D1_RECT_F {
        for (const auto& c : m_controls) {
            if (c.id == id && c.param == param) return toScreen(c.rect);
        }
        return {};
    };
    auto drawToggle = [&](int id, bool on) {
        D2D1_RECT_F r = findCtrl(id);
        if (r.bottom < kBodyTop || r.top > kWndH) return;
        float rad = (r.bottom - r.top) * 0.5f;
        br->SetColor(Hex(on ? pal.accent : pal.toggleOff));
        rt->FillRoundedRectangle(D2D1::RoundedRect(r, rad, rad), br);
        float knobR = rad - 2.5f;
        float kx = on ? (r.right - rad) : (r.left + rad);
        br->SetColor(Hex(0xFFFFFF));
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kx, (r.top + r.bottom) * 0.5f), knobR, knobR), br);
    };
    auto drawBtn = [&](int id, int param, const std::wstring& txt, bool active, bool danger = false) {
        D2D1_RECT_F r = findCtrl(id, param);
        if (r.bottom < kBodyTop || r.top > kWndH) return;
        bool hov = (m_hoverCtrlId == id && m_hoverCtrlParam == param);
        uint32_t bg = active ? pal.accent : (danger ? (hov ? 0xDC2626 : 0xEF4444) : (hov ? pal.hoverBg : pal.cardBg));
        br->SetColor(Hex(bg));
        rt->FillRoundedRectangle(D2D1::RoundedRect(r, 6, 6), br);
        if (!active && !danger) {
            br->SetColor(Hex(pal.border));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(r, 6, 6), br, 0.9f);
        }
        br->SetColor(Hex((active || danger) ? 0xFFFFFF : pal.textPrimary));
        rt->DrawTextW(txt.c_str(), static_cast<UINT32>(txt.size()), m_d2d->fmtBtn.Get(), r, br);
    };
    auto drawSlider = [&](int id, int val, int minV, int maxV, const std::wstring& suffix) {
        D2D1_RECT_F r = findCtrl(id);
        if (r.bottom < kBodyTop || r.top > kWndH) return;
        float midY = (r.top + r.bottom) * 0.5f;
        float ratio = static_cast<float>(val - minV) / static_cast<float>(std::max(1, maxV - minV));
        ratio = std::clamp(ratio, 0.0f, 1.0f);
        float knobX = r.left + ratio * (r.right - r.left);

        br->SetColor(Hex(pal.toggleOff));
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left, midY - 2.0f, r.right, midY + 2.0f), 2, 2), br);
        br->SetColor(Hex(pal.accent));
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left, midY - 2.0f, knobX, midY + 2.0f), 2, 2), br);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobX, midY), 6.5f, 6.5f), br);

        std::wstring valStr = std::to_wstring(val) + suffix;
        br->SetColor(Hex(pal.textSecondary));
        rt->DrawTextW(valStr.c_str(), static_cast<UINT32>(valStr.size()), m_d2d->fmtBtn.Get(),
                      D2D1::RectF(r.right + 4.0f, r.top, r.right + 44.0f, r.bottom), br);
    };

    // --- 0. 基础 ---
    drawSection(0, L"基础");
    float y = m_sectionY[0] + 30.0f;
    drawRowText(y, L"呼出快捷键");
    drawBtn(kCtrlToggleHotkey, 0,
            m_recordingMode == 1 ? L"请按下组合键..." : FormatHotkey(m_config->toggleHotkey),
            m_recordingMode == 1);
    y += 38.0f;
    drawRowText(y, L"软件自启动");         drawToggle(kCtrlAutoStart, m_autoStart); y += 38.0f;
    drawRowText(y, L"管理员权限启动");     drawToggle(kCtrlRunAsAdmin, m_config->runAsAdmin); y += 38.0f;
    drawRowText(y, L"置顶启动器");         drawToggle(kCtrlAlwaysOnTop, m_config->alwaysOnTop); y += 38.0f;
    drawRowText(y, L"全屏模式保持隐藏");    drawToggle(kCtrlHideOnFullscreen, m_config->hideOnFullscreen); y += 38.0f;
    drawRowText(y, L"程序自动收缩");       drawToggle(kCtrlAutoDockHide, m_config->autoDockHide); y += 38.0f;
    drawRowText(y, L"吸附边界");           drawToggle(kCtrlSnapToEdge, m_config->snapToEdge);

    // --- 1. 界面 ---
    drawSection(1, L"界面");
    y = m_sectionY[1] + 30.0f;
    drawRowText(y, L"自定义标题");
    {
        D2D1_RECT_F tr = D2D1::RectF(
            m_rcTitleEditContent.left,
            kBodyTop + m_rcTitleEditContent.top - m_scrollY,
            m_rcTitleEditContent.right,
            kBodyTop + m_rcTitleEditContent.bottom - m_scrollY);
        if (tr.bottom >= kBodyTop && tr.top <= kWndH) {
            bool focused = (GetFocus() == m_titleEdit);
            br->SetColor(Hex(pal.cardBg));
            rt->FillRoundedRectangle(D2D1::RoundedRect(tr, 6, 6), br);
            br->SetColor(Hex(focused ? pal.accent : pal.border));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(tr, 6, 6), br, 1.0f);
        }
    }
    y += 38.0f;
    drawRowText(y, L"界面透明度");         drawSlider(kCtrlSliderOpacity, m_config->windowOpacity, 40, 100, L"%"); y += 38.0f;
    drawRowText(y, L"界面风格");
    drawBtn(kCtrlThemeMode, 0, L"浅色", m_config->themeMode == ThemeMode::Light);
    drawBtn(kCtrlThemeMode, 1, L"深色", m_config->themeMode == ThemeMode::Dark);
    drawBtn(kCtrlThemeMode, 2, L"跟随系统", m_config->themeMode == ThemeMode::FollowSystem);
    y += 38.0f;
    drawRowText(y, L"界面分组显示");
    drawBtn(kCtrlGroupPos, 0, L"上方", m_config->groupPosition == GroupPosition::Top);
    drawBtn(kCtrlGroupPos, 1, L"左侧", m_config->groupPosition == GroupPosition::Left);
    y += 38.0f;
    drawRowText(y, L"界面恢复");
    drawBtn(kCtrlResetGeometry, 0, L"恢复默认大小/位置", false);
    y += 38.0f;
    drawRowText(y, L"项目图标大小");
    drawBtn(kCtrlIconSize, 0, L"小",   m_config->iconSize == IconSizeLevel::Small);
    drawBtn(kCtrlIconSize, 1, L"标准", m_config->iconSize == IconSizeLevel::Normal);
    drawBtn(kCtrlIconSize, 2, L"大",   m_config->iconSize == IconSizeLevel::Large);
    drawBtn(kCtrlIconSize, 3, L"超大", m_config->iconSize == IconSizeLevel::ExtraLarge);
    y += 38.0f;
    drawRowText(y, L"项目间距");           drawSlider(kCtrlSliderSpacing, m_config->itemSpacingDip, 4, 28, L"px"); y += 38.0f;
    drawRowText(y, L"展示方式");
    drawBtn(kCtrlViewMode, 0, L"平铺", m_config->viewMode == ViewMode::Tile);
    drawBtn(kCtrlViewMode, 1, L"列表", m_config->viewMode == ViewMode::List);
    y += 38.0f;
    std::wstring bgLabel = m_config->bgImagePath.empty()
        ? L"皮肤背景（未设置）"
        : (L"皮肤背景：" + ShellHelper::GetFileNameWithoutExt(m_config->bgImagePath));
    drawRowText(y, bgLabel.c_str());
    drawBtn(kCtrlPickBgImage, 0, L"选择图片", false);
    drawBtn(kCtrlClearBgImage, 0, L"清除", false);
    y += 38.0f;
    drawRowText(y, L"背景模糊度");         drawSlider(kCtrlSliderBgBlur, m_config->bgBlurRadius, 0, 20, L""); y += 38.0f;
    drawRowText(y, L"背景透明度");         drawSlider(kCtrlSliderBgOpacity, m_config->bgOpacity, 0, 100, L"%"); y += 38.0f;
    drawRowText(y, L"项目排序");
    drawBtn(kCtrlSortMode, 0, L"拖动排序", m_config->sortMode == SortMode::ManualDrag);
    drawBtn(kCtrlSortMode, 1, L"按名称",   m_config->sortMode == SortMode::ByName);
    drawBtn(kCtrlSortMode, 2, L"启动次数", m_config->sortMode == SortMode::ByLaunchCount);

    // --- 2. 操作 ---
    drawSection(2, L"操作");
    y = m_sectionY[2] + 30.0f;
    drawRowText(y, L"双击运行项目");       drawToggle(kCtrlDoubleClick, m_config->launchMode == LaunchMode::DoubleClick); y += 38.0f;
    drawRowText(y, L"运行项目后隐藏");     drawToggle(kCtrlHideAfterLaunch, m_config->hideAfterLaunch); y += 38.0f;
    drawRowText(y, L"鼠标悬停切换分组");   drawToggle(kCtrlHoverSwitchGroup, m_config->hoverSwitchGroup);

    // --- 3. 插件 ---
    drawSection(3, L"插件");
    drawRowText(m_sectionY[3] + 30.0f, L"插件栏显示");
    drawBtn(kCtrlPluginDisplayMode, 0, L"图标+名称", m_config->pluginDisplayMode == PluginDisplayMode::IconAndName);
    drawBtn(kCtrlPluginDisplayMode, 1, L"仅图标",    m_config->pluginDisplayMode == PluginDisplayMode::IconOnly);
    drawBtn(kCtrlPluginDisplayMode, 2, L"不显示",    m_config->pluginDisplayMode == PluginDisplayMode::Hidden);
    drawBtn(kCtrlImportPlugin,      0, L"+ 导入插件",   true);
    drawBtn(kCtrlReloadPlugins,     0, L"热重载 DLL",   false);
    drawBtn(kCtrlOpenPluginsDir,    0, L"打开插件目录", false);

    if (m_plugins && !m_plugins->Entries().empty() && m_rcPluginListContent.bottom > m_rcPluginListContent.top) {
        D2D1_RECT_F boxScreen = D2D1::RectF(
            m_rcPluginListContent.left,
            kBodyTop + m_rcPluginListContent.top - m_scrollY,
            m_rcPluginListContent.right,
            kBodyTop + m_rcPluginListContent.bottom - m_scrollY);
        if (boxScreen.bottom >= kBodyTop && boxScreen.top <= kWndH) {
            D2D1_ROUNDED_RECT boxRR = D2D1::RoundedRect(boxScreen, 7.0f, 7.0f);
            br->SetColor(Hex(pal.cardBg, 0.72f));
            rt->FillRoundedRectangle(boxRR, br);
            br->SetColor(Hex(pal.border));
            rt->DrawRoundedRectangle(boxRR, br, 1.0f);

            rt->PushAxisAlignedClip(boxScreen, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

            auto drawPlugBtn = [&](int id, int param, const std::wstring& txt, bool active, bool danger = false) {
                for (const auto& c : m_pluginControls) {
                    if (c.id == id && c.param == param) {
                        D2D1_RECT_F sr = D2D1::RectF(
                            c.rect.left,
                            boxScreen.top + c.rect.top - m_pluginScrollY,
                            c.rect.right,
                            boxScreen.top + c.rect.bottom - m_pluginScrollY);
                        if (sr.bottom < boxScreen.top || sr.top > boxScreen.bottom) return;
                        bool hover = (m_hoverCtrlId == id && m_hoverCtrlParam == param);
                        uint32_t bg = active ? pal.accent : (hover ? pal.hoverBg : pal.cardBg);
                        uint32_t fg = active ? 0xFFFFFF : (danger ? 0xDC2626 : pal.textPrimary);
                        br->SetColor(Hex(bg));
                        rt->FillRoundedRectangle(D2D1::RoundedRect(sr, 6, 6), br);
                        br->SetColor(Hex(active ? pal.accent : (danger ? 0xFCA5A5 : pal.border)));
                        rt->DrawRoundedRectangle(D2D1::RoundedRect(sr, 6, 6), br, 1.0f);
                        br->SetColor(Hex(fg));
                        rt->DrawTextW(txt.c_str(), static_cast<UINT32>(txt.size()), m_d2d->fmtBtn.Get(), sr, br);
                        return;
                    }
                }
            };

            const auto& entries = m_plugins->Entries();
            constexpr float kPluginRowH = 38.0f;
            float boxH = boxScreen.bottom - boxScreen.top;
            bool hasScroll = (m_pluginContentH > boxH + 1.0f);
            float textRight = boxScreen.right - (hasScroll ? 294.0f : 286.0f);
            for (size_t i = 0; i < entries.size(); ++i) {
                float sy = boxScreen.top + 4.0f + static_cast<float>(i) * kPluginRowH - m_pluginScrollY;
                if (sy + kPluginRowH < boxScreen.top || sy > boxScreen.bottom) continue;

                const auto& e = entries[i];
                std::wstring dispName = e.name;
                bool isHidden = false;
                auto itMeta = m_config->pluginCustomMeta.find(e.id);
                if (itMeta != m_config->pluginCustomMeta.end()) {
                    if (!itMeta->second.customName.empty()) dispName = itMeta->second.customName;
                    isHidden = itMeta->second.hiddenInBar;
                }
                DWORD attr = GetFileAttributesW(e.filePath.c_str());
                bool isDir = (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
                std::wstring ext = isDir ? L"" : ShellHelper::GetExtensionLower(e.filePath);
                std::wstring tag = (e.type == PluginType::Dll) ? L"[DLL] "
                                 : (e.type == PluginType::Python) ? L"[PY] "
                                 : isDir ? L"[目录] "
                                 : (ext == L".lnk") ? L"[快捷] "
                                 : (ext == L".exe" || ext == L".bat" || ext == L".cmd") ? L"[EXE] "
                                 : L"[文件] ";
                std::wstring status = (e.faulted && e.disabled) ? L" (异常禁用)"
                                    : e.faulted ? L" (异常)"
                                    : e.disabled ? L" (禁用)" : L"";
                std::wstring line = tag + dispName + status;
                br->SetColor(Hex(e.faulted ? 0xEF4444 : ((e.disabled || isHidden) ? pal.textMuted : pal.textPrimary)));
                rt->DrawTextW(line.c_str(), static_cast<UINT32>(line.size()), m_d2d->fmtLabel.Get(),
                              D2D1::RectF(boxScreen.left + 8.0f, sy, textRight, sy + kPluginRowH), br);

                bool recThis = (m_recordingMode == 2 && m_recordingPluginKey == e.id);
                std::wstring hkText = L"快捷键";
                auto itHk = m_config->pluginHotkeys.find(e.id);
                if (itHk != m_config->pluginHotkeys.end() && itHk->second.IsValid()) {
                    hkText = FormatHotkey(itHk->second);
                }
                drawPlugBtn(kCtrlPluginToggleShow,   static_cast<int>(i), isHidden ? L"隐藏" : L"显示", !isHidden);
                drawPlugBtn(kCtrlPluginEditMeta,     static_cast<int>(i), L"设置", false);
                drawPlugBtn(kCtrlPluginHotkey,       static_cast<int>(i), recThis ? L"按组合键..." : hkText, recThis);
                drawPlugBtn(kCtrlPluginClearHk,      static_cast<int>(i), L"×", false);
                // 动作动词清晰直观：已禁用时高亮“启用”，运行中显示“禁用”（紧挨“卸载”前面）
                drawPlugBtn(kCtrlPluginToggleEnable, static_cast<int>(i), e.disabled ? L"启用" : L"禁用", e.disabled);
                drawPlugBtn(kCtrlPluginUninstall,    static_cast<int>(i), L"卸载", false, true);
            }

            // 插件列表独立垂直滚动条
            if (hasScroll) {
                float trackH = std::max(1.0f, boxH - 10.0f);
                float thumbH = std::max(24.0f, trackH * (boxH / m_pluginContentH));
                float maxScroll = std::max(1.0f, m_pluginContentH - boxH);
                float ratio = m_pluginScrollY / maxScroll;
                float thumbY = boxScreen.top + 5.0f + ratio * (trackH - thumbH);
                br->SetColor(Hex(pal.scrollThumb));
                rt->FillRoundedRectangle(D2D1::RoundedRect(
                    D2D1::RectF(boxScreen.right - 8.0f, thumbY, boxScreen.right - 3.0f, thumbY + thumbH), 2.5f, 2.5f), br);
            }

            rt->PopAxisAlignedClip();
        }
    } else {
        float sy = kBodyTop + (m_sectionY[3] + 112.0f) - m_scrollY;
        br->SetColor(Hex(pal.textMuted));
        const wchar_t* noneTxt = L"当前未检测到插件，可点击上方导入或直接拖入 .dll / .py / .exe / .lnk / 文件夹";
        rt->DrawTextW(noneTxt, static_cast<UINT32>(wcslen(noneTxt)), m_d2d->fmtSub.Get(),
                      D2D1::RectF(20, sy, kWndW - 20, sy + 28), br);
    }

    // --- 4. 配置 ---
    drawSection(4, L"配置");
    drawBtn(kCtrlExportConfig,     0, L"导出配置...", false);
    drawBtn(kCtrlImportConfig,     0, L"导入配置...", false);
    drawBtn(kCtrlOpenDataDir,      0, L"数据目录",    false);
    drawBtn(kCtrlResetAllSettings, 0, L"恢复默认设置", false, true);

    // 底部版本号
    {
        float verY = kBodyTop + (m_sectionY[4] + 74.0f) - m_scrollY;
        if (verY + 24.0f >= kBodyTop && verY <= kWndH) {
            const wchar_t* verTxt = L"YG启动器 1.0.0";
            br->SetColor(Hex(pal.textMuted));
            rt->DrawTextW(verTxt, static_cast<UINT32>(wcslen(verTxt)), m_d2d->fmtBtn.Get(),
                          D2D1::RectF(20.0f, verY, kWndW - 20.0f, verY + 24.0f), br);
        }
    }

    rt->PopAxisAlignedClip();

    // 极简右侧滚动条
    float viewH = kWndH - kBodyTop;
    if (m_contentHeight > viewH + 1.0f) {
        float trackH = viewH - 12.0f;
        float thumbH = std::max(30.0f, trackH * (viewH / m_contentHeight));
        float ratio = m_scrollY / (m_contentHeight - viewH);
        float thumbY = kBodyTop + 6.0f + ratio * (trackH - thumbH);
        br->SetColor(Hex(pal.scrollThumb));
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(kWndW - 8.0f, thumbY, kWndW - 3.0f, thumbY + thumbH), 2.5f, 2.5f), br);
    }

    // 窗口外边框
    br->SetColor(Hex(pal.border));
    rt->DrawRectangle(D2D1::RectF(0.5f, 0.5f, kWndW - 0.5f, kWndH - 0.5f), br, 1.0f);

    if (rt->EndDraw() == D2DERR_RECREATE_TARGET) {
        m_d2d->Discard();
    }
    EndPaint(m_hwnd, &ps);
}

void SettingsWindow::HandleSliderDrag(float xDip) {
    if (!m_config || m_draggingSliderId == 0) return;
    float w = std::max(1.0f, m_draggingSliderRect.right - m_draggingSliderRect.left);
    float ratio = std::clamp((xDip - m_draggingSliderRect.left) / w, 0.0f, 1.0f);

    bool changed = false;
    if (m_draggingSliderId == kCtrlSliderOpacity) {
        int v = 40 + static_cast<int>(std::round(ratio * 60.0f));
        if (v != m_config->windowOpacity) {
            m_config->windowOpacity = v;
            ApplyOpacity(); // 设置窗口同步跟随主窗口透明度实时变化
            changed = true;
        }
    } else if (m_draggingSliderId == kCtrlSliderSpacing) {
        int v = 4 + static_cast<int>(std::round(ratio * 24.0f));
        if (v != m_config->itemSpacingDip) { m_config->itemSpacingDip = v; changed = true; }
    } else if (m_draggingSliderId == kCtrlSliderBgBlur) {
        int v = static_cast<int>(std::round(ratio * 20.0f));
        if (v != m_config->bgBlurRadius) { m_config->bgBlurRadius = v; changed = true; }
    } else if (m_draggingSliderId == kCtrlSliderBgOpacity) {
        int v = static_cast<int>(std::round(ratio * 100.0f));
        if (v != m_config->bgOpacity) { m_config->bgOpacity = v; changed = true; }
    }

    if (changed) {
        if (m_cb.onConfigChanged) m_cb.onConfigChanged(false, true);
        InvalidateRect(m_hwnd, nullptr, FALSE);
    }
}

void SettingsWindow::HandleHotkeyCapture(WPARAM vk) {
    if (m_recordingMode == 0 || !m_config) return;
    if (vk == VK_ESCAPE) {
        m_recordingMode = 0;
        InvalidateRect(m_hwnd, nullptr, FALSE);
        return;
    }
    if (vk == VK_CONTROL || vk == VK_SHIFT || vk == VK_MENU || vk == VK_LWIN || vk == VK_RWIN) {
        return; // 等待主键按下
    }

    uint32_t mods = 0;
    if (GetKeyState(VK_CONTROL) & 0x8000) mods |= MOD_CONTROL;
    if (GetKeyState(VK_MENU) & 0x8000)    mods |= MOD_ALT;
    if (GetKeyState(VK_SHIFT) & 0x8000)   mods |= MOD_SHIFT;
    if ((GetKeyState(VK_LWIN) & 0x8000) || (GetKeyState(VK_RWIN) & 0x8000)) mods |= MOD_WIN;

    // 防止裸字母抢占日常打字，要求至少带一个修饰键或为 F1~F12
    if (mods == 0 && !(vk >= VK_F1 && vk <= VK_F12)) return;

    HotkeyBinding hk = { mods, static_cast<uint32_t>(vk) };
    if (m_recordingMode == 1) {
        m_config->toggleHotkey = hk;
    } else if (m_recordingMode == 2 && !m_recordingPluginKey.empty()) {
        m_config->pluginHotkeys[m_recordingPluginKey] = hk;
    }

    m_recordingMode = 0;
    if (m_cb.onConfigChanged) m_cb.onConfigChanged(true, false);
    InvalidateRect(m_hwnd, nullptr, FALSE);
}

void SettingsWindow::HandleClick(float xDip, float yDip) {
    if (!m_config) return;
    if (PtInD2D(xDip, yDip, m_rcClose)) {
        Close();
        return;
    }

    // 顶部锚点导航点击 -> 直接定位到对应设置分组
    for (int i = 0; i < 5; ++i) {
        if (PtInD2D(xDip, yDip, m_rcNav[i])) {
            m_scrollY = m_sectionY[i];
            ClampScroll();
            m_activeNav = i;
            UpdateTitleEditPosition();
            InvalidateRect(m_hwnd, nullptr, FALSE);
            return;
        }
    }

    if (yDip < kBodyTop) return;
    float contentY = yDip - kBodyTop + m_scrollY;

    // 优先检测插件列表内嵌滚动区里的按钮点击
    if (m_rcPluginListContent.bottom > m_rcPluginListContent.top &&
        PtInD2D(xDip, contentY, m_rcPluginListContent)) {
        float innerY = contentY - m_rcPluginListContent.top + m_pluginScrollY;
        for (const auto& c : m_pluginControls) {
            if (!PtInD2D(xDip, innerY, c.rect)) continue;
            m_recordingMode = 0;
            if (c.id == kCtrlPluginToggleEnable) {
                if (m_plugins && c.param >= 0 && c.param < static_cast<int>(m_plugins->Entries().size())) {
                    bool nextDisabled = !m_plugins->Entries()[c.param].disabled;
                    if (m_cb.onSetPluginDisabled) m_cb.onSetPluginDisabled(static_cast<size_t>(c.param), nextDisabled);
                }
                return;
            }
            if (c.id == kCtrlPluginToggleShow) {
                if (m_plugins && c.param >= 0 && c.param < static_cast<int>(m_plugins->Entries().size())) {
                    const auto& e = m_plugins->Entries()[c.param];
                    auto& meta = m_config->pluginCustomMeta[e.id];
                    meta.hiddenInBar = !meta.hiddenInBar;
                    if (m_cb.onConfigChanged) m_cb.onConfigChanged(false, true);
                    InvalidateRect(m_hwnd, nullptr, FALSE);
                }
                return;
            }
            if (c.id == kCtrlPluginEditMeta) {
                if (m_plugins && c.param >= 0 && c.param < static_cast<int>(m_plugins->Entries().size())) {
                    // 跨模态对话框前按值拷贝字段，防止目录监听重建 m_entries 导致悬空引用
                    std::wstring pluginId = m_plugins->Entries()[c.param].id;
                    std::wstring pluginName = m_plugins->Entries()[c.param].name;
                    PluginCustomMeta meta = m_config->pluginCustomMeta[pluginId];
                    if (Dialogs::EditPluginAppearance(m_hwnd, pluginName, meta)) {
                        m_config->pluginCustomMeta[pluginId] = std::move(meta);
                        if (m_cb.onConfigChanged) m_cb.onConfigChanged(false, true);
                        InvalidateRect(m_hwnd, nullptr, FALSE);
                    }
                }
                return;
            }
            if (c.id == kCtrlPluginHotkey) {
                if (m_plugins && c.param >= 0 && c.param < static_cast<int>(m_plugins->Entries().size())) {
                    m_recordingMode = 2;
                    m_recordingPluginKey = m_plugins->Entries()[c.param].id;
                    SetFocus(m_hwnd);
                    InvalidateRect(m_hwnd, nullptr, FALSE);
                }
                return;
            }
            if (c.id == kCtrlPluginClearHk) {
                if (m_plugins && c.param >= 0 && c.param < static_cast<int>(m_plugins->Entries().size())) {
                    m_config->pluginHotkeys.erase(m_plugins->Entries()[c.param].id);
                    if (m_cb.onConfigChanged) m_cb.onConfigChanged(true, false);
                    InvalidateRect(m_hwnd, nullptr, FALSE);
                }
                return;
            }
            if (c.id == kCtrlPluginUninstall) {
                if (m_cb.onUninstallPlugin && c.param >= 0) {
                    m_cb.onUninstallPlugin(static_cast<size_t>(c.param));
                    RebuildLayout();
                    InvalidateRect(m_hwnd, nullptr, FALSE);
                }
                return;
            }
        }
        return;
    }

    for (const auto& c : m_controls) {
        if (!PtInD2D(xDip, contentY, c.rect)) continue;
        m_recordingMode = 0;

        switch (c.id) {
        case kCtrlToggleHotkey:
            m_recordingMode = 1;
            SetFocus(m_hwnd);
            InvalidateRect(m_hwnd, nullptr, FALSE);
            return;
        case kCtrlAutoStart:
            m_autoStart = !m_autoStart;
            ShellHelper::SetAutoStart(m_autoStart);
            InvalidateRect(m_hwnd, nullptr, FALSE);
            return;
        case kCtrlRunAsAdmin: {
            bool wantAdmin = !m_config->runAsAdmin;
            m_config->runAsAdmin = wantAdmin;
            if (m_cb.onConfigChanged) m_cb.onConfigChanged(false, false);
            if (wantAdmin && !ShellHelper::IsProcessElevated()) {
                // 立即以管理员身份重启，若 UAC 被取消则恢复关闭状态
                if (ShellHelper::RelaunchAsAdmin(L"--elevate-restart")) {
                    PostQuitMessage(0);
                    return;
                }
                m_config->runAsAdmin = false;
                if (m_cb.onConfigChanged) m_cb.onConfigChanged(false, false);
            }
            InvalidateRect(m_hwnd, nullptr, FALSE);
            return;
        }
        case kCtrlAlwaysOnTop:
            m_config->alwaysOnTop = !m_config->alwaysOnTop;
            if (m_cb.onConfigChanged) m_cb.onConfigChanged(false, false);
            InvalidateRect(m_hwnd, nullptr, FALSE);
            return;
        case kCtrlHideOnFullscreen:
            m_config->hideOnFullscreen = !m_config->hideOnFullscreen;
            if (m_cb.onConfigChanged) m_cb.onConfigChanged(false, false);
            InvalidateRect(m_hwnd, nullptr, FALSE);
            return;
        case kCtrlAutoDockHide:
            m_config->autoDockHide = !m_config->autoDockHide;
            if (m_cb.onConfigChanged) m_cb.onConfigChanged(false, false);
            InvalidateRect(m_hwnd, nullptr, FALSE);
            return;
        case kCtrlSnapToEdge:
            m_config->snapToEdge = !m_config->snapToEdge;
            if (m_cb.onConfigChanged) m_cb.onConfigChanged(false, false);
            InvalidateRect(m_hwnd, nullptr, FALSE);
            return;
        case kCtrlThemeMode:
            m_config->themeMode = static_cast<ThemeMode>(c.param);
            if (m_cb.onConfigChanged) m_cb.onConfigChanged(false, false);
            InvalidateRect(m_hwnd, nullptr, FALSE);
            if (m_titleEdit) InvalidateRect(m_titleEdit, nullptr, TRUE);
            return;
        case kCtrlGroupPos:
            m_config->groupPosition = c.param == 1 ? GroupPosition::Left : GroupPosition::Top;
            if (m_cb.onConfigChanged) m_cb.onConfigChanged(false, true);
            InvalidateRect(m_hwnd, nullptr, FALSE);
            return;
        case kCtrlResetGeometry:
            if (m_cb.onResetWindowGeometry) m_cb.onResetWindowGeometry();
            return;
        case kCtrlIconSize:
            m_config->iconSize = static_cast<IconSizeLevel>(c.param);
            if (m_cb.onConfigChanged) m_cb.onConfigChanged(false, true);
            InvalidateRect(m_hwnd, nullptr, FALSE);
            return;
        case kCtrlViewMode:
            m_config->viewMode = c.param == 1 ? ViewMode::List : ViewMode::Tile;
            if (m_cb.onConfigChanged) m_cb.onConfigChanged(false, true);
            InvalidateRect(m_hwnd, nullptr, FALSE);
            return;
        case kCtrlPickBgImage: {
            std::wstring path;
            if (Dialogs::BrowseForFile(m_hwnd, L"选择皮肤背景图片",
                                       L"图片文件 (*.jpg;*.jpeg;*.png;*.bmp)\0*.jpg;*.jpeg;*.png;*.bmp\0所有文件 (*.*)\0*.*\0",
                                       path) && !path.empty()) {
                m_config->bgImagePath = path;
                if (m_cb.onConfigChanged) m_cb.onConfigChanged(false, false);
                InvalidateRect(m_hwnd, nullptr, FALSE);
            }
            return;
        }
        case kCtrlClearBgImage:
            m_config->bgImagePath.clear();
            if (m_cb.onConfigChanged) m_cb.onConfigChanged(false, false);
            InvalidateRect(m_hwnd, nullptr, FALSE);
            return;
        case kCtrlSortMode:
            m_config->sortMode = static_cast<SortMode>(c.param);
            if (m_cb.onConfigChanged) m_cb.onConfigChanged(false, true);
            InvalidateRect(m_hwnd, nullptr, FALSE);
            return;
        case kCtrlDoubleClick:
            m_config->launchMode = (m_config->launchMode == LaunchMode::DoubleClick)
                                       ? LaunchMode::SingleClick : LaunchMode::DoubleClick;
            if (m_cb.onConfigChanged) m_cb.onConfigChanged(false, false);
            InvalidateRect(m_hwnd, nullptr, FALSE);
            return;
        case kCtrlHideAfterLaunch:
            m_config->hideAfterLaunch = !m_config->hideAfterLaunch;
            if (m_cb.onConfigChanged) m_cb.onConfigChanged(false, false);
            InvalidateRect(m_hwnd, nullptr, FALSE);
            return;
        case kCtrlHoverSwitchGroup:
            m_config->hoverSwitchGroup = !m_config->hoverSwitchGroup;
            if (m_cb.onConfigChanged) m_cb.onConfigChanged(false, false);
            InvalidateRect(m_hwnd, nullptr, FALSE);
            return;
        case kCtrlPluginDisplayMode:
            m_config->pluginDisplayMode = static_cast<PluginDisplayMode>(c.param);
            if (m_cb.onConfigChanged) m_cb.onConfigChanged(false, true);
            InvalidateRect(m_hwnd, nullptr, FALSE);
            return;
        case kCtrlImportPlugin: {
            std::wstring path;
            if (Dialogs::BrowseForFileOrFolder(m_hwnd, L"导入插件（支持文件、快捷方式或文件夹）", path) && !path.empty()) {
                if (m_cb.onImportPlugin) m_cb.onImportPlugin(path);
                RebuildLayout();
                InvalidateRect(m_hwnd, nullptr, FALSE);
            }
            return;
        }
        case kCtrlReloadPlugins:
            if (m_cb.onReloadPlugins) m_cb.onReloadPlugins();
            RebuildLayout();
            InvalidateRect(m_hwnd, nullptr, FALSE);
            return;
        case kCtrlOpenPluginsDir:
            if (m_cb.onOpenPluginsDir) m_cb.onOpenPluginsDir();
            return;
        case kCtrlExportConfig:
            if (m_cb.onExportConfig) m_cb.onExportConfig();
            return;
        case kCtrlImportConfig:
            if (m_cb.onImportConfig) m_cb.onImportConfig();
            RefreshView();
            return;
        case kCtrlOpenDataDir:
            if (m_cb.onOpenDataDir) m_cb.onOpenDataDir();
            return;
        case kCtrlResetAllSettings:
            if (MessageBoxW(m_hwnd,
                            L"确定要将所有基础、界面与操作设置恢复为默认值吗？\n（您的分组与已添加的程序项目将被保留）",
                            L"恢复默认设置", MB_YESNO | MB_ICONQUESTION) == IDYES) {
                if (m_cb.onResetAllSettings) m_cb.onResetAllSettings();
                m_autoStart = ShellHelper::IsAutoStartEnabled();
                RefreshView();
            }
            return;
        default:
            return;
        }
    }
}

LRESULT CALLBACK SettingsWindow::StaticWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    SettingsWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = reinterpret_cast<SettingsWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->m_hwnd = hwnd;
    } else {
        self = reinterpret_cast<SettingsWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->WndProc(msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT SettingsWindow::WndProc(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_NCCALCSIZE:
        if (wParam == TRUE) return 0;
        break;
    case WM_CREATE: {
        DWORD corner = DWMWCP_ROUND;
        DwmSetWindowAttribute(m_hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));

        m_titleEdit = CreateWindowExW(
            0, L"EDIT", m_config ? m_config->appTitle.c_str() : L"YG启动器",
            WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
            0, 0, 134, 18, m_hwnd,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(kTitleEditCtrlId)),
            GetModuleHandleW(nullptr), nullptr);
        m_editFont = CreateFontW(-MulDiv(9, static_cast<int>(m_dpi), 72), 0, 0, 0, FW_NORMAL,
                                 FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                 CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS,
                                 L"Microsoft YaHei UI");
        SendMessageW(m_titleEdit, WM_SETFONT, reinterpret_cast<WPARAM>(m_editFont), TRUE);

        ApplyOpacity();
        DragAcceptFiles(m_hwnd, TRUE);
        RebuildLayout();
        return 0;
    }
    case WM_DROPFILES: {
        HDROP hDrop = reinterpret_cast<HDROP>(wParam);
        UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < count; ++i) {
            UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
            std::wstring p(len, L'\0');
            DragQueryFileW(hDrop, i, &p[0], len + 1);
            if (!p.empty() && m_cb.onImportPlugin) m_cb.onImportPlugin(p);
        }
        DragFinish(hDrop);
        RebuildLayout();
        InvalidateRect(m_hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_NCHITTEST: {
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ScreenToClient(m_hwnd, &pt);
        float x = PxToDip(static_cast<float>(pt.x));
        float y = PxToDip(static_cast<float>(pt.y));
        if (y <= kHeaderH && !PtInD2D(x, y, m_rcClose)) return HTCAPTION;
        return HTCLIENT;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        OnPaint();
        return 0;
    case WM_MOUSEMOVE: {
        float x = PxToDip(static_cast<float>(GET_X_LPARAM(lParam)));
        float y = PxToDip(static_cast<float>(GET_Y_LPARAM(lParam)));
        if (m_draggingPluginScroll) {
            float boxTop = kBodyTop + m_rcPluginListContent.top - m_scrollY;
            float boxH = std::max(1.0f, m_rcPluginListContent.bottom - m_rcPluginListContent.top);
            float trackH = std::max(1.0f, boxH - 10.0f);
            float thumbH = std::max(24.0f, trackH * (boxH / std::max(1.0f, m_pluginContentH)));
            float avail = std::max(1.0f, trackH - thumbH);
            float ratio = std::clamp((y - (boxTop + 5.0f) - m_pluginScrollDragOffset) / avail, 0.0f, 1.0f);
            m_pluginScrollY = ratio * std::max(0.0f, m_pluginContentH - boxH);
            InvalidateRect(m_hwnd, nullptr, FALSE);
            return 0;
        }
        if (m_draggingSliderId != 0) {
            HandleSliderDrag(x);
            return 0;
        }
        bool newClose = PtInD2D(x, y, m_rcClose);
        int newNav = -1;
        for (int i = 0; i < 5; ++i) {
            if (PtInD2D(x, y, m_rcNav[i])) { newNav = i; break; }
        }
        int newCtrl = 0, newParam = 0;
        if (y >= kBodyTop) {
            float cy = y - kBodyTop + m_scrollY;
            if (m_rcPluginListContent.bottom > m_rcPluginListContent.top &&
                PtInD2D(x, cy, m_rcPluginListContent)) {
                float innerY = cy - m_rcPluginListContent.top + m_pluginScrollY;
                for (const auto& c : m_pluginControls) {
                    if (PtInD2D(x, innerY, c.rect)) { newCtrl = c.id; newParam = c.param; break; }
                }
            } else {
                for (const auto& c : m_controls) {
                    if (PtInD2D(x, cy, c.rect)) { newCtrl = c.id; newParam = c.param; break; }
                }
            }
        }
        if (newClose != m_hoverClose || newNav != m_hoverNav ||
            newCtrl != m_hoverCtrlId || newParam != m_hoverCtrlParam) {
            m_hoverClose = newClose;
            m_hoverNav = newNav;
            m_hoverCtrlId = newCtrl;
            m_hoverCtrlParam = newParam;
            InvalidateRect(m_hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_LBUTTONDOWN: {
        float x = PxToDip(static_cast<float>(GET_X_LPARAM(lParam)));
        float y = PxToDip(static_cast<float>(GET_Y_LPARAM(lParam)));
        if (y >= kBodyTop) {
            float cy = y - kBodyTop + m_scrollY;
            // 插件列表独立滚动条拖动
            if (m_rcPluginListContent.bottom > m_rcPluginListContent.top) {
                float boxH = m_rcPluginListContent.bottom - m_rcPluginListContent.top;
                if (m_pluginContentH > boxH + 1.0f &&
                    x >= m_rcPluginListContent.right - 14.0f && x <= m_rcPluginListContent.right &&
                    cy >= m_rcPluginListContent.top && cy <= m_rcPluginListContent.bottom) {
                    float boxTop = kBodyTop + m_rcPluginListContent.top - m_scrollY;
                    float trackH = std::max(1.0f, boxH - 10.0f);
                    float thumbH = std::max(24.0f, trackH * (boxH / m_pluginContentH));
                    float maxScroll = std::max(1.0f, m_pluginContentH - boxH);
                    float thumbY = boxTop + 5.0f + (m_pluginScrollY / maxScroll) * (trackH - thumbH);
                    m_draggingPluginScroll = true;
                    m_pluginScrollDragOffset = (y >= thumbY && y <= thumbY + thumbH) ? (y - thumbY) : (thumbH * 0.5f);
                    SetCapture(m_hwnd);
                    return 0;
                }
            }
            for (const auto& c : m_controls) {
                if ((c.id == kCtrlSliderOpacity || c.id == kCtrlSliderSpacing ||
                     c.id == kCtrlSliderBgBlur || c.id == kCtrlSliderBgOpacity) &&
                    PtInD2D(x, cy, c.rect)) {
                    m_draggingSliderId = c.id;
                    m_draggingSliderRect = c.rect;
                    SetCapture(m_hwnd);
                    HandleSliderDrag(x);
                    return 0;
                }
            }
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        if (m_draggingPluginScroll) {
            m_draggingPluginScroll = false;
            ReleaseCapture();
            return 0;
        }
        if (m_draggingSliderId != 0) {
            m_draggingSliderId = 0;
            ReleaseCapture();
            return 0;
        }
        HandleClick(PxToDip(static_cast<float>(GET_X_LPARAM(lParam))),
                    PxToDip(static_cast<float>(GET_Y_LPARAM(lParam))));
        return 0;
    }
    case WM_MOUSEWHEEL: {
        int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ScreenToClient(m_hwnd, &pt);
        float mx = PxToDip(static_cast<float>(pt.x));
        float my = PxToDip(static_cast<float>(pt.y));
        if (my >= kBodyTop && m_rcPluginListContent.bottom > m_rcPluginListContent.top) {
            float cy = my - kBodyTop + m_scrollY;
            float boxH = m_rcPluginListContent.bottom - m_rcPluginListContent.top;
            if (m_pluginContentH > boxH + 1.0f && PtInD2D(mx, cy, m_rcPluginListContent)) {
                float maxPlugScroll = m_pluginContentH - boxH;
                float next = std::clamp(m_pluginScrollY + (static_cast<float>(-delta) / 120.0f) * 38.0f, 0.0f, maxPlugScroll);
                if (std::abs(next - m_pluginScrollY) > 0.1f) {
                    m_pluginScrollY = next;
                    InvalidateRect(m_hwnd, nullptr, FALSE);
                    return 0;
                }
            }
        }
        m_scrollY += (static_cast<float>(-delta) / 120.0f) * 44.0f;
        ClampScroll();
        UpdateTitleEditPosition();
        InvalidateRect(m_hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_CTLCOLOREDIT: {
        if (reinterpret_cast<HWND>(lParam) == m_titleEdit && m_config) {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            ThemePalette pal = Theme::Resolve(m_config->themeMode);
            COLORREF bg = RGB((pal.cardBg >> 16) & 0xFF, (pal.cardBg >> 8) & 0xFF, pal.cardBg & 0xFF);
            COLORREF fg = RGB((pal.textPrimary >> 16) & 0xFF, (pal.textPrimary >> 8) & 0xFF, pal.textPrimary & 0xFF);
            SetBkColor(hdc, bg);
            SetTextColor(hdc, fg);
            if (m_editBgBrush) DeleteObject(m_editBgBrush);
            m_editBgBrush = CreateSolidBrush(bg);
            return reinterpret_cast<LRESULT>(m_editBgBrush);
        }
        break;
    }
    case WM_COMMAND: {
        if (LOWORD(wParam) == kTitleEditCtrlId && (HIWORD(wParam) == EN_SETFOCUS || HIWORD(wParam) == EN_KILLFOCUS)) {
            InvalidateRect(m_hwnd, nullptr, FALSE);
            return 0;
        }
        if (LOWORD(wParam) == kTitleEditCtrlId && HIWORD(wParam) == EN_CHANGE && m_titleEdit && m_config) {
            int len = GetWindowTextLengthW(m_titleEdit);
            std::wstring text(len, L'\0');
            if (len > 0) GetWindowTextW(m_titleEdit, &text[0], len + 1);
            if (!text.empty() && text != m_config->appTitle) {
                m_config->appTitle = text;
                if (m_cb.onConfigChanged) m_cb.onConfigChanged(false, false);
            }
            return 0;
        }
        break;
    }
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        if (m_recordingMode != 0) {
            HandleHotkeyCapture(wParam);
            return 0;
        }
        if (wParam == VK_ESCAPE) {
            Close();
            return 0;
        }
        break;
    case WM_DPICHANGED: {
        m_dpi = HIWORD(wParam);
        const auto* suggested = reinterpret_cast<const RECT*>(lParam);
        SetWindowPos(m_hwnd, nullptr,
                     suggested->left, suggested->top,
                     static_cast<int>(std::round(DipToPx(kWndW))),
                     static_cast<int>(std::round(DipToPx(kWndH))),
                     SWP_NOZORDER | SWP_NOACTIVATE);
        if (m_d2d && m_d2d->rt) {
            m_d2d->rt->SetDpi(static_cast<float>(m_dpi), static_cast<float>(m_dpi));
            m_d2d->rt->Resize(D2D1::SizeU(
                static_cast<UINT32>(std::round(DipToPx(kWndW))),
                static_cast<UINT32>(std::round(DipToPx(kWndH)))));
        }
        if (m_titleEdit) {
            if (m_editFont) DeleteObject(m_editFont);
            m_editFont = CreateFontW(-MulDiv(9, static_cast<int>(m_dpi), 72), 0, 0, 0, FW_NORMAL,
                                     FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                     CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS,
                                     L"Microsoft YaHei UI");
            SendMessageW(m_titleEdit, WM_SETFONT, reinterpret_cast<WPARAM>(m_editFont), TRUE);
            UpdateTitleEditPosition();
        }
        InvalidateRect(m_hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_DESTROY:
        m_d2d->Discard();
        if (m_editBgBrush) { DeleteObject(m_editBgBrush); m_editBgBrush = nullptr; }
        m_hwnd = nullptr;
        m_titleEdit = nullptr;
        return 0;
    }
    return DefWindowProcW(m_hwnd, msg, wParam, lParam);
}

} // namespace sonic
