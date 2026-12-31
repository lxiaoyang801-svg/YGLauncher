#include "ui/Dialogs.h"
#include "core/PinyinHelper.h"
#include "core/ShellHelper.h"
#include "ui/Theme.h"
#include <commctrl.h>
#include <commdlg.h>
#include <uxtheme.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <algorithm>
#include <atomic>
#include <cwctype>
#include <memory>
#include <thread>

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#ifndef WM_DPICHANGED
#define WM_DPICHANGED 0x02E0
#endif

namespace sonic {

namespace {

// 统一响应独立弹窗的 WM_DPICHANGED（规则第 10.3 条）
void HandleDialogDpiChanged(HWND hwnd, LPARAM lParam) {
    const auto* suggested = reinterpret_cast<const RECT*>(lParam);
    if (suggested) {
        SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                     suggested->right - suggested->left, suggested->bottom - suggested->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }
    InvalidateRect(hwnd, nullptr, TRUE);
}

// 全局弹窗外观配置（由 MainWindow 在启动与设置变更时实时同步）
ThemeMode g_dialogThemeMode = ThemeMode::Light;
int g_dialogOpacityPercent = 100;

struct DialogVisuals {
    bool isDark = false;
    COLORREF bg = RGB(248, 250, 252);
    COLORREF editBg = RGB(255, 255, 255);
    COLORREF text = RGB(24, 24, 27);
    COLORREF subText = RGB(113, 113, 122);
    HBRUSH hBgBrush = nullptr;
    HBRUSH hEditBrush = nullptr;

    void Init() {
        ThemePalette pal = Theme::Resolve(g_dialogThemeMode);
        isDark = pal.isDark;
        auto toRef = [](uint32_t rgb) {
            return RGB((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF);
        };
        bg = toRef(pal.windowBg);
        editBg = toRef(pal.cardBg);
        text = toRef(pal.textPrimary);
        subText = toRef(pal.textSecondary);
        hBgBrush = CreateSolidBrush(bg);
        hEditBrush = CreateSolidBrush(editBg);
    }

    void Destroy() {
        if (hBgBrush) { DeleteObject(hBgBrush); hBgBrush = nullptr; }
        if (hEditBrush) { DeleteObject(hEditBrush); hEditBrush = nullptr; }
    }

    void ApplyWindow(HWND hwnd) const {
        if (!hwnd) return;
        BOOL dark = isDark ? TRUE : FALSE;
        DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
        LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        if ((ex & WS_EX_LAYERED) == 0) {
            SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex | WS_EX_LAYERED);
        }
        int pct = std::clamp(g_dialogOpacityPercent, 40, 100);
        BYTE alpha = static_cast<BYTE>(std::clamp((pct * 255 + 50) / 100, 102, 255));
        SetLayeredWindowAttributes(hwnd, 0, alpha, LWA_ALPHA);
    }

    bool HandleThemeMsg(HWND hwnd, UINT msg, WPARAM wParam, LRESULT& outRes, bool subStatic = false) const {
        if (msg == WM_ERASEBKGND) {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            RECT rc = {};
            GetClientRect(hwnd, &rc);
            FillRect(hdc, &rc, hBgBrush);
            outRes = 1;
            return true;
        }
        if (msg == WM_CTLCOLORSTATIC || msg == WM_CTLCOLORBTN) {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, subStatic ? subText : text);
            outRes = reinterpret_cast<LRESULT>(hBgBrush);
            return true;
        }
        if (msg == WM_CTLCOLOREDIT) {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            SetBkColor(hdc, editBg);
            SetTextColor(hdc, text);
            outRes = reinterpret_cast<LRESULT>(hEditBrush);
            return true;
        }
        return false;
    }
};

// 统一获取所在显示器实时 DPI（优先 GetDpiForWindow，兼容 Per-Monitor V2）
UINT QueryDpiSafe(HWND hwnd) {
    HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
    if (hUser32 && hwnd) {
        using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
        auto fn = reinterpret_cast<GetDpiForWindowFn>(GetProcAddress(hUser32, "GetDpiForWindow"));
        if (fn) {
            UINT d = fn(hwnd);
            if (d >= 96) return d;
        }
    }
    HDC hdc = GetDC(hwnd);
    UINT d = static_cast<UINT>(GetDeviceCaps(hdc, LOGPIXELSY));
    ReleaseDC(hwnd, hdc);
    return d >= 96 ? d : 96;
}

// 按逻辑客户区尺寸精确换算包含标题栏/边框的窗口物理尺寸，避免高 DPI 下裁切底部按钮
SIZE CalcWindowSizeForClientDip(int clientWDip, int clientHDip, DWORD style, DWORD exStyle, UINT dpi) {
    RECT rc = { 0, 0, MulDiv(clientWDip, static_cast<int>(dpi), 96), MulDiv(clientHDip, static_cast<int>(dpi), 96) };
    HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
    bool adjusted = false;
    if (hUser32) {
        using AdjustFn = BOOL(WINAPI*)(LPRECT, DWORD, BOOL, DWORD, UINT);
        auto fn = reinterpret_cast<AdjustFn>(GetProcAddress(hUser32, "AdjustWindowRectExForDpi"));
        if (fn) {
            adjusted = (fn(&rc, style, FALSE, exStyle, dpi) == TRUE);
        }
    }
    if (!adjusted) {
        AdjustWindowRectEx(&rc, style, FALSE, exStyle);
    }
    return { rc.right - rc.left, rc.bottom - rc.top };
}

struct InputDialogState {
    std::wstring label;
    std::wstring value;
    bool accepted = false;
    bool done = false;
    HWND hwndEdit = nullptr;
    HFONT hFont = nullptr;
    DialogVisuals vis;
};

constexpr int kIdEdit = 1001;
constexpr int kIdOk = 1002;
constexpr int kIdCancel = 1003;

LRESULT CALLBACK InputDlgProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* state = reinterpret_cast<InputDialogState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        state = reinterpret_cast<InputDialogState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
        state->vis.Init();
        state->vis.ApplyWindow(hwnd);

        int dpi = static_cast<int>(QueryDpiSafe(hwnd));
        auto S = [&](int v) { return MulDiv(v, dpi, 96); };

        state->hFont = CreateFontW(-MulDiv(9, dpi, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                   DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                   CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");

        HWND hLbl = CreateWindowExW(0, L"STATIC", state->label.c_str(),
                                    WS_CHILD | WS_VISIBLE,
                                    S(16), S(14), S(308), S(20), hwnd, nullptr, cs->hInstance, nullptr);
        state->hwndEdit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", state->value.c_str(),
                                          WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                          S(16), S(40), S(308), S(26), hwnd,
                                          reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdEdit)),
                                          cs->hInstance, nullptr);
        HWND hOk = CreateWindowExW(0, L"BUTTON", L"确定",
                                   WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                                   S(160), S(80), S(78), S(28), hwnd,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdOk)),
                                   cs->hInstance, nullptr);
        HWND hCancel = CreateWindowExW(0, L"BUTTON", L"取消",
                                       WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                       S(246), S(80), S(78), S(28), hwnd,
                                       reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdCancel)),
                                       cs->hInstance, nullptr);

        SendMessageW(hLbl, WM_SETFONT, reinterpret_cast<WPARAM>(state->hFont), TRUE);
        SendMessageW(state->hwndEdit, WM_SETFONT, reinterpret_cast<WPARAM>(state->hFont), TRUE);
        SendMessageW(hOk, WM_SETFONT, reinterpret_cast<WPARAM>(state->hFont), TRUE);
        SendMessageW(hCancel, WM_SETFONT, reinterpret_cast<WPARAM>(state->hFont), TRUE);

        SendMessageW(state->hwndEdit, EM_SETSEL, 0, -1);
        SetFocus(state->hwndEdit);
        return 0;
    }
    case WM_COMMAND: {
        int id = LOWORD(wParam);
        if (id == kIdOk || id == IDOK) {
            if (state && state->hwndEdit) {
                int len = GetWindowTextLengthW(state->hwndEdit);
                std::wstring text(len, L'\0');
                if (len > 0) {
                    GetWindowTextW(state->hwndEdit, &text[0], len + 1);
                }
                state->value = std::move(text);
                state->accepted = true;
                state->done = true;
            }
            DestroyWindow(hwnd);
            return 0;
        }
        if (id == kIdCancel || id == IDCANCEL) {
            if (state) state->done = true;
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    }
    case WM_CLOSE:
        if (state) state->done = true;
        DestroyWindow(hwnd);
        return 0;
    case WM_ERASEBKGND:
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORBTN: {
        LRESULT res = 0;
        if (state && state->vis.HandleThemeMsg(hwnd, msg, wParam, res)) return res;
        break;
    }
    case WM_DPICHANGED:
        HandleDialogDpiChanged(hwnd, lParam);
        return 0;
    case WM_DESTROY:
        if (state) {
            if (state->hFont) { DeleteObject(state->hFont); state->hFont = nullptr; }
            state->vis.Destroy();
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

void Dialogs::SetAppearance(ThemeMode mode, int opacityPercent) {
    g_dialogThemeMode = mode;
    g_dialogOpacityPercent = std::clamp(opacityPercent, 40, 100);
}

bool Dialogs::PromptTextInput(HWND owner,
                              const std::wstring& title,
                              const std::wstring& label,
                              const std::wstring& initialValue,
                              std::wstring& outValue) {
    static const wchar_t* kClassName = L"SonicLauncherInputDlg";
    HINSTANCE hInst = GetModuleHandleW(nullptr);

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    if (!GetClassInfoExW(hInst, kClassName, &wc)) {
        wc.lpfnWndProc = InputDlgProc;
        wc.hInstance = hInst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        wc.lpszClassName = kClassName;
        RegisterClassExW(&wc);
    }

    UINT dpi = QueryDpiSafe(owner);
    DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE;
    DWORD exStyle = WS_EX_DLGMODALFRAME | WS_EX_TOPMOST;
    // 确定按钮在 y=80, h=28 -> 底边 108 DIP，底部留白 18 DIP => 客户区 340 x 126 DIP
    SIZE sz = CalcWindowSizeForClientDip(340, 126, style, exStyle, dpi);
    int w = sz.cx;
    int h = sz.cy;
    int x = CW_USEDEFAULT, y = CW_USEDEFAULT;
    if (owner && IsWindow(owner)) {
        RECT orc = {};
        GetWindowRect(owner, &orc);
        x = orc.left + ((orc.right - orc.left) - w) / 2;
        y = orc.top + ((orc.bottom - orc.top) - h) / 2;
    }

    InputDialogState state;
    state.label = label;
    state.value = initialValue;

    if (owner) EnableWindow(owner, FALSE);
    HWND hwnd = CreateWindowExW(
        WS_EX_DLGMODALFRAME | WS_EX_TOPMOST,
        kClassName, title.c_str(),
        WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
        x, y, w, h, owner, nullptr, hInst, &state);

    MSG msg = {};
    while (!state.done && IsWindow(hwnd) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN) {
            if (msg.wParam == VK_RETURN) {
                SendMessageW(hwnd, WM_COMMAND, kIdOk, 0);
                continue;
            }
            if (msg.wParam == VK_ESCAPE) {
                SendMessageW(hwnd, WM_COMMAND, kIdCancel, 0);
                continue;
            }
        }
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    if (owner) {
        EnableWindow(owner, TRUE);
        SetForegroundWindow(owner);
    }

    if (state.accepted) {
        outValue = state.value;
        return true;
    }
    return false;
}

// ==================== 编辑项目弹窗（对齐参考图 4） ====================
namespace {

struct EditItemState {
    LaunchItem item;
    bool isUrlMode = false;
    bool isCmdMode = false;
    bool accepted = false;
    bool done = false;

    HWND hName = nullptr;
    HWND hType = nullptr;
    HWND hTarget = nullptr;
    HWND hArgs = nullptr;
    HWND hWorkDir = nullptr;
    HWND hHotkey = nullptr;
    HWND hNote = nullptr;
    HWND hAdmin = nullptr;
    HFONT hFont = nullptr;
    HFONT hSmallFont = nullptr;
    WNDPROC origHotkeyProc = nullptr;
    DialogVisuals vis;
};

constexpr int kEditIdName = 5001;
constexpr int kEditIdTarget = 5002;
constexpr int kEditIdBrowse = 5003;
constexpr int kEditIdArgs = 5004;
constexpr int kEditIdWorkDir = 5005;
constexpr int kEditIdHotkey = 5006;
constexpr int kEditIdNote = 5007;
constexpr int kEditIdAdmin = 5008;
constexpr int kEditIdOk = 5009;
constexpr int kEditIdCancel = 5010;

std::wstring DetectItemTypeLabel(const std::wstring& targetPath, const std::wstring& rawPath) {
    if (ShellHelper::IsSystemActionPath(targetPath) || ShellHelper::IsSystemActionPath(rawPath)) return L"系统功能";
    if (ShellHelper::IsUrlPath(targetPath) || ShellHelper::IsUrlPath(rawPath)) return L"网址";
    std::wstring p = !targetPath.empty() ? targetPath : rawPath;
    DWORD attr = GetFileAttributesW(p.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) return L"文件夹";
    std::wstring ext = ShellHelper::GetExtensionLower(p);
    if (ext == L".exe" || ext == L".bat" || ext == L".cmd" || ext == L".com" || ext == L".msi") return L"程序";
    if (ShellHelper::GetExtensionLower(rawPath) == L".lnk") return L"快捷方式";
    if (!p.empty() && !ShellHelper::PathExists(p) &&
        p.find(L'\\') == std::wstring::npos && p.find(L':') == std::wstring::npos) {
        return L"命令行";
    }
    return L"文件";
}

std::wstring ReadEditText(HWND hEdit) {
    if (!hEdit) return L"";
    int len = GetWindowTextLengthW(hEdit);
    std::wstring s(len, L'\0');
    if (len > 0) GetWindowTextW(hEdit, &s[0], len + 1);
    return s;
}

LRESULT CALLBACK HotkeyEditSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<EditItemState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (st && (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN)) {
        if (wParam == VK_BACK || wParam == VK_DELETE) {
            st->item.hotkey = {};
            SetWindowTextW(hwnd, L"");
            return 0;
        }
        if (wParam == VK_TAB || wParam == VK_ESCAPE || wParam == VK_RETURN) {
            return CallWindowProcW(st->origHotkeyProc, hwnd, msg, wParam, lParam);
        }
        if (wParam == VK_CONTROL || wParam == VK_SHIFT || wParam == VK_MENU ||
            wParam == VK_LWIN || wParam == VK_RWIN) {
            return 0;
        }

        uint32_t mods = 0;
        if (GetKeyState(VK_CONTROL) & 0x8000) mods |= MOD_CONTROL;
        if (GetKeyState(VK_MENU) & 0x8000)    mods |= MOD_ALT;
        if (GetKeyState(VK_SHIFT) & 0x8000)   mods |= MOD_SHIFT;
        if ((GetKeyState(VK_LWIN) & 0x8000) || (GetKeyState(VK_RWIN) & 0x8000)) mods |= MOD_WIN;

        if (mods != 0 || (wParam >= VK_F1 && wParam <= VK_F12)) {
            st->item.hotkey = { mods, static_cast<uint32_t>(wParam) };
            SetWindowTextW(hwnd, FormatHotkey(st->item.hotkey).c_str());
        }
        return 0;
    }
    if (msg == WM_CHAR || msg == WM_SYSCHAR) return 0; // 阻止手动输入字符
    return st ? CallWindowProcW(st->origHotkeyProc, hwnd, msg, wParam, lParam)
              : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK EditItemDlgProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<EditItemState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        st = reinterpret_cast<EditItemState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
        st->vis.Init();
        st->vis.ApplyWindow(hwnd);

        int dpi = static_cast<int>(QueryDpiSafe(hwnd));
        auto S = [&](int v) { return MulDiv(v, dpi, 96); };

        st->hFont = CreateFontW(-MulDiv(9, dpi, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
        st->hSmallFont = CreateFontW(-MulDiv(8, dpi, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                     DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                     CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");

        auto mkLabel = [&](const wchar_t* text, int y, HFONT f = nullptr) -> HWND {
            HWND h = CreateWindowExW(0, L"STATIC", text, WS_CHILD | WS_VISIBLE,
                                     S(20), S(y), S(400), S(18), hwnd, nullptr, cs->hInstance, nullptr);
            SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(f ? f : st->hFont), TRUE);
            return h;
        };
        auto mkEdit = [&](const std::wstring& val, int y, int w, int h, int id, DWORD extra = 0) -> HWND {
            HWND he = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", val.c_str(),
                                      WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL | extra,
                                      S(20), S(y), S(w), S(h), hwnd,
                                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), cs->hInstance, nullptr);
            SendMessageW(he, WM_SETFONT, reinterpret_cast<WPARAM>(st->hFont), TRUE);
            return he;
        };

        int y = 14;
        mkLabel(L"名称", y); y += 20;
        st->hName = mkEdit(st->item.name, y, 400, 26, kEditIdName); y += 36;

        mkLabel(L"类型", y); y += 20;
        std::wstring typeLabel = st->isUrlMode ? L"网址"
                               : st->isCmdMode ? L"命令行"
                                               : DetectItemTypeLabel(st->item.targetPath, st->item.rawPath);
        st->hType = mkLabel(typeLabel.c_str(), y); y += 28;

        mkLabel(st->isUrlMode ? L"网址" : (st->isCmdMode ? L"命令" : L"目标"), y); y += 20;
        std::wstring initTarget = !st->item.targetPath.empty() ? st->item.targetPath : st->item.rawPath;
        if (st->isUrlMode && initTarget.empty()) initTarget = L"https://";
        if (st->isCmdMode && !initTarget.empty() && !st->item.arguments.empty()) {
            initTarget += L" " + st->item.arguments;
        }
        if (st->isUrlMode || st->isCmdMode) {
            st->hTarget = mkEdit(initTarget, y, 400, 26, kEditIdTarget);
            if (st->isCmdMode) {
                SendMessageW(st->hTarget, EM_SETCUEBANNER, TRUE,
                             reinterpret_cast<LPARAM>(L"例如：cmd、mstsc /v:127.0.0.1、calc"));
            }
        } else {
            st->hTarget = mkEdit(initTarget, y, 318, 26, kEditIdTarget);
            HWND hBrowse = CreateWindowExW(0, L"BUTTON", L"浏览",
                                           WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                           S(346), S(y), S(74), S(26), hwnd,
                                           reinterpret_cast<HMENU>(static_cast<INT_PTR>(kEditIdBrowse)),
                                           cs->hInstance, nullptr);
            SendMessageW(hBrowse, WM_SETFONT, reinterpret_cast<WPARAM>(st->hFont), TRUE);
        }
        y += 36;

        mkLabel(L"参数", y); y += 20;
        st->hArgs = mkEdit((st->isUrlMode || st->isCmdMode) ? L"" : st->item.arguments, y, 400, 26, kEditIdArgs);
        if (st->isUrlMode || st->isCmdMode) EnableWindow(st->hArgs, FALSE);
        y += 36;

        mkLabel(L"起始目录", y); y += 20;
        st->hWorkDir = mkEdit((st->isUrlMode || st->isCmdMode) ? L"" : st->item.workingDir, y, 400, 26, kEditIdWorkDir);
        if (st->isUrlMode || st->isCmdMode) EnableWindow(st->hWorkDir, FALSE);
        y += 36;

        mkLabel(L"专属快捷键", y); y += 20;
        std::wstring hkStr = st->item.hotkey.IsValid() ? FormatHotkey(st->item.hotkey) : L"";
        st->hHotkey = mkEdit(hkStr, y, 400, 26, kEditIdHotkey);
        SetWindowLongPtrW(st->hHotkey, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
        st->origHotkeyProc = reinterpret_cast<WNDPROC>(
            SetWindowLongPtrW(st->hHotkey, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(HotkeyEditSubclassProc)));
        y += 29;
        mkLabel(L"可选。按下组合键即可绑定，退格清除。", y, st->hSmallFont); y += 24;

        mkLabel(L"备注", y); y += 20;
        st->hNote = CreateWindowExW(
            WS_EX_CLIENTEDGE, L"EDIT", st->item.note.c_str(),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_MULTILINE | ES_AUTOVSCROLL | WS_VSCROLL,
            S(20), S(y), S(400), S(72), hwnd,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(kEditIdNote)), cs->hInstance, nullptr);
        SendMessageW(st->hNote, WM_SETFONT, reinterpret_cast<WPARAM>(st->hFont), TRUE);
        y += 82;

        st->hAdmin = CreateWindowExW(
            0, L"BUTTON", L"用管理员身份启动",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
            S(20), S(y), S(200), S(22), hwnd,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(kEditIdAdmin)), cs->hInstance, nullptr);
        // 深色模式下禁用 uxtheme 浅色覆写，使 WM_CTLCOLORSTATIC 的亮白文字与深色背景正确生效（复用已有画刷，零 GDI 泄漏）
        if (st->vis.isDark) {
            SetWindowTheme(st->hAdmin, L"", L"");
        }
        SendMessageW(st->hAdmin, WM_SETFONT, reinterpret_cast<WPARAM>(st->hFont), TRUE);
        SendMessageW(st->hAdmin, BM_SETCHECK, (!st->isUrlMode && st->item.runAsAdmin) ? BST_CHECKED : BST_UNCHECKED, 0);
        if (st->isUrlMode) EnableWindow(st->hAdmin, FALSE);
        y += 32;

        HWND hOk = CreateWindowExW(0, L"BUTTON", L"确定",
                                   WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                                   S(256), S(y), S(78), S(28), hwnd,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(kEditIdOk)), cs->hInstance, nullptr);
        HWND hCancel = CreateWindowExW(0, L"BUTTON", L"取消",
                                       WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                       S(342), S(y), S(78), S(28), hwnd,
                                       reinterpret_cast<HMENU>(static_cast<INT_PTR>(kEditIdCancel)), cs->hInstance, nullptr);
        SendMessageW(hOk, WM_SETFONT, reinterpret_cast<WPARAM>(st->hFont), TRUE);
        SendMessageW(hCancel, WM_SETFONT, reinterpret_cast<WPARAM>(st->hFont), TRUE);

        // 根据实际排布后的最终底部坐标 (y + 按钮高 28 + 底部安全留白 20) 反算精确窗口外框，彻底杜绝算错截断
        int finalClientHDip = y + 28 + 20;
        DWORD style = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE));
        DWORD exStyle = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE));
        SIZE exactSz = CalcWindowSizeForClientDip(440, finalClientHDip, style, exStyle, static_cast<UINT>(dpi));
        SetWindowPos(hwnd, nullptr, 0, 0, exactSz.cx, exactSz.cy, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);

        SendMessageW(st->hName, EM_SETSEL, 0, -1);
        SetFocus(st->hName);
        return 0;
    }
    case WM_ERASEBKGND:
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORBTN: {
        LRESULT res = 0;
        if (st && st->vis.HandleThemeMsg(hwnd, msg, wParam, res)) return res;
        break;
    }
    case WM_COMMAND: {
        int id = LOWORD(wParam);
        if (id == kEditIdBrowse && st) {
            std::wstring picked;
            if (Dialogs::BrowseForFile(hwnd, L"选择目标文件",
                                       L"程序与快捷方式 (*.exe;*.lnk;*.bat)\0*.exe;*.lnk;*.bat\0所有文件 (*.*)\0*.*\0",
                                       picked) && !picked.empty()) {
                SetWindowTextW(st->hTarget, picked.c_str());
                std::wstring parent = ShellHelper::GetParentDir(picked);
                if (!parent.empty()) SetWindowTextW(st->hWorkDir, parent.c_str());
                SetWindowTextW(st->hType, DetectItemTypeLabel(picked, picked).c_str());
            }
            return 0;
        }
        if ((id == kEditIdOk || id == IDOK) && st) {
            std::wstring name = ReadEditText(st->hName);
            std::wstring target = ReadEditText(st->hTarget);
            if (st->isUrlMode) {
                if (target.empty() || target == L"https://" || target == L"http://") {
                    MessageBoxW(hwnd, L"请输入有效的网址。", L"提示", MB_OK | MB_ICONWARNING);
                    SetFocus(st->hTarget);
                    return 0;
                }
                if (!ShellHelper::IsUrlPath(target)) {
                    target = L"https://" + target;
                }
                if (name.empty()) name = target;
                st->item.name = name;
                st->item.targetPath = target;
                st->item.rawPath = target;
                st->item.arguments.clear();
                st->item.workingDir.clear();
                st->item.runAsAdmin = false;
            } else if (st->isCmdMode) {
                auto trimW = [](std::wstring s) {
                    while (!s.empty() && iswspace(s.front())) s.erase(s.begin());
                    while (!s.empty() && iswspace(s.back())) s.pop_back();
                    return s;
                };
                target = trimW(target);
                if (target.empty()) {
                    MessageBoxW(hwnd, L"请输入要执行的命令（如 cmd、mstsc）。", L"提示", MB_OK | MB_ICONWARNING);
                    SetFocus(st->hTarget);
                    return 0;
                }
                std::wstring args;
                // 支持直接把整条命令写进命令框（如 mstsc /v:127.0.0.1 或 "C:\Program Files\a.exe" -x）
                if (!ShellHelper::PathExists(target)) {
                    if (target.front() == L'"') {
                        size_t q = target.find(L'"', 1);
                        if (q != std::wstring::npos) {
                            args = trimW(target.substr(q + 1));
                            target = trimW(target.substr(1, q - 1));
                        }
                    } else {
                        size_t sp = target.find(L' ');
                        if (sp != std::wstring::npos) {
                            args = trimW(target.substr(sp + 1));
                            target = trimW(target.substr(0, sp));
                        }
                    }
                }
                if (name.empty() || name == L"新命令") name = target;
                st->item.name = name;
                st->item.targetPath = target;
                st->item.rawPath = target;
                st->item.arguments = args;
                st->item.workingDir.clear();
                st->item.runAsAdmin = (SendMessageW(st->hAdmin, BM_GETCHECK, 0, 0) == BST_CHECKED);
            } else {
                if (!name.empty()) st->item.name = name;
                if (!target.empty()) {
                    if (_wcsicmp(target.c_str(), st->item.targetPath.c_str()) != 0) {
                        st->item.targetPath = target;
                        st->item.rawPath = target;
                    }
                }
                st->item.arguments = ReadEditText(st->hArgs);
                st->item.workingDir = ReadEditText(st->hWorkDir);
                st->item.runAsAdmin = (SendMessageW(st->hAdmin, BM_GETCHECK, 0, 0) == BST_CHECKED);
            }
            st->item.note = ReadEditText(st->hNote);
            ShellHelper::CheckItemExists(st->item);
            st->accepted = true;
            st->done = true;
            DestroyWindow(hwnd);
            return 0;
        }
        if ((id == kEditIdCancel || id == IDCANCEL) && st) {
            st->done = true;
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    }
    case WM_CLOSE:
        if (st) st->done = true;
        DestroyWindow(hwnd);
        return 0;
    case WM_DPICHANGED:
        HandleDialogDpiChanged(hwnd, lParam);
        return 0;
    case WM_DESTROY:
        if (st) {
            if (st->hFont) { DeleteObject(st->hFont); st->hFont = nullptr; }
            if (st->hSmallFont) { DeleteObject(st->hSmallFont); st->hSmallFont = nullptr; }
            st->vis.Destroy();
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

bool Dialogs::EditLaunchItem(HWND owner, LaunchItem& inOutItem,
                             bool forceUrlMode, const std::wstring& dialogTitle,
                             bool forceCmdMode) {
    static const wchar_t* kClassName = L"YGLauncherEditItemDlg";
    HINSTANCE hInst = GetModuleHandleW(nullptr);

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    if (!GetClassInfoExW(hInst, kClassName, &wc)) {
        wc.lpfnWndProc = EditItemDlgProc;
        wc.hInstance = hInst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH));
        wc.lpszClassName = kClassName;
        RegisterClassExW(&wc);
    }

    UINT dpi = QueryDpiSafe(owner);
    DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE;
    DWORD exStyle = WS_EX_DLGMODALFRAME | WS_EX_TOPMOST;
    // 客户区逻辑高度 541 DIP（按钮底边 y=493+28=521，底部预留 20 DIP 边距），WM_CREATE 内还会按最终 y 二次精确校准
    SIZE sz = CalcWindowSizeForClientDip(440, 541, style, exStyle, dpi);
    int w = sz.cx;
    int h = sz.cy;
    int x = CW_USEDEFAULT, y = CW_USEDEFAULT;
    if (owner && IsWindow(owner)) {
        RECT orc = {};
        GetWindowRect(owner, &orc);
        x = orc.left + ((orc.right - orc.left) - w) / 2;
        y = orc.top + ((orc.bottom - orc.top) - h) / 2;
    }

    EditItemState state;
    state.item = inOutItem;
    state.isUrlMode = forceUrlMode || (!forceCmdMode && (ShellHelper::IsUrlPath(inOutItem.targetPath) || ShellHelper::IsUrlPath(inOutItem.rawPath)));
    bool autoCmdMode = false;
    if (!state.isUrlMode && !forceCmdMode &&
        !ShellHelper::IsSystemActionPath(inOutItem.targetPath) &&
        !ShellHelper::IsSystemActionPath(inOutItem.rawPath)) {
        std::wstring p = !inOutItem.targetPath.empty() ? inOutItem.targetPath : inOutItem.rawPath;
        if (!p.empty() && !ShellHelper::PathExists(p) &&
            p.find(L'\\') == std::wstring::npos && p.find(L':') == std::wstring::npos) {
            autoCmdMode = true;
        }
    }
    state.isCmdMode = forceCmdMode || autoCmdMode;
    std::wstring titleText = dialogTitle.empty() ? L"编辑项目" : dialogTitle;

    if (owner) EnableWindow(owner, FALSE);
    HWND hwnd = CreateWindowExW(
        WS_EX_DLGMODALFRAME | WS_EX_TOPMOST,
        kClassName, titleText.c_str(),
        WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
        x, y, w, h, owner, nullptr, hInst, &state);

    MSG msg = {};
    while (!state.done && IsWindow(hwnd) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) {
            SendMessageW(hwnd, WM_COMMAND, kEditIdCancel, 0);
            continue;
        }
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    if (owner) {
        EnableWindow(owner, TRUE);
        SetForegroundWindow(owner);
    }

    if (state.accepted) {
        inOutItem = std::move(state.item);
        return true;
    }
    return false;
}

bool Dialogs::BrowseForFile(HWND owner,
                            const std::wstring& title,
                            const wchar_t* filter,
                            std::wstring& outPath) {
    wchar_t fileBuf[MAX_PATH * 4] = {};
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = filter ? filter : L"所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = _countof(fileBuf);
    ofn.lpstrTitle = title.c_str();
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

    if (GetOpenFileNameW(&ofn)) {
        outPath = fileBuf;
        return true;
    }
    return false;
}

bool Dialogs::SaveFileDialog(HWND owner,
                             const std::wstring& title,
                             const wchar_t* filter,
                             const std::wstring& defaultName,
                             std::wstring& outPath) {
    wchar_t fileBuf[MAX_PATH * 4] = {};
    wcsncpy_s(fileBuf, defaultName.c_str(), _TRUNCATE);

    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = filter ? filter : L"JSON 配置文件 (*.json)\0*.json\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = _countof(fileBuf);
    ofn.lpstrTitle = title.c_str();
    ofn.lpstrDefExt = L"json";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

    if (GetSaveFileNameW(&ofn)) {
        outPath = fileBuf;
        return true;
    }
    return false;
}

bool Dialogs::BrowseForFolder(HWND owner, const std::wstring& title, std::wstring& outPath) {
    IFileOpenDialog* pDlg = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&pDlg));
    if (FAILED(hr) || !pDlg) return false;

    DWORD opts = 0;
    if (SUCCEEDED(pDlg->GetOptions(&opts))) {
        pDlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    }
    pDlg->SetTitle(title.c_str());

    bool ok = false;
    if (SUCCEEDED(pDlg->Show(owner))) {
        IShellItem* pItem = nullptr;
        if (SUCCEEDED(pDlg->GetResult(&pItem)) && pItem) {
            PWSTR psz = nullptr;
            if (SUCCEEDED(pItem->GetDisplayName(SIGDN_FILESYSPATH, &psz)) && psz) {
                outPath = psz;
                CoTaskMemFree(psz);
                ok = true;
            }
            pItem->Release();
        }
    }
    pDlg->Release();
    return ok;
}

namespace {

class FileOrFolderEvents : public IFileDialogEvents {
public:
    FileOrFolderEvents(IFileOpenDialog* dlg, std::wstring* outFolderPath, bool* pickedFolder)
        : m_dlg(dlg), m_outFolderPath(outFolderPath), m_pickedFolder(pickedFolder) {}

    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IFileDialogEvents) {
            *ppv = static_cast<IFileDialogEvents*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&m_ref); }
    IFACEMETHODIMP_(ULONG) Release() override {
        ULONG r = InterlockedDecrement(&m_ref);
        if (r == 0) delete this;
        return r;
    }

    IFACEMETHODIMP OnFileOk(IFileDialog*) override { return S_OK; }
    IFACEMETHODIMP OnFolderChanging(IFileDialog* pfd, IShellItem* psiFolder) override {
        // 仅当用户点击了右下角“选择此文件夹”按钮（而非双击列表进入目录）时，直接选定该文件夹返回
        if (pfd && psiFolder && m_isFolderSelected && IsOkButtonTriggered(pfd)) {
            SFGAOF attr = 0;
            if (SUCCEEDED(psiFolder->GetAttributes(SFGAO_FOLDER | SFGAO_FILESYSTEM | SFGAO_STREAM, &attr)) &&
                (attr & SFGAO_FOLDER) && (attr & SFGAO_FILESYSTEM) && !(attr & SFGAO_STREAM)) {
                PWSTR psz = nullptr;
                if (SUCCEEDED(psiFolder->GetDisplayName(SIGDN_FILESYSPATH, &psz)) && psz) {
                    *m_outFolderPath = psz;
                    *m_pickedFolder = true;
                    CoTaskMemFree(psz);
                    pfd->Close(S_OK);
                    return S_FALSE; // 阻止进入文件夹，直接返回选中结果
                }
            }
        }
        return S_OK;
    }
    IFACEMETHODIMP OnFolderChange(IFileDialog* pfd) override {
        UpdateOkButtonLabel(pfd);
        return S_OK;
    }
    IFACEMETHODIMP OnSelectionChange(IFileDialog* pfd) override {
        UpdateOkButtonLabel(pfd);
        return S_OK;
    }
    IFACEMETHODIMP OnShareViolation(IFileDialog*, IShellItem*, FDE_SHAREVIOLATION_RESPONSE*) override { return E_NOTIMPL; }
    IFACEMETHODIMP OnTypeChange(IFileDialog*) override { return S_OK; }
    IFACEMETHODIMP OnOverwrite(IFileDialog*, IShellItem*, FDE_OVERWRITE_RESPONSE*) override { return E_NOTIMPL; }

private:
    bool IsOkButtonTriggered(IFileDialog* pfd) const {
        IOleWindow* pOw = nullptr;
        HWND hDlg = nullptr;
        if (SUCCEEDED(pfd->QueryInterface(IID_PPV_ARGS(&pOw))) && pOw) {
            pOw->GetWindow(&hDlg);
            pOw->Release();
        }
        if (!hDlg) return false;
        HWND hOk = GetDlgItem(hDlg, IDOK);
        if (!hOk) return false;
        if (GetFocus() == hOk) return true;
        POINT pt = {};
        RECT rc = {};
        if (GetCursorPos(&pt) && GetWindowRect(hOk, &rc) && PtInRect(&rc, pt)) {
            return true;
        }
        return false;
    }

    void UpdateOkButtonLabel(IFileDialog* pfd) {
        if (!pfd) return;
        bool isFolder = false;
        IShellItem* pSel = nullptr;
        if (SUCCEEDED(pfd->GetCurrentSelection(&pSel)) && pSel) {
            SFGAOF attr = 0;
            if (SUCCEEDED(pSel->GetAttributes(SFGAO_FOLDER | SFGAO_FILESYSTEM | SFGAO_STREAM, &attr))) {
                isFolder = ((attr & SFGAO_FOLDER) != 0) &&
                           ((attr & SFGAO_FILESYSTEM) != 0) &&
                           ((attr & SFGAO_STREAM) == 0);
            }
            pSel->Release();
        }
        m_isFolderSelected = isFolder;
        pfd->SetOkButtonLabel(isFolder ? L"选择此文件夹" : L"打开");
    }

    ULONG m_ref = 1;
    IFileOpenDialog* m_dlg = nullptr;
    std::wstring* m_outFolderPath = nullptr;
    bool* m_pickedFolder = nullptr;
    bool m_isFolderSelected = false;
};

struct ConfirmDlgState {
    std::wstring message;
    bool accepted = false;
    bool done = false;
    HFONT hFont = nullptr;
    DialogVisuals vis;
};

LRESULT CALLBACK ConfirmDlgProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<ConfirmDlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        st = reinterpret_cast<ConfirmDlgState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
        st->vis.Init();
        st->vis.ApplyWindow(hwnd);

        int dpi = static_cast<int>(QueryDpiSafe(hwnd));
        auto S = [&](int v) { return MulDiv(v, dpi, 96); };
        st->hFont = CreateFontW(-MulDiv(9, dpi, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");

        HWND hIcon = CreateWindowExW(0, L"STATIC", nullptr, WS_CHILD | WS_VISIBLE | SS_ICON,
                                     S(22), S(22), S(32), S(32), hwnd, nullptr, cs->hInstance, nullptr);
        SendMessageW(hIcon, STM_SETICON, reinterpret_cast<WPARAM>(LoadIconW(nullptr, IDI_WARNING)), 0);

        HWND hMsg = CreateWindowExW(0, L"STATIC", st->message.c_str(),
                                    WS_CHILD | WS_VISIBLE,
                                    S(66), S(24), S(316), S(48), hwnd, nullptr, cs->hInstance, nullptr);
        SendMessageW(hMsg, WM_SETFONT, reinterpret_cast<WPARAM>(st->hFont), TRUE);

        HWND hOk = CreateWindowExW(0, L"BUTTON", L"确定", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                                   S(216), S(86), S(78), S(28), hwnd, reinterpret_cast<HMENU>(IDOK), cs->hInstance, nullptr);
        HWND hCancel = CreateWindowExW(0, L"BUTTON", L"取消", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                       S(304), S(86), S(78), S(28), hwnd, reinterpret_cast<HMENU>(IDCANCEL), cs->hInstance, nullptr);
        SendMessageW(hOk, WM_SETFONT, reinterpret_cast<WPARAM>(st->hFont), TRUE);
        SendMessageW(hCancel, WM_SETFONT, reinterpret_cast<WPARAM>(st->hFont), TRUE);

        SIZE sz = CalcWindowSizeForClientDip(402, 132,
                                             static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE)),
                                             static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE)),
                                             static_cast<UINT>(dpi));
        SetWindowPos(hwnd, nullptr, 0, 0, sz.cx, sz.cy, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        SetFocus(hOk);
        return 0;
    }
    case WM_ERASEBKGND:
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN: {
        LRESULT res = 0;
        if (st && st->vis.HandleThemeMsg(hwnd, msg, wParam, res)) return res;
        break;
    }
    case WM_COMMAND: {
        int id = LOWORD(wParam);
        if (id == IDOK && st) {
            st->accepted = true;
            st->done = true;
            DestroyWindow(hwnd);
            return 0;
        }
        if (id == IDCANCEL && st) {
            st->done = true;
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    }
    case WM_CLOSE:
        if (st) st->done = true;
        DestroyWindow(hwnd);
        return 0;
    case WM_DPICHANGED:
        HandleDialogDpiChanged(hwnd, lParam);
        return 0;
    case WM_DESTROY:
        if (st) {
            if (st->hFont) { DeleteObject(st->hFont); st->hFont = nullptr; }
            st->vis.Destroy();
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

bool Dialogs::ConfirmWarning(HWND owner, const std::wstring& title, const std::wstring& message) {
    static const wchar_t* kCls = L"YGLauncherConfirmDlg";
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    if (!GetClassInfoExW(hInst, kCls, &wc)) {
        wc.lpfnWndProc = ConfirmDlgProc;
        wc.hInstance = hInst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr;
        wc.lpszClassName = kCls;
        RegisterClassExW(&wc);
    }
    UINT dpi = QueryDpiSafe(owner);
    DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE;
    DWORD exStyle = WS_EX_DLGMODALFRAME | WS_EX_TOPMOST;
    SIZE sz = CalcWindowSizeForClientDip(402, 132, style, exStyle, dpi);
    int x = CW_USEDEFAULT, y = CW_USEDEFAULT;
    if (owner && IsWindow(owner)) {
        RECT orc = {};
        GetWindowRect(owner, &orc);
        x = orc.left + ((orc.right - orc.left) - sz.cx) / 2;
        y = orc.top + ((orc.bottom - orc.top) - sz.cy) / 2;
    }
    ConfirmDlgState state;
    state.message = message;
    if (owner) EnableWindow(owner, FALSE);
    HWND hwnd = CreateWindowExW(exStyle, kCls, title.c_str(), style, x, y, sz.cx, sz.cy, owner, nullptr, hInst, &state);
    MSG msg = {};
    while (!state.done && IsWindow(hwnd) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) {
            SendMessageW(hwnd, WM_COMMAND, IDCANCEL, 0);
            continue;
        }
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (owner) { EnableWindow(owner, TRUE); SetForegroundWindow(owner); }
    return state.accepted;
}

bool Dialogs::BrowseForFileOrFolder(HWND owner, const std::wstring& title, std::wstring& outPath) {
    IFileOpenDialog* pDlg = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&pDlg));
    if (FAILED(hr) || !pDlg) return false;

    DWORD opts = 0;
    if (SUCCEEDED(pDlg->GetOptions(&opts))) {
        pDlg->SetOptions(opts | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_FILEMUSTEXIST | FOS_NODEREFERENCELINKS);
    }
    pDlg->SetTitle(title.c_str());

    static const COMDLG_FILTERSPEC kSpecs[] = {
        { L"所有文件 (*.*)", L"*.*" },
        { L"插件与快捷方式 (*.dll;*.py;*.exe;*.lnk)", L"*.dll;*.py;*.pyw;*.exe;*.lnk;*.bat;*.cmd" }
    };
    pDlg->SetFileTypes(_countof(kSpecs), kSpecs);

    std::wstring folderChosen;
    bool pickedFolder = false;
    DWORD cookie = 0;
    auto* events = new FileOrFolderEvents(pDlg, &folderChosen, &pickedFolder);
    pDlg->SetOkButtonLabel(L"打开");
    pDlg->Advise(static_cast<IFileDialogEvents*>(events), &cookie);

    bool ok = false;
    HRESULT showHr = pDlg->Show(owner);
    if (cookie != 0) pDlg->Unadvise(cookie);
    events->Release();

    if (pickedFolder && !folderChosen.empty()) {
        outPath = folderChosen;
        ok = true;
    } else if (SUCCEEDED(showHr)) {
        IShellItem* pItem = nullptr;
        if (SUCCEEDED(pDlg->GetResult(&pItem)) && pItem) {
            PWSTR psz = nullptr;
            if (SUCCEEDED(pItem->GetDisplayName(SIGDN_FILESYSPATH, &psz)) && psz) {
                outPath = psz;
                CoTaskMemFree(psz);
                ok = true;
            }
            pItem->Release();
        }
    }
    pDlg->Release();
    return ok;
}

namespace {

struct PluginMetaState {
    std::wstring defaultName;
    PluginCustomMeta meta;
    bool accepted = false;
    bool done = false;
    HWND hName = nullptr;
    HWND hIcon = nullptr;
    HFONT hFont = nullptr;
    DialogVisuals vis;
};

LRESULT CALLBACK PluginMetaDlgProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<PluginMetaState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        st = reinterpret_cast<PluginMetaState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
        st->vis.Init();
        st->vis.ApplyWindow(hwnd);
        int dpi = static_cast<int>(QueryDpiSafe(hwnd));
        auto S = [&](int v) { return MulDiv(v, dpi, 96); };
        st->hFont = CreateFontW(-MulDiv(9, dpi, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
        auto mkLbl = [&](const wchar_t* t, int y) {
            HWND h = CreateWindowExW(0, L"STATIC", t, WS_CHILD | WS_VISIBLE,
                                     S(18), S(y), S(380), S(18), hwnd, nullptr, cs->hInstance, nullptr);
            SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(st->hFont), TRUE);
        };
        int y = 14;
        std::wstring nameHint = L"显示名称（留空则使用默认：" + st->defaultName + L"）";
        mkLbl(nameHint.c_str(), y); y += 20;
        st->hName = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", st->meta.customName.c_str(),
                                    WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                    S(18), S(y), S(380), S(26), hwnd, reinterpret_cast<HMENU>(7001), cs->hInstance, nullptr);
        SendMessageW(st->hName, WM_SETFONT, reinterpret_cast<WPARAM>(st->hFont), TRUE);
        y += 36;
        mkLbl(L"自定义图标（支持 .ico / .png / .jpg / .bmp / .exe，留空用默认）", y); y += 20;
        st->hIcon = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", st->meta.customIconPath.c_str(),
                                    WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                    S(18), S(y), S(240), S(26), hwnd, reinterpret_cast<HMENU>(7002), cs->hInstance, nullptr);
        SendMessageW(st->hIcon, WM_SETFONT, reinterpret_cast<WPARAM>(st->hFont), TRUE);
        HWND hBrowse = CreateWindowExW(0, L"BUTTON", L"浏览", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                       S(264), S(y), S(64), S(26), hwnd, reinterpret_cast<HMENU>(7003), cs->hInstance, nullptr);
        HWND hClear = CreateWindowExW(0, L"BUTTON", L"清除", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                      S(334), S(y), S(64), S(26), hwnd, reinterpret_cast<HMENU>(7004), cs->hInstance, nullptr);
        SendMessageW(hBrowse, WM_SETFONT, reinterpret_cast<WPARAM>(st->hFont), TRUE);
        SendMessageW(hClear, WM_SETFONT, reinterpret_cast<WPARAM>(st->hFont), TRUE);
        y += 42;
        HWND hOk = CreateWindowExW(0, L"BUTTON", L"确定", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                                   S(234), S(y), S(78), S(28), hwnd, reinterpret_cast<HMENU>(7006), cs->hInstance, nullptr);
        HWND hCancel = CreateWindowExW(0, L"BUTTON", L"取消", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                       S(320), S(y), S(78), S(28), hwnd, reinterpret_cast<HMENU>(7007), cs->hInstance, nullptr);
        SendMessageW(hOk, WM_SETFONT, reinterpret_cast<WPARAM>(st->hFont), TRUE);
        SendMessageW(hCancel, WM_SETFONT, reinterpret_cast<WPARAM>(st->hFont), TRUE);

        SIZE sz = CalcWindowSizeForClientDip(416, y + 28 + 18,
                                             static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE)),
                                             static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE)),
                                             static_cast<UINT>(dpi));
        SetWindowPos(hwnd, nullptr, 0, 0, sz.cx, sz.cy, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        SetFocus(st->hName);
        return 0;
    }
    case WM_ERASEBKGND:
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORBTN: {
        LRESULT res = 0;
        if (st && st->vis.HandleThemeMsg(hwnd, msg, wParam, res)) return res;
        break;
    }
    case WM_COMMAND: {
        int id = LOWORD(wParam);
        if (id == 7003 && st) {
            std::wstring picked;
            if (Dialogs::BrowseForFile(hwnd, L"选择插件图标",
                                       L"图标与图片 (*.ico;*.png;*.jpg;*.bmp;*.exe)\0*.ico;*.png;*.jpg;*.bmp;*.exe\0所有文件 (*.*)\0*.*\0",
                                       picked) && !picked.empty()) {
                SetWindowTextW(st->hIcon, picked.c_str());
            }
            return 0;
        }
        if (id == 7004 && st) {
            SetWindowTextW(st->hIcon, L"");
            return 0;
        }
        if ((id == 7006 || id == IDOK) && st) {
            st->meta.customName = ReadEditText(st->hName);
            st->meta.customIconPath = ReadEditText(st->hIcon);
            st->accepted = true;
            st->done = true;
            DestroyWindow(hwnd);
            return 0;
        }
        if ((id == 7007 || id == IDCANCEL) && st) {
            st->done = true;
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    }
    case WM_CLOSE:
        if (st) st->done = true;
        DestroyWindow(hwnd);
        return 0;
    case WM_DPICHANGED:
        HandleDialogDpiChanged(hwnd, lParam);
        return 0;
    case WM_DESTROY:
        if (st) {
            if (st->hFont) { DeleteObject(st->hFont); st->hFont = nullptr; }
            st->vis.Destroy();
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

bool Dialogs::EditPluginAppearance(HWND owner, const std::wstring& defaultName, PluginCustomMeta& inOutMeta) {
    static const wchar_t* kCls = L"YGLauncherPluginMetaDlg";
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    if (!GetClassInfoExW(hInst, kCls, &wc)) {
        wc.lpfnWndProc = PluginMetaDlgProc;
        wc.hInstance = hInst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr;
        wc.lpszClassName = kCls;
        RegisterClassExW(&wc);
    }

    UINT dpi = QueryDpiSafe(owner);
    DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE;
    DWORD exStyle = WS_EX_DLGMODALFRAME | WS_EX_TOPMOST;
    SIZE sz = CalcWindowSizeForClientDip(416, 178, style, exStyle, dpi);
    int x = CW_USEDEFAULT, y = CW_USEDEFAULT;
    if (owner && IsWindow(owner)) {
        RECT orc = {};
        GetWindowRect(owner, &orc);
        x = orc.left + ((orc.right - orc.left) - sz.cx) / 2;
        y = orc.top + ((orc.bottom - orc.top) - sz.cy) / 2;
    }

    PluginMetaState state;
    state.defaultName = defaultName;
    state.meta = inOutMeta;
    if (owner) EnableWindow(owner, FALSE);
    HWND hwnd = CreateWindowExW(exStyle, kCls, L"插件设置", style, x, y, sz.cx, sz.cy, owner, nullptr, hInst, &state);
    MSG msg = {};
    while (!state.done && IsWindow(hwnd) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) {
            SendMessageW(hwnd, WM_COMMAND, 7007, 0);
            continue;
        }
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (owner) { EnableWindow(owner, TRUE); SetForegroundWindow(owner); }
    if (state.accepted) { inOutMeta = std::move(state.meta); return true; }
    return false;
}

// ==================== 通用带图标批量勾选弹窗（添加系统功能 / 从开始菜单添加） ====================
namespace {

struct ChecklistDlgState {
    std::wstring headerHint;
    bool showSearchBox = false;
    const std::vector<Dialogs::ChecklistCandidate>* candidates = nullptr;
    std::vector<bool> checked;
    std::vector<size_t> visibleIndices;
    std::vector<int> candidateIconIdx;
    bool populating = false;
    bool accepted = false;
    bool done = false;

    HWND hSearch = nullptr;
    HWND hList = nullptr;
    HWND hFooter = nullptr;
    HFONT hFont = nullptr;
    HIMAGELIST hImgList = nullptr;
    DialogVisuals vis;
    std::shared_ptr<std::atomic<bool>> alive;
};

constexpr int kChkIdSearch = 8001;
constexpr int kChkIdList = 8002;
constexpr int kChkIdOk = 8003;
constexpr int kChkIdCancel = 8004;
constexpr UINT kMsgChecklistIconBatch = WM_APP + 210;

struct IconBatchItem {
    size_t idx = 0;
    HICON hIcon = nullptr;
};

HICON ExtractSmallIconFromSpec(const std::wstring& ip) {
    if (ip.empty()) return nullptr;
    size_t comma = ip.rfind(L',');
    if (comma != std::wstring::npos && comma + 1 < ip.size()) {
        std::wstring filePart = ip.substr(0, comma);
        std::wstring idxPart = ip.substr(comma + 1);
        wchar_t* endPtr = nullptr;
        long iconIdx = wcstol(idxPart.c_str(), &endPtr, 10);
        if (endPtr && *endPtr == L'\0') {
            HICON hSmall = nullptr;
            if (ExtractIconExW(filePart.c_str(), static_cast<int>(iconIdx), nullptr, &hSmall, 1) > 0 && hSmall) {
                return hSmall;
            }
        }
    }
    SHFILEINFOW sfi = {};
    if (SHGetFileInfoW(ip.c_str(), 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_SMALLICON) && sfi.hIcon) {
        return sfi.hIcon;
    }
    return nullptr;
}

void UpdateChecklistFooter(ChecklistDlgState* st) {
    if (!st || !st->hFooter || !st->candidates) return;
    size_t selCount = 0;
    for (bool b : st->checked) {
        if (b) ++selCount;
    }
    std::wstring msg = L"共 " + std::to_wstring(st->candidates->size()) + L" 项";
    if (selCount > 0) msg += L"，已勾选 " + std::to_wstring(selCount) + L" 项";
    else msg += L"，勾选后添加";
    SetWindowTextW(st->hFooter, msg.c_str());
}

void PopulateChecklistView(ChecklistDlgState* st, const std::wstring& filter) {
    if (!st || !st->hList || !st->candidates) return;
    st->populating = true;
    SendMessageW(st->hList, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(st->hList);
    st->visibleIndices.clear();

    std::wstring q = filter;
    std::transform(q.begin(), q.end(), q.begin(), [](wchar_t c) {
        return static_cast<wchar_t>(std::towlower(c));
    });

    const auto& list = *st->candidates;
    for (size_t i = 0; i < list.size(); ++i) {
        if (!q.empty()) {
            std::wstring low = list[i].label;
            std::transform(low.begin(), low.end(), low.begin(), [](wchar_t c) {
                return static_cast<wchar_t>(std::towlower(c));
            });
            if (low.find(q) == std::wstring::npos &&
                PinyinHelper::GetInitialsLower(list[i].label).find(q) == std::wstring::npos) {
                continue;
            }
        }
        int row = static_cast<int>(st->visibleIndices.size());
        st->visibleIndices.push_back(i);

        LVITEMW lvi = {};
        lvi.mask = LVIF_TEXT | LVIF_IMAGE | LVIF_PARAM;
        lvi.iItem = row;
        lvi.pszText = const_cast<LPWSTR>(list[i].label.c_str());
        lvi.iImage = (i < st->candidateIconIdx.size()) ? st->candidateIconIdx[i] : 0;
        lvi.lParam = static_cast<LPARAM>(i);
        ListView_InsertItem(st->hList, &lvi);
        ListView_SetCheckState(st->hList, row, st->checked[i] ? TRUE : FALSE);
    }

    SendMessageW(st->hList, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(st->hList, nullptr, TRUE);
    st->populating = false;
    UpdateChecklistFooter(st);
}

LRESULT CALLBACK ChecklistDlgProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<ChecklistDlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        st = reinterpret_cast<ChecklistDlgState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
        st->vis.Init();
        st->vis.ApplyWindow(hwnd);
        st->alive = std::make_shared<std::atomic<bool>>(true);

        int dpi = static_cast<int>(QueryDpiSafe(hwnd));
        auto S = [&](int v) { return MulDiv(v, dpi, 96); };
        st->hFont = CreateFontW(-MulDiv(9, dpi, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");

        int y = 14;
        if (st->showSearchBox) {
            st->hSearch = CreateWindowExW(
                WS_EX_CLIENTEDGE, L"EDIT", L"",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                S(18), S(y), S(424), S(28), hwnd,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(kChkIdSearch)), cs->hInstance, nullptr);
            SendMessageW(st->hSearch, WM_SETFONT, reinterpret_cast<WPARAM>(st->hFont), TRUE);
            SendMessageW(st->hSearch, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"输入程序名称或拼音首字母搜索..."));
            y += 38;
        } else if (!st->headerHint.empty()) {
            HWND hHint = CreateWindowExW(0, L"STATIC", st->headerHint.c_str(),
                                         WS_CHILD | WS_VISIBLE,
                                         S(18), S(y), S(424), S(20), hwnd, nullptr, cs->hInstance, nullptr);
            SendMessageW(hHint, WM_SETFONT, reinterpret_cast<WPARAM>(st->hFont), TRUE);
            y += 28;
        }

        int listH = 380;
        st->hList = CreateWindowExW(
            WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_NOCOLUMNHEADER | LVS_SHOWSELALWAYS,
            S(18), S(y), S(424), S(listH), hwnd,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(kChkIdList)), cs->hInstance, nullptr);
        SendMessageW(st->hList, WM_SETFONT, reinterpret_cast<WPARAM>(st->hFont), TRUE);
        ListView_SetExtendedListViewStyle(
            st->hList, LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
        ListView_SetBkColor(st->hList, st->vis.editBg);
        ListView_SetTextBkColor(st->hList, st->vis.editBg);
        ListView_SetTextColor(st->hList, st->vis.text);

        LVCOLUMNW col = {};
        col.mask = LVCF_WIDTH;
        col.cx = S(396);
        ListView_InsertColumn(st->hList, 0, &col);

        // 构建小图标 ImageList（<=30 项直接提取；>30 项如开始菜单改为后台异步加载，弹窗 0ms 秒开）
        int iconPx = std::max(16, S(18));
        st->hImgList = ImageList_Create(iconPx, iconPx, ILC_COLOR32 | ILC_MASK, 32, 64);
        HICON hDefIcon = LoadIconW(nullptr, IDI_APPLICATION);
        ImageList_AddIcon(st->hImgList, hDefIcon);

        st->candidateIconIdx.assign(st->candidates->size(), 0);
        if (st->candidates->size() <= 30) {
            for (size_t i = 0; i < st->candidates->size(); ++i) {
                HICON hExtracted = ExtractSmallIconFromSpec((*st->candidates)[i].iconPath);
                if (hExtracted) {
                    int imgIdx = ImageList_AddIcon(st->hImgList, hExtracted);
                    if (imgIdx >= 0) st->candidateIconIdx[i] = imgIdx;
                    DestroyIcon(hExtracted);
                }
            }
        } else {
            std::vector<std::wstring> iconPaths;
            iconPaths.reserve(st->candidates->size());
            for (const auto& c : *st->candidates) iconPaths.push_back(c.iconPath);
            auto alive = st->alive;
            std::thread([hwnd, alive, paths = std::move(iconPaths)]() {
                CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
                auto* batch = new std::vector<IconBatchItem>();
                batch->reserve(16);
                auto flush = [&]() {
                    if (batch->empty()) return;
                    if (!alive->load() || !IsWindow(hwnd) ||
                        !PostMessageW(hwnd, kMsgChecklistIconBatch, 0, reinterpret_cast<LPARAM>(batch))) {
                        for (auto& it : *batch) {
                            if (it.hIcon) DestroyIcon(it.hIcon);
                        }
                        delete batch;
                    }
                    batch = new std::vector<IconBatchItem>();
                    batch->reserve(16);
                };
                for (size_t i = 0; i < paths.size(); ++i) {
                    if (!alive->load()) break;
                    HICON hIc = ExtractSmallIconFromSpec(paths[i]);
                    if (hIc) {
                        batch->push_back({ i, hIc });
                        if (batch->size() >= 16) flush();
                    }
                }
                flush();
                delete batch;
                CoUninitialize();
            }).detach();
        }
        ListView_SetImageList(st->hList, st->hImgList, LVSIL_SMALL);

        y += listH + 14;
        st->hFooter = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE,
                                      S(18), S(y + 5), S(240), S(20), hwnd, nullptr, cs->hInstance, nullptr);
        SendMessageW(st->hFooter, WM_SETFONT, reinterpret_cast<WPARAM>(st->hFont), TRUE);

        HWND hOk = CreateWindowExW(0, L"BUTTON", L"添加",
                                   WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                                   S(276), S(y), S(78), S(30), hwnd,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(kChkIdOk)), cs->hInstance, nullptr);
        HWND hCancel = CreateWindowExW(0, L"BUTTON", L"取消",
                                       WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                       S(364), S(y), S(78), S(30), hwnd,
                                       reinterpret_cast<HMENU>(static_cast<INT_PTR>(kChkIdCancel)), cs->hInstance, nullptr);
        SendMessageW(hOk, WM_SETFONT, reinterpret_cast<WPARAM>(st->hFont), TRUE);
        SendMessageW(hCancel, WM_SETFONT, reinterpret_cast<WPARAM>(st->hFont), TRUE);

        // 严格按最终控件底边反算客户区 + 标题栏外框尺寸（规则第 10 条）
        int finalClientHDip = y + 30 + 18;
        SIZE exactSz = CalcWindowSizeForClientDip(460, finalClientHDip,
                                                  static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE)),
                                                  static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE)),
                                                  static_cast<UINT>(dpi));
        SetWindowPos(hwnd, nullptr, 0, 0, exactSz.cx, exactSz.cy, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);

        PopulateChecklistView(st, L"");
        SetFocus(st->hSearch ? st->hSearch : st->hList);
        return 0;
    }
    case kMsgChecklistIconBatch: {
        auto* batch = reinterpret_cast<std::vector<IconBatchItem>*>(lParam);
        if (batch) {
            if (st && st->hImgList && st->hList) {
                bool anyVisibleUpdated = false;
                for (auto& it : *batch) {
                    if (it.hIcon) {
                        int imgIdx = ImageList_AddIcon(st->hImgList, it.hIcon);
                        DestroyIcon(it.hIcon);
                        if (imgIdx >= 0 && it.idx < st->candidateIconIdx.size()) {
                            st->candidateIconIdx[it.idx] = imgIdx;
                            for (size_t row = 0; row < st->visibleIndices.size(); ++row) {
                                if (st->visibleIndices[row] == it.idx) {
                                    LVITEMW lvi = {};
                                    lvi.mask = LVIF_IMAGE;
                                    lvi.iItem = static_cast<int>(row);
                                    lvi.iImage = imgIdx;
                                    ListView_SetItem(st->hList, &lvi);
                                    anyVisibleUpdated = true;
                                    break;
                                }
                            }
                        }
                    }
                }
                if (anyVisibleUpdated) InvalidateRect(st->hList, nullptr, FALSE);
            } else {
                for (auto& it : *batch) {
                    if (it.hIcon) DestroyIcon(it.hIcon);
                }
            }
            delete batch;
        }
        return 0;
    }
    case WM_ERASEBKGND:
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORBTN: {
        LRESULT res = 0;
        if (st && st->vis.HandleThemeMsg(hwnd, msg, wParam, res, msg == WM_CTLCOLORSTATIC)) return res;
        break;
    }
    case WM_NOTIFY: {
        auto* nm = reinterpret_cast<NMHDR*>(lParam);
        if (st && nm && nm->idFrom == kChkIdList) {
            if (nm->code == LVN_ITEMCHANGED && !st->populating) {
                auto* nmlv = reinterpret_cast<NMLISTVIEW*>(lParam);
                if ((nmlv->uChanged & LVIF_STATE) &&
                    ((nmlv->uNewState ^ nmlv->uOldState) & LVIS_STATEIMAGEMASK)) {
                    size_t origIdx = static_cast<size_t>(nmlv->lParam);
                    if (origIdx < st->checked.size()) {
                        st->checked[origIdx] = (ListView_GetCheckState(st->hList, nmlv->iItem) != FALSE);
                        UpdateChecklistFooter(st);
                    }
                }
            } else if (nm->code == NM_CLICK) {
                // 点击整行文字时也方便切换勾选状态
                auto* nma = reinterpret_cast<NMITEMACTIVATE*>(lParam);
                if (nma->iItem >= 0) {
                    LVHITTESTINFO hti = {};
                    hti.pt = nma->ptAction;
                    ListView_HitTest(st->hList, &hti);
                    if (!(hti.flags & LVHT_ONITEMSTATEICON)) {
                        BOOL cur = ListView_GetCheckState(st->hList, nma->iItem);
                        ListView_SetCheckState(st->hList, nma->iItem, !cur);
                    }
                }
            }
        }
        return 0;
    }
    case WM_COMMAND: {
        int id = LOWORD(wParam);
        if (id == kChkIdSearch && HIWORD(wParam) == EN_CHANGE && st && st->hSearch) {
            PopulateChecklistView(st, ReadEditText(st->hSearch));
            return 0;
        }
        if ((id == kChkIdOk || id == IDOK) && st) {
            st->accepted = true;
            st->done = true;
            DestroyWindow(hwnd);
            return 0;
        }
        if ((id == kChkIdCancel || id == IDCANCEL) && st) {
            st->done = true;
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    }
    case WM_CLOSE:
        if (st) st->done = true;
        DestroyWindow(hwnd);
        return 0;
    case WM_DPICHANGED:
        HandleDialogDpiChanged(hwnd, lParam);
        return 0;
    case WM_DESTROY: {
        // 排空已入队但尚未处理的异步图标批次消息，防止 HICON 与堆内存泄漏
        MSG pending = {};
        while (PeekMessageW(&pending, hwnd, kMsgChecklistIconBatch, kMsgChecklistIconBatch, PM_REMOVE)) {
            auto* batch = reinterpret_cast<std::vector<IconBatchItem>*>(pending.lParam);
            if (batch) {
                for (auto& it : *batch) {
                    if (it.hIcon) DestroyIcon(it.hIcon);
                }
                delete batch;
            }
        }
        if (st) {
            if (st->alive) st->alive->store(false);
            if (st->hImgList) { ImageList_Destroy(st->hImgList); st->hImgList = nullptr; }
            if (st->hFont) { DeleteObject(st->hFont); st->hFont = nullptr; }
            st->vis.Destroy();
        }
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

bool Dialogs::PickChecklistItems(HWND owner,
                                 const std::wstring& title,
                                 const std::wstring& headerHint,
                                 bool showSearchBox,
                                 const std::vector<ChecklistCandidate>& candidates,
                                 std::vector<size_t>& outSelectedIndices) {
    static const wchar_t* kCls = L"YGLauncherChecklistDlg";
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    if (!GetClassInfoExW(hInst, kCls, &wc)) {
        wc.lpfnWndProc = ChecklistDlgProc;
        wc.hInstance = hInst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH));
        wc.lpszClassName = kCls;
        RegisterClassExW(&wc);
    }

    UINT dpi = QueryDpiSafe(owner);
    DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE;
    DWORD exStyle = WS_EX_DLGMODALFRAME | WS_EX_TOPMOST;
    SIZE sz = CalcWindowSizeForClientDip(460, showSearchBox ? 494 : 484, style, exStyle, dpi);
    int x = CW_USEDEFAULT, y = CW_USEDEFAULT;
    if (owner && IsWindow(owner)) {
        RECT orc = {};
        GetWindowRect(owner, &orc);
        x = orc.left + ((orc.right - orc.left) - sz.cx) / 2;
        y = orc.top + ((orc.bottom - orc.top) - sz.cy) / 2;
    }

    ChecklistDlgState state;
    state.headerHint = headerHint;
    state.showSearchBox = showSearchBox;
    state.candidates = &candidates;
    state.checked.assign(candidates.size(), false);

    if (owner) EnableWindow(owner, FALSE);
    HWND hwnd = CreateWindowExW(exStyle, kCls, title.c_str(), style, x, y, sz.cx, sz.cy, owner, nullptr, hInst, &state);
    MSG msg = {};
    while (!state.done && IsWindow(hwnd) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) {
            SendMessageW(hwnd, WM_COMMAND, kChkIdCancel, 0);
            continue;
        }
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (owner) { EnableWindow(owner, TRUE); SetForegroundWindow(owner); }

    outSelectedIndices.clear();
    if (state.accepted) {
        for (size_t i = 0; i < state.checked.size(); ++i) {
            if (state.checked[i]) outSelectedIndices.push_back(i);
        }
        return !outSelectedIndices.empty();
    }
    return false;
}

} // namespace sonic
