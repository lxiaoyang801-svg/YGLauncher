#include "ui/MainWindow.h"
#include "core/ConfigStore.h"
#include "core/PinyinHelper.h"
#include "core/ShellHelper.h"
#include "ui/Dialogs.h"

#include <dwmapi.h>
#include <ole2.h>
#include <psapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <windowsx.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cwctype>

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

namespace {

constexpr float kTitleHeightDip = 42.0f;
constexpr float kTopGroupHeightDip = 38.0f;
constexpr float kLeftGroupWidthDip = 102.0f;
constexpr float kPluginBarHeightDip = 40.0f;
constexpr float kDockStripDip = 4.0f;
constexpr float kDockSnapThresholdDip = 12.0f;
constexpr int kSearchEditId = 2001;

bool PointInRect(float x, float y, const D2D1_RECT_F& r) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

D2D1_RECT_F OffsetRectF(const D2D1_RECT_F& r, float dx, float dy) {
    return D2D1::RectF(r.left + dx, r.top + dy, r.right + dx, r.bottom + dy);
}

// 从全局内存安全读取带长度上限的宽字符串（防无 '\0' 结尾的畸形剪贴板数据越界读）
std::wstring ReadSafeWideFromHGlobal(HGLOBAL hMem, size_t maxChars = 2048) {
    if (!hMem) return {};
    SIZE_T byteSz = GlobalSize(hMem);
    if (byteSz < sizeof(wchar_t)) return {};
    size_t capChars = std::min<size_t>(byteSz / sizeof(wchar_t), maxChars);
    const wchar_t* ptr = static_cast<const wchar_t*>(GlobalLock(hMem));
    if (!ptr) return {};
    size_t len = wcsnlen(ptr, capChars);
    std::wstring res(ptr, len);
    GlobalUnlock(hMem);
    return res;
}

// 规范化浏览器拖入的网址文本（支持直接双击全选地址栏无协议头域名如 www.baidu.com / github.com/xxx）
bool NormalizeDroppedUrl(const std::wstring& raw, std::wstring& outUrl, std::wstring& outTitle) {
    std::wstring s = raw;
    // 只取第一行并去除首尾空白
    size_t nl = s.find_first_of(L"\r\n");
    if (nl != std::wstring::npos) s.resize(nl);
    while (!s.empty() && iswspace(s.front())) s.erase(s.begin());
    while (!s.empty() && iswspace(s.back())) s.pop_back();
    if (s.empty() || s.size() > 2048) return false;
    // 排除带空格的普通句子（网址不应含空格）
    if (s.find(L' ') != std::wstring::npos || s.find(L'\t') != std::wstring::npos) return false;

    std::wstring low = s;
    std::transform(low.begin(), low.end(), low.begin(), [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
    bool hasScheme = (low.rfind(L"http://", 0) == 0 || low.rfind(L"https://", 0) == 0);
    if (hasScheme) {
        outUrl = s;
    } else if (low.rfind(L"www.", 0) == 0) {
        outUrl = L"https://" + s;
    } else {
        // 识别常见裸域名（如 github.com、zhihu.com/question/123、localhost:8080）
        size_t slash = s.find(L'/');
        std::wstring host = (slash == std::wstring::npos) ? s : s.substr(0, slash);
        size_t dot = host.rfind(L'.');
        bool looksLikeHost = (dot != std::wstring::npos && dot > 0 && dot + 2 <= host.size());
        if (!looksLikeHost && low.rfind(L"localhost:", 0) != 0) return false;
        // 排除本地磁盘路径（如 C:\foo.exe）
        if (s.size() >= 2 && s[1] == L':' && (s.size() < 3 || s[2] == L'\\' || s[2] == L'/')) return false;
        outUrl = L"https://" + s;
    }

    // 提取简洁主机名作默认标题
    size_t schemePos = outUrl.find(L"://");
    size_t hostStart = (schemePos == std::wstring::npos) ? 0 : (schemePos + 3);
    size_t hostEnd = outUrl.find_first_of(L"/?#", hostStart);
    std::wstring host = (hostEnd == std::wstring::npos) ? outUrl.substr(hostStart) : outUrl.substr(hostStart, hostEnd - hostStart);
    if (host.size() > 4 && _wcsnicmp(host.c_str(), L"www.", 4) == 0) host.erase(0, 4);
    outTitle = host.empty() ? L"新网址" : host;
    return true;
}

// 轻量 OLE IDropTarget：支持从浏览器拖入网址（CFSTR_INETURLW / CF_UNICODETEXT）并完全兼容 CF_HDROP 文件拖入
class MainWindowDropTarget final : public IDropTarget {
public:
    explicit MainWindowDropTarget(MainWindow* owner)
        : m_owner(owner),
          m_cfInetUrlW(static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_INETURLW))) {}

    void Detach() { m_owner = nullptr; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IDropTarget) {
            *ppv = static_cast<IDropTarget*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(++m_refCount); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG c = static_cast<ULONG>(--m_refCount);
        if (c == 0) delete this;
        return c;
    }

    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* pDataObj, DWORD, POINTL pt, DWORD* pdwEffect) override {
        m_canAccept = false;
        if (m_owner && pDataObj) {
            FORMATETC feDrop = { CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
            FORMATETC feUrl  = { m_cfInetUrlW, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
            FORMATETC feTxt  = { CF_UNICODETEXT, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
            if (pDataObj->QueryGetData(&feDrop) == S_OK ||
                (m_cfInetUrlW != 0 && pDataObj->QueryGetData(&feUrl) == S_OK) ||
                pDataObj->QueryGetData(&feTxt) == S_OK) {
                m_canAccept = true;
            }
        }
        UpdateHover(pt);
        if (pdwEffect) *pdwEffect = m_canAccept ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DragOver(DWORD, POINTL pt, DWORD* pdwEffect) override {
        UpdateHover(pt);
        if (pdwEffect) *pdwEffect = m_canAccept ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DragLeave() override {
        m_canAccept = false;
        if (m_owner) m_owner->SetOleDropHoverPluginBar(false);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Drop(IDataObject* pDataObj, DWORD, POINTL pt, DWORD* pdwEffect) override {
        if (m_owner) m_owner->SetOleDropHoverPluginBar(false);
        if (!m_owner || !pDataObj) {
            if (pdwEffect) *pdwEffect = DROPEFFECT_NONE;
            return S_OK;
        }
        HWND hwnd = m_owner->Handle();
        POINT cli = { pt.x, pt.y };
        if (hwnd) ScreenToClient(hwnd, &cli);
        UINT dpi = hwnd ? GetDpiForWindow(hwnd) : 96;
        float dropYDip = static_cast<float>(cli.y) * 96.0f / static_cast<float>(dpi > 0 ? dpi : 96);

        // 1. 优先处理文件/文件夹拖放（CF_HDROP）
        FORMATETC feDrop = { CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
        STGMEDIUM stg = {};
        if (SUCCEEDED(pDataObj->GetData(&feDrop, &stg))) {
            HDROP hDrop = static_cast<HDROP>(GlobalLock(stg.hGlobal));
            std::vector<std::wstring> paths;
            if (hDrop) {
                UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
                paths.reserve(count);
                for (UINT i = 0; i < count; ++i) {
                    UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
                    std::wstring p(len, L'\0');
                    DragQueryFileW(hDrop, i, &p[0], len + 1);
                    paths.push_back(std::move(p));
                }
                GlobalUnlock(stg.hGlobal);
            }
            ReleaseStgMedium(&stg);
            if (!paths.empty()) {
                m_owner->OnOleDropFiles(paths, dropYDip);
                if (pdwEffect) *pdwEffect = DROPEFFECT_COPY;
                return S_OK;
            }
        }

        // 2. 处理浏览器拖入的网址（CFSTR_INETURLW 或双击全选地址栏文本 CF_UNICODETEXT）
        std::wstring urlRaw;
        if (m_cfInetUrlW != 0) {
            FORMATETC feUrl = { m_cfInetUrlW, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
            STGMEDIUM stgUrl = {};
            if (SUCCEEDED(pDataObj->GetData(&feUrl, &stgUrl))) {
                urlRaw = ReadSafeWideFromHGlobal(stgUrl.hGlobal);
                ReleaseStgMedium(&stgUrl);
            }
        }
        if (urlRaw.empty()) {
            FORMATETC feTxt = { CF_UNICODETEXT, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
            STGMEDIUM stgTxt = {};
            if (SUCCEEDED(pDataObj->GetData(&feTxt, &stgTxt))) {
                urlRaw = ReadSafeWideFromHGlobal(stgTxt.hGlobal);
                ReleaseStgMedium(&stgTxt);
            }
        }

        if (!urlRaw.empty()) {
            m_owner->OnOleDropUrlText(urlRaw, dropYDip);
            if (pdwEffect) *pdwEffect = DROPEFFECT_COPY;
            return S_OK;
        }
        if (pdwEffect) *pdwEffect = DROPEFFECT_NONE;
        return S_OK;
    }

private:
    void UpdateHover(POINTL pt) {
        if (!m_owner || !m_canAccept) return;
        HWND hwnd = m_owner->Handle();
        if (!hwnd) return;
        POINT cli = { pt.x, pt.y };
        ScreenToClient(hwnd, &cli);
        RECT cr = {};
        GetClientRect(hwnd, &cr);
        UINT dpi = GetDpiForWindow(hwnd);
        float yDip = static_cast<float>(cli.y) * 96.0f / static_cast<float>(dpi > 0 ? dpi : 96);
        float hDip = static_cast<float>(cr.bottom - cr.top) * 96.0f / static_cast<float>(dpi > 0 ? dpi : 96);
        m_owner->SetOleDropHoverPluginBar(yDip >= hDip - kPluginBarHeightDip);
    }

    std::atomic<LONG> m_refCount{ 1 };
    MainWindow* m_owner = nullptr;
    bool m_canAccept = false;
    CLIPFORMAT m_cfInetUrlW = 0;
};

std::wstring ToLowerStr(const std::wstring& s) {
    std::wstring out = s;
    std::transform(out.begin(), out.end(), out.begin(), [](wchar_t c) {
        return static_cast<wchar_t>(std::towlower(c));
    });
    return out;
}

} // namespace

MainWindow::MainWindow() = default;

MainWindow::~MainWindow() {
    HideItemTooltip();
    ClosePluginOverflowPopup();
    if (m_tooltipHwnd && IsWindow(m_tooltipHwnd)) {
        DestroyWindow(m_tooltipHwnd);
        m_tooltipHwnd = nullptr;
    }
    m_settingsWindow.Close();
    m_plugins.Shutdown();
    m_tray.Destroy();
    if (m_searchFont) {
        DeleteObject(m_searchFont);
        m_searchFont = nullptr;
    }
    if (m_searchBgBrush) {
        DeleteObject(m_searchBgBrush);
        m_searchBgBrush = nullptr;
    }
}

UINT MainWindow::QueryWindowDpi() const {
    if (m_hwnd) {
        HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
        if (hUser32) {
            using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
            auto fn = reinterpret_cast<GetDpiForWindowFn>(GetProcAddress(hUser32, "GetDpiForWindow"));
            if (fn) {
                UINT dpi = fn(m_hwnd);
                if (dpi >= 96) return dpi;
            }
        }
    }
    HDC hdc = GetDC(nullptr);
    UINT dpi = static_cast<UINT>(GetDeviceCaps(hdc, LOGPIXELSY));
    ReleaseDC(nullptr, hdc);
    return dpi >= 96 ? dpi : 96;
}

void MainWindow::ApplyWindowStyleAndRoundCorners() {
    if (!m_hwnd) return;
    // Windows 11 原生圆角（Win10 上自动静默忽略，不再调用 DwmExtendFrameIntoClientArea 避免灰边）
    DWORD cornerPref = DWMWCP_ROUND;
    DwmSetWindowAttribute(m_hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &cornerPref, sizeof(cornerPref));
}

void MainWindow::ApplyWindowEffects() {
    if (!m_hwnd) return;
    // 窗口透明度
    BYTE alpha = static_cast<BYTE>(std::clamp(m_config.windowOpacity, 40, 100) * 255 / 100);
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

    // 同步全局弹窗主题风格与透明度（规则第 11 条）
    Dialogs::SetAppearance(m_config.themeMode, m_config.windowOpacity);
    m_plugins.SetAppearance(Theme::Resolve(m_config.themeMode).isDark, alpha);
    if (m_tooltipHwnd && IsWindow(m_tooltipHwnd)) {
        m_tipIsDark = Theme::Resolve(m_config.themeMode).isDark;
        LONG_PTR tipEx = GetWindowLongPtrW(m_tooltipHwnd, GWL_EXSTYLE);
        if (!(tipEx & WS_EX_LAYERED)) SetWindowLongPtrW(m_tooltipHwnd, GWL_EXSTYLE, tipEx | WS_EX_LAYERED);
        SetLayeredWindowAttributes(m_tooltipHwnd, 0, alpha, LWA_ALPHA);
        InvalidateRect(m_tooltipHwnd, nullptr, FALSE);
    }
    if (m_overflowPopupHwnd && IsWindow(m_overflowPopupHwnd)) {
        SetLayeredWindowAttributes(m_overflowPopupHwnd, 0, alpha, LWA_ALPHA);
        InvalidateRect(m_overflowPopupHwnd, nullptr, FALSE);
    }

    UpdateTopmostState();
}

void MainWindow::UnregisterAllHotkeys() {
    if (!m_hwnd) return;
    UnregisterHotKey(m_hwnd, kHotkeyToggleWindow);
    for (const auto& kv : m_hotkeyToPluginId) {
        UnregisterHotKey(m_hwnd, kv.first);
    }
    m_hotkeyToPluginId.clear();
    for (const auto& kv : m_hotkeyToItemId) {
        UnregisterHotKey(m_hwnd, kv.first);
    }
    m_hotkeyToItemId.clear();
}

void MainWindow::RegisterAllHotkeys() {
    if (!m_hwnd) return;
    UnregisterAllHotkeys();

    if (m_config.toggleHotkey.IsValid()) {
        RegisterHotKey(m_hwnd, kHotkeyToggleWindow,
                       m_config.toggleHotkey.modifiers, m_config.toggleHotkey.vk);
    }

    int nextId = kHotkeyPluginBase;
    const auto& plugEntries = m_plugins.Entries();
    for (const auto& kv : m_config.pluginHotkeys) {
        if (!kv.second.IsValid()) continue;
        // 跳过已禁用的插件，不白白占用全局快捷键
        bool isDisabled = false;
        for (const auto& pe : plugEntries) {
            if (_wcsicmp(pe.id.c_str(), kv.first.c_str()) == 0 ||
                _wcsicmp(pe.filePath.c_str(), kv.first.c_str()) == 0) {
                isDisabled = pe.disabled;
                break;
            }
        }
        if (isDisabled) continue;
        if (RegisterHotKey(m_hwnd, nextId, kv.second.modifiers, kv.second.vk)) {
            m_hotkeyToPluginId[nextId] = kv.first;
            ++nextId;
        }
    }

    int nextItemId = kHotkeyItemBase;
    for (const auto& g : m_config.groups) {
        for (const auto& it : g.items) {
            if (!it.hotkey.IsValid()) continue;
            if (RegisterHotKey(m_hwnd, nextItemId, it.hotkey.modifiers, it.hotkey.vk)) {
                m_hotkeyToItemId[nextItemId] = it.id;
                ++nextItemId;
            }
        }
    }
}

bool MainWindow::Create(HINSTANCE hInstance, bool startMinimized) {
    m_hInstance = hInstance;
    ConfigStore::Load(m_config);
    m_renderer.Initialize();
    m_iconCache.Initialize();

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS | CS_DROPSHADOW;
    wc.lpfnWndProc = &MainWindow::StaticWndProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = kWindowClassName;
    if (!RegisterClassExW(&wc)) return false;

    m_dpi = QueryWindowDpi();
    int wPx = static_cast<int>(std::round(DipToPx(static_cast<float>(std::max(340, m_config.windowWidthDip)))));
    int hPx = static_cast<int>(std::round(DipToPx(static_cast<float>(std::max(380, m_config.windowHeightDip)))));

    int xPx = m_config.windowX;
    int yPx = m_config.windowY;
    if (xPx == CW_USEDEFAULT || yPx == CW_USEDEFAULT) {
        RECT work = {};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        xPx = work.left + ((work.right - work.left) - wPx) / 2;
        yPx = work.top + ((work.bottom - work.top) - hPx) / 2;
    }

    // WS_EX_TOOLWINDOW 避免 Win+D 显示桌面时把置顶启动器最小化隐藏，也不占用任务栏
    m_hwnd = CreateWindowExW(
        WS_EX_ACCEPTFILES | WS_EX_TOOLWINDOW,
        kWindowClassName,
        m_config.appTitle.c_str(),
        WS_POPUP | WS_CLIPCHILDREN,
        xPx, yPx, wPx, hPx,
        nullptr, nullptr, hInstance, this);

    if (!m_hwnd) return false;

    // 管理员权限运行时放行来自普通权限资源管理器/二次双击进程的消息（突破 Windows UIPI 隔离）
    // 1) kMsgActivateInstance：确保收缩/隐藏状态下双击 EXE 能唤醒高权限已有实例
    // 2) WM_DROPFILES / WM_COPYDATA / WM_COPYGLOBALDATA：确保管理员模式下仍支持从桌面/文件夹拖拽添加软件与插件
    ChangeWindowMessageFilterEx(m_hwnd, kMsgActivateInstance, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(m_hwnd, WM_DROPFILES, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(m_hwnd, WM_COPYDATA, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(m_hwnd, 0x0049 /*WM_COPYGLOBALDATA*/, MSGFLT_ALLOW, nullptr);

    m_dpi = QueryWindowDpi();
    // 注册 OLE IDropTarget，支持浏览器双击全选拖入网址与文件/文件夹拖放
    auto* dt = new MainWindowDropTarget(this);
    if (SUCCEEDED(RegisterDragDrop(m_hwnd, dt))) {
        m_dropTarget = dt;
    } else {
        dt->Detach();
        dt->Release();
    }
    ApplyWindowStyleAndRoundCorners();
    ApplyWindowEffects();

    m_tray.Create(m_hwnd, m_config.appTitle);
    SendMessageW(m_hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(m_tray.GetAppIcon()));
    SendMessageW(m_hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(m_tray.GetAppIcon()));

    m_plugins.Initialize(
        m_hwnd,
        [this](bool active) { m_pluginPopupActive = active; },
        [this]() {
            if (m_hwnd && IsWindow(m_hwnd)) {
                RecalculateLayout();
                InvalidateRect(m_hwnd, nullptr, FALSE);
                m_settingsWindow.RefreshView();
            }
        },
        [this](const std::wstring& faultPath) {
            bool exists = false;
            for (const auto& pp : m_config.pausedPluginPaths) {
                if (_wcsicmp(pp.c_str(), faultPath.c_str()) == 0) { exists = true; break; }
            }
            if (!exists) m_config.pausedPluginPaths.push_back(faultPath);
            ScheduleSaveConfig();
        });
    // 首屏先行：先注册热键并立即显示主窗口，把插件拉起与磁盘巡检延后到首帧之后执行，压低冷启动耗时
    RegisterAllHotkeys();
    SetTimer(m_hwnd, kTimerDockCheck, 150, nullptr);

    RecalculateLayout();

    if (!startMinimized) {
        ShowWindow(m_hwnd, SW_SHOW);
        UpdateWindow(m_hwnd);
        DetectDockEdge();
    } else {
        SetTimer(m_hwnd, kTimerTrimMemory, 3000, nullptr);
    }

    PostMessageW(m_hwnd, kMsgDeferredInit, 0, 0);
    return true;
}

LRESULT CALLBACK MainWindow::StaticWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    MainWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = reinterpret_cast<MainWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->m_hwnd = hwnd;
    } else {
        self = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->WndProc(msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT MainWindow::WndProc(UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == m_tray.GetTaskbarCreatedMessage() && msg != 0) {
        m_tray.Recreate();
        return 0;
    }

    switch (msg) {
    case WM_NCCALCSIZE:
        if (wParam == TRUE) return 0;
        break;

    case WM_NCHITTEST: {
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ScreenToClient(m_hwnd, &pt);
        if (!m_isDockedHidden && DetectResizeEdgePx(pt.x, pt.y) != 0) {
            return HTCLIENT;
        }
        HitResult hit = HitTestDip(PxToDip(static_cast<float>(pt.x)), PxToDip(static_cast<float>(pt.y)));
        if (hit.zone == HitZone::TitleBar) return HTCAPTION;
        return HTCLIENT;
    }

    case WM_SETCURSOR: {
        if (LOWORD(lParam) == HTCLIENT && !m_isDockedHidden) {
            POINT pt = {};
            GetCursorPos(&pt);
            ScreenToClient(m_hwnd, &pt);
            int edge = m_resizeEdge != 0 ? m_resizeEdge : DetectResizeEdgePx(pt.x, pt.y);
            if (edge != 0) {
                UpdateResizeCursor(edge);
                return TRUE;
            }
        }
        break;
    }

    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        mmi->ptMinTrackSize.x = static_cast<LONG>(DipToPx(340.0f));
        mmi->ptMinTrackSize.y = static_cast<LONG>(DipToPx(380.0f));
        return 0;
    }

    case WM_SIZE: {
        UINT wPx = LOWORD(lParam);
        UINT hPx = HIWORD(lParam);
        if (wPx > 0 && hPx > 0) {
            m_widthDip = PxToDip(static_cast<float>(wPx));
            m_heightDip = PxToDip(static_cast<float>(hPx));
            m_renderer.Resize(wPx, hPx);
            RecalculateLayout();
            UpdateSearchBoxBounds();
            InvalidateRect(m_hwnd, nullptr, FALSE);
        }
        return 0;
    }

    case WM_DPICHANGED: {
        m_dpi = HIWORD(wParam);
        m_renderer.SetDpi(m_dpi);
        const auto* suggested = reinterpret_cast<const RECT*>(lParam);
        SetWindowPos(m_hwnd, nullptr,
                     suggested->left, suggested->top,
                     suggested->right - suggested->left,
                     suggested->bottom - suggested->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        if (m_hwndSearch) {
            if (m_searchFont) DeleteObject(m_searchFont);
            m_searchFont = CreateFontW(-MulDiv(9, static_cast<int>(m_dpi), 72), 0, 0, 0, FW_NORMAL,
                                       FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                       CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS,
                                       L"Microsoft YaHei UI");
            SendMessageW(m_hwndSearch, WM_SETFONT, reinterpret_cast<WPARAM>(m_searchFont), TRUE);
            UpdateSearchBoxBounds();
        }
        RecalculateLayout();
        InvalidateRect(m_hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_SETTINGCHANGE:
        if (m_config.themeMode == ThemeMode::FollowSystem) {
            InvalidateRect(m_hwnd, nullptr, FALSE);
            m_settingsWindow.RefreshView();
        }
        return 0;

    case WM_EXITSIZEMOVE: {
        if (!m_isDockedHidden) {
            RECT rc = {};
            GetWindowRect(m_hwnd, &rc);
            m_config.windowX = rc.left;
            m_config.windowY = rc.top;
            m_config.windowWidthDip = static_cast<int>(std::round(PxToDip(static_cast<float>(rc.right - rc.left))));
            m_config.windowHeightDip = static_cast<int>(std::round(PxToDip(static_cast<float>(rc.bottom - rc.top))));
            DetectDockEdge();
            ScheduleSaveConfig();
        }
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT:
        OnPaint();
        return 0;

    case WM_MOUSEMOVE: {
        if (m_resizeEdge != 0) {
            POINT cur = {};
            GetCursorPos(&cur);
            int dx = cur.x - m_resizeStartPt.x;
            int dy = cur.y - m_resizeStartPt.y;
            RECT r = m_resizeStartRect;
            int minW = static_cast<int>(std::round(DipToPx(340.0f)));
            int minH = static_cast<int>(std::round(DipToPx(380.0f)));
            if (m_resizeEdge & 1) r.left = std::min(r.right - minW, r.left + dx);
            if (m_resizeEdge & 2) r.right = std::max(r.left + minW, r.right + dx);
            if (m_resizeEdge & 4) r.top = std::min(r.bottom - minH, r.top + dy);
            if (m_resizeEdge & 8) r.bottom = std::max(r.top + minH, r.bottom + dy);
            SetWindowPos(m_hwnd, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        if (!m_trackingMouse) {
            TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, m_hwnd, 0 };
            TrackMouseEvent(&tme);
            m_trackingMouse = true;
        }
        if (m_isDockedHidden) ExpandFromDockEdge();
        // 鼠标真正进入窗口后，解除“双击托盘展开保持”，恢复正常移出自动收缩
        m_holdExpandedUntilBlur = false;
        OnMouseMove(PxToDip(static_cast<float>(GET_X_LPARAM(lParam))),
                    PxToDip(static_cast<float>(GET_Y_LPARAM(lParam))));
        return 0;
    }

    case WM_MOUSELEAVE:
        m_trackingMouse = false;
        m_pendingHoverGroupIdx = -1;
        m_pendingTooltipIdx = -1;
        KillTimer(m_hwnd, kTimerHoverGroup);
        KillTimer(m_hwnd, kTimerItemTooltip);
        HideItemTooltip();
        // 右键菜单或模态弹窗期间保留当前悬停背景，防止右键弹出菜单时高亮瞬间消失
        if (!m_menuActive) {
            m_hover = {};
            InvalidateRect(m_hwnd, nullptr, FALSE);
        }
        return 0;

    case WM_ACTIVATE:
        if (LOWORD(wParam) == WA_INACTIVE) {
            // 双击托盘第 2 下或双击 EXE 唤醒瞬间，系统可能短暂把焦点给任务栏/资源管理器，
            // 在保护期内不解除展开保持，避免刚展开 300ms 就立刻缩回
            if (GetTickCount64() >= m_holdExpandProtectUntilTick) {
                m_holdExpandedUntilBlur = false;
            }
            HideItemTooltip();
            if (m_searchOpen && !m_menuActive) {
                ToggleSearchBox(false);
            }
        }
        return 0;

    case WM_CTLCOLOREDIT: {
        if (reinterpret_cast<HWND>(lParam) == m_hwndSearch) {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            ThemePalette pal = Theme::Resolve(m_config.themeMode);
            COLORREF bgCol = RGB((pal.cardBg >> 16) & 0xFF, (pal.cardBg >> 8) & 0xFF, pal.cardBg & 0xFF);
            COLORREF txtCol = RGB((pal.textPrimary >> 16) & 0xFF, (pal.textPrimary >> 8) & 0xFF, pal.textPrimary & 0xFF);
            SetBkColor(hdc, bgCol);
            SetTextColor(hdc, txtCol);
            if (!m_searchBgBrush || m_searchBgColor != bgCol) {
                if (m_searchBgBrush) DeleteObject(m_searchBgBrush);
                m_searchBgBrush = CreateSolidBrush(bgCol);
                m_searchBgColor = bgCol;
            }
            return reinterpret_cast<LRESULT>(m_searchBgBrush);
        }
        break;
    }

    case WM_LBUTTONDOWN: {
        int cx = GET_X_LPARAM(lParam);
        int cy = GET_Y_LPARAM(lParam);
        int edge = !m_isDockedHidden ? DetectResizeEdgePx(cx, cy) : 0;
        if (edge != 0) {
            m_resizeEdge = edge;
            GetCursorPos(&m_resizeStartPt);
            GetWindowRect(m_hwnd, &m_resizeStartRect);
            SetCapture(m_hwnd);
            return 0;
        }
        OnLButtonDown(PxToDip(static_cast<float>(cx)), PxToDip(static_cast<float>(cy)));
        return 0;
    }

    case WM_LBUTTONUP:
        if (m_resizeEdge != 0) {
            m_resizeEdge = 0;
            ReleaseCapture();
            RECT rc = {};
            GetWindowRect(m_hwnd, &rc);
            m_config.windowX = rc.left;
            m_config.windowY = rc.top;
            m_config.windowWidthDip = static_cast<int>(std::round(PxToDip(static_cast<float>(rc.right - rc.left))));
            m_config.windowHeightDip = static_cast<int>(std::round(PxToDip(static_cast<float>(rc.bottom - rc.top))));
            DetectDockEdge();
            ScheduleSaveConfig();
            return 0;
        }
        OnLButtonUp(PxToDip(static_cast<float>(GET_X_LPARAM(lParam))),
                    PxToDip(static_cast<float>(GET_Y_LPARAM(lParam))));
        return 0;

    case WM_LBUTTONDBLCLK:
        OnLButtonDblClk(PxToDip(static_cast<float>(GET_X_LPARAM(lParam))),
                        PxToDip(static_cast<float>(GET_Y_LPARAM(lParam))));
        return 0;

    case WM_RBUTTONUP:
        OnRButtonUp(PxToDip(static_cast<float>(GET_X_LPARAM(lParam))),
                    PxToDip(static_cast<float>(GET_Y_LPARAM(lParam))));
        return 0;

    case WM_MOUSEWHEEL:
        OnMouseWheel(GET_WHEEL_DELTA_WPARAM(wParam));
        return 0;

    case WM_DROPFILES:
        OnDropFiles(reinterpret_cast<HDROP>(wParam));
        return 0;

    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) {
            if (m_searchOpen) ToggleSearchBox(false);
            else HideToTray();
            return 0;
        }
        if (wParam == 'F' && (GetKeyState(VK_CONTROL) & 0x8000)) {
            ToggleSearchBox(true);
            return 0;
        }
        break;

    case WM_COMMAND: {
        if (LOWORD(wParam) == kSearchEditId && HIWORD(wParam) == EN_CHANGE && m_hwndSearch) {
            int len = GetWindowTextLengthW(m_hwndSearch);
            std::wstring text(len, L'\0');
            if (len > 0) GetWindowTextW(m_hwndSearch, &text[0], len + 1);
            m_searchQuery = text;
            m_scrollY = 0.0f;
            RecalculateLayout();
            InvalidateRect(m_hwnd, nullptr, FALSE);
            return 0;
        }
        break;
    }

    case WM_HOTKEY: {
        int hkId = static_cast<int>(wParam);
        if (hkId == kHotkeyToggleWindow) {
            if (IsWindowVisible(m_hwnd) && !m_isDockedHidden && GetForegroundWindow() == m_hwnd) {
                HideToTray();
            } else {
                ActivateAndShow();
            }
            return 0;
        }
        auto it = m_hotkeyToPluginId.find(hkId);
        if (it != m_hotkeyToPluginId.end()) {
            m_plugins.TriggerPluginById(it->second, m_hwnd);
            return 0;
        }
        auto itItem = m_hotkeyToItemId.find(hkId);
        if (itItem != m_hotkeyToItemId.end()) {
            uint64_t targetId = itItem->second;
            for (int gi = 0; gi < static_cast<int>(m_config.groups.size()); ++gi) {
                for (int ii = 0; ii < static_cast<int>(m_config.groups[gi].items.size()); ++ii) {
                    if (m_config.groups[gi].items[ii].id == targetId) {
                        LaunchItemRef({ gi, ii }, false);
                        return 0;
                    }
                }
            }
            return 0;
        }
        break;
    }

    case WM_TIMER:
        if (wParam == kTimerDockCheck) {
            OnDockTimer();
            return 0;
        }
        if (wParam == kTimerTrimMemory) {
            KillTimer(m_hwnd, kTimerTrimMemory);
            if (!IsWindowVisible(m_hwnd)) TrimWorkingSet();
            return 0;
        }
        if (wParam == kTimerStartupTrim) {
            KillTimer(m_hwnd, kTimerStartupTrim);
            SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
            return 0;
        }
        if (wParam == kTimerSaveConfig) {
            KillTimer(m_hwnd, kTimerSaveConfig);
            SaveConfigNow();
            return 0;
        }
        if (wParam == kTimerHoverGroup) {
            KillTimer(m_hwnd, kTimerHoverGroup);
            if (m_config.hoverSwitchGroup && m_pendingHoverGroupIdx >= 0 &&
                m_hover.zone == HitZone::GroupTab && m_hover.index == m_pendingHoverGroupIdx) {
                SwitchActiveGroup(m_pendingHoverGroupIdx);
            }
            m_pendingHoverGroupIdx = -1;
            return 0;
        }
        if (wParam == kTimerDragAnim) {
            StepDragAnimation();
            return 0;
        }
        if (wParam == kTimerItemTooltip) {
            KillTimer(m_hwnd, kTimerItemTooltip);
            if (m_pendingTooltipIdx >= 0 && !m_menuActive && m_dragKind == DragKind::None &&
                m_hover.zone == HitZone::GridItem && m_hover.index == m_pendingTooltipIdx) {
                ShowItemTooltip(m_pendingTooltipIdx);
            }
            return 0;
        }
        break;

    case WM_CAPTURECHANGED:
        if (m_draggingScroll) {
            m_draggingScroll = false;
        }
        if (m_dragKind != DragKind::None || m_pressKind != DragKind::None) {
            CancelActiveDrag();
        }
        return 0;

    case kMsgSearchBlurCheck:
        if (m_searchOpen && !m_menuActive && GetFocus() != m_hwndSearch) {
            ToggleSearchBox(false);
        }
        return 0;

    case kMsgFaviconReady:
        m_iconCache.InvalidateItem(static_cast<uint64_t>(wParam));
        InvalidateRect(m_hwnd, nullptr, FALSE);
        return 0;

    case kMsgDeferredInit:
        m_plugins.ScanAndLoadAll(m_config.customPluginPaths, m_config.disabledPluginPaths, m_config.pausedPluginPaths);
        RegisterAllHotkeys();
        CheckCurrentGroupMissingStatus();
        RecalculateLayout();
        InvalidateRect(m_hwnd, nullptr, FALSE);
        // 首屏及插件稳定后修剪进程工作集（参考 YGShot trimWorkingSet）
        SetTimer(m_hwnd, kTimerStartupTrim, 1200, nullptr);
        return 0;

    case TrayIcon::kTrayCallbackMsg:
        if (lParam == WM_LBUTTONUP || lParam == WM_LBUTTONDBLCLK) {
            ActivateAndShow();
        } else if (lParam == WM_RBUTTONUP) {
            ShowTrayMenu();
        }
        return 0;

    case kMsgActivateInstance:
        ActivateAndShow();
        return 0;

    case PluginManager::kMsgPluginsChanged:
        m_plugins.ScanAndLoadAll(m_config.customPluginPaths, m_config.disabledPluginPaths, m_config.pausedPluginPaths);
        RecalculateLayout();
        InvalidateRect(m_hwnd, nullptr, FALSE);
        m_settingsWindow.RefreshView();
        return 0;

    case PluginManager::kMsgPluginPopupActive:
        m_pluginPopupActive = (wParam != 0);
        m_plugins.SetPopupActiveState(m_pluginPopupActive);
        return 0;

    case PluginManager::kMsgPluginProcessExited:
        m_plugins.OnPluginProcessExited(static_cast<uint64_t>(wParam));
        return 0;

    case PluginManager::kMsgPluginBarRefresh:
        RecalculateLayout();
        InvalidateRect(m_hwnd, nullptr, FALSE);
        m_settingsWindow.RefreshView();
        return 0;

    case WM_CLOSE:
        HideToTray();
        return 0;

    case WM_DESTROY:
        KillTimer(m_hwnd, kTimerDockCheck);
        KillTimer(m_hwnd, kTimerTrimMemory);
        KillTimer(m_hwnd, kTimerSaveConfig);
        KillTimer(m_hwnd, kTimerHoverGroup);
        KillTimer(m_hwnd, kTimerItemTooltip);
        StopDragAnimTimer();
        if (m_dropTarget) {
            static_cast<MainWindowDropTarget*>(m_dropTarget)->Detach();
            RevokeDragDrop(m_hwnd);
            m_dropTarget->Release();
            m_dropTarget = nullptr;
        }
        HideItemTooltip();
        if (m_tooltipHwnd && IsWindow(m_tooltipHwnd)) {
            DestroyWindow(m_tooltipHwnd);
            m_tooltipHwnd = nullptr;
        }
        UnregisterAllHotkeys();
        m_settingsWindow.Close();
        m_plugins.Shutdown();
        m_tray.Destroy();
        SaveConfigNow();
        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProcW(m_hwnd, msg, wParam, lParam);
}

void MainWindow::RebuildVisibleItems() {
    m_visibleItems.clear();
    std::wstring query = ToLowerStr(m_searchQuery);

    if (!query.empty()) {
        for (int gi = 0; gi < static_cast<int>(m_config.groups.size()); ++gi) {
            const auto& g = m_config.groups[gi];
            for (int ii = 0; ii < static_cast<int>(g.items.size()); ++ii) {
                const auto& it = g.items[ii];
                if (ToLowerStr(it.name).find(query) != std::wstring::npos ||
                    ToLowerStr(it.targetPath).find(query) != std::wstring::npos ||
                    PinyinHelper::GetInitialsLower(it.name).find(query) != std::wstring::npos) {
                    m_visibleItems.push_back({ gi, ii });
                }
            }
        }
    } else if (m_config.activeGroupIndex >= 0 &&
               m_config.activeGroupIndex < static_cast<int>(m_config.groups.size())) {
        const auto& g = m_config.groups[m_config.activeGroupIndex];
        for (int ii = 0; ii < static_cast<int>(g.items.size()); ++ii) {
            m_visibleItems.push_back({ m_config.activeGroupIndex, ii });
        }
    }

    if (m_config.sortMode == SortMode::ByName) {
        std::stable_sort(m_visibleItems.begin(), m_visibleItems.end(), [&](const VisibleItemRef& a, const VisibleItemRef& b) {
            const auto& ia = m_config.groups[a.groupIndex].items[a.itemIndex];
            const auto& ib = m_config.groups[b.groupIndex].items[b.itemIndex];
            return StrCmpLogicalW(ia.name.c_str(), ib.name.c_str()) < 0;
        });
    } else if (m_config.sortMode == SortMode::ByLaunchCount) {
        std::stable_sort(m_visibleItems.begin(), m_visibleItems.end(), [&](const VisibleItemRef& a, const VisibleItemRef& b) {
            const auto& ia = m_config.groups[a.groupIndex].items[a.itemIndex];
            const auto& ib = m_config.groups[b.groupIndex].items[b.itemIndex];
            if (ia.launchCount != ib.launchCount) return ia.launchCount > ib.launchCount;
            return StrCmpLogicalW(ia.name.c_str(), ib.name.c_str()) < 0;
        });
    }
}

void MainWindow::RecalculateLayout() {
    RebuildVisibleItems();

    m_rcTitle = D2D1::RectF(0.0f, 0.0f, m_widthDip, kTitleHeightDip);
    float btnW = 34.0f, btnH = 30.0f;
    float btnY = (kTitleHeightDip - btnH) * 0.5f;
    m_rcBtnClose  = D2D1::RectF(m_widthDip - 8.0f - btnW, btnY, m_widthDip - 8.0f, btnY + btnH);
    m_rcBtnMenu   = D2D1::RectF(m_rcBtnClose.left - btnW - 2.0f, btnY, m_rcBtnClose.left - 2.0f, btnY + btnH);
    m_rcBtnSearch = D2D1::RectF(m_rcBtnMenu.left - btnW - 2.0f, btnY, m_rcBtnMenu.left - 2.0f, btnY + btnH);

    // 底部插件横条（支持图标+名称 / 仅图标 / 不显示；支持单插件隐藏与右侧溢出收纳按钮）
    m_pluginItemRects.clear();
    m_visiblePluginIndices.clear();
    m_overflowPluginIndices.clear();
    m_rcPluginOverflow = {};

    if (m_config.pluginDisplayMode == PluginDisplayMode::Hidden) {
        m_rcPluginBar = D2D1::RectF(0.0f, m_heightDip, m_widthDip, m_heightDip);
    } else {
        m_rcPluginBar = D2D1::RectF(0.0f, m_heightDip - kPluginBarHeightDip, m_widthDip, m_heightDip);
        float pBtnH = 26.0f;
        float pBtnY = m_rcPluginBar.top + (kPluginBarHeightDip - pBtnH) * 0.5f;

        const auto& entries = m_plugins.Entries();
        std::vector<size_t> shownCandidates;
        for (size_t i = 0; i < entries.size(); ++i) {
            if (entries[i].disabled) continue;
            auto itMeta = m_config.pluginCustomMeta.find(entries[i].id);
            if (itMeta != m_config.pluginCustomMeta.end() && itMeta->second.hiddenInBar) continue;
            shownCandidates.push_back(i);
        }
        // 按用户拖动保存的 pluginOrder 排序（未记录的新插件保持原顺序排后）
        if (!m_config.pluginOrder.empty() && shownCandidates.size() > 1) {
            auto rankOf = [&](const std::wstring& id) -> size_t {
                for (size_t r = 0; r < m_config.pluginOrder.size(); ++r) {
                    if (_wcsicmp(m_config.pluginOrder[r].c_str(), id.c_str()) == 0) return r;
                }
                return m_config.pluginOrder.size();
            };
            std::stable_sort(shownCandidates.begin(), shownCandidates.end(), [&](size_t a, size_t b) {
                return rankOf(entries[a].id) < rankOf(entries[b].id);
            });
        }

        auto calcChipW = [&](size_t idx) -> float {
            if (m_config.pluginDisplayMode == PluginDisplayMode::IconOnly) return 32.0f;
            std::wstring dispName = GetPluginDisplayName(entries[idx]);
            float textW = m_renderer.MeasureTextWidth(dispName, m_renderer.PluginFormat(), 110.0f);
            return std::min(132.0f, 34.0f + textW + 10.0f);
        };

        // 先试排一遍检查是否会溢出；如果溢出则右侧预留 34 DIP 给溢出收纳按钮
        float totalW = 10.0f;
        for (size_t idx : shownCandidates) totalW += calcChipW(idx) + 6.0f;
        bool hasOverflow = (totalW > m_widthDip - 8.0f);
        float maxRight = hasOverflow ? (m_widthDip - 42.0f) : (m_widthDip - 8.0f);

        float px = 10.0f;
        for (size_t idx : shownCandidates) {
            float chipW = calcChipW(idx);
            if (px + chipW > maxRight) {
                m_overflowPluginIndices.push_back(idx);
                continue;
            }
            m_visiblePluginIndices.push_back(idx);
            m_pluginItemRects.push_back(D2D1::RectF(px, pBtnY, px + chipW, pBtnY + pBtnH));
            px += chipW + 6.0f;
        }

        if (!m_overflowPluginIndices.empty()) {
            m_rcPluginOverflow = D2D1::RectF(m_widthDip - 36.0f, pBtnY, m_widthDip - 8.0f, pBtnY + pBtnH);
        }
    }

    m_groupTabRects.clear();
    if (m_config.groupPosition == GroupPosition::Top) {
        m_rcGroupBar = D2D1::RectF(0.0f, kTitleHeightDip, m_widthDip, kTitleHeightDip + kTopGroupHeightDip);
        m_rcGrid = D2D1::RectF(0.0f, m_rcGroupBar.bottom, m_widthDip, m_rcPluginBar.top);

        float tx = 14.0f;
        for (size_t i = 0; i < m_config.groups.size(); ++i) {
            bool active = static_cast<int>(i) == m_config.activeGroupIndex;
            float tw = m_renderer.MeasureTextWidth(m_config.groups[i].name, m_renderer.TabFormat(active), 140.0f);
            float tabW = std::max(46.0f, tw + 20.0f);
            m_groupTabRects.push_back(D2D1::RectF(tx, m_rcGroupBar.top + 3.0f, tx + tabW, m_rcGroupBar.bottom - 3.0f));
            tx += tabW + 6.0f;
        }
    } else {
        m_rcGroupBar = D2D1::RectF(0.0f, kTitleHeightDip, kLeftGroupWidthDip, m_rcPluginBar.top);
        m_rcGrid = D2D1::RectF(kLeftGroupWidthDip, kTitleHeightDip, m_widthDip, m_rcPluginBar.top);

        float ty = m_rcGroupBar.top + 8.0f;
        for (size_t i = 0; i < m_config.groups.size(); ++i) {
            m_groupTabRects.push_back(D2D1::RectF(8.0f, ty, kLeftGroupWidthDip - 8.0f, ty + 34.0f));
            ty += 38.0f;
        }
    }

    // 根据展示方式（平铺/列表）、图标大小与间距计算单元格
    m_itemCellRects.clear();
    float padX = 12.0f;
    float padY = 10.0f;
    float scrollReserve = 10.0f;
    float availW = std::max(80.0f, (m_rcGrid.right - m_rcGrid.left) - padX * 2.0f - scrollReserve);
    float iconDip = GetIconDipSize(m_config.iconSize);
    float spacing = static_cast<float>(std::clamp(m_config.itemSpacingDip, 4, 28));

    if (m_config.viewMode == ViewMode::List) {
        float rowH = std::max(44.0f, iconDip * 0.72f + 14.0f);
        float rowStep = rowH + spacing * 0.35f;
        float startX = m_rcGrid.left + padX;
        float startY = m_rcGrid.top + padY;
        for (size_t i = 0; i < m_visibleItems.size(); ++i) {
            float y = startY + static_cast<float>(i) * rowStep;
            m_itemCellRects.push_back(D2D1::RectF(startX, y, startX + availW, y + rowH));
        }
        m_contentHeight = padY * 2.0f + static_cast<float>(m_visibleItems.size()) * rowStep;
    } else {
        float baseCellW = iconDip + 36.0f + spacing;
        float baseCellH = iconDip + 40.0f + spacing * 0.5f;
        int cols = std::max(1, static_cast<int>(std::floor(availW / baseCellW)));
        float cellW = availW / static_cast<float>(cols);
        float startX = m_rcGrid.left + padX;
        float startY = m_rcGrid.top + padY;
        for (size_t i = 0; i < m_visibleItems.size(); ++i) {
            int col = static_cast<int>(i) % cols;
            int row = static_cast<int>(i) / cols;
            float x = startX + col * cellW;
            float y = startY + row * baseCellH;
            m_itemCellRects.push_back(D2D1::RectF(x, y, x + cellW, y + baseCellH));
        }
        int rows = (static_cast<int>(m_visibleItems.size()) + cols - 1) / cols;
        m_contentHeight = padY * 2.0f + rows * baseCellH;
    }
    ClampScrollOffset();

    float viewH = std::max(1.0f, m_rcGrid.bottom - m_rcGrid.top);
    m_rcScrollTrack = D2D1::RectF(m_rcGrid.right - 9.0f, m_rcGrid.top + 6.0f,
                                  m_rcGrid.right - 3.0f, m_rcGrid.bottom - 6.0f);
    if (m_contentHeight > viewH + 1.0f) {
        float trackH = std::max(10.0f, m_rcScrollTrack.bottom - m_rcScrollTrack.top);
        float thumbH = std::max(28.0f, trackH * (viewH / m_contentHeight));
        float maxScroll = m_contentHeight - viewH;
        float ratio = maxScroll > 0.0f ? (m_scrollY / maxScroll) : 0.0f;
        float thumbTop = m_rcScrollTrack.top + ratio * (trackH - thumbH);
        m_rcScrollThumb = D2D1::RectF(m_rcScrollTrack.left, thumbTop, m_rcScrollTrack.right, thumbTop + thumbH);
    } else {
        m_rcScrollThumb = {};
    }
}

void MainWindow::ClampScrollOffset() {
    float viewH = std::max(1.0f, m_rcGrid.bottom - m_rcGrid.top);
    float maxScroll = std::max(0.0f, m_contentHeight - viewH);
    if (m_scrollY < 0.0f) m_scrollY = 0.0f;
    if (m_scrollY > maxScroll) m_scrollY = maxScroll;
}

MainWindow::HitResult MainWindow::HitTestDip(float xDip, float yDip) const {
    if (PointInRect(xDip, yDip, m_rcBtnClose))  return { HitZone::BtnClose, -1 };
    if (PointInRect(xDip, yDip, m_rcBtnMenu))   return { HitZone::BtnMenu, -1 };
    if (PointInRect(xDip, yDip, m_rcBtnSearch)) return { HitZone::BtnSearch, -1 };
    if (PointInRect(xDip, yDip, m_rcTitle))     return { HitZone::TitleBar, -1 };

    if (PointInRect(xDip, yDip, m_rcGroupBar)) {
        for (size_t i = 0; i < m_groupTabRects.size(); ++i) {
            if (PointInRect(xDip, yDip, m_groupTabRects[i])) {
                return { HitZone::GroupTab, static_cast<int>(i) };
            }
        }
        return { HitZone::GroupBarEmpty, -1 };
    }

    if (m_rcPluginBar.bottom > m_rcPluginBar.top && PointInRect(xDip, yDip, m_rcPluginBar)) {
        if (m_rcPluginOverflow.right > m_rcPluginOverflow.left && PointInRect(xDip, yDip, m_rcPluginOverflow)) {
            return { HitZone::PluginOverflow, -1 };
        }
        for (size_t i = 0; i < m_pluginItemRects.size(); ++i) {
            if (PointInRect(xDip, yDip, m_pluginItemRects[i])) {
                return { HitZone::PluginItem, static_cast<int>(i) };
            }
        }
        return { HitZone::PluginBarEmpty, -1 };
    }

    if (m_rcScrollThumb.bottom > m_rcScrollThumb.top) {
        D2D1_RECT_F wideTrack = m_rcScrollTrack;
        wideTrack.left -= 4.0f;
        wideTrack.right += 2.0f;
        if (PointInRect(xDip, yDip, wideTrack)) {
            if (yDip >= m_rcScrollThumb.top && yDip <= m_rcScrollThumb.bottom) return { HitZone::ScrollbarThumb, -1 };
            return { HitZone::ScrollbarTrack, -1 };
        }
    }

    if (PointInRect(xDip, yDip, m_rcGrid)) {
        float gy = yDip + m_scrollY;
        for (size_t i = 0; i < m_itemCellRects.size(); ++i) {
            if (PointInRect(xDip, gy, m_itemCellRects[i])) {
                return { HitZone::GridItem, static_cast<int>(i) };
            }
        }
        return { HitZone::GridEmpty, -1 };
    }

    return { HitZone::None, -1 };
}

void MainWindow::OnPaint() {
    PAINTSTRUCT ps = {};
    BeginPaint(m_hwnd, &ps);
    if (!m_renderer.EnsureRenderTarget(m_hwnd, m_dpi)) {
        EndPaint(m_hwnd, &ps);
        return;
    }

    ThemePalette pal = Theme::Resolve(m_config.themeMode);
    auto* rt = m_renderer.RT();
    rt->BeginDraw();
    rt->Clear(D2DRenderer::Hex(pal.windowBg));

    DrawBackgroundSkin(rt, pal);
    DrawTitleBar(rt, pal);
    DrawGroupBar(rt, pal);
    DrawItemGrid(rt, pal);
    DrawScrollbar(rt, pal);
    DrawPluginBar(rt, pal);

    // 顶层绘制跟随鼠标的半透明浮起卡片（项目 / 分组 / 插件）
    if (m_dragKind == DragKind::GridItem && m_pressItemIdx >= 0 &&
        m_pressItemIdx < static_cast<int>(m_visibleItems.size()) &&
        m_pressItemIdx < static_cast<int>(m_itemCellRects.size())) {
        const auto& base = m_itemCellRects[m_pressItemIdx];
        float w = base.right - base.left;
        float h = base.bottom - base.top;
        D2D1_RECT_F card = D2D1::RectF(m_dragCurX - w * 0.5f, m_dragCurY - h * 0.5f,
                                       m_dragCurX + w * 0.5f, m_dragCurY + h * 0.5f);
        D2D1_RECT_F shadow = OffsetRectF(card, 0.0f, 3.0f);
        rt->FillRoundedRectangle(D2D1::RoundedRect(shadow, 9.0f, 9.0f),
                                 m_renderer.Brush(D2DRenderer::Hex(0x000000, 0.14f)));
        rt->FillRoundedRectangle(D2D1::RoundedRect(card, 8.0f, 8.0f),
                                 m_renderer.Brush(D2DRenderer::Hex(pal.cardBg, 0.92f)));

        const auto& ref = m_visibleItems[m_pressItemIdx];
        if (ref.groupIndex >= 0 && ref.groupIndex < static_cast<int>(m_config.groups.size()) &&
            ref.itemIndex >= 0 && ref.itemIndex < static_cast<int>(m_config.groups[ref.groupIndex].items.size())) {
            const auto& item = m_config.groups[ref.groupIndex].items[ref.itemIndex];
            std::wstring iconSrc = !item.rawPath.empty() && ShellHelper::PathExists(item.rawPath)
                                       ? item.rawPath : item.targetPath;
            ID2D1Bitmap* bmp = m_iconCache.GetItemBitmap(rt, item.id, iconSrc);
            float iconDip = GetIconDipSize(m_config.iconSize);
            if (m_config.viewMode == ViewMode::List) {
                float listIcon = std::min(iconDip * 0.72f, h - 10.0f);
                D2D1_RECT_F iconRect = D2D1::RectF(card.left + 10.0f, card.top + (h - listIcon) * 0.5f,
                                                   card.left + 10.0f + listIcon, card.top + (h + listIcon) * 0.5f);
                if (bmp) rt->DrawBitmap(bmp, iconRect, 0.95f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                else if (ShellHelper::IsUrlPath(item.targetPath) || ShellHelper::IsUrlPath(item.rawPath)) m_renderer.DrawWebIconPlaceholder(iconRect);
                else m_renderer.DrawMissingPlaceholder(iconRect);
                D2D1_RECT_F nameRect = D2D1::RectF(iconRect.right + 10.0f, card.top + 4.0f, card.right - 8.0f, card.bottom - 4.0f);
                rt->DrawTextW(item.name.c_str(), static_cast<UINT32>(item.name.size()),
                              m_renderer.TabLeftFormat(false), nameRect,
                              m_renderer.Brush(D2DRenderer::Hex(pal.textPrimary)));
            } else {
                float iconX = card.left + (w - iconDip) * 0.5f;
                float iconY = card.top + 8.0f;
                D2D1_RECT_F iconRect = D2D1::RectF(iconX, iconY, iconX + iconDip, iconY + iconDip);
                if (bmp) rt->DrawBitmap(bmp, iconRect, 0.95f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                else if (ShellHelper::IsUrlPath(item.targetPath) || ShellHelper::IsUrlPath(item.rawPath)) m_renderer.DrawWebIconPlaceholder(iconRect);
                else m_renderer.DrawMissingPlaceholder(iconRect);
                D2D1_RECT_F textRect = D2D1::RectF(card.left + 4.0f, iconRect.bottom + 5.0f, card.right - 4.0f, card.bottom - 4.0f);
                rt->DrawTextW(item.name.c_str(), static_cast<UINT32>(item.name.size()),
                              m_renderer.ItemFormat(), textRect,
                              m_renderer.Brush(D2DRenderer::Hex(pal.textPrimary)));
            }
        }
    } else if (m_dragKind == DragKind::GroupTab && m_pressItemIdx >= 0 &&
               m_pressItemIdx < static_cast<int>(m_groupTabRects.size()) &&
               m_pressItemIdx < static_cast<int>(m_config.groups.size())) {
        const auto& base = m_groupTabRects[m_pressItemIdx];
        float w = base.right - base.left;
        float h = base.bottom - base.top;
        D2D1_RECT_F card = D2D1::RectF(m_dragCurX - w * 0.5f, m_dragCurY - h * 0.5f,
                                       m_dragCurX + w * 0.5f, m_dragCurY + h * 0.5f);
        rt->FillRoundedRectangle(D2D1::RoundedRect(OffsetRectF(card, 0.0f, 2.0f), 7.0f, 7.0f),
                                 m_renderer.Brush(D2DRenderer::Hex(0x000000, 0.12f)));
        rt->FillRoundedRectangle(D2D1::RoundedRect(card, 6.0f, 6.0f),
                                 m_renderer.Brush(D2DRenderer::Hex(pal.cardBg, 0.92f)));
        D2D1_RECT_F textRect = card;
        IDWriteTextFormat* fmt = m_renderer.TabFormat(true);
        if (m_config.groupPosition == GroupPosition::Left) {
            textRect.left += 10.0f;
            fmt = m_renderer.TabLeftFormat(true);
        }
        const auto& name = m_config.groups[m_pressItemIdx].name;
        rt->DrawTextW(name.c_str(), static_cast<UINT32>(name.size()), fmt, textRect,
                      m_renderer.Brush(D2DRenderer::Hex(pal.textPrimary)));
    } else if (m_dragKind == DragKind::PluginItem && m_pressItemIdx >= 0 &&
               m_pressItemIdx < static_cast<int>(m_pluginItemRects.size()) &&
               m_pressItemIdx < static_cast<int>(m_visiblePluginIndices.size())) {
        const auto& entries = m_plugins.Entries();
        size_t entryIdx = m_visiblePluginIndices[m_pressItemIdx];
        if (entryIdx < entries.size()) {
            const auto& entry = entries[entryIdx];
            const auto& base = m_pluginItemRects[m_pressItemIdx];
            float w = base.right - base.left;
            float h = base.bottom - base.top;
            D2D1_RECT_F card = D2D1::RectF(m_dragCurX - w * 0.5f, m_dragCurY - h * 0.5f,
                                           m_dragCurX + w * 0.5f, m_dragCurY + h * 0.5f);
            rt->FillRoundedRectangle(D2D1::RoundedRect(OffsetRectF(card, 0.0f, 2.0f), 7.0f, 7.0f),
                                     m_renderer.Brush(D2DRenderer::Hex(0x000000, 0.12f)));
            rt->FillRoundedRectangle(D2D1::RoundedRect(card, 6.0f, 6.0f),
                                     m_renderer.Brush(D2DRenderer::Hex(pal.cardBg, 0.94f)));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(card, 6.0f, 6.0f),
                                     m_renderer.Brush(D2DRenderer::Hex(pal.border, 0.90f)), 0.9f);

            std::wstring customIcon;
            auto itMeta = m_config.pluginCustomMeta.find(entry.id);
            if (itMeta != m_config.pluginCustomMeta.end()) customIcon = itMeta->second.customIconPath;
            ID2D1Bitmap* bmp = nullptr;
            if (!customIcon.empty()) bmp = m_iconCache.GetCustomIconBitmap(rt, customIcon);
            if (!bmp) bmp = m_iconCache.GetFileBitmap(rt, entry.filePath);

            bool iconOnly = (m_config.pluginDisplayMode == PluginDisplayMode::IconOnly);
            if (iconOnly) {
                if (bmp) {
                    float padX = (w - 18.0f) * 0.5f;
                    rt->DrawBitmap(bmp, D2D1::RectF(card.left + padX, card.top + 4.0f, card.left + padX + 18.0f, card.bottom - 4.0f),
                                   0.95f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                } else {
                    m_renderer.DrawPluginTypeIcon(D2D1::RectF(card.left + 4.0f, card.top + 4.0f, card.right - 4.0f, card.bottom - 4.0f),
                                                  static_cast<int>(entry.type), entry.loaded && !entry.faulted);
                }
            } else {
                if (bmp) {
                    rt->DrawBitmap(bmp, D2D1::RectF(card.left + 5.0f, card.top + 4.0f, card.left + 23.0f, card.bottom - 4.0f),
                                   0.95f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                } else {
                    m_renderer.DrawPluginTypeIcon(D2D1::RectF(card.left + 5.0f, card.top + 4.0f, card.left + 23.0f, card.bottom - 4.0f),
                                                  static_cast<int>(entry.type), entry.loaded && !entry.faulted);
                }
                std::wstring dispName = GetPluginDisplayName(entry);
                rt->DrawTextW(dispName.c_str(), static_cast<UINT32>(dispName.size()), m_renderer.PluginFormat(),
                              D2D1::RectF(card.left + 28.0f, card.top, card.right - 6.0f, card.bottom),
                              m_renderer.Brush(D2DRenderer::Hex(entry.faulted ? 0xEF4444 : pal.textPrimary)));
            }
        }
    }

    rt->DrawRectangle(D2D1::RectF(0.5f, 0.5f, m_widthDip - 0.5f, m_heightDip - 0.5f),
                      m_renderer.Brush(D2DRenderer::Hex(pal.border)), 1.0f);

    if (rt->EndDraw() == D2DERR_RECREATE_TARGET) {
        m_iconCache.ReleaseDeviceResources();
        m_renderer.DiscardDeviceResources();
    }
    EndPaint(m_hwnd, &ps);
}

void MainWindow::DrawBackgroundSkin(ID2D1HwndRenderTarget* rt, const ThemePalette&) {
    if (m_config.bgImagePath.empty() || m_config.bgOpacity <= 0) return;
    ID2D1Bitmap* bg = m_iconCache.GetBackgroundBitmap(rt, m_config.bgImagePath, m_config.bgBlurRadius);
    if (!bg) return;

    D2D1_SIZE_F bmpSz = bg->GetSize();
    if (bmpSz.width <= 0 || bmpSz.height <= 0) return;

    // Cover 等比铺满窗口，不拉伸变形
    float scale = std::max(m_widthDip / bmpSz.width, m_heightDip / bmpSz.height);
    float drawW = bmpSz.width * scale;
    float drawH = bmpSz.height * scale;
    float ox = (m_widthDip - drawW) * 0.5f;
    float oy = (m_heightDip - drawH) * 0.5f;
    float opacity = static_cast<float>(std::clamp(m_config.bgOpacity, 0, 100)) / 100.0f;

    rt->DrawBitmap(bg, D2D1::RectF(ox, oy, ox + drawW, oy + drawH),
                   opacity, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
}

void MainWindow::DrawTitleBar(ID2D1HwndRenderTarget* rt, const ThemePalette& pal) {
    float barAlpha = m_config.bgImagePath.empty() ? 1.0f : 0.78f;
    rt->FillRectangle(m_rcTitle, m_renderer.Brush(D2DRenderer::Hex(pal.barBg, barAlpha)));
    rt->DrawLine(D2D1::Point2F(0.0f, m_rcTitle.bottom - 0.5f),
                 D2D1::Point2F(m_widthDip, m_rcTitle.bottom - 0.5f),
                 m_renderer.Brush(D2DRenderer::Hex(pal.divider)), 1.0f);

    // 软件名称（支持自定义，默认 YG启动器，无左侧小猫图标与版本号）
    float titleX = 14.0f;
    float maxTitleW = std::max(40.0f, (m_searchOpen ? m_rcBtnSearch.left - 130.0f : m_rcBtnSearch.left - 12.0f) - titleX);
    float titleW = std::min(maxTitleW, m_renderer.MeasureTextWidth(m_config.appTitle, m_renderer.TitleFormat(), maxTitleW) + 4.0f);
    D2D1_RECT_F rcName = D2D1::RectF(titleX, 0.0f, titleX + titleW, kTitleHeightDip);
    rt->DrawTextW(m_config.appTitle.c_str(), static_cast<UINT32>(m_config.appTitle.size()),
                  m_renderer.TitleFormat(), rcName, m_renderer.Brush(D2DRenderer::Hex(pal.textPrimary)));

    // 搜索展开时，在标题栏自绘圆角胶囊搜索框（对齐参考图 2）
    if (m_searchOpen && m_rcSearchCapsule.right > m_rcSearchCapsule.left) {
        float rad = (m_rcSearchCapsule.bottom - m_rcSearchCapsule.top) * 0.5f;
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(m_rcSearchCapsule, rad, rad);
        rt->FillRoundedRectangle(rr, m_renderer.Brush(D2DRenderer::Hex(pal.cardBg)));
        rt->DrawRoundedRectangle(rr, m_renderer.Brush(D2DRenderer::Hex(pal.border)), 1.0f);
    }

    auto drawBtnBg = [&](const D2D1_RECT_F& r, bool hovered, bool isClose) {
        if (!hovered) return;
        rt->FillRoundedRectangle(D2D1::RoundedRect(r, 5.0f, 5.0f),
                                 m_renderer.Brush(D2DRenderer::Hex(isClose ? 0xE81123 : pal.hoverBg)));
    };

    bool hSearch = m_hover.zone == HitZone::BtnSearch;
    bool hMenu = m_hover.zone == HitZone::BtnMenu;
    bool hClose = m_hover.zone == HitZone::BtnClose;

    drawBtnBg(m_rcBtnSearch, hSearch || m_searchOpen, false);
    drawBtnBg(m_rcBtnMenu, hMenu, false);
    drawBtnBg(m_rcBtnClose, hClose, true);

    m_renderer.DrawSearchIcon((m_rcBtnSearch.left + m_rcBtnSearch.right) * 0.5f,
                              (m_rcBtnSearch.top + m_rcBtnSearch.bottom) * 0.5f, 14.0f,
                              D2DRenderer::Hex(m_searchOpen ? pal.accent : pal.textSecondary));
    m_renderer.DrawMenuIcon((m_rcBtnMenu.left + m_rcBtnMenu.right) * 0.5f,
                            (m_rcBtnMenu.top + m_rcBtnMenu.bottom) * 0.5f, 14.0f,
                            D2DRenderer::Hex(pal.textSecondary));
    m_renderer.DrawCloseIcon((m_rcBtnClose.left + m_rcBtnClose.right) * 0.5f,
                             (m_rcBtnClose.top + m_rcBtnClose.bottom) * 0.5f, 13.0f,
                             D2DRenderer::Hex(hClose ? 0xFFFFFF : pal.textSecondary));
}

void MainWindow::DrawGroupBar(ID2D1HwndRenderTarget* rt, const ThemePalette& pal) {
    if (m_config.bgImagePath.empty()) {
        rt->FillRectangle(m_rcGroupBar, m_renderer.Brush(D2DRenderer::Hex(pal.windowBg)));
    } else {
        rt->FillRectangle(m_rcGroupBar, m_renderer.Brush(D2DRenderer::Hex(pal.windowBg, 0.50f)));
    }

    if (m_config.groupPosition == GroupPosition::Left) {
        rt->DrawLine(D2D1::Point2F(m_rcGroupBar.right - 0.5f, m_rcGroupBar.top),
                     D2D1::Point2F(m_rcGroupBar.right - 0.5f, m_rcGroupBar.bottom),
                     m_renderer.Brush(D2DRenderer::Hex(pal.divider)), 1.0f);
    }

    for (size_t i = 0; i < m_groupTabRects.size() && i < m_config.groups.size(); ++i) {
        if (m_dragKind == DragKind::GroupTab && static_cast<int>(i) == m_pressItemIdx) {
            D2D1_RECT_F slot = m_groupTabRects[i];
            if (m_dragTargetIdx >= 0 && m_dragTargetIdx < static_cast<int>(m_groupTabRects.size())) {
                slot = m_groupTabRects[m_dragTargetIdx];
            }
            rt->FillRoundedRectangle(D2D1::RoundedRect(slot, 6.0f, 6.0f),
                                     m_renderer.Brush(D2DRenderer::Hex(pal.hoverBg, 0.55f)));
            continue;
        }
        bool active = (static_cast<int>(i) == m_config.activeGroupIndex) && m_searchQuery.empty();
        bool hovered = (m_dragKind == DragKind::None && m_hover.zone == HitZone::GroupTab && m_hover.index == static_cast<int>(i));
        D2D1_RECT_F r = m_groupTabRects[i];
        if (i < m_groupAnimOffsets.size()) {
            r = OffsetRectF(r, m_groupAnimOffsets[i].x, m_groupAnimOffsets[i].y);
        }

        if (hovered && !active) {
            rt->FillRoundedRectangle(D2D1::RoundedRect(r, 6.0f, 6.0f),
                                     m_renderer.Brush(D2DRenderer::Hex(pal.hoverBg, 0.85f)));
        } else if (active && m_config.groupPosition == GroupPosition::Left) {
            rt->FillRoundedRectangle(D2D1::RoundedRect(r, 6.0f, 6.0f),
                                     m_renderer.Brush(D2DRenderer::Hex(pal.selectedBg, 0.85f)));
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left, r.top + 8.0f, r.left + 3.0f, r.bottom - 8.0f), 1.5f, 1.5f),
                                     m_renderer.Brush(D2DRenderer::Hex(pal.accent)));
        }

        D2D1_RECT_F textRect = r;
        IDWriteTextFormat* fmt = nullptr;
        if (m_config.groupPosition == GroupPosition::Top) {
            fmt = m_renderer.TabFormat(active);
            if (active) {
                float cx = (r.left + r.right) * 0.5f;
                rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 12.0f, r.bottom - 2.5f, cx + 12.0f, r.bottom), 1.2f, 1.2f),
                                         m_renderer.Brush(D2DRenderer::Hex(pal.accent)));
            }
        } else {
            textRect.left += 10.0f;
            fmt = m_renderer.TabLeftFormat(active);
        }

        rt->DrawTextW(m_config.groups[i].name.c_str(),
                      static_cast<UINT32>(m_config.groups[i].name.size()),
                      fmt, textRect,
                      m_renderer.Brush(D2DRenderer::Hex(active ? pal.textPrimary : pal.textSecondary)));
    }
}

void MainWindow::DrawItemGrid(ID2D1HwndRenderTarget* rt, const ThemePalette& pal) {
    rt->PushAxisAlignedClip(m_rcGrid, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    if (m_visibleItems.empty()) {
        const wchar_t* hint = m_searchQuery.empty()
            ? L"拖拽程序、快捷方式或文件夹到此处添加"
            : L"未找到匹配的启动项";
        rt->DrawTextW(hint, static_cast<UINT32>(wcslen(hint)), m_renderer.HintFormat(),
                      m_rcGrid, m_renderer.Brush(D2DRenderer::Hex(pal.textMuted)));
        rt->PopAxisAlignedClip();
        return;
    }

    float iconDip = GetIconDipSize(m_config.iconSize);
    bool isList = (m_config.viewMode == ViewMode::List);

    for (size_t i = 0; i < m_visibleItems.size() && i < m_itemCellRects.size(); ++i) {
        if (m_dragKind == DragKind::GridItem && static_cast<int>(i) == m_pressItemIdx) {
            if (!m_dragOverPluginBar && m_dragTargetIdx >= 0 &&
                m_dragTargetIdx < static_cast<int>(m_itemCellRects.size())) {
                D2D1_RECT_F slot = m_itemCellRects[m_dragTargetIdx];
                slot.top -= m_scrollY;
                slot.bottom -= m_scrollY;
                if (slot.bottom >= m_rcGrid.top && slot.top <= m_rcGrid.bottom) {
                    D2D1_RECT_F bg = D2D1::RectF(slot.left + 3.0f, slot.top + 2.0f, slot.right - 3.0f, slot.bottom - 2.0f);
                    rt->FillRoundedRectangle(D2D1::RoundedRect(bg, 8.0f, 8.0f),
                                             m_renderer.Brush(D2DRenderer::Hex(pal.hoverBg, 0.55f)));
                }
            }
            continue;
        }
        D2D1_RECT_F cell = m_itemCellRects[i];
        if (i < m_itemAnimOffsets.size()) {
            cell = OffsetRectF(cell, m_itemAnimOffsets[i].x, m_itemAnimOffsets[i].y);
        }
        cell.top -= m_scrollY;
        cell.bottom -= m_scrollY;
        if (cell.bottom < m_rcGrid.top || cell.top > m_rcGrid.bottom) continue;

        const auto& ref = m_visibleItems[i];
        const auto& item = m_config.groups[ref.groupIndex].items[ref.itemIndex];
        bool hovered = (m_dragKind == DragKind::None && m_hover.zone == HitZone::GridItem && m_hover.index == static_cast<int>(i));
        bool selected = (m_selectedVisibleIdx == static_cast<int>(i));

        if (hovered || selected) {
            D2D1_RECT_F bg = D2D1::RectF(cell.left + 3.0f, cell.top + 2.0f, cell.right - 3.0f, cell.bottom - 2.0f);
            rt->FillRoundedRectangle(D2D1::RoundedRect(bg, 8.0f, 8.0f),
                                     m_renderer.Brush(D2DRenderer::Hex(selected ? pal.selectedBg : pal.hoverBg, 0.85f)));
        }

        std::wstring iconSrc = !item.rawPath.empty() && ShellHelper::PathExists(item.rawPath)
                                   ? item.rawPath : item.targetPath;
        ID2D1Bitmap* bmp = m_iconCache.GetItemBitmap(rt, item.id, iconSrc);

        auto snapDip = [&](float v) {
            return PxToDip(std::round(DipToPx(v)));
        };

        if (isList) {
            float listIcon = snapDip(std::min(iconDip * 0.72f, (cell.bottom - cell.top) - 10.0f));
            float ix = snapDip(cell.left + 10.0f);
            float iy = snapDip(cell.top + ((cell.bottom - cell.top) - listIcon) * 0.5f);
            D2D1_RECT_F iconRect = D2D1::RectF(ix, iy, ix + listIcon, iy + listIcon);
            if (bmp) rt->DrawBitmap(bmp, iconRect, item.isMissing ? 0.38f : 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            else if (ShellHelper::IsUrlPath(item.targetPath) || ShellHelper::IsUrlPath(item.rawPath)) m_renderer.DrawWebIconPlaceholder(iconRect);
            else m_renderer.DrawMissingPlaceholder(iconRect);
            if (item.isMissing) m_renderer.DrawMissingBadge(iconRect.right - 2.0f, iconRect.bottom - 2.0f, 6.0f);

            float tx = iconRect.right + 10.0f;
            D2D1_RECT_F nameRect = D2D1::RectF(tx, cell.top + 4.0f, cell.right - 54.0f, cell.bottom - 4.0f);
            rt->DrawTextW(item.name.c_str(), static_cast<UINT32>(item.name.size()),
                          m_renderer.TabLeftFormat(false), nameRect,
                          m_renderer.Brush(D2DRenderer::Hex(item.isMissing ? pal.textMuted : pal.textPrimary)));

            if (item.launchCount > 0) {
                std::wstring cnt = std::to_wstring(item.launchCount) + L"次";
                rt->DrawTextW(cnt.c_str(), static_cast<UINT32>(cnt.size()), m_renderer.BadgeFormat(),
                              D2D1::RectF(cell.right - 50.0f, cell.top, cell.right - 8.0f, cell.bottom),
                              m_renderer.Brush(D2DRenderer::Hex(pal.textMuted)));
            }
        } else {
            float drawIconDip = snapDip(iconDip);
            float iconX = snapDip(cell.left + ((cell.right - cell.left) - drawIconDip) * 0.5f);
            float iconY = snapDip(cell.top + 8.0f);
            D2D1_RECT_F iconRect = D2D1::RectF(iconX, iconY, iconX + drawIconDip, iconY + drawIconDip);
            if (bmp) rt->DrawBitmap(bmp, iconRect, item.isMissing ? 0.38f : 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            else if (ShellHelper::IsUrlPath(item.targetPath) || ShellHelper::IsUrlPath(item.rawPath)) m_renderer.DrawWebIconPlaceholder(iconRect);
            else m_renderer.DrawMissingPlaceholder(iconRect);
            if (item.isMissing) m_renderer.DrawMissingBadge(iconRect.right - 4.0f, iconRect.bottom - 4.0f, 7.0f);

            D2D1_RECT_F textRect = D2D1::RectF(cell.left + 4.0f, iconRect.bottom + 5.0f,
                                               cell.right - 4.0f, cell.bottom - 4.0f);
            rt->DrawTextW(item.name.c_str(), static_cast<UINT32>(item.name.size()),
                          m_renderer.ItemFormat(), textRect,
                          m_renderer.Brush(D2DRenderer::Hex(item.isMissing ? pal.textMuted : pal.textPrimary)));
        }
    }

    rt->PopAxisAlignedClip();
}

void MainWindow::DrawScrollbar(ID2D1HwndRenderTarget* rt, const ThemePalette& pal) {
    if (m_rcScrollThumb.bottom <= m_rcScrollThumb.top) return;
    bool active = m_draggingScroll || m_hover.zone == HitZone::ScrollbarThumb;
    rt->FillRoundedRectangle(D2D1::RoundedRect(m_rcScrollThumb, 3.0f, 3.0f),
                             m_renderer.Brush(D2DRenderer::Hex(active ? pal.scrollThumbHover : pal.scrollThumb)));
}

std::wstring MainWindow::GetPluginDisplayName(const PluginEntry& entry) const {
    auto it = m_config.pluginCustomMeta.find(entry.id);
    if (it != m_config.pluginCustomMeta.end() && !it->second.customName.empty()) {
        return it->second.customName;
    }
    return entry.name;
}

void MainWindow::DrawPluginBar(ID2D1HwndRenderTarget* rt, const ThemePalette& pal) {
    if (m_rcPluginBar.bottom <= m_rcPluginBar.top) return;

    float barAlpha = m_config.bgImagePath.empty() ? 1.0f : 0.78f;
    rt->FillRectangle(m_rcPluginBar, m_renderer.Brush(D2DRenderer::Hex(pal.barBg, barAlpha)));
    rt->DrawLine(D2D1::Point2F(0.0f, m_rcPluginBar.top + 0.5f),
                 D2D1::Point2F(m_widthDip, m_rcPluginBar.top + 0.5f),
                 m_renderer.Brush(D2DRenderer::Hex(pal.divider)), 1.0f);

    const auto& entries = m_plugins.Entries();
    bool showDropHighlight = (m_dragKind == DragKind::GridItem && m_dragOverPluginBar) || m_oleDropOverPluginBar;
    if (m_visiblePluginIndices.empty() && m_overflowPluginIndices.empty()) {
        if (showDropHighlight) {
            D2D1_RECT_F dropRc = D2D1::RectF(m_rcPluginBar.left + 4.0f, m_rcPluginBar.top + 3.0f,
                                             m_rcPluginBar.right - 4.0f, m_rcPluginBar.bottom - 3.0f);
            D2D1_ROUNDED_RECT drr = D2D1::RoundedRect(dropRc, 7.0f, 7.0f);
            rt->FillRoundedRectangle(drr, m_renderer.Brush(D2DRenderer::Hex(pal.accent, 0.16f)));
            rt->DrawRoundedRectangle(drr, m_renderer.Brush(D2DRenderer::Hex(pal.accent, 0.95f)), 1.6f);
            const wchar_t* dropTip = L"+ 松开添加到插件栏";
            rt->DrawTextW(dropTip, static_cast<UINT32>(wcslen(dropTip)), m_renderer.PluginFormat(),
                          dropRc, m_renderer.Brush(D2DRenderer::Hex(pal.accent)));
        } else {
            D2D1_RECT_F hintRect = D2D1::RectF(12.0f, m_rcPluginBar.top, m_widthDip - 12.0f, m_rcPluginBar.bottom);
            const wchar_t* tip = L"插件栏：可拖入程序、网址、系统功能或 .dll / .py";
            rt->DrawTextW(tip, static_cast<UINT32>(wcslen(tip)), m_renderer.PluginFormat(),
                          hintRect, m_renderer.Brush(D2DRenderer::Hex(pal.textMuted)));
        }
        return;
    }

    bool iconOnly = (m_config.pluginDisplayMode == PluginDisplayMode::IconOnly);
    for (size_t i = 0; i < m_pluginItemRects.size() && i < m_visiblePluginIndices.size(); ++i) {
        if (m_dragKind == DragKind::PluginItem && static_cast<int>(i) == m_pressItemIdx) {
            D2D1_RECT_F slot = m_pluginItemRects[i];
            if (m_dragTargetIdx >= 0 && m_dragTargetIdx < static_cast<int>(m_pluginItemRects.size())) {
                slot = m_pluginItemRects[m_dragTargetIdx];
            }
            rt->FillRoundedRectangle(D2D1::RoundedRect(slot, 6.0f, 6.0f),
                                     m_renderer.Brush(D2DRenderer::Hex(pal.hoverBg, 0.55f)));
            continue;
        }
        size_t entryIdx = m_visiblePluginIndices[i];
        if (entryIdx >= entries.size()) continue;
        const auto& entry = entries[entryIdx];
        D2D1_RECT_F r = m_pluginItemRects[i];
        if (i < m_pluginAnimOffsets.size()) {
            r = OffsetRectF(r, m_pluginAnimOffsets[i].x, m_pluginAnimOffsets[i].y);
        }
        bool hovered = (m_dragKind == DragKind::None && m_hover.zone == HitZone::PluginItem && m_hover.index == static_cast<int>(i));

        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(r, 6.0f, 6.0f);
        rt->FillRoundedRectangle(rr, m_renderer.Brush(D2DRenderer::Hex(hovered ? pal.selectedBg : pal.cardBg, 0.92f)));
        rt->DrawRoundedRectangle(rr, m_renderer.Brush(D2DRenderer::Hex(entry.faulted ? 0xEF4444 : (hovered ? pal.accent : pal.border))), 0.9f);

        // 自定义图标优先 -> EXE 文件图标 -> DLL/PY 类型徽标
        std::wstring customIcon;
        auto itMeta = m_config.pluginCustomMeta.find(entry.id);
        if (itMeta != m_config.pluginCustomMeta.end()) customIcon = itMeta->second.customIconPath;

        ID2D1Bitmap* bmp = nullptr;
        if (!customIcon.empty()) bmp = m_iconCache.GetCustomIconBitmap(rt, customIcon);
        if (!bmp) bmp = m_iconCache.GetFileBitmap(rt, entry.filePath);

        if (iconOnly) {
            if (bmp) {
                float padX = ((r.right - r.left) - 18.0f) * 0.5f;
                rt->DrawBitmap(bmp, D2D1::RectF(r.left + padX, r.top + 4.0f, r.left + padX + 18.0f, r.bottom - 4.0f),
                               1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            } else {
                D2D1_RECT_F glyphRect = D2D1::RectF(r.left + 4.0f, r.top + 4.0f, r.right - 4.0f, r.bottom - 4.0f);
                m_renderer.DrawPluginTypeIcon(glyphRect, static_cast<int>(entry.type), entry.loaded && !entry.faulted);
            }
        } else {
            if (bmp) {
                rt->DrawBitmap(bmp, D2D1::RectF(r.left + 5.0f, r.top + 4.0f, r.left + 23.0f, r.bottom - 4.0f),
                               1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            } else {
                D2D1_RECT_F glyphRect = D2D1::RectF(r.left + 5.0f, r.top + 4.0f, r.left + 23.0f, r.bottom - 4.0f);
                m_renderer.DrawPluginTypeIcon(glyphRect, static_cast<int>(entry.type), entry.loaded && !entry.faulted);
            }

            std::wstring dispName = GetPluginDisplayName(entry);
            D2D1_RECT_F nameRect = D2D1::RectF(r.left + 28.0f, r.top, r.right - 6.0f, r.bottom);
            rt->DrawTextW(dispName.c_str(), static_cast<UINT32>(dispName.size()),
                          m_renderer.PluginFormat(), nameRect,
                          m_renderer.Brush(D2DRenderer::Hex(entry.faulted ? 0xEF4444 : pal.textPrimary)));
        }
    }

    // 溢出收纳按钮（仅当存在排不下的插件时显示：绘制精致的 >> 双尖括号图标）
    if (!m_overflowPluginIndices.empty() && m_rcPluginOverflow.right > m_rcPluginOverflow.left) {
        bool hOv = (m_hover.zone == HitZone::PluginOverflow);
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(m_rcPluginOverflow, 6.0f, 6.0f);
        rt->FillRoundedRectangle(rr, m_renderer.Brush(D2DRenderer::Hex(hOv ? pal.selectedBg : pal.cardBg, 0.92f)));
        rt->DrawRoundedRectangle(rr, m_renderer.Brush(D2DRenderer::Hex(hOv ? pal.accent : pal.border)), 0.9f);

        auto* iconBrush = m_renderer.Brush(D2DRenderer::Hex(hOv ? pal.accent : pal.textSecondary));
        float cx = (m_rcPluginOverflow.left + m_rcPluginOverflow.right) * 0.5f;
        float cy = (m_rcPluginOverflow.top + m_rcPluginOverflow.bottom) * 0.5f;
        // 左侧 >
        rt->DrawLine(D2D1::Point2F(cx - 4.8f, cy - 3.6f), D2D1::Point2F(cx - 1.2f, cy), iconBrush, 1.5f);
        rt->DrawLine(D2D1::Point2F(cx - 1.2f, cy), D2D1::Point2F(cx - 4.8f, cy + 3.6f), iconBrush, 1.5f);
        // 右侧 >
        rt->DrawLine(D2D1::Point2F(cx + 0.6f, cy - 3.6f), D2D1::Point2F(cx + 4.2f, cy), iconBrush, 1.5f);
        rt->DrawLine(D2D1::Point2F(cx + 4.2f, cy), D2D1::Point2F(cx + 0.6f, cy + 3.6f), iconBrush, 1.5f);
    }

    // 拖动网格项目或外部文件/网址悬停在插件栏上方时，给出醒目的放入高亮提示
    if (showDropHighlight) {
        D2D1_RECT_F dropRc = D2D1::RectF(m_rcPluginBar.left + 4.0f, m_rcPluginBar.top + 3.0f,
                                         m_rcPluginBar.right - 4.0f, m_rcPluginBar.bottom - 3.0f);
        D2D1_ROUNDED_RECT drr = D2D1::RoundedRect(dropRc, 7.0f, 7.0f);
        rt->FillRoundedRectangle(drr, m_renderer.Brush(D2DRenderer::Hex(pal.accent, 0.16f)));
        rt->DrawRoundedRectangle(drr, m_renderer.Brush(D2DRenderer::Hex(pal.accent, 0.95f)), 1.6f);
        const wchar_t* dropTip = L"+ 松开添加到插件栏";
        rt->DrawTextW(dropTip, static_cast<UINT32>(wcslen(dropTip)), m_renderer.PluginFormat(),
                      dropRc, m_renderer.Brush(D2DRenderer::Hex(pal.accent)));
    }
}

void MainWindow::SwitchActiveGroup(int groupIndex) {
    if (groupIndex < 0 || groupIndex >= static_cast<int>(m_config.groups.size())) return;
    if (m_config.activeGroupIndex == groupIndex && m_searchQuery.empty()) return;
    m_config.activeGroupIndex = groupIndex;
    m_scrollY = 0.0f;
    m_selectedVisibleIdx = -1;
    if (m_searchOpen) ToggleSearchBox(false);
    CheckCurrentGroupMissingStatus();
    RecalculateLayout();
    ScheduleSaveConfig();
    InvalidateRect(m_hwnd, nullptr, FALSE);
}

void MainWindow::OnMouseMove(float xDip, float yDip) {
    if (m_draggingScroll) {
        float viewH = std::max(1.0f, m_rcGrid.bottom - m_rcGrid.top);
        float maxScroll = std::max(0.0f, m_contentHeight - viewH);
        float trackH = std::max(1.0f, (m_rcScrollTrack.bottom - m_rcScrollTrack.top) -
                                      (m_rcScrollThumb.bottom - m_rcScrollThumb.top));
        m_scrollY = m_scrollDragStartOffset + ((yDip - m_scrollDragStartY) / trackH) * maxScroll;
        ClampScrollOffset();
        RecalculateLayout();
        InvalidateRect(m_hwnd, nullptr, FALSE);
        return;
    }

    // 三区拖动检测：网格项目（任意排序模式均支持拖动，自动切为手动排序；也支持拖入插件栏）、分组标签、插件栏
    if (m_pressKind != DragKind::None && m_pressItemIdx >= 0) {
        float dist = std::hypot(xDip - m_pressStartX, yDip - m_pressStartY);
        if (m_dragKind == DragKind::None && dist >= 6.0f) {
            bool canStart = false;
            if (m_pressKind == DragKind::GridItem) {
                canStart = (m_pressItemIdx < static_cast<int>(m_visibleItems.size()));
            } else if (m_pressKind == DragKind::GroupTab) {
                canStart = (m_config.groups.size() > 1 && m_pressItemIdx < static_cast<int>(m_groupTabRects.size()));
            } else if (m_pressKind == DragKind::PluginItem) {
                canStart = (m_visiblePluginIndices.size() > 1 && m_pressItemIdx < static_cast<int>(m_pluginItemRects.size()));
            }
            if (canStart) {
                m_dragKind = m_pressKind;
                m_isDraggingItem = (m_dragKind == DragKind::GridItem);
                m_dragTargetIdx = m_pressItemIdx;
                m_dragCurX = xDip;
                m_dragCurY = yDip;
                SetCapture(m_hwnd);
                StartDragAnimTimer();
            }
        }
        if (m_dragKind != DragKind::None) {
            m_dragCurX = xDip;
            m_dragCurY = yDip;
            if (m_dragKind == DragKind::GridItem) {
                bool overPlugin = (m_rcPluginBar.bottom > m_rcPluginBar.top && yDip >= m_rcPluginBar.top);
                int target = m_pressItemIdx;
                if (!overPlugin && m_searchQuery.empty() && !m_itemCellRects.empty()) {
                    float contentY = yDip + m_scrollY;
                    float bestDist = 1e30f;
                    int bestIdx = m_pressItemIdx;
                    for (size_t i = 0; i < m_itemCellRects.size() && i < m_visibleItems.size(); ++i) {
                        float cx = (m_itemCellRects[i].left + m_itemCellRects[i].right) * 0.5f;
                        float cy = (m_itemCellRects[i].top + m_itemCellRects[i].bottom) * 0.5f;
                        float d = (xDip - cx) * (xDip - cx) + (contentY - cy) * (contentY - cy);
                        if (d < bestDist) {
                            bestDist = d;
                            bestIdx = static_cast<int>(i);
                        }
                    }
                    target = bestIdx;
                }
                m_dragTargetIdx = target;
                m_dragOverPluginBar = overPlugin;
            } else if (m_dragKind == DragKind::GroupTab) {
                float bestDist = 1e30f;
                int bestIdx = m_pressItemIdx;
                bool isTop = (m_config.groupPosition == GroupPosition::Top);
                for (size_t i = 0; i < m_groupTabRects.size() && i < m_config.groups.size(); ++i) {
                    float c = isTop
                        ? (m_groupTabRects[i].left + m_groupTabRects[i].right) * 0.5f
                        : (m_groupTabRects[i].top + m_groupTabRects[i].bottom) * 0.5f;
                    float d = std::fabs((isTop ? xDip : yDip) - c);
                    if (d < bestDist) {
                        bestDist = d;
                        bestIdx = static_cast<int>(i);
                    }
                }
                m_dragTargetIdx = bestIdx;
            } else if (m_dragKind == DragKind::PluginItem) {
                float bestDist = 1e30f;
                int bestIdx = m_pressItemIdx;
                for (size_t i = 0; i < m_pluginItemRects.size() && i < m_visiblePluginIndices.size(); ++i) {
                    float cx = (m_pluginItemRects[i].left + m_pluginItemRects[i].right) * 0.5f;
                    float d = std::fabs(xDip - cx);
                    if (d < bestDist) {
                        bestDist = d;
                        bestIdx = static_cast<int>(i);
                    }
                }
                m_dragTargetIdx = bestIdx;
            }
            InvalidateRect(m_hwnd, nullptr, FALSE);
            return;
        }
    }

    HitResult hit = HitTestDip(xDip, yDip);
    if (hit.zone != m_hover.zone || hit.index != m_hover.index) {
        m_hover = hit;
        if (m_config.hoverSwitchGroup && hit.zone == HitZone::GroupTab && hit.index != m_config.activeGroupIndex) {
            m_pendingHoverGroupIdx = hit.index;
            SetTimer(m_hwnd, kTimerHoverGroup, 150, nullptr);
        } else {
            m_pendingHoverGroupIdx = -1;
            KillTimer(m_hwnd, kTimerHoverGroup);
        }
        if (hit.zone == HitZone::GridItem && hit.index >= 0 && hit.index < static_cast<int>(m_visibleItems.size())) {
            if (hit.index != m_tooltipVisibleIdx) {
                HideItemTooltip();
                m_pendingTooltipIdx = hit.index;
                SetTimer(m_hwnd, kTimerItemTooltip, 380, nullptr);
            }
        } else {
            m_pendingTooltipIdx = -1;
            KillTimer(m_hwnd, kTimerItemTooltip);
            HideItemTooltip();
        }
        InvalidateRect(m_hwnd, nullptr, FALSE);
    }
}

void MainWindow::OnLButtonDown(float xDip, float yDip) {
    HideItemTooltip();
    HitResult hit = HitTestDip(xDip, yDip);
    // 左键点击界面其他位置（非搜索按钮、非结果项）时直接隐藏搜索框
    if (m_searchOpen && hit.zone != HitZone::BtnSearch && hit.zone != HitZone::GridItem) {
        ToggleSearchBox(false);
    }
    if (hit.zone == HitZone::ScrollbarThumb) {
        m_draggingScroll = true;
        m_scrollDragStartY = yDip;
        m_scrollDragStartOffset = m_scrollY;
        SetCapture(m_hwnd);
        return;
    }
    if (hit.zone == HitZone::GridItem) {
        m_selectedVisibleIdx = hit.index;
        m_pressKind = DragKind::GridItem;
        m_pressItemIdx = hit.index;
        m_pressStartX = xDip;
        m_pressStartY = yDip;
        m_dragKind = DragKind::None;
        m_isDraggingItem = false;
        m_dragTargetIdx = -1;
        m_dragOverPluginBar = false;
        InvalidateRect(m_hwnd, nullptr, FALSE);
    } else if (hit.zone == HitZone::GroupTab) {
        m_pressKind = DragKind::GroupTab;
        m_pressItemIdx = hit.index;
        m_pressStartX = xDip;
        m_pressStartY = yDip;
        m_dragKind = DragKind::None;
        m_isDraggingItem = false;
        m_dragTargetIdx = -1;
    } else if (hit.zone == HitZone::PluginItem) {
        m_pressKind = DragKind::PluginItem;
        m_pressItemIdx = hit.index;
        m_pressStartX = xDip;
        m_pressStartY = yDip;
        m_dragKind = DragKind::None;
        m_isDraggingItem = false;
        m_dragTargetIdx = -1;
    }
}

void MainWindow::OnLButtonUp(float xDip, float yDip) {
    if (m_draggingScroll) {
        m_draggingScroll = false;
        ReleaseCapture();
        return;
    }

    if (m_dragKind != DragKind::None) {
        DragKind kind = m_dragKind;
        int fromVis = m_pressItemIdx;
        int toVis = m_dragTargetIdx;
        bool overPlugin = m_dragOverPluginBar;
        CancelActiveDrag();

        if (kind == DragKind::GridItem) {
            if (overPlugin && fromVis >= 0 && fromVis < static_cast<int>(m_visibleItems.size())) {
                PinLaunchItemToPluginBar(m_visibleItems[fromVis]);
                return;
            }
            if (m_searchQuery.empty() && fromVis >= 0 && toVis >= 0 && fromVis != toVis &&
                fromVis < static_cast<int>(m_visibleItems.size()) &&
                toVis < static_cast<int>(m_visibleItems.size())) {
                int gi = m_config.activeGroupIndex;
                if (gi >= 0 && gi < static_cast<int>(m_config.groups.size())) {
                    auto& items = m_config.groups[gi].items;
                    // 若当前是按名称/按频次排序，先将当前视觉顺序固化为手动排序，确保拖动始终生效
                    if (m_config.sortMode != SortMode::ManualDrag) {
                        std::vector<LaunchItem> reordered;
                        reordered.reserve(items.size());
                        std::vector<bool> taken(items.size(), false);
                        for (const auto& ref : m_visibleItems) {
                            if (ref.groupIndex == gi && ref.itemIndex >= 0 &&
                                ref.itemIndex < static_cast<int>(items.size()) && !taken[ref.itemIndex]) {
                                taken[ref.itemIndex] = true;
                                reordered.push_back(std::move(items[ref.itemIndex]));
                            }
                        }
                        for (size_t i = 0; i < items.size(); ++i) {
                            if (!taken[i]) reordered.push_back(std::move(items[i]));
                        }
                        items = std::move(reordered);
                        m_config.sortMode = SortMode::ManualDrag;
                        m_settingsWindow.RefreshView();
                        if (fromVis < static_cast<int>(items.size()) && toVis < static_cast<int>(items.size())) {
                            LaunchItem moved = std::move(items[fromVis]);
                            items.erase(items.begin() + fromVis);
                            items.insert(items.begin() + toVis, std::move(moved));
                            m_selectedVisibleIdx = toVis;
                            RecalculateLayout();
                            ScheduleSaveConfig();
                        }
                    } else {
                        int fromIdx = m_visibleItems[fromVis].itemIndex;
                        int toIdx = m_visibleItems[toVis].itemIndex;
                        if (fromIdx >= 0 && toIdx >= 0 &&
                            fromIdx < static_cast<int>(items.size()) && toIdx < static_cast<int>(items.size())) {
                            LaunchItem moved = std::move(items[fromIdx]);
                            items.erase(items.begin() + fromIdx);
                            items.insert(items.begin() + toIdx, std::move(moved));
                            m_selectedVisibleIdx = toVis;
                            RecalculateLayout();
                            ScheduleSaveConfig();
                        }
                    }
                }
            }
        } else if (kind == DragKind::GroupTab) {
            if (fromVis >= 0 && toVis >= 0 && fromVis != toVis &&
                fromVis < static_cast<int>(m_config.groups.size()) &&
                toVis < static_cast<int>(m_config.groups.size())) {
                uint64_t activeId = (m_config.activeGroupIndex >= 0 &&
                                     m_config.activeGroupIndex < static_cast<int>(m_config.groups.size()))
                                        ? m_config.groups[m_config.activeGroupIndex].id : 0;
                Group moved = std::move(m_config.groups[fromVis]);
                m_config.groups.erase(m_config.groups.begin() + fromVis);
                m_config.groups.insert(m_config.groups.begin() + toVis, std::move(moved));
                for (size_t i = 0; i < m_config.groups.size(); ++i) {
                    if (m_config.groups[i].id == activeId) {
                        m_config.activeGroupIndex = static_cast<int>(i);
                        break;
                    }
                }
                RecalculateLayout();
                ScheduleSaveConfig();
            }
        } else if (kind == DragKind::PluginItem) {
            if (fromVis >= 0 && toVis >= 0 && fromVis != toVis &&
                fromVis < static_cast<int>(m_visiblePluginIndices.size()) &&
                toVis < static_cast<int>(m_visiblePluginIndices.size())) {
                const auto& entries = m_plugins.Entries();
                std::vector<size_t> merged = m_visiblePluginIndices;
                size_t movedIdx = merged[fromVis];
                merged.erase(merged.begin() + fromVis);
                merged.insert(merged.begin() + toVis, movedIdx);
                for (size_t ov : m_overflowPluginIndices) merged.push_back(ov);

                std::vector<std::wstring> newOrder;
                newOrder.reserve(merged.size() + m_config.pluginOrder.size());
                auto containsId = [&](const std::wstring& id) {
                    for (const auto& s : newOrder) {
                        if (_wcsicmp(s.c_str(), id.c_str()) == 0) return true;
                    }
                    return false;
                };
                for (size_t idx : merged) {
                    if (idx < entries.size() && !containsId(entries[idx].id)) {
                        newOrder.push_back(entries[idx].id);
                    }
                }
                // 保留暂未启用/离线插件的历史排序位置
                for (const auto& oldId : m_config.pluginOrder) {
                    if (!containsId(oldId)) newOrder.push_back(oldId);
                }
                m_config.pluginOrder = std::move(newOrder);
                RecalculateLayout();
                ScheduleSaveConfig();
            }
        }
        InvalidateRect(m_hwnd, nullptr, FALSE);
        return;
    }
    m_pressKind = DragKind::None;
    m_pressItemIdx = -1;

    HitResult hit = HitTestDip(xDip, yDip);
    switch (hit.zone) {
    case HitZone::BtnClose:
        HideToTray();
        break;
    case HitZone::BtnMenu:
        OpenSettingsWindow();
        break;
    case HitZone::BtnSearch:
        ToggleSearchBox(!m_searchOpen);
        break;
    case HitZone::GroupTab:
        SwitchActiveGroup(hit.index);
        break;
    case HitZone::GridItem:
        if (hit.index >= 0 && hit.index < static_cast<int>(m_visibleItems.size())) {
            if (m_config.launchMode == LaunchMode::SingleClick) {
                VisibleItemRef ref = m_visibleItems[hit.index];
                if (m_searchOpen) ToggleSearchBox(false);
                LaunchItemRef(ref, false);
            }
        }
        break;
    case HitZone::PluginItem:
        if (hit.index >= 0 && hit.index < static_cast<int>(m_pluginItemRects.size()) &&
            hit.index < static_cast<int>(m_visiblePluginIndices.size())) {
            const auto& r = m_pluginItemRects[hit.index];
            POINT tl = { static_cast<LONG>(DipToPx(r.left)), static_cast<LONG>(DipToPx(r.top)) };
            POINT br = { static_cast<LONG>(DipToPx(r.right)), static_cast<LONG>(DipToPx(r.bottom)) };
            ClientToScreen(m_hwnd, &tl);
            ClientToScreen(m_hwnd, &br);
            RECT screenRc = { tl.x, tl.y, br.x, br.y };
            m_plugins.TriggerPlugin(m_visiblePluginIndices[hit.index], m_hwnd, screenRc);
        }
        break;
    case HitZone::PluginOverflow:
        ShowPluginOverflowMenu();
        break;
    default:
        break;
    }
}

void MainWindow::OnLButtonDblClk(float xDip, float yDip) {
    HitResult hit = HitTestDip(xDip, yDip);
    if (hit.zone == HitZone::GroupTab &&
        hit.index >= 0 && hit.index < static_cast<int>(m_config.groups.size())) {
        std::wstring name;
        m_menuActive = true;
        bool ok = Dialogs::PromptTextInput(m_hwnd, L"重命名分组", L"请输入新的分组名称：",
                                           m_config.groups[hit.index].name, name);
        m_menuActive = false;
        if (ok && !name.empty()) {
            m_config.groups[hit.index].name = name;
            RecalculateLayout();
            ScheduleSaveConfig();
            InvalidateRect(m_hwnd, nullptr, FALSE);
        }
        return;
    }
    if (hit.zone == HitZone::GridItem && m_config.launchMode == LaunchMode::DoubleClick) {
        if (hit.index >= 0 && hit.index < static_cast<int>(m_visibleItems.size())) {
            LaunchItemRef(m_visibleItems[hit.index], false);
        }
    }
}

void MainWindow::OnRButtonUp(float xDip, float yDip) {
    HideItemTooltip();
    POINT pt = { static_cast<LONG>(DipToPx(xDip)), static_cast<LONG>(DipToPx(yDip)) };
    ClientToScreen(m_hwnd, &pt);

    HitResult hit = HitTestDip(xDip, yDip);
    // 右键点击界面任意其他位置时先隐藏搜索框
    if (m_searchOpen && hit.zone != HitZone::GridItem) {
        ToggleSearchBox(false);
    }
    // 弹出右键菜单前锁定当前命中的项目/分组/插件高亮背景
    if (hit.zone == HitZone::GroupTab || hit.zone == HitZone::GridItem || hit.zone == HitZone::PluginItem) {
        m_hover = hit;
        InvalidateRect(m_hwnd, nullptr, FALSE);
        UpdateWindow(m_hwnd);
    }
    if (hit.zone == HitZone::GroupTab) {
        ShowGroupContextMenu(hit.index, pt);
    } else if (hit.zone == HitZone::GroupBarEmpty) {
        ShowGroupEmptyContextMenu(pt);
    } else if (hit.zone == HitZone::GridItem && hit.index >= 0 && hit.index < static_cast<int>(m_visibleItems.size())) {
        ShowItemContextMenu(m_visibleItems[hit.index], pt);
    } else if (hit.zone == HitZone::GridEmpty) {
        ShowGridEmptyContextMenu(pt);
    } else if (hit.zone == HitZone::PluginItem && hit.index >= 0 &&
               hit.index < static_cast<int>(m_visiblePluginIndices.size())) {
        ShowPluginContextMenu(static_cast<int>(m_visiblePluginIndices[hit.index]), pt);
    }

    // 菜单关闭后按实时鼠标位置同步悬停高亮（移出窗口则清除）
    POINT cur = {};
    if (GetCursorPos(&cur)) {
        RECT cr = {};
        GetClientRect(m_hwnd, &cr);
        POINT cli = cur;
        ScreenToClient(m_hwnd, &cli);
        if (PtInRect(&cr, cli)) {
            m_hover = HitTestDip(PxToDip(static_cast<float>(cli.x)), PxToDip(static_cast<float>(cli.y)));
        } else {
            m_hover = {};
        }
        InvalidateRect(m_hwnd, nullptr, FALSE);
    }
}

void MainWindow::OnMouseWheel(int delta) {
    HideItemTooltip();
    float step = (static_cast<float>(-delta) / 120.0f) * 48.0f;
    m_scrollY += step;
    ClampScrollOffset();
    RecalculateLayout();
    InvalidateRect(m_hwnd, nullptr, FALSE);
}

void MainWindow::OnDropFiles(HDROP hDrop) {
    UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
    POINT dropPt = {};
    DragQueryPoint(hDrop, &dropPt);
    float dropYDip = PxToDip(static_cast<float>(dropPt.y));

    std::vector<std::wstring> paths;
    paths.reserve(count);
    for (UINT i = 0; i < count; ++i) {
        UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
        std::wstring p(len, L'\0');
        DragQueryFileW(hDrop, i, &p[0], len + 1);
        paths.push_back(std::move(p));
    }
    DragFinish(hDrop);
    OnOleDropFiles(paths, dropYDip);
}

void MainWindow::OnOleDropFiles(const std::vector<std::wstring>& paths, float dropYDip) {
    m_oleDropOverPluginBar = false;
    if (paths.empty()) return;
    if (m_rcPluginBar.bottom > m_rcPluginBar.top && dropYDip >= m_rcPluginBar.top) AddCustomPlugins(paths);
    else AddFilesToCurrentGroup(paths);
}

void MainWindow::OnOleDropUrlText(const std::wstring& rawText, float dropYDip) {
    m_oleDropOverPluginBar = false;
    std::wstring url, title;
    if (!NormalizeDroppedUrl(rawText, url, title)) return;

    if (m_rcPluginBar.bottom > m_rcPluginBar.top && dropYDip >= m_rcPluginBar.top) {
        auto& meta = m_config.pluginCustomMeta[url];
        if (meta.customName.empty() && !title.empty()) {
            meta.customName = title;
        }
        AddCustomPlugins({ url });
        return;
    }

    if (m_config.groups.empty()) return;
    if (m_config.activeGroupIndex < 0 || m_config.activeGroupIndex >= static_cast<int>(m_config.groups.size())) {
        m_config.activeGroupIndex = 0;
    }
    LaunchItem item;
    item.id = m_config.nextId++;
    item.name = title.empty() ? url : title;
    item.rawPath = url;
    item.targetPath = url;
    item.isMissing = false;
    uint64_t newId = item.id;
    m_config.groups[m_config.activeGroupIndex].items.push_back(std::move(item));
    RecalculateLayout();
    ScheduleSaveConfig();
    InvalidateRect(m_hwnd, nullptr, FALSE);
    FetchFaviconAsync(newId, url);
}

void MainWindow::SetOleDropHoverPluginBar(bool overPluginBar) {
    if (m_oleDropOverPluginBar != overPluginBar) {
        m_oleDropOverPluginBar = overPluginBar;
        InvalidateRect(m_hwnd, nullptr, FALSE);
    }
}

void MainWindow::StartDragAnimTimer() {
    if (!m_dragAnimRunning && m_hwnd) {
        m_dragAnimRunning = true;
        SetTimer(m_hwnd, kTimerDragAnim, 16, nullptr);
    }
}

void MainWindow::StopDragAnimTimer() {
    if (m_dragAnimRunning && m_hwnd) {
        KillTimer(m_hwnd, kTimerDragAnim);
        m_dragAnimRunning = false;
    }
}

void MainWindow::CancelActiveDrag() {
    if (GetCapture() == m_hwnd) {
        ReleaseCapture();
    }
    m_pressKind = DragKind::None;
    m_dragKind = DragKind::None;
    m_isDraggingItem = false;
    m_pressItemIdx = -1;
    m_dragTargetIdx = -1;
    m_dragOverPluginBar = false;
    m_itemAnimOffsets.clear();
    m_groupAnimOffsets.clear();
    m_pluginAnimOffsets.clear();
    StopDragAnimTimer();
    InvalidateRect(m_hwnd, nullptr, FALSE);
}

void MainWindow::StepDragAnimation() {
    auto stepVector = [](std::vector<D2D1_POINT_2F>& offsets,
                         const std::vector<D2D1_RECT_F>& baseRects,
                         bool active, int fromIdx, int toIdx) -> bool {
        if (offsets.size() != baseRects.size()) {
            offsets.assign(baseRects.size(), D2D1::Point2F(0.0f, 0.0f));
        }
        bool anyMoving = false;
        const size_t n = baseRects.size();
        for (size_t i = 0; i < n; ++i) {
            float tx = 0.0f, ty = 0.0f;
            if (active && fromIdx >= 0 && toIdx >= 0 && fromIdx != toIdx &&
                fromIdx < static_cast<int>(n) && toIdx < static_cast<int>(n) &&
                static_cast<int>(i) != fromIdx) {
                int idx = static_cast<int>(i);
                int destIdx = idx;
                if (fromIdx < toIdx && idx > fromIdx && idx <= toIdx) destIdx = idx - 1;
                else if (fromIdx > toIdx && idx >= toIdx && idx < fromIdx) destIdx = idx + 1;
                if (destIdx != idx) {
                    tx = baseRects[destIdx].left - baseRects[idx].left;
                    ty = baseRects[destIdx].top - baseRects[idx].top;
                }
            }
            float dx = tx - offsets[i].x;
            float dy = ty - offsets[i].y;
            if (std::fabs(dx) < 0.35f && std::fabs(dy) < 0.35f) {
                offsets[i].x = tx;
                offsets[i].y = ty;
            } else {
                offsets[i].x += dx * 0.30f;
                offsets[i].y += dy * 0.30f;
                anyMoving = true;
            }
        }
        return anyMoving;
    };

    bool moving = false;
    moving |= stepVector(m_itemAnimOffsets, m_itemCellRects,
                         m_dragKind == DragKind::GridItem && !m_dragOverPluginBar && m_searchQuery.empty(),
                         m_pressItemIdx, m_dragTargetIdx);
    moving |= stepVector(m_groupAnimOffsets, m_groupTabRects,
                         m_dragKind == DragKind::GroupTab,
                         m_pressItemIdx, m_dragTargetIdx);
    moving |= stepVector(m_pluginAnimOffsets, m_pluginItemRects,
                         m_dragKind == DragKind::PluginItem,
                         m_pressItemIdx, m_dragTargetIdx);

    if (m_dragKind == DragKind::None && !moving) {
        StopDragAnimTimer();
    }
    InvalidateRect(m_hwnd, nullptr, FALSE);
}

LRESULT CALLBACK MainWindow::SearchEditSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* self = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self) {
        if (msg == WM_KEYDOWN && wParam == VK_ESCAPE) {
            self->ToggleSearchBox(false);
            return 0;
        }
        if (msg == WM_KILLFOCUS) {
            // 延后一帧检查：如果用户点击的是主界面其他区域或桌面，立即隐藏搜索框
            PostMessageW(self->m_hwnd, kMsgSearchBlurCheck, 0, 0);
        }
        return CallWindowProcW(self->m_origSearchProc, hwnd, msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void MainWindow::ToggleSearchBox(bool show) {
    m_searchOpen = show;
    if (show) {
        if (!m_hwndSearch) {
            // 去掉 WS_EX_CLIENTEDGE 方框，由标题栏 Direct2D 绘制圆角胶囊外框
            m_hwndSearch = CreateWindowExW(
                0, L"EDIT", L"",
                WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                0, 0, 100, 18, m_hwnd,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(kSearchEditId)),
                m_hInstance, nullptr);
            SetWindowLongPtrW(m_hwndSearch, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
            m_origSearchProc = reinterpret_cast<WNDPROC>(
                SetWindowLongPtrW(m_hwndSearch, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&MainWindow::SearchEditSubclassProc)));
            m_searchFont = CreateFontW(-MulDiv(9, static_cast<int>(m_dpi), 72), 0, 0, 0, FW_NORMAL,
                                       FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                       CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS,
                                       L"Microsoft YaHei UI");
            SendMessageW(m_hwndSearch, WM_SETFONT, reinterpret_cast<WPARAM>(m_searchFont), TRUE);
            SendMessageW(m_hwndSearch, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"搜索名称/拼音..."));
        }
        UpdateSearchBoxBounds();
        ShowWindow(m_hwndSearch, SW_SHOW);
        SetFocus(m_hwndSearch);
    } else {
        if (m_hwndSearch) {
            SetWindowTextW(m_hwndSearch, L"");
            ShowWindow(m_hwndSearch, SW_HIDE);
        }
        m_rcSearchCapsule = {};
        m_searchQuery.clear();
        m_scrollY = 0.0f;
        RecalculateLayout();
    }
    InvalidateRect(m_hwnd, nullptr, FALSE);
}

void MainWindow::UpdateSearchBoxBounds() {
    if (!m_hwndSearch || !m_searchOpen) return;
    float rightDip = m_rcBtnSearch.left - 6.0f;
    float widthDip = std::min(168.0f, std::max(90.0f, rightDip - 96.0f));
    float leftDip = rightDip - widthDip;
    float capH = 26.0f;
    float capTop = (kTitleHeightDip - capH) * 0.5f;
    m_rcSearchCapsule = D2D1::RectF(leftDip, capTop, rightDip, capTop + capH);

    // 内部无边框 EDIT 水平缩进 10 DIP、垂直居中，完美贴合圆角胶囊
    float editH = 18.0f;
    float editTop = (kTitleHeightDip - editH) * 0.5f + 1.0f;
    MoveWindow(m_hwndSearch,
               static_cast<int>(DipToPx(leftDip + 10.0f)),
               static_cast<int>(DipToPx(editTop)),
               static_cast<int>(DipToPx(widthDip - 20.0f)),
               static_cast<int>(DipToPx(editH)),
               TRUE);
}

LRESULT CALLBACK MainWindow::TooltipWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* self = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_DPICHANGED) {
        if (auto* rc = reinterpret_cast<const RECT*>(lParam)) {
            SetWindowPos(hwnd, nullptr, rc->left, rc->top, rc->right - rc->left, rc->bottom - rc->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
        InvalidateRect(hwnd, nullptr, TRUE);
        return 0;
    }
    if (msg == WM_PAINT && self) {
        PAINTSTRUCT ps = {};
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc = {};
        GetClientRect(hwnd, &rc);
        int w = rc.right - rc.left;
        int h = rc.bottom - rc.top;

        HDC memDC = CreateCompatibleDC(hdc);
        HBITMAP bmp = CreateCompatibleBitmap(hdc, w, h);
        HGDIOBJ oldBmp = SelectObject(memDC, bmp);

        COLORREF bg = self->m_tipIsDark ? RGB(38, 40, 44) : RGB(255, 255, 255);
        COLORREF borderCol = self->m_tipIsDark ? RGB(64, 68, 76) : RGB(224, 224, 224);
        COLORREF lblCol = self->m_tipIsDark ? RGB(150, 156, 168) : RGB(130, 130, 130);
        COLORREF valCol = self->m_tipIsDark ? RGB(240, 242, 245) : RGB(31, 31, 31);

        HBRUSH hBg = CreateSolidBrush(bg);
        FillRect(memDC, &rc, hBg);
        DeleteObject(hBg);

        HPEN hPen = CreatePen(PS_SOLID, 1, borderCol);
        HGDIOBJ oldPen = SelectObject(memDC, hPen);
        HGDIOBJ oldBr = SelectObject(memDC, GetStockObject(NULL_BRUSH));
        Rectangle(memDC, 0, 0, w, h);
        SelectObject(memDC, oldBr);
        SelectObject(memDC, oldPen);
        DeleteObject(hPen);

        int dpi = static_cast<int>(GetDpiForWindow(hwnd));
        if (dpi == 0) dpi = static_cast<int>(self->m_dpi);
        auto S = [&](int v) { return MulDiv(v, dpi, 96); };
        HFONT fLbl = CreateFontW(-MulDiv(8, dpi, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                 DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
        HFONT fVal = CreateFontW(-MulDiv(9, dpi, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                 DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");

        SetBkMode(memDC, TRANSPARENT);
        int padX = S(12);
        int y = S(10);
        int maxW = w - padX * 2;

        auto drawPair = [&](const wchar_t* label, const std::wstring& value) {
            SelectObject(memDC, fLbl);
            SetTextColor(memDC, lblCol);
            RECT rL = { padX, y, padX + maxW, y + S(16) };
            DrawTextW(memDC, label, -1, &rL, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);
            y += S(17);

            SelectObject(memDC, fVal);
            SetTextColor(memDC, valCol);
            RECT rV = { padX, y, padX + maxW, y + S(120) };
            int dh = DrawTextW(memDC, value.c_str(), static_cast<int>(value.size()), &rV,
                               DT_LEFT | DT_WORDBREAK | DT_EDITCONTROL | DT_NOPREFIX);
            y += std::max(S(18), dh) + S(8);
        };

        drawPair(L"标题", self->m_tipTitle);
        drawPair(L"路径", self->m_tipPath);
        drawPair(L"启动次数", self->m_tipCount);
        drawPair(L"备注", self->m_tipNote);

        DeleteObject(fLbl);
        DeleteObject(fVal);

        BitBlt(hdc, 0, 0, w, h, memDC, 0, 0, SRCCOPY);
        SelectObject(memDC, oldBmp);
        DeleteObject(bmp);
        DeleteDC(memDC);
        EndPaint(hwnd, &ps);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void MainWindow::ShowItemTooltip(int visibleIdx) {
    if (visibleIdx < 0 || visibleIdx >= static_cast<int>(m_visibleItems.size()) ||
        visibleIdx >= static_cast<int>(m_itemCellRects.size())) {
        return;
    }

    const auto& ref = m_visibleItems[visibleIdx];
    const auto& item = m_config.groups[ref.groupIndex].items[ref.itemIndex];

    m_tipTitle = item.name;
    m_tipPath = !item.targetPath.empty() ? item.targetPath : item.rawPath;
    if (item.isMissing) m_tipPath += L" (目标已失效)";
    m_tipCount = std::to_wstring(item.launchCount);
    m_tipNote = item.note.empty() ? L"无" : item.note;
    m_tipIsDark = Theme::Resolve(m_config.themeMode).isDark;

    if (!m_tooltipHwnd) {
        static const wchar_t* kTipClass = L"YGLauncherItemTooltipWnd";
        WNDCLASSEXW wc = {};
        wc.cbSize = sizeof(wc);
        if (!GetClassInfoExW(m_hInstance, kTipClass, &wc)) {
            wc.style = CS_DROPSHADOW;
            wc.lpfnWndProc = &MainWindow::TooltipWndProc;
            wc.hInstance = m_hInstance;
            wc.lpszClassName = kTipClass;
            RegisterClassExW(&wc);
        }
        m_tooltipHwnd = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED,
            kTipClass, L"", WS_POPUP,
            0, 0, 260, 160, m_hwnd, nullptr, m_hInstance, nullptr);
        SetWindowLongPtrW(m_tooltipHwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        DWORD corner = DWMWCP_ROUND;
        DwmSetWindowAttribute(m_tooltipHwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
    }
    {
        BYTE tipAlpha = static_cast<BYTE>(std::clamp(m_config.windowOpacity, 40, 100) * 255 / 100);
        SetLayeredWindowAttributes(m_tooltipHwnd, 0, tipAlpha, LWA_ALPHA);
    }

    // 精确测量卡片所需高度
    int dpi = static_cast<int>(m_dpi);
    auto S = [&](int v) { return MulDiv(v, dpi, 96); };
    int tipW = S(268);
    int padX = S(12);
    int maxW = tipW - padX * 2;

    HDC hdc = GetDC(m_tooltipHwnd);
    HFONT fVal = CreateFontW(-MulDiv(9, dpi, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    HGDIOBJ oldF = SelectObject(hdc, fVal);
    auto calcPairH = [&](const std::wstring& val) -> int {
        RECT r = { 0, 0, maxW, 0 };
        int dh = DrawTextW(hdc, val.c_str(), static_cast<int>(val.size()), &r,
                           DT_CALCRECT | DT_LEFT | DT_WORDBREAK | DT_EDITCONTROL | DT_NOPREFIX);
        return S(17) + std::max(S(18), dh) + S(8);
    };
    int tipH = S(14) + calcPairH(m_tipTitle) + calcPairH(m_tipPath) + calcPairH(m_tipCount) + calcPairH(m_tipNote);
    SelectObject(hdc, oldF);
    DeleteObject(fVal);
    ReleaseDC(m_tooltipHwnd, hdc);

    // 定位在悬停单元格下方偏左，避免超出显示器工作区
    D2D1_RECT_F cell = m_itemCellRects[visibleIdx];
    POINT anchor = { static_cast<LONG>(DipToPx(cell.left)), static_cast<LONG>(DipToPx(cell.bottom - m_scrollY + 4.0f)) };
    ClientToScreen(m_hwnd, &anchor);

    HMONITOR hMon = MonitorFromPoint(anchor, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { sizeof(mi) };
    if (GetMonitorInfoW(hMon, &mi)) {
        if (anchor.x + tipW > mi.rcWork.right) anchor.x = mi.rcWork.right - tipW - 6;
        if (anchor.x < mi.rcWork.left) anchor.x = mi.rcWork.left + 6;
        if (anchor.y + tipH > mi.rcWork.bottom) {
            POINT topPt = { static_cast<LONG>(DipToPx(cell.left)), static_cast<LONG>(DipToPx(cell.top - m_scrollY - 4.0f)) };
            ClientToScreen(m_hwnd, &topPt);
            anchor.y = std::max<LONG>(mi.rcWork.top + 6, topPt.y - tipH);
        }
    }

    m_tooltipVisibleIdx = visibleIdx;
    SetWindowPos(m_tooltipHwnd, HWND_TOPMOST, anchor.x, anchor.y, tipW, tipH, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InvalidateRect(m_tooltipHwnd, nullptr, TRUE);
}

void MainWindow::HideItemTooltip() {
    m_tooltipVisibleIdx = -1;
    if (m_tooltipHwnd && IsWindowVisible(m_tooltipHwnd)) {
        ShowWindow(m_tooltipHwnd, SW_HIDE);
    }
}

void MainWindow::ResetWindowGeometry() {
    m_dockEdge = DockEdge::None;
    m_isDockedHidden = false;
    m_config.windowWidthDip = 430;
    m_config.windowHeightDip = 590;

    int wPx = static_cast<int>(std::round(DipToPx(430.0f)));
    int hPx = static_cast<int>(std::round(DipToPx(590.0f)));
    RECT work = {};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int xPx = work.left + ((work.right - work.left) - wPx) / 2;
    int yPx = work.top + ((work.bottom - work.top) - hPx) / 2;
    m_config.windowX = xPx;
    m_config.windowY = yPx;

    SetWindowPos(m_hwnd, m_config.alwaysOnTop ? HWND_TOPMOST : HWND_NOTOPMOST,
                 xPx, yPx, wPx, hPx, SWP_SHOWWINDOW);
    RecalculateLayout();
    ScheduleSaveConfig();
    InvalidateRect(m_hwnd, nullptr, FALSE);
}

void MainWindow::OpenSettingsWindow() {
    SettingsWindow::Callbacks cb;
    cb.onConfigChanged = [this](bool needHotkeyRefresh, bool needLayoutRefresh) {
        SetWindowTextW(m_hwnd, m_config.appTitle.c_str());
        m_tray.UpdateTooltip(m_config.appTitle);
        if (!m_config.autoDockHide && m_isDockedHidden) ExpandFromDockEdge();
        if (!m_config.snapToEdge) m_dockEdge = DockEdge::None;
        ApplyWindowEffects();
        if (needHotkeyRefresh) RegisterAllHotkeys();
        if (needLayoutRefresh) RecalculateLayout();
        ScheduleSaveConfig();
        InvalidateRect(m_hwnd, nullptr, FALSE);
    };
    cb.onResetWindowGeometry = [this]() { ResetWindowGeometry(); };
    cb.onReloadPlugins = [this]() {
        m_plugins.ReloadAllDllPlugins();
        m_plugins.ScanAndLoadAll(m_config.customPluginPaths, m_config.disabledPluginPaths, m_config.pausedPluginPaths);
        RecalculateLayout();
        InvalidateRect(m_hwnd, nullptr, FALSE);
    };
    cb.onImportPlugin = [this](const std::wstring& srcPath) {
        if (!ShellHelper::PathExists(srcPath)) return;
        DWORD attr = GetFileAttributesW(srcPath.c_str());
        bool isDir = (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
        std::wstring ext = isDir ? L"" : ShellHelper::GetExtensionLower(srcPath);
        if (!isDir && (ext == L".dll" || ext == L".py" || ext == L".pyw")) {
            if (m_plugins.ImportPluginFile(srcPath, m_config.disabledPluginPaths, &m_config.pausedPluginPaths)) {
                m_plugins.ScanAndLoadAll(m_config.customPluginPaths, m_config.disabledPluginPaths, m_config.pausedPluginPaths);
                RegisterAllHotkeys();
                RecalculateLayout();
                ScheduleSaveConfig();
                InvalidateRect(m_hwnd, nullptr, FALSE);
            }
        } else {
            // 快捷方式(.lnk)、可执行文件(.exe)、普通文件、文件夹均以引用方式加入插件栏
            AddCustomPlugins({ srcPath });
        }
    };
    cb.onSetPluginDisabled = [this](size_t index, bool disabled) {
        m_plugins.SetPluginDisabled(index, disabled, m_config.pausedPluginPaths);
        RegisterAllHotkeys();
        RecalculateLayout();
        ScheduleSaveConfig();
        InvalidateRect(m_hwnd, nullptr, FALSE);
        m_settingsWindow.RefreshView();
    };
    cb.onUninstallPlugin = [this](size_t index) {
        if (index < m_plugins.Entries().size()) {
            m_config.pluginHotkeys.erase(m_plugins.Entries()[index].id);
        }
        m_plugins.UninstallPlugin(index, m_config.customPluginPaths, m_config.disabledPluginPaths, m_config.pausedPluginPaths);
        RegisterAllHotkeys();
        RecalculateLayout();
        ScheduleSaveConfig();
        InvalidateRect(m_hwnd, nullptr, FALSE);
    };
    cb.onOpenPluginsDir = [this]() {
        ShellHelper::ExecuteFile(ShellHelper::GetPluginsDir(), L"", L"", m_hwnd);
    };
    cb.onOpenDataDir = [this]() {
        ShellHelper::ExecuteFile(ShellHelper::GetDataDir(), L"", L"", m_hwnd);
    };
    cb.onExportConfig = [this]() {
        std::wstring dst;
        if (Dialogs::SaveFileDialog(m_hwnd, L"导出配置",
                                    L"JSON 配置文件 (*.json)\0*.json\0所有文件 (*.*)\0*.*\0",
                                    L"yg_launcher_config.json", dst)) {
            if (ConfigStore::SaveToFileAtomic(dst, m_config, false)) {
                MessageBoxW(m_hwnd, L"配置导出成功！", m_config.appTitle.c_str(), MB_OK | MB_ICONINFORMATION);
            }
        }
    };
    cb.onImportConfig = [this]() {
        std::wstring src;
        if (Dialogs::BrowseForFile(m_hwnd, L"导入配置",
                                   L"JSON 配置文件 (*.json)\0*.json\0所有文件 (*.*)\0*.*\0", src)) {
            AppConfig loaded;
            if (ConfigStore::LoadFromFile(src, loaded)) {
                m_config = std::move(loaded);
                SetWindowTextW(m_hwnd, m_config.appTitle.c_str());
                m_tray.UpdateTooltip(m_config.appTitle);
                ApplyWindowEffects();
                RegisterAllHotkeys();
                m_plugins.ScanAndLoadAll(m_config.customPluginPaths, m_config.disabledPluginPaths, m_config.pausedPluginPaths);
                CheckCurrentGroupMissingStatus();
                RecalculateLayout();
                SaveConfigNow();
                InvalidateRect(m_hwnd, nullptr, FALSE);
                MessageBoxW(m_hwnd, L"配置导入成功并已生效！", m_config.appTitle.c_str(), MB_OK | MB_ICONINFORMATION);
            } else {
                MessageBoxW(m_hwnd, L"配置文件格式无效，导入失败。", m_config.appTitle.c_str(), MB_OK | MB_ICONERROR);
            }
        }
    };
    cb.onResetAllSettings = [this]() {
        // 保留用户的分组、图标项与插件名单状态，仅重置全部偏好设置项
        AppConfig def;
        def.groups = std::move(m_config.groups);
        def.customPluginPaths = std::move(m_config.customPluginPaths);
        def.disabledPluginPaths = std::move(m_config.disabledPluginPaths);
        def.pausedPluginPaths = std::move(m_config.pausedPluginPaths);
        def.nextId = m_config.nextId;
        def.activeGroupIndex = std::clamp(m_config.activeGroupIndex, 0,
                                          std::max(0, static_cast<int>(def.groups.size()) - 1));
        m_config = std::move(def);

        SetWindowTextW(m_hwnd, m_config.appTitle.c_str());
        m_tray.UpdateTooltip(m_config.appTitle);
        ApplyWindowEffects();
        RegisterAllHotkeys();
        ResetWindowGeometry();
        SaveConfigNow();
    };

    m_settingsWindow.OpenOrFocus(m_hwnd, &m_config, &m_plugins, cb);
}

void MainWindow::ShowTrayMenu() {
    m_menuActive = true;
    HMENU hMenu = CreatePopupMenu();
    AppendMenuW(hMenu, MF_STRING, 201, L"设置");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hMenu, MF_STRING, 202, L"退出");

    POINT pt = {};
    GetCursorPos(&pt);
    SetForegroundWindow(m_hwnd);
    UINT cmd = TrackPopupMenu(hMenu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, m_hwnd, nullptr);
    DestroyMenu(hMenu);
    m_menuActive = false;

    if (cmd == 201) OpenSettingsWindow();
    else if (cmd == 202) DestroyWindow(m_hwnd);
}

void MainWindow::ShowGroupContextMenu(int groupIndex, POINT screenPt) {
    if (groupIndex < 0 || groupIndex >= static_cast<int>(m_config.groups.size())) return;
    m_menuActive = true;
    HMENU hMenu = CreatePopupMenu();
    AppendMenuW(hMenu, MF_STRING, 301, L"新建分组...");
    AppendMenuW(hMenu, MF_STRING, 302, L"重命名分组...");
    AppendMenuW(hMenu, MF_STRING | (m_config.groups.size() <= 1 ? MF_GRAYED : 0), 303, L"删除分组");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hMenu, MF_STRING, 304,
                m_config.groupPosition == GroupPosition::Top ? L"切换为左侧分组" : L"切换为上方分组");

    SetForegroundWindow(m_hwnd);
    UINT cmd = TrackPopupMenu(hMenu, TPM_RETURNCMD, screenPt.x, screenPt.y, 0, m_hwnd, nullptr);
    DestroyMenu(hMenu);
    m_menuActive = false;

    if (cmd == 301) {
        std::wstring name;
        m_menuActive = true;
        bool ok = Dialogs::PromptTextInput(m_hwnd, L"新建分组", L"请输入分组名称：", L"新分组", name);
        m_menuActive = false;
        if (ok && !name.empty()) {
            Group g;
            g.id = m_config.nextId++;
            g.name = name;
            m_config.groups.push_back(std::move(g));
            SwitchActiveGroup(static_cast<int>(m_config.groups.size()) - 1);
        }
    } else if (cmd == 302) {
        std::wstring name;
        m_menuActive = true;
        bool ok = Dialogs::PromptTextInput(m_hwnd, L"重命名分组", L"请输入新的分组名称：",
                                           m_config.groups[groupIndex].name, name);
        m_menuActive = false;
        if (ok && !name.empty()) {
            m_config.groups[groupIndex].name = name;
            RecalculateLayout();
            ScheduleSaveConfig();
            InvalidateRect(m_hwnd, nullptr, FALSE);
        }
    } else if (cmd == 303 && m_config.groups.size() > 1) {
        std::wstring grpName = m_config.groups[groupIndex].name;
        m_menuActive = true;
        bool confirmed = Dialogs::ConfirmWarning(
            m_hwnd,
            m_config.appTitle,
            L"确定删除分组「" + grpName + L"」吗？里面的项目也会一起删除。");
        m_menuActive = false;
        if (confirmed) {
            for (const auto& item : m_config.groups[groupIndex].items) m_iconCache.RemoveItem(item.id);
            m_config.groups.erase(m_config.groups.begin() + groupIndex);
            if (m_config.activeGroupIndex >= static_cast<int>(m_config.groups.size())) {
                m_config.activeGroupIndex = static_cast<int>(m_config.groups.size()) - 1;
            }
            RecalculateLayout();
            ScheduleSaveConfig();
            InvalidateRect(m_hwnd, nullptr, FALSE);
        }
    } else if (cmd == 304) {
        m_config.groupPosition = (m_config.groupPosition == GroupPosition::Top)
                                     ? GroupPosition::Left : GroupPosition::Top;
        RecalculateLayout();
        ScheduleSaveConfig();
        InvalidateRect(m_hwnd, nullptr, FALSE);
        m_settingsWindow.RefreshView();
    }
}

void MainWindow::ShowItemContextMenu(VisibleItemRef ref, POINT screenPt) {
    if (ref.groupIndex < 0 || ref.groupIndex >= static_cast<int>(m_config.groups.size())) return;
    if (ref.itemIndex < 0 || ref.itemIndex >= static_cast<int>(m_config.groups[ref.groupIndex].items.size())) return;
    const auto& curItem = m_config.groups[ref.groupIndex].items[ref.itemIndex];
    uint64_t targetItemId = curItem.id;
    bool hasRelPath = ShellHelper::IsAppRelativePath(curItem.rawPath) ||
                      ShellHelper::IsAppRelativePath(curItem.targetPath) ||
                      ShellHelper::IsAppRelativePath(curItem.workingDir);
    bool canToRel = ShellHelper::CanConvertToAppRelativePath(curItem.rawPath, true) ||
                    ShellHelper::CanConvertToAppRelativePath(curItem.targetPath, true) ||
                    ShellHelper::CanConvertToAppRelativePath(curItem.workingDir, true);

    m_menuActive = true;
    HMENU hMenu = CreatePopupMenu();
    AppendMenuW(hMenu, MF_STRING, 401, L"打开");
    AppendMenuW(hMenu, MF_STRING, 402, L"以管理员身份运行");
    AppendMenuW(hMenu, MF_STRING, 403, L"打开文件所在位置");
    AppendMenuW(hMenu, MF_STRING, 409, L"资源管理器菜单...");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hMenu, MF_STRING, 408, L"编辑...");
    AppendMenuW(hMenu, MF_STRING, 407, L"删除此项");
    AppendMenuW(hMenu, MF_STRING, 406, L"刷新图标缓存");

    // 更多子菜单：移动到/复制到（仅在存在其他分组时显示）+ 转为相对路径/转为绝对路径
    HMENU hMore = CreatePopupMenu();
    if (m_config.groups.size() > 1) {
        HMENU hMove = CreatePopupMenu();
        HMENU hCopy = CreatePopupMenu();
        for (size_t gi = 0; gi < m_config.groups.size(); ++gi) {
            if (static_cast<int>(gi) == ref.groupIndex) continue;
            AppendMenuW(hMove, MF_STRING, 500 + static_cast<UINT>(gi), m_config.groups[gi].name.c_str());
            AppendMenuW(hCopy, MF_STRING, 800 + static_cast<UINT>(gi), m_config.groups[gi].name.c_str());
        }
        AppendMenuW(hMore, MF_POPUP, reinterpret_cast<UINT_PTR>(hMove), L"移动到");
        AppendMenuW(hMore, MF_POPUP, reinterpret_cast<UINT_PTR>(hCopy), L"复制到");
        AppendMenuW(hMore, MF_SEPARATOR, 0, nullptr);
    }
    AppendMenuW(hMore, MF_STRING | (canToRel ? 0 : MF_GRAYED), 410, L"转为相对路径");
    AppendMenuW(hMore, MF_STRING | (hasRelPath ? 0 : MF_GRAYED), 411, L"转为绝对路径");
    AppendMenuW(hMenu, MF_POPUP, reinterpret_cast<UINT_PTR>(hMore), L"更多");

    SetForegroundWindow(m_hwnd);
    UINT cmd = TrackPopupMenu(hMenu, TPM_RETURNCMD, screenPt.x, screenPt.y, 0, m_hwnd, nullptr);
    DestroyMenu(hMenu);
    m_menuActive = false;

    if (m_searchOpen) ToggleSearchBox(false);
    if (cmd == 0) return;

    // 菜单模态期间配置/布局可能变化，按 itemId 重新定位最新分组与索引，杜绝悬空引用
    int curGi = -1, curIi = -1;
    for (size_t gi = 0; gi < m_config.groups.size() && curGi < 0; ++gi) {
        const auto& items = m_config.groups[gi].items;
        for (size_t ii = 0; ii < items.size(); ++ii) {
            if (items[ii].id == targetItemId) {
                curGi = static_cast<int>(gi);
                curIi = static_cast<int>(ii);
                break;
            }
        }
    }
    if (curGi < 0 || curIi < 0) return;
    ref.groupIndex = curGi;
    ref.itemIndex = curIi;
    auto& item = m_config.groups[ref.groupIndex].items[ref.itemIndex];

    if (cmd == 401) {
        LaunchItemRef(ref, false);
    } else if (cmd == 402) {
        SetForegroundWindow(m_hwnd);
        AllowSetForegroundWindow(ASFW_ANY);
        LaunchItemRef(ref, true);
    } else if (cmd == 403) {
        ShellHelper::OpenContainingFolder(!item.targetPath.empty() ? item.targetPath : item.rawPath);
    } else if (cmd == 409) {
        std::wstring filePath = (!item.rawPath.empty() && ShellHelper::PathExists(item.rawPath))
                                    ? item.rawPath : item.targetPath;
        m_menuActive = true;
        bool ok = ShellHelper::ShowExplorerContextMenu(m_hwnd, filePath, screenPt);
        m_menuActive = false;
        if (!ok && !ShellHelper::PathExists(filePath)) {
            MessageBoxW(m_hwnd, L"目标文件已不存在，无法打开资源管理器菜单。",
                        m_config.appTitle.c_str(), MB_OK | MB_ICONWARNING);
        }
    } else if (cmd == 408) {
        std::wstring oldTarget = item.targetPath;
        m_menuActive = true;
        bool ok = Dialogs::EditLaunchItem(m_hwnd, item);
        m_menuActive = false;
        if (ok) {
            if (_wcsicmp(oldTarget.c_str(), item.targetPath.c_str()) != 0) {
                if (ShellHelper::IsUrlPath(item.targetPath)) {
                    FetchFaviconAsync(item.id, item.targetPath);
                } else if (!item.isMissing) {
                    std::wstring src = ShellHelper::PathExists(item.rawPath) ? item.rawPath
                                     : ShellHelper::ResolveCommandExecutable(item.targetPath);
                    if (src.empty()) {
                        wchar_t sysDir[MAX_PATH] = {};
                        GetSystemDirectoryW(sysDir, MAX_PATH);
                        src = std::wstring(sysDir) + L"\\cmd.exe";
                    }
                    m_iconCache.ExtractAndSaveIcon(item.id, src, true);
                }
            }
            RegisterAllHotkeys();
            RecalculateLayout();
            ScheduleSaveConfig();
            InvalidateRect(m_hwnd, nullptr, FALSE);
        }
    } else if (cmd == 406) {
        if (ShellHelper::IsUrlPath(item.targetPath) || ShellHelper::IsUrlPath(item.rawPath)) {
            FetchFaviconAsync(item.id, !item.targetPath.empty() ? item.targetPath : item.rawPath);
        } else {
            ShellHelper::CheckItemExists(item);
            if (!item.isMissing) {
                std::wstring src = ShellHelper::PathExists(item.rawPath) ? item.rawPath
                                 : ShellHelper::ResolveCommandExecutable(item.targetPath);
                if (!src.empty()) {
                    m_iconCache.ExtractAndSaveIcon(item.id, src, true);
                }
            }
        }
        InvalidateRect(m_hwnd, nullptr, FALSE);
    } else if (cmd == 410) {
        item.rawPath = ShellHelper::TryConvertToAppRelativePath(item.rawPath, true);
        item.targetPath = ShellHelper::TryConvertToAppRelativePath(item.targetPath, true);
        item.workingDir = ShellHelper::TryConvertToAppRelativePath(item.workingDir, true);
        ShellHelper::CheckItemExists(item);
        ScheduleSaveConfig();
        InvalidateRect(m_hwnd, nullptr, FALSE);
    } else if (cmd == 411) {
        item.rawPath = ShellHelper::ExpandAppRelativePath(item.rawPath);
        item.targetPath = ShellHelper::ExpandAppRelativePath(item.targetPath);
        item.workingDir = ShellHelper::ExpandAppRelativePath(item.workingDir);
        ShellHelper::CheckItemExists(item);
        ScheduleSaveConfig();
        InvalidateRect(m_hwnd, nullptr, FALSE);
    } else if (cmd == 407) {
        uint64_t id = item.id;
        m_config.groups[ref.groupIndex].items.erase(m_config.groups[ref.groupIndex].items.begin() + ref.itemIndex);
        m_iconCache.RemoveItem(id);
        RegisterAllHotkeys();
        RecalculateLayout();
        ScheduleSaveConfig();
        InvalidateRect(m_hwnd, nullptr, FALSE);
    } else if (cmd >= 500 && cmd < 500 + m_config.groups.size()) {
        int dstGroup = static_cast<int>(cmd - 500);
        LaunchItem moved = std::move(item);
        m_config.groups[ref.groupIndex].items.erase(m_config.groups[ref.groupIndex].items.begin() + ref.itemIndex);
        m_config.groups[dstGroup].items.push_back(std::move(moved));
        RecalculateLayout();
        ScheduleSaveConfig();
        InvalidateRect(m_hwnd, nullptr, FALSE);
    } else if (cmd >= 800 && cmd < 800 + m_config.groups.size()) {
        int dstGroup = static_cast<int>(cmd - 800);
        LaunchItem copied = item;
        uint64_t oldId = item.id;
        copied.id = m_config.nextId++;
        copied.hotkey = {}; // 副本不复制专属快捷键，防止冲突
        copied.launchCount = 0;
        std::wstring oldPng = IconCache::GetIconPngPath(oldId);
        std::wstring newPng = IconCache::GetIconPngPath(copied.id);
        if (ShellHelper::PathExists(oldPng)) {
            CopyFileW(oldPng.c_str(), newPng.c_str(), FALSE);
        }
        m_config.groups[dstGroup].items.push_back(std::move(copied));
        ScheduleSaveConfig();
    }
}

void MainWindow::ShowGroupEmptyContextMenu(POINT screenPt) {
    m_menuActive = true;
    HMENU hMenu = CreatePopupMenu();
    AppendMenuW(hMenu, MF_STRING, 351, L"新建分组...");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hMenu, MF_STRING, 352,
                m_config.groupPosition == GroupPosition::Top ? L"切换为左侧分组" : L"切换为上方分组");

    SetForegroundWindow(m_hwnd);
    UINT cmd = TrackPopupMenu(hMenu, TPM_RETURNCMD, screenPt.x, screenPt.y, 0, m_hwnd, nullptr);
    DestroyMenu(hMenu);
    m_menuActive = false;

    if (cmd == 351) {
        std::wstring name;
        m_menuActive = true;
        bool ok = Dialogs::PromptTextInput(m_hwnd, L"新建分组", L"请输入分组名称：", L"新分组", name);
        m_menuActive = false;
        if (ok && !name.empty()) {
            Group g; g.id = m_config.nextId++; g.name = name;
            m_config.groups.push_back(std::move(g));
            SwitchActiveGroup(static_cast<int>(m_config.groups.size()) - 1);
        }
    } else if (cmd == 352) {
        m_config.groupPosition = (m_config.groupPosition == GroupPosition::Top)
                                     ? GroupPosition::Left : GroupPosition::Top;
        RecalculateLayout();
        ScheduleSaveConfig();
        InvalidateRect(m_hwnd, nullptr, FALSE);
        m_settingsWindow.RefreshView();
    }
}

void MainWindow::ShowGridEmptyContextMenu(POINT screenPt) {
    m_menuActive = true;
    HMENU hMenu = CreatePopupMenu();
    AppendMenuW(hMenu, MF_STRING, 601, L"添加程序或文件");
    AppendMenuW(hMenu, MF_STRING, 603, L"添加网址");
    AppendMenuW(hMenu, MF_STRING, 607, L"添加命令行");
    AppendMenuW(hMenu, MF_STRING, 604, L"添加系统功能");
    AppendMenuW(hMenu, MF_STRING, 606, L"从开始菜单添加");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hMenu, MF_STRING, 605, L"刷新失效状态");
    AppendMenuW(hMenu, MF_STRING, 608, L"全部转为相对路径");
    AppendMenuW(hMenu, MF_STRING, 609, L"全部转为绝对路径");

    SetForegroundWindow(m_hwnd);
    UINT cmd = TrackPopupMenu(hMenu, TPM_RETURNCMD, screenPt.x, screenPt.y, 0, m_hwnd, nullptr);
    DestroyMenu(hMenu);
    m_menuActive = false;

    if (cmd == 601) {
        std::wstring path;
        m_menuActive = true;
        bool ok = Dialogs::BrowseForFileOrFolder(m_hwnd, L"添加程序或文件（支持选择文件夹）", path);
        m_menuActive = false;
        if (ok && !path.empty()) AddFilesToCurrentGroup({ path });
    } else if (cmd == 603) {
        if (!m_config.groups.empty()) {
            LaunchItem item;
            item.id = m_config.nextId++;
            item.name = L"新网址";
            m_menuActive = true;
            bool ok = Dialogs::EditLaunchItem(m_hwnd, item, true, L"添加网址");
            m_menuActive = false;
            if (ok && !item.targetPath.empty()) {
                uint64_t newId = item.id;
                std::wstring url = item.targetPath;
                m_config.groups[m_config.activeGroupIndex].items.push_back(std::move(item));
                RegisterAllHotkeys();
                RecalculateLayout();
                ScheduleSaveConfig();
                InvalidateRect(m_hwnd, nullptr, FALSE);
                FetchFaviconAsync(newId, url);
            }
        }
    } else if (cmd == 607) {
        if (!m_config.groups.empty()) {
            LaunchItem item;
            item.id = m_config.nextId++;
            item.name = L"新命令";
            m_menuActive = true;
            bool ok = Dialogs::EditLaunchItem(m_hwnd, item, false, L"添加命令行", true);
            m_menuActive = false;
            if (ok && !item.targetPath.empty()) {
                std::wstring iconSrc = ShellHelper::ResolveCommandExecutable(item.targetPath);
                if (iconSrc.empty()) {
                    wchar_t sysDir[MAX_PATH] = {};
                    GetSystemDirectoryW(sysDir, MAX_PATH);
                    iconSrc = std::wstring(sysDir) + L"\\cmd.exe";
                }
                m_iconCache.ExtractAndSaveIcon(item.id, iconSrc, true);
                m_config.groups[m_config.activeGroupIndex].items.push_back(std::move(item));
                RegisterAllHotkeys();
                RecalculateLayout();
                ScheduleSaveConfig();
                InvalidateRect(m_hwnd, nullptr, FALSE);
            }
        }
    } else if (cmd == 604) {
        // 弹出「添加系统功能」批量勾选弹窗（对齐参考图 1）
        wchar_t sysDirBuf[MAX_PATH] = {};
        wchar_t winDirBuf[MAX_PATH] = {};
        GetSystemDirectoryW(sysDirBuf, MAX_PATH);
        GetWindowsDirectoryW(winDirBuf, MAX_PATH);
        std::wstring sysDir(sysDirBuf);
        std::wstring winDir(winDirBuf);

        auto getKnownDir = [](const KNOWNFOLDERID& fid) -> std::wstring {
            PWSTR p = nullptr;
            if (SUCCEEDED(SHGetKnownFolderPath(fid, 0, nullptr, &p)) && p) {
                std::wstring s(p);
                CoTaskMemFree(p);
                return s;
            }
            return L"";
        };

        struct SysItemDef {
            std::wstring name;
            std::wstring desc;
            std::wstring target;
            std::wstring args;
            std::wstring iconPath;
        };
        std::wstring explorer = winDir + L"\\explorer.exe";
        std::wstring dlDir = getKnownDir(FOLDERID_Downloads);
        std::wstring docDir = getKnownDir(FOLDERID_Documents);
        std::wstring deskDir = getKnownDir(FOLDERID_Desktop);
        std::wstring psExe = sysDir + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
        std::wstring snipExe = sysDir + L"\\SnippingTool.exe";
        std::wstring shell32 = sysDir + L"\\shell32.dll";
        std::wstring imageres = sysDir + L"\\imageres.dll";
        std::wstring sndVol = sysDir + L"\\SndVol.exe";

        std::vector<SysItemDef> defs = {
            { L"此电脑",         L"打开此电脑",                explorer, L"shell:MyComputerFolder", imageres + L",-109" },
            { L"文件资源管理器", L"打开资源管理器",            explorer, L"",                       explorer },
            { L"下载",           L"打开下载文件夹",            dlDir,    L"",                       dlDir },
            { L"文档",           L"打开文档文件夹",            docDir,   L"",                       docDir },
            { L"桌面",           L"打开桌面文件夹",            deskDir,  L"",                       deskDir },
            { L"回收站",         L"打开回收站",                explorer, L"shell:RecycleBinFolder", imageres + L",-55" },
            { L"任务管理器",     L"打开任务管理器",            sysDir + L"\\taskmgr.exe", L"",      sysDir + L"\\taskmgr.exe" },
            { L"设置",           L"打开 Windows 设置",         L"ms-settings:",           L"",      imageres + L",-114" },
            { L"控制面板",       L"打开控制面板",              sysDir + L"\\control.exe", L"",      sysDir + L"\\control.exe" },
            { L"终端",           L"打开 Windows 终端或 PowerShell", psExe, L"",                     psExe },
            { L"截图",           L"打开屏幕截图",              ShellHelper::PathExists(snipExe) ? snipExe : L"ms-screenclip:", L"", snipExe },
            { L"锁屏",           L"锁定这台电脑",              sysDir + L"\\rundll32.exe", L"user32.dll,LockWorkStation", imageres + L",-59" },
            { L"睡眠",           L"让电脑进入睡眠",            L"yg-action:sleep",        L"",      imageres + L",-101" },
            { L"关机",           L"关闭电脑",                  L"yg-action:shutdown",     L"",      shell32 + L",27" },
            { L"重启",           L"重新启动电脑",              L"yg-action:restart",      L"",      shell32 + L",238" },
            { L"注销",           L"注销当前用户",              L"yg-action:logoff",       L"",      imageres + L",-88" },
            { L"清空回收站",     L"清空回收站",                L"yg-action:empty_recycle_bin", L"", imageres + L",-54" },
            { L"静音切换",       L"切换静音",                  L"yg-action:volume_mute",  L"",      sndVol + L",0" },
            { L"音量加",         L"提高系统音量",              L"yg-action:volume_up",    L"",      sndVol + L",0" },
            { L"音量减",         L"降低系统音量",              L"yg-action:volume_down",  L"",      sndVol + L",0" },
            { L"命令提示符",     L"打开命令提示符",            sysDir + L"\\cmd.exe",     L"",      sysDir + L"\\cmd.exe" },
            { L"记事本",         L"打开记事本",                sysDir + L"\\notepad.exe", L"",      sysDir + L"\\notepad.exe" },
            { L"计算器",         L"打开计算器",                sysDir + L"\\calc.exe",    L"",      sysDir + L"\\calc.exe" },
            { L"注册表编辑器",   L"打开注册表编辑器",          winDir + L"\\regedit.exe", L"",      winDir + L"\\regedit.exe" },
            { L"服务管理",       L"打开系统服务管理",          sysDir + L"\\services.msc", L"",     sysDir + L"\\services.msc" },
            { L"设备管理器",     L"打开设备管理器",            sysDir + L"\\devmgmt.msc", L"",      sysDir + L"\\devmgmt.msc" },
            { L"画图",           L"打开画图工具",              sysDir + L"\\mspaint.exe", L"",      sysDir + L"\\mspaint.exe" }
        };

        std::vector<Dialogs::ChecklistCandidate> cands;
        cands.reserve(defs.size());
        for (const auto& d : defs) {
            cands.push_back({ d.name + L"   " + d.desc, d.iconPath });
        }

        std::vector<size_t> picked;
        m_menuActive = true;
        bool ok = Dialogs::PickChecklistItems(m_hwnd, L"添加系统功能", L"勾选后添加到当前这一页", false, cands, picked);
        m_menuActive = false;
        if (ok && !picked.empty() && !m_config.groups.empty()) {
            auto& grp = m_config.groups[m_config.activeGroupIndex];
            for (size_t idx : picked) {
                if (idx >= defs.size() || defs[idx].target.empty()) continue;
                const auto& d = defs[idx];
                LaunchItem item = ShellHelper::BuildItemFromPath(d.target, m_config.nextId++);
                item.name = d.name;
                item.arguments = d.args;
                item.note = d.desc;
                ShellHelper::CheckItemExists(item);
                if (!d.iconPath.empty()) {
                    m_iconCache.ExtractAndSaveIcon(item.id, d.iconPath, true);
                }
                grp.items.push_back(std::move(item));
            }
            RecalculateLayout();
            ScheduleSaveConfig();
            InvalidateRect(m_hwnd, nullptr, FALSE);
        }
    } else if (cmd == 606) {
        // 弹出「从开始菜单添加」带搜索框的批量勾选弹窗（对齐参考图 2）
        auto startShortcuts = ShellHelper::CollectStartMenuShortcuts();
        std::vector<Dialogs::ChecklistCandidate> cands;
        cands.reserve(startShortcuts.size());
        for (const auto& s : startShortcuts) {
            cands.push_back({ s.displayPath, s.lnkPath });
        }

        std::vector<size_t> picked;
        m_menuActive = true;
        bool ok = Dialogs::PickChecklistItems(m_hwnd, L"从开始菜单添加", L"", true, cands, picked);
        m_menuActive = false;
        if (ok && !picked.empty()) {
            std::vector<std::wstring> paths;
            paths.reserve(picked.size());
            for (size_t idx : picked) {
                if (idx < startShortcuts.size()) paths.push_back(startShortcuts[idx].lnkPath);
            }
            AddFilesToCurrentGroup(paths);
        }
    } else if (cmd == 605) {
        CheckCurrentGroupMissingStatus();
        InvalidateRect(m_hwnd, nullptr, FALSE);
    } else if (cmd == 608 || cmd == 609) {
        if (m_config.activeGroupIndex >= 0 && m_config.activeGroupIndex < static_cast<int>(m_config.groups.size())) {
            bool toRel = (cmd == 608);
            bool anyChanged = false;
            for (auto& item : m_config.groups[m_config.activeGroupIndex].items) {
                std::wstring newRaw = toRel ? ShellHelper::TryConvertToAppRelativePath(item.rawPath, true)
                                            : ShellHelper::ExpandAppRelativePath(item.rawPath);
                std::wstring newTgt = toRel ? ShellHelper::TryConvertToAppRelativePath(item.targetPath, true)
                                            : ShellHelper::ExpandAppRelativePath(item.targetPath);
                std::wstring newDir = toRel ? ShellHelper::TryConvertToAppRelativePath(item.workingDir, true)
                                            : ShellHelper::ExpandAppRelativePath(item.workingDir);
                if (newRaw != item.rawPath || newTgt != item.targetPath || newDir != item.workingDir) {
                    item.rawPath = std::move(newRaw);
                    item.targetPath = std::move(newTgt);
                    item.workingDir = std::move(newDir);
                    ShellHelper::CheckItemExists(item);
                    anyChanged = true;
                }
            }
            if (anyChanged) {
                ScheduleSaveConfig();
                InvalidateRect(m_hwnd, nullptr, FALSE);
            }
        }
    }
}

void MainWindow::ClosePluginOverflowPopup() {
    if (m_overflowPopupHwnd && IsWindow(m_overflowPopupHwnd)) {
        DestroyWindow(m_overflowPopupHwnd);
    }
    m_overflowPopupHwnd = nullptr;
    m_overflowHoverIdx = -1;
    m_overflowMenuOpen = false;
}

LRESULT CALLBACK MainWindow::OverflowPopupWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* self = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps = {};
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc = {};
        GetClientRect(hwnd, &rc);
        if (self) {
            int dpi = static_cast<int>(self->m_dpi);
            auto S = [&](int v) { return MulDiv(v, dpi, 96); };
            ThemePalette pal = Theme::Resolve(self->m_config.themeMode);
            auto toRef = [](uint32_t c) { return RGB((c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF); };

            HDC memDC = CreateCompatibleDC(hdc);
            HBITMAP bmp = CreateCompatibleBitmap(hdc, rc.right, rc.bottom);
            HGDIOBJ oldBmp = SelectObject(memDC, bmp);

            HBRUSH bgBr = CreateSolidBrush(toRef(pal.cardBg));
            FillRect(memDC, &rc, bgBr);
            DeleteObject(bgBr);

            HPEN borderPen = CreatePen(PS_SOLID, 1, toRef(pal.border));
            HGDIOBJ oldPen = SelectObject(memDC, borderPen);
            HGDIOBJ oldBr = SelectObject(memDC, GetStockObject(NULL_BRUSH));
            Rectangle(memDC, 0, 0, rc.right, rc.bottom);
            SelectObject(memDC, oldBr);
            SelectObject(memDC, oldPen);
            DeleteObject(borderPen);

            HFONT font = CreateFontW(-MulDiv(9, dpi, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                     DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                     CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
            HGDIOBJ oldFont = SelectObject(memDC, font);
            SetBkMode(memDC, TRANSPARENT);

            const auto& entries = self->m_plugins.Entries();
            int pad = S(6);
            int rowH = S(32);
            int iconSz = S(16);

            for (size_t i = 0; i < self->m_overflowPluginIndices.size(); ++i) {
                size_t idx = self->m_overflowPluginIndices[i];
                if (idx >= entries.size()) continue;
                const auto& e = entries[idx];
                RECT rowRc = { pad, pad + static_cast<int>(i) * rowH, rc.right - pad, pad + static_cast<int>(i + 1) * rowH };

                if (static_cast<int>(i) == self->m_overflowHoverIdx) {
                    HBRUSH hovBr = CreateSolidBrush(toRef(pal.selectedBg));
                    HPEN hovPen = CreatePen(PS_SOLID, 1, toRef(pal.selectedBg));
                    HGDIOBJ op = SelectObject(memDC, hovPen);
                    HGDIOBJ ob = SelectObject(memDC, hovBr);
                    RoundRect(memDC, rowRc.left, rowRc.top + S(1), rowRc.right, rowRc.bottom - S(1), S(6), S(6));
                    SelectObject(memDC, ob);
                    SelectObject(memDC, op);
                    DeleteObject(hovPen);
                    DeleteObject(hovBr);
                }

                // 提取原生系统小图标
                std::wstring iconSrc = e.filePath;
                auto itMeta = self->m_config.pluginCustomMeta.find(e.id);
                if (itMeta != self->m_config.pluginCustomMeta.end() && !itMeta->second.customIconPath.empty()) {
                    iconSrc = itMeta->second.customIconPath;
                }
                SHFILEINFOW sfi = {};
                if (SHGetFileInfoW(iconSrc.c_str(), 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_SMALLICON) && sfi.hIcon) {
                    int iy = rowRc.top + (rowH - iconSz) / 2;
                    DrawIconEx(memDC, rowRc.left + S(8), iy, sfi.hIcon, iconSz, iconSz, 0, nullptr, DI_NORMAL);
                    DestroyIcon(sfi.hIcon);
                }

                std::wstring label = self->GetPluginDisplayName(e);
                SetTextColor(memDC, toRef(e.faulted ? 0xEF4444 : pal.textPrimary));
                RECT txtRc = { rowRc.left + S(30), rowRc.top, rowRc.right - S(8), rowRc.bottom };
                DrawTextW(memDC, label.c_str(), static_cast<int>(label.size()), &txtRc,
                          DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            }

            SelectObject(memDC, oldFont);
            DeleteObject(font);
            BitBlt(hdc, 0, 0, rc.right, rc.bottom, memDC, 0, 0, SRCCOPY);
            SelectObject(memDC, oldBmp);
            DeleteObject(bmp);
            DeleteDC(memDC);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_MOUSEMOVE: {
        if (self) {
            TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, hwnd, 0 };
            TrackMouseEvent(&tme);
            int dpi = static_cast<int>(self->m_dpi);
            int pad = MulDiv(6, dpi, 96);
            int rowH = MulDiv(32, dpi, 96);
            int y = GET_Y_LPARAM(lParam);
            int hit = (y >= pad) ? (y - pad) / rowH : -1;
            if (hit < 0 || hit >= static_cast<int>(self->m_overflowPluginIndices.size())) hit = -1;
            if (hit != self->m_overflowHoverIdx) {
                self->m_overflowHoverIdx = hit;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        if (self && !self->m_overflowMenuOpen) {
            self->m_overflowHoverIdx = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_LBUTTONUP: {
        if (self) {
            int dpi = static_cast<int>(self->m_dpi);
            int pad = MulDiv(6, dpi, 96);
            int rowH = MulDiv(32, dpi, 96);
            int y = GET_Y_LPARAM(lParam);
            int hit = (y >= pad) ? (y - pad) / rowH : -1;
            if (hit >= 0 && hit < static_cast<int>(self->m_overflowPluginIndices.size())) {
                size_t idx = self->m_overflowPluginIndices[hit];
                POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
                ClientToScreen(hwnd, &pt);
                self->ClosePluginOverflowPopup();
                RECT anchor = { pt.x, pt.y, pt.x + 28, pt.y + 26 };
                self->m_plugins.TriggerPlugin(idx, self->m_hwnd, anchor);
            }
        }
        return 0;
    }
    case WM_RBUTTONUP: {
        if (self) {
            int dpi = static_cast<int>(self->m_dpi);
            int pad = MulDiv(6, dpi, 96);
            int rowH = MulDiv(32, dpi, 96);
            int y = GET_Y_LPARAM(lParam);
            int hit = (y >= pad) ? (y - pad) / rowH : -1;
            if (hit >= 0 && hit < static_cast<int>(self->m_overflowPluginIndices.size())) {
                size_t idx = self->m_overflowPluginIndices[hit];
                self->m_overflowHoverIdx = hit;
                InvalidateRect(hwnd, nullptr, FALSE);
                UpdateWindow(hwnd);

                POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
                ClientToScreen(hwnd, &pt);

                // 弹出右键菜单期间保持溢出浮窗本身不消失（将浮窗自身作为菜单宿主，不切走焦点也不被主窗口遮挡）
                self->m_overflowMenuOpen = true;
                self->ShowPluginContextMenu(static_cast<int>(idx), pt, hwnd);
                self->m_overflowMenuOpen = false;

                if (self->m_overflowPluginIndices.empty()) {
                    self->ClosePluginOverflowPopup();
                } else if (self->m_overflowPopupHwnd && IsWindow(self->m_overflowPopupHwnd)) {
                    // 若刚执行了卸载/设置变更，动态刷新高度并保留显示
                    int popW = MulDiv(196, dpi, 96);
                    int popH = pad * 2 + static_cast<int>(self->m_overflowPluginIndices.size()) * rowH;
                    RECT cur = {};
                    GetWindowRect(self->m_overflowPopupHwnd, &cur);
                    SetWindowPos(self->m_overflowPopupHwnd, HWND_TOPMOST,
                                 cur.left, cur.bottom - popH, popW, popH, SWP_SHOWWINDOW);
                    SetForegroundWindow(self->m_overflowPopupHwnd);
                    InvalidateRect(self->m_overflowPopupHwnd, nullptr, FALSE);
                }
            }
        }
        return 0;
    }
    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE && self) {
            self->ClosePluginOverflowPopup();
            return 0;
        }
        break;
    case WM_ACTIVATE:
        if (LOWORD(wParam) == WA_INACTIVE && self && !self->m_overflowMenuOpen) {
            self->ClosePluginOverflowPopup();
        }
        return 0;
    case WM_DPICHANGED: {
        const auto* suggested = reinterpret_cast<const RECT*>(lParam);
        if (suggested) {
            SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                         suggested->right - suggested->left, suggested->bottom - suggested->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_DESTROY:
        if (self && self->m_overflowPopupHwnd == hwnd) {
            self->m_overflowPopupHwnd = nullptr;
            self->m_overflowHoverIdx = -1;
            self->m_overflowMenuOpen = false;
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void MainWindow::ShowPluginOverflowMenu() {
    if (m_overflowPopupHwnd && IsWindow(m_overflowPopupHwnd)) {
        ClosePluginOverflowPopup();
        return;
    }
    if (m_overflowPluginIndices.empty()) return;

    static const wchar_t* kOvClass = L"YGLauncherPluginOverflowWnd";
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    if (!GetClassInfoExW(m_hInstance, kOvClass, &wc)) {
        wc.style = CS_DROPSHADOW;
        wc.lpfnWndProc = &MainWindow::OverflowPopupWndProc;
        wc.hInstance = m_hInstance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kOvClass;
        RegisterClassExW(&wc);
    }

    int dpi = static_cast<int>(m_dpi);
    int pad = MulDiv(6, dpi, 96);
    int rowH = MulDiv(32, dpi, 96);
    int popW = MulDiv(196, dpi, 96);
    int popH = pad * 2 + static_cast<int>(m_overflowPluginIndices.size()) * rowH;

    POINT anchor = { static_cast<LONG>(DipToPx(m_rcPluginOverflow.right)),
                     static_cast<LONG>(DipToPx(m_rcPluginOverflow.top)) };
    ClientToScreen(m_hwnd, &anchor);
    int px = anchor.x - popW;
    int py = anchor.y - popH - MulDiv(4, dpi, 96);

    HMONITOR hMon = MonitorFromPoint(anchor, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { sizeof(mi) };
    if (GetMonitorInfoW(hMon, &mi)) {
        if (px < mi.rcWork.left + 4) px = mi.rcWork.left + 4;
        if (px + popW > mi.rcWork.right - 4) px = mi.rcWork.right - popW - 4;
        if (py < mi.rcWork.top + 4) py = anchor.y + MulDiv(28, dpi, 96);
    }

    m_overflowHoverIdx = -1;
    m_overflowMenuOpen = false;
    // owner 设为 m_hwnd，保证溢出浮窗永远位于主窗口之上，不会被主窗口遮挡
    m_overflowPopupHwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED,
        kOvClass, L"", WS_POPUP | WS_VISIBLE,
        px, py, popW, popH, m_hwnd, nullptr, m_hInstance, nullptr);
    if (m_overflowPopupHwnd) {
        SetWindowLongPtrW(m_overflowPopupHwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        DWORD corner = DWMWCP_ROUND;
        DwmSetWindowAttribute(m_overflowPopupHwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
        BYTE alpha = static_cast<BYTE>(std::clamp(m_config.windowOpacity, 40, 100) * 255 / 100);
        SetLayeredWindowAttributes(m_overflowPopupHwnd, 0, alpha, LWA_ALPHA);
        SetForegroundWindow(m_overflowPopupHwnd);
        InvalidateRect(m_overflowPopupHwnd, nullptr, FALSE);
    }
}

void MainWindow::ShowPluginContextMenu(int pluginIndex, POINT screenPt, HWND menuOwner) {
    const auto& entries = m_plugins.Entries();
    if (pluginIndex < 0 || pluginIndex >= static_cast<int>(entries.size())) return;
    // 拷贝关键字段，避免 TrackPopupMenu 模态期间目录热监听重建 m_entries 导致引用失效 (UAF)
    PluginEntry entryCopy = entries[pluginIndex];

    HWND hostMenuWnd = (menuOwner && IsWindow(menuOwner)) ? menuOwner : m_hwnd;
    m_menuActive = true;
    HMENU hMenu = CreatePopupMenu();
    AppendMenuW(hMenu, MF_STRING, 701, L"运行 / 打开");
    AppendMenuW(hMenu, MF_STRING, 706, L"插件设置...");
    if (entryCopy.type == PluginType::Dll) {
        AppendMenuW(hMenu, MF_STRING, 702, L"热重载此 DLL");
        AppendMenuW(hMenu, MF_STRING | (entryCopy.loaded ? 0 : MF_GRAYED), 703, L"停止此 DLL");
    }
    AppendMenuW(hMenu, MF_STRING, 704, L"打开插件所在位置");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hMenu, MF_STRING, 707, L"禁用此插件");
    AppendMenuW(hMenu, MF_STRING, 705, L"卸载");

    SetForegroundWindow(hostMenuWnd);
    UINT cmd = TrackPopupMenu(hMenu, TPM_RETURNCMD, screenPt.x, screenPt.y, 0, hostMenuWnd, nullptr);
    DestroyMenu(hMenu);
    m_menuActive = false;
    if (cmd == 0) return;

    // 菜单返回后按 filePath 重新定位最新索引
    int curIdx = -1;
    const auto& latest = m_plugins.Entries();
    for (size_t i = 0; i < latest.size(); ++i) {
        if (_wcsicmp(latest[i].filePath.c_str(), entryCopy.filePath.c_str()) == 0) {
            curIdx = static_cast<int>(i);
            break;
        }
    }
    if (curIdx < 0) return;

    if (cmd == 701) {
        RECT screenRc = { screenPt.x, screenPt.y, screenPt.x + 28, screenPt.y + 26 };
        m_plugins.TriggerPlugin(static_cast<size_t>(curIdx), m_hwnd, screenRc);
    } else if (cmd == 706) {
        PluginCustomMeta meta = m_config.pluginCustomMeta[entryCopy.id];
        m_menuActive = true;
        bool ok = Dialogs::EditPluginAppearance(m_hwnd, entryCopy.name, meta);
        m_menuActive = false;
        if (ok) {
            m_config.pluginCustomMeta[entryCopy.id] = std::move(meta);
            RecalculateLayout();
            ScheduleSaveConfig();
            InvalidateRect(m_hwnd, nullptr, FALSE);
            m_settingsWindow.RefreshView();
        }
    } else if (cmd == 702) {
        m_plugins.ReloadPlugin(static_cast<size_t>(curIdx));
        RecalculateLayout();
        InvalidateRect(m_hwnd, nullptr, FALSE);
        m_settingsWindow.RefreshView();
    } else if (cmd == 703) {
        m_plugins.UnloadPlugin(static_cast<size_t>(curIdx));
        InvalidateRect(m_hwnd, nullptr, FALSE);
    } else if (cmd == 704) {
        ShellHelper::OpenContainingFolder(entryCopy.filePath);
    } else if (cmd == 707) {
        m_plugins.SetPluginDisabled(static_cast<size_t>(curIdx), true, m_config.pausedPluginPaths);
        RegisterAllHotkeys();
        RecalculateLayout();
        ScheduleSaveConfig();
        InvalidateRect(m_hwnd, nullptr, FALSE);
        m_settingsWindow.RefreshView();
    } else if (cmd == 705) {
        m_config.pluginHotkeys.erase(entryCopy.id);
        m_plugins.UninstallPlugin(static_cast<size_t>(curIdx), m_config.customPluginPaths, m_config.disabledPluginPaths, m_config.pausedPluginPaths);
        RegisterAllHotkeys();
        RecalculateLayout();
        ScheduleSaveConfig();
        InvalidateRect(m_hwnd, nullptr, FALSE);
        m_settingsWindow.RefreshView();
    }
}

void MainWindow::LaunchItemRef(const VisibleItemRef& ref, bool runAsAdmin) {
    auto& item = m_config.groups[ref.groupIndex].items[ref.itemIndex];
    if (!ShellHelper::CheckItemExists(item)) {
        InvalidateRect(m_hwnd, nullptr, FALSE);
        m_menuActive = true;
        int res = MessageBoxW(m_hwnd,
                              (L"目标文件已不存在：\n" + item.targetPath + L"\n\n是否重新定位该程序？").c_str(),
                              m_config.appTitle.c_str(),
                              MB_YESNO | MB_ICONWARNING);
        m_menuActive = false;
        if (res == IDYES) {
            std::wstring newPath;
            m_menuActive = true;
            bool ok = Dialogs::BrowseForFile(m_hwnd, L"重新定位目标程序",
                                             L"程序与快捷方式 (*.exe;*.lnk;*.bat)\0*.exe;*.lnk;*.bat\0所有文件 (*.*)\0*.*\0",
                                             newPath);
            m_menuActive = false;
            if (ok && !newPath.empty()) {
                uint64_t keepId = item.id;
                std::wstring keepName = item.name;
                uint32_t keepCnt = item.launchCount;
                item = ShellHelper::BuildItemFromPath(newPath, keepId);
                item.name = keepName;
                item.launchCount = keepCnt;
                m_iconCache.ExtractAndSaveIcon(keepId, newPath, true);
                ScheduleSaveConfig();
                InvalidateRect(m_hwnd, nullptr, FALSE);
            }
        }
        return;
    }

    if (ShellHelper::Launch(item, m_hwnd, runAsAdmin)) {
        item.launchCount++;
        if (m_config.sortMode == SortMode::ByLaunchCount) RecalculateLayout();
        ScheduleSaveConfig();
        if (m_config.hideAfterLaunch) {
            if (m_config.autoDockHide && m_dockEdge != DockEdge::None) CollapseToDockEdge();
            else HideToTray();
        }
    } else {
        DWORD err = GetLastError();
        if (err != ERROR_CANCELLED && !ShellHelper::IsSystemActionPath(item.targetPath)) {
            m_menuActive = true;
            MessageBoxW(m_hwnd,
                        (L"无法启动项目「" + item.name + L"」。\n请检查目标路径或运行权限。").c_str(),
                        m_config.appTitle.c_str(),
                        MB_OK | MB_ICONWARNING);
            m_menuActive = false;
        }
    }
}

void MainWindow::CheckCurrentGroupMissingStatus() {
    if (m_config.activeGroupIndex < 0 || m_config.activeGroupIndex >= static_cast<int>(m_config.groups.size())) return;
    for (auto& item : m_config.groups[m_config.activeGroupIndex].items) {
        ShellHelper::CheckItemExists(item);
    }
}

void MainWindow::AddFilesToCurrentGroup(const std::vector<std::wstring>& paths) {
    if (m_config.groups.empty()) return;
    auto& group = m_config.groups[m_config.activeGroupIndex];
    for (const auto& p : paths) {
        LaunchItem item = ShellHelper::BuildItemFromPath(p, m_config.nextId++);
        m_iconCache.ExtractAndSaveIcon(item.id, p, true);
        group.items.push_back(std::move(item));
    }
    RecalculateLayout();
    ScheduleSaveConfig();
    InvalidateRect(m_hwnd, nullptr, FALSE);
}

void MainWindow::PinLaunchItemToPluginBar(const VisibleItemRef& ref) {
    if (ref.groupIndex < 0 || ref.groupIndex >= static_cast<int>(m_config.groups.size())) return;
    const auto& items = m_config.groups[ref.groupIndex].items;
    if (ref.itemIndex < 0 || ref.itemIndex >= static_cast<int>(items.size())) return;
    const LaunchItem& item = items[ref.itemIndex];

    // 优先使用实际存在的 rawPath（保留 .lnk 图标与参数），否则使用 targetPath（支持系统功能 yg-action: / 网址 / 命令行）
    std::wstring plugTarget;
    if (!item.rawPath.empty() && ShellHelper::PathExists(item.rawPath) && item.arguments.empty()) {
        plugTarget = item.rawPath;
    } else {
        plugTarget = !item.targetPath.empty() ? item.targetPath : item.rawPath;
        if (!item.arguments.empty() && !ShellHelper::IsSystemActionPath(plugTarget) && !ShellHelper::IsUrlPath(plugTarget)) {
            if (plugTarget.find(L' ') != std::wstring::npos && plugTarget.front() != L'"') {
                plugTarget = L"\"" + plugTarget + L"\" " + item.arguments;
            } else {
                plugTarget += L" " + item.arguments;
            }
        }
    }
    if (plugTarget.empty()) return;
    // 若位于软件当前目录及子目录内，自动采用 %FR%\ 相对路径存储
    plugTarget = ShellHelper::TryConvertToAppRelativePath(plugTarget, false);
    std::wstring plugExpanded = ShellHelper::ExpandAppRelativePath(plugTarget);

    // 自动移出禁用/暂停名单并去重加入 customPluginPaths
    m_config.disabledPluginPaths.erase(
        std::remove_if(m_config.disabledPluginPaths.begin(), m_config.disabledPluginPaths.end(), [&](const std::wstring& dp) {
            return _wcsicmp(ShellHelper::ExpandAppRelativePath(dp).c_str(), plugExpanded.c_str()) == 0;
        }),
        m_config.disabledPluginPaths.end());
    m_config.pausedPluginPaths.erase(
        std::remove_if(m_config.pausedPluginPaths.begin(), m_config.pausedPluginPaths.end(), [&](const std::wstring& pp) {
            return _wcsicmp(ShellHelper::ExpandAppRelativePath(pp).c_str(), plugExpanded.c_str()) == 0;
        }),
        m_config.pausedPluginPaths.end());

    bool exists = false;
    for (const auto& old : m_config.customPluginPaths) {
        if (_wcsicmp(ShellHelper::ExpandAppRelativePath(old).c_str(), plugExpanded.c_str()) == 0) { exists = true; break; }
    }
    if (!exists) {
        m_config.customPluginPaths.push_back(plugTarget);
    }

    // 同步项目名称与图标缓存（拷贝独立图标副本，避免后续删除网格项时影响插件栏图标）
    auto& meta = m_config.pluginCustomMeta[plugTarget];
    if (meta.customName.empty() && !item.name.empty()) {
        meta.customName = item.name;
    }
    meta.hiddenInBar = false;
    if (meta.customIconPath.empty()) {
        std::wstring srcPng = IconCache::GetIconPngPath(item.id);
        if (ShellHelper::PathExists(srcPng)) {
            std::wstring plugPng = IconCache::GetIconPngPath(m_config.nextId++);
            if (CopyFileW(srcPng.c_str(), plugPng.c_str(), FALSE)) {
                meta.customIconPath = plugPng;
            }
        }
    }

    m_plugins.ScanAndLoadAll(m_config.customPluginPaths, m_config.disabledPluginPaths, m_config.pausedPluginPaths);
    RecalculateLayout();
    ScheduleSaveConfig();
    InvalidateRect(m_hwnd, nullptr, FALSE);
    m_settingsWindow.RefreshView();
}

void MainWindow::AddCustomPlugins(const std::vector<std::wstring>& paths) {
    bool changed = false;
    for (const auto& rawP : paths) {
        if (rawP.empty()) continue;
        if (!ShellHelper::PathExists(rawP) && !ShellHelper::IsUrlPath(rawP) && !ShellHelper::IsSystemActionPath(rawP)) continue;
        std::wstring p = ShellHelper::TryConvertToAppRelativePath(rawP, false);
        std::wstring pExpanded = ShellHelper::ExpandAppRelativePath(p);
        // 如果拖入的是之前卸载或禁用过的插件，自动移出名单恢复加载
        size_t before = m_config.disabledPluginPaths.size();
        m_config.disabledPluginPaths.erase(
            std::remove_if(m_config.disabledPluginPaths.begin(), m_config.disabledPluginPaths.end(), [&](const std::wstring& dp) {
                return _wcsicmp(ShellHelper::ExpandAppRelativePath(dp).c_str(), pExpanded.c_str()) == 0;
            }),
            m_config.disabledPluginPaths.end());
        if (m_config.disabledPluginPaths.size() != before) changed = true;

        size_t beforePaused = m_config.pausedPluginPaths.size();
        m_config.pausedPluginPaths.erase(
            std::remove_if(m_config.pausedPluginPaths.begin(), m_config.pausedPluginPaths.end(), [&](const std::wstring& pp) {
                return _wcsicmp(ShellHelper::ExpandAppRelativePath(pp).c_str(), pExpanded.c_str()) == 0;
            }),
            m_config.pausedPluginPaths.end());
        if (m_config.pausedPluginPaths.size() != beforePaused) changed = true;

        bool exists = false;
        for (const auto& old : m_config.customPluginPaths) {
            if (_wcsicmp(ShellHelper::ExpandAppRelativePath(old).c_str(), pExpanded.c_str()) == 0) { exists = true; break; }
        }
        if (!exists) {
            m_config.customPluginPaths.push_back(p);
            changed = true;
        }
    }
    if (changed) {
        m_plugins.ScanAndLoadAll(m_config.customPluginPaths, m_config.disabledPluginPaths, m_config.pausedPluginPaths);
        RecalculateLayout();
        ScheduleSaveConfig();
        InvalidateRect(m_hwnd, nullptr, FALSE);
        m_settingsWindow.RefreshView();
    }
}

void MainWindow::FetchFaviconAsync(uint64_t itemId, const std::wstring& url) {
    HWND hwnd = m_hwnd;
    std::thread([hwnd, itemId, url]() {
        if (IconCache::DownloadAndSaveFavicon(itemId, url)) {
            if (hwnd && IsWindow(hwnd)) {
                PostMessageW(hwnd, kMsgFaviconReady, static_cast<WPARAM>(itemId), 0);
            }
        }
    }).detach();
}

void MainWindow::ScheduleSaveConfig() {
    if (m_hwnd && IsWindow(m_hwnd)) {
        SetTimer(m_hwnd, kTimerSaveConfig, 250, nullptr);
    } else {
        SaveConfigNow();
    }
}

void MainWindow::SaveConfigNow() {
    ConfigStore::Save(m_config);
}

void MainWindow::ActivateAndShow() {
    KillTimer(m_hwnd, kTimerTrimMemory);
    m_hiddenByFullscreen = false;
    if (IsIconic(m_hwnd)) {
        ShowWindow(m_hwnd, SW_RESTORE);
    }
    if (m_isDockedHidden) {
        ExpandFromDockEdge();
    }
    if (m_dockEdge != DockEdge::None) {
        // 通过托盘双击、双击 EXE 或快捷键主动唤出时保持展开，
        // 直到鼠标进入后再离开，或保护期结束后窗口失焦
        m_holdExpandedUntilBlur = true;
        m_holdExpandProtectUntilTick = GetTickCount64() + 600;
        m_mouseLeaveTick = 0;
    }
    ShowWindow(m_hwnd, SW_SHOW);
    SetWindowPos(m_hwnd,
                 m_config.alwaysOnTop ? HWND_TOPMOST : HWND_TOP,
                 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    SetForegroundWindow(m_hwnd);
    CheckCurrentGroupMissingStatus();
    InvalidateRect(m_hwnd, nullptr, FALSE);
}

void MainWindow::HideToTray() {
    if (m_searchOpen) ToggleSearchBox(false);
    ShowWindow(m_hwnd, SW_HIDE);
    SetTimer(m_hwnd, kTimerTrimMemory, 3000, nullptr);
}

void MainWindow::TrimWorkingSet() {
    m_iconCache.ReleaseDeviceResources();
    m_renderer.DiscardDeviceResources();
    SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
}

// ==================== 贴边自动隐藏 & 全屏模式保持隐藏 ====================

bool MainWindow::IsOtherAppFullscreen() const {
    QUERY_USER_NOTIFICATION_STATE quns = QUNS_ACCEPTS_NOTIFICATIONS;
    if (SUCCEEDED(SHQueryUserNotificationState(&quns))) {
        if (quns == QUNS_RUNNING_D3D_FULL_SCREEN) return true;
    }

    HWND fg = GetForegroundWindow();
    if (!fg || fg == m_hwnd) return false;

    DWORD fgPid = 0;
    GetWindowThreadProcessId(fg, &fgPid);
    if (fgPid == GetCurrentProcessId()) return false;

    wchar_t cls[64] = {};
    GetClassNameW(fg, cls, _countof(cls));
    if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 || wcscmp(cls, L"Shell_TrayWnd") == 0) {
        return false;
    }

    RECT rc = {};
    if (!GetWindowRect(fg, &rc)) return false;
    HMONITOR hMon = MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { sizeof(mi) };
    if (!GetMonitorInfoW(hMon, &mi)) return false;

    return rc.left <= mi.rcMonitor.left && rc.top <= mi.rcMonitor.top &&
           rc.right >= mi.rcMonitor.right && rc.bottom >= mi.rcMonitor.bottom;
}

void MainWindow::DetectDockEdge() {
    if (!m_config.snapToEdge) {
        m_dockEdge = DockEdge::None;
        UpdateTopmostState();
        return;
    }

    RECT rc = {};
    GetWindowRect(m_hwnd, &rc);
    HMONITOR hMon = MonitorFromWindow(m_hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { sizeof(mi) };
    if (!GetMonitorInfoW(hMon, &mi)) return;

    int snapPx = static_cast<int>(std::round(DipToPx(kDockSnapThresholdDip)));
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;

    m_dockEdge = DockEdge::None;
    if (std::abs(rc.top - mi.rcWork.top) <= snapPx) {
        m_dockEdge = DockEdge::Top;
        rc.top = mi.rcWork.top;
        rc.bottom = rc.top + h;
    } else if (std::abs(rc.left - mi.rcWork.left) <= snapPx) {
        m_dockEdge = DockEdge::Left;
        rc.left = mi.rcWork.left;
        rc.right = rc.left + w;
    } else if (std::abs(rc.right - mi.rcWork.right) <= snapPx) {
        m_dockEdge = DockEdge::Right;
        rc.right = mi.rcWork.right;
        rc.left = rc.right - w;
    }

    if (m_dockEdge != DockEdge::None) {
        m_expandedRectPx = rc;
        SetWindowPos(m_hwnd, nullptr, rc.left, rc.top, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
    }
    UpdateTopmostState();
}

void MainWindow::UpdateTopmostState() {
    if (!m_hwnd) return;
    bool topmost = m_config.alwaysOnTop || (m_config.autoDockHide && m_dockEdge != DockEdge::None);
    SetWindowPos(m_hwnd, topmost ? HWND_TOPMOST : HWND_NOTOPMOST,
                 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

bool MainWindow::IsDockAutoHideBlocked() const {
    return m_menuActive || m_pluginPopupActive || m_searchOpen ||
           m_draggingScroll || m_isDraggingItem || m_settingsWindow.IsOpen() ||
           (m_overflowPopupHwnd && IsWindowVisible(m_overflowPopupHwnd)) ||
           m_holdExpandedUntilBlur;
}

void MainWindow::OnDockTimer() {
    ULONGLONG now = GetTickCount64();
    // 仅在插件活跃期（浮窗打开或刚触发交互 15s 内）按需探活；待机状态 0 通信、0 唤醒
    if (m_plugins.HasActiveProbeWork() && now - m_lastHealthCheckTick >= 2000) {
        m_lastHealthCheckTick = now;
        m_plugins.CheckPluginHealth();
    }

    // 全屏模式保持隐藏检测
    if (m_config.hideOnFullscreen) {
        bool full = IsOtherAppFullscreen();
        if (full && IsWindowVisible(m_hwnd)) {
            ShowWindow(m_hwnd, SW_HIDE);
            m_hiddenByFullscreen = true;
            return;
        }
        if (!full && m_hiddenByFullscreen) {
            m_hiddenByFullscreen = false;
            ShowWindow(m_hwnd, SW_SHOWNOACTIVATE);
        }
    } else if (m_hiddenByFullscreen) {
        m_hiddenByFullscreen = false;
        ShowWindow(m_hwnd, SW_SHOWNOACTIVATE);
    }

    // 置顶守护：按 Win+D 显示桌面时，如“置顶启动器”已开启则确保窗口不被桌面压底或最小化
    if (m_config.alwaysOnTop && !m_hiddenByFullscreen && IsWindowVisible(m_hwnd)) {
        if (IsIconic(m_hwnd)) {
            ShowWindow(m_hwnd, SW_RESTORE);
        }
        HWND fg = GetForegroundWindow();
        if (fg && fg != m_hwnd) {
            wchar_t cls[64] = {};
            GetClassNameW(fg, cls, _countof(cls));
            if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0) {
                SetWindowPos(m_hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
        }
    }

    if (!m_config.autoDockHide || m_dockEdge == DockEdge::None || !IsWindowVisible(m_hwnd)) {
        return;
    }

    POINT pt = {};
    GetCursorPos(&pt);
    RECT rc = {};
    GetWindowRect(m_hwnd, &rc);
    RECT hitRc = { rc.left - 2, rc.top - 2, rc.right + 2, rc.bottom + 2 };
    bool cursorInside = PtInRect(&hitRc, pt) != FALSE;

    if (m_isDockedHidden) {
        if (cursorInside) ExpandFromDockEdge();
    } else {
        if (cursorInside || IsDockAutoHideBlocked()) {
            m_mouseLeaveTick = 0;
        } else {
            if (m_mouseLeaveTick == 0) m_mouseLeaveTick = now;
            else if (now - m_mouseLeaveTick >= 300) CollapseToDockEdge();
        }
    }
}

void MainWindow::CollapseToDockEdge() {
    if (m_isDockedHidden || m_dockEdge == DockEdge::None) return;
    GetWindowRect(m_hwnd, &m_expandedRectPx);

    HMONITOR hMon = MonitorFromWindow(m_hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { sizeof(mi) };
    if (!GetMonitorInfoW(hMon, &mi)) return;

    int stripPx = std::max(3, static_cast<int>(std::round(DipToPx(kDockStripDip))));
    int w = m_expandedRectPx.right - m_expandedRectPx.left;
    int h = m_expandedRectPx.bottom - m_expandedRectPx.top;
    int nx = m_expandedRectPx.left;
    int ny = m_expandedRectPx.top;

    if (m_dockEdge == DockEdge::Top) ny = mi.rcWork.top - h + stripPx;
    else if (m_dockEdge == DockEdge::Left) nx = mi.rcWork.left - w + stripPx;
    else if (m_dockEdge == DockEdge::Right) nx = mi.rcWork.right - stripPx;

    m_isDockedHidden = true;
    SetWindowPos(m_hwnd, HWND_TOPMOST, nx, ny, w, h, SWP_NOACTIVATE);
    SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
}

void MainWindow::ExpandFromDockEdge() {
    if (!m_isDockedHidden) return;
    m_isDockedHidden = false;
    m_mouseLeaveTick = 0;
    int w = m_expandedRectPx.right - m_expandedRectPx.left;
    int h = m_expandedRectPx.bottom - m_expandedRectPx.top;
    SetWindowPos(m_hwnd, (m_config.alwaysOnTop || m_config.autoDockHide) ? HWND_TOPMOST : HWND_NOTOPMOST,
                 m_expandedRectPx.left, m_expandedRectPx.top, w, h, SWP_NOACTIVATE);
    InvalidateRect(m_hwnd, nullptr, FALSE);
}

int MainWindow::DetectResizeEdgePx(int clientX, int clientY) const {
    RECT rc = {};
    GetClientRect(m_hwnd, &rc);
    int b = std::max(4, static_cast<int>(std::round(DipToPx(5.0f))));
    int edge = 0;
    if (clientX < b) edge |= 1;
    else if (clientX >= rc.right - b) edge |= 2;
    if (clientY < b) edge |= 4;
    else if (clientY >= rc.bottom - b) edge |= 8;
    return edge;
}

void MainWindow::UpdateResizeCursor(int edge) const {
    LPCWSTR id = IDC_ARROW;
    if (edge == (1 | 4) || edge == (2 | 8)) id = IDC_SIZENWSE;
    else if (edge == (2 | 4) || edge == (1 | 8)) id = IDC_SIZENESW;
    else if (edge & (1 | 2)) id = IDC_SIZEWE;
    else if (edge & (4 | 8)) id = IDC_SIZENS;
    SetCursor(LoadCursorW(nullptr, id));
}

} // namespace sonic
