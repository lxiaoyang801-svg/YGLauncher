// YGLauncher 原生 DLL 插件：一键桌面整理（方案 A：同盘隔离收纳箱 + IFolderView 坐标还原 + bakdesk 归档）
#include "LauncherPluginAPI.h"

#include <d2d1.h>
#include <dwrite.h>
#include <dwmapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <exdisp.h>
#include <shobjidl.h>
#include <shellapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

// ==================== 全局状态 ====================

HINSTANCE g_hInst = nullptr;
SonicHostAPI g_host = {};
std::wstring g_dataDir;
HWND g_workerHwnd = nullptr;
HWND g_toastHwnd = nullptr;

std::atomic<bool> g_tidyBusy{ false };
HANDLE g_cancelEvent = nullptr;
std::thread g_tidyThread;

constexpr const wchar_t* kToastWndCls  = L"YGDesktopTidyToastWnd";
constexpr const wchar_t* kWorkerWndCls = L"YGDesktopTidyWorkerWnd";
constexpr UINT kMsgTidyDone = WM_APP + 260;

bool g_isDark = false;
uint8_t g_alpha = 255;
UINT g_dpi = 96;

std::wstring g_toastTitle;
std::wstring g_toastDetail;
bool g_toastIsHiddenState = false;

ComPtr<ID2D1Factory> g_d2dFactory;
ComPtr<IDWriteFactory> g_dwriteFactory;
ComPtr<IDWriteTextFormat> g_fmtTitle;
ComPtr<IDWriteTextFormat> g_fmtDetail;
ComPtr<ID2D1HwndRenderTarget> g_rt;
ComPtr<ID2D1SolidColorBrush> g_brush;

constexpr UINT_PTR kTimerToastClose      = 301;
constexpr UINT_PTR kTimerRestorePos      = 302;
constexpr UINT_PTR kTimerIdleTrim        = 303;
constexpr UINT_PTR kTimerRestorePosFinal = 304;
int g_restorePosPollTries = 0;
size_t g_restoreLastMatched = 0;
int g_restoreStableTicks = 0;

struct IconPosItem {
    std::wstring name;
    int x = 0;
    int y = 0;
};

struct SysIconOrigState {
    std::wstring clsid;
    int origValue = -1; // -1 表示原注册表中无此键值
};

struct TidyState {
    bool isHidden = false;
    std::wstring desktopDir;
    std::wstring vaultDir;
    std::wstring publicDesktopDir;
    std::wstring publicVaultDir;
    std::vector<std::wstring> movedItems;
    std::vector<std::wstring> skippedItems;
    std::vector<std::wstring> publicSkippedItems;
    std::vector<SysIconOrigState> sysIconStates;
    std::vector<IconPosItem> iconPositions;
};

std::vector<IconPosItem> g_pendingRestorePositions;

struct PendingTidyUiResult {
    std::wstring title;
    std::wstring detail;
    bool isHiddenState = false;
    bool scheduleRestorePos = false;
    std::vector<IconPosItem> restorePositions;
};
std::mutex g_uiResultMutex;
PendingTidyUiResult g_uiResult;

// ==================== 基础工具函数 ====================

float DipToPx(float dip) { return dip * static_cast<float>(g_dpi) / 96.0f; }

UINT QueryDpiForHwnd(HWND hwnd) {
    HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
    if (hUser32) {
        using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
        auto fn = reinterpret_cast<GetDpiForWindowFn>(GetProcAddress(hUser32, "GetDpiForWindow"));
        if (fn && hwnd) {
            UINT d = fn(hwnd);
            if (d >= 96) return d;
        }
    }
    return 96;
}

std::wstring ToLowerW(std::wstring s) {
    for (auto& ch : s) {
        if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
    return s;
}

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int sz = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (sz <= 0) return {};
    std::string out(static_cast<size_t>(sz), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &out[0], sz, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int sz = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (sz <= 0) return {};
    std::wstring out(static_cast<size_t>(sz), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &out[0], sz);
    return out;
}

std::wstring JoinPath(const std::wstring& dir, const std::wstring& name) {
    if (dir.empty()) return name;
    if (dir.back() == L'\\' || dir.back() == L'/') return dir + name;
    return dir + L"\\" + name;
}

bool PathExistsW(const std::wstring& p) {
    return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool IsIgnoredSystemDesktopFile(const std::wstring& name) {
    return name == L"." || name == L".." || _wcsicmp(name.c_str(), L"desktop.ini") == 0;
}

std::wstring GetDesktopDir() {
    PWSTR p = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &p)) && p) {
        std::wstring res(p);
        CoTaskMemFree(p);
        return res;
    }
    return {};
}

std::wstring GetPublicDesktopDir() {
    PWSTR p = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_PublicDesktop, 0, nullptr, &p)) && p) {
        std::wstring res(p);
        CoTaskMemFree(p);
        return res;
    }
    return {};
}

std::wstring ResolvePublicVaultDir(const std::wstring& publicDesktopDir) {
    size_t slash = publicDesktopDir.find_last_of(L"\\/");
    if (slash != std::wstring::npos && slash > 2) {
        return JoinPath(publicDesktopDir.substr(0, slash), L".yg_desktop_public_vault");
    }
    return L"C:\\Users\\Public\\.yg_desktop_public_vault";
}

bool IsCurrentProcessElevated() {
    HANDLE hToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hToken)) return false;
    TOKEN_ELEVATION elev = {};
    DWORD len = 0;
    bool elevated = GetTokenInformation(hToken, TokenElevation, &elev, sizeof(elev), &len) &&
                    (elev.TokenIsElevated != 0);
    CloseHandle(hToken);
    return elevated;
}

std::wstring GetSelfDllPath() {
    HMODULE hSelf = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&GetSelfDllPath), &hSelf) || !hSelf) {
        return {};
    }
    wchar_t buf[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(hSelf, buf, MAX_PATH);
    return (n > 0 && n < MAX_PATH) ? std::wstring(buf, n) : std::wstring();
}

// 通过系统 rundll32.exe 提权调用本插件自身导出的 RunTidyPublicHelperW（完全自包含，不耦合主程序、零黑框）
bool RunElevatedSelfHelper(const std::wstring& args) {
    std::wstring dllPath = GetSelfDllPath();
    if (dllPath.empty()) return false;

    wchar_t sysDir[MAX_PATH] = {};
    if (GetSystemDirectoryW(sysDir, MAX_PATH) == 0) return false;
    std::wstring rundll = JoinPath(sysDir, L"rundll32.exe");
    // 注意：rundll32 必须传不带 W 的基础名，系统才会自动匹配导出函数 RunTidyPublicHelperW 并传宽字符参数
    std::wstring params = L"\"" + dllPath + L"\",RunTidyPublicHelper " + args;

    SHELLEXECUTEINFOW sei = {};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    sei.lpVerb = L"runas";
    sei.lpFile = rundll.c_str();
    sei.lpParameters = params.c_str();
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei)) {
        return false; // 用户取消 UAC 或执行失败
    }
    if (sei.hProcess) {
        if (g_cancelEvent) {
            HANDLE waits[2] = { g_cancelEvent, sei.hProcess };
            WaitForMultipleObjects(2, waits, FALSE, 15000);
        } else {
            WaitForSingleObject(sei.hProcess, 15000);
        }
        CloseHandle(sei.hProcess);
    }
    return true;
}

// ==================== 系统虚拟图标（此电脑/回收站/控制面板/网络/用户文件） ====================

constexpr const wchar_t* kHideSysIconsRegPath =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\HideDesktopIcons\\NewStartPanel";

const wchar_t* kSystemDesktopIconClsids[] = {
    L"{20D04FE0-3AEA-1069-A2D8-08002B30309D}", // 此电脑
    L"{645FF040-5081-101B-9F08-00AA002F954E}", // 回收站
    L"{5399E694-6CE5-4D6C-8FCE-1D8870FDCBA0}", // 控制面板
    L"{59031a47-3f72-44a7-89c5-5595fe6b30ee}", // 用户文件
    L"{F02C1A0D-BE21-4350-88B0-7367FC96EF3C}", // 网络
};

void HideSystemDesktopIcons(std::vector<SysIconOrigState>& outOrig) {
    outOrig.clear();
    HKEY hKey = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kHideSysIconsRegPath, 0, nullptr, 0,
                        KEY_READ | KEY_WRITE, nullptr, &hKey, nullptr) != ERROR_SUCCESS) {
        return;
    }
    DWORD one = 1;
    for (const wchar_t* clsid : kSystemDesktopIconClsids) {
        SysIconOrigState rec;
        rec.clsid = clsid;
        DWORD val = 0, type = 0, cb = sizeof(val);
        if (RegQueryValueExW(hKey, clsid, nullptr, &type, reinterpret_cast<LPBYTE>(&val), &cb) == ERROR_SUCCESS &&
            type == REG_DWORD) {
            rec.origValue = static_cast<int>(val);
        } else {
            rec.origValue = -1;
        }
        outOrig.push_back(std::move(rec));
        RegSetValueExW(hKey, clsid, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&one), sizeof(one));
    }
    RegCloseKey(hKey);
}

void RestoreSystemDesktopIcons(const std::vector<SysIconOrigState>& origStates) {
    if (origStates.empty()) return;
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kHideSysIconsRegPath, 0, KEY_WRITE, &hKey) != ERROR_SUCCESS) {
        return;
    }
    for (const auto& rec : origStates) {
        if (rec.origValue < 0) {
            RegDeleteValueW(hKey, rec.clsid.c_str());
        } else {
            DWORD v = static_cast<DWORD>(rec.origValue);
            RegSetValueExW(hKey, rec.clsid.c_str(), 0, REG_DWORD, reinterpret_cast<const BYTE*>(&v), sizeof(v));
        }
    }
    RegCloseKey(hKey);
}

HWND FindDesktopDefView() {
    HWND hDefView = nullptr;
    HWND hProgman = FindWindowW(L"Progman", nullptr);
    if (hProgman) {
        hDefView = FindWindowExW(hProgman, nullptr, L"SHELLDLL_DefView", nullptr);
    }
    if (!hDefView) {
        HWND hWorker = nullptr;
        while ((hWorker = FindWindowExW(nullptr, hWorker, L"WorkerW", nullptr)) != nullptr) {
            hDefView = FindWindowExW(hWorker, nullptr, L"SHELLDLL_DefView", nullptr);
            if (hDefView) break;
        }
    }
    return hDefView;
}

HWND FindDesktopListView() {
    HWND hDefView = FindDesktopDefView();
    return hDefView ? FindWindowExW(hDefView, nullptr, L"SysListView32", nullptr) : nullptr;
}

// 即时刷新桌面视图（使系统虚拟图标与公共桌面快捷方式瞬间生效）
void RefreshDesktopView(const std::wstring& desktopDir, const std::wstring& publicDesktopDir) {
    if (!desktopDir.empty()) {
        SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW | SHCNF_FLUSH, desktopDir.c_str(), nullptr);
    }
    if (!publicDesktopDir.empty()) {
        SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW | SHCNF_FLUSH, publicDesktopDir.c_str(), nullptr);
    }
    HWND hDefView = FindDesktopDefView();
    if (hDefView) {
        // 0x7103 = Explorer 桌面视图 F5 刷新命令，使用 SendMessageTimeout 等待 Explorer 接手刷新
        DWORD_PTR res = 0;
        SendMessageTimeoutW(hDefView, WM_COMMAND, 0x7103, 0, SMTO_ABORTIFHUNG, 1000, &res);
    }
}

// 在桌面同卷选取隐藏收纳目录，确保 MoveFileExW 100% 走同盘零拷贝原子移动
std::wstring ResolveSameVolumeVaultDir(const std::wstring& desktopDir) {
    wchar_t deskDrive = (desktopDir.size() >= 2 && desktopDir[1] == L':')
                            ? static_cast<wchar_t>(towupper(desktopDir[0]))
                            : L'\0';

    // 优先使用 %LOCALAPPDATA%\YGLauncher\DesktopVault（若与桌面同盘）
    PWSTR localApp = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localApp)) && localApp) {
        std::wstring base(localApp);
        CoTaskMemFree(localApp);
        wchar_t appDrive = (base.size() >= 2 && base[1] == L':')
                               ? static_cast<wchar_t>(towupper(base[0]))
                               : L'\0';
        if (deskDrive != L'\0' && appDrive == deskDrive) {
            std::wstring ygDir = JoinPath(base, L"YGLauncher");
            CreateDirectoryW(ygDir.c_str(), nullptr);
            return JoinPath(ygDir, L"DesktopVault");
        }
    }

    // 桌面被重定向到其他盘（如 D:\Desktop）时，在桌面父目录建隐藏收纳目录保证同卷
    size_t slash = desktopDir.find_last_of(L"\\/");
    if (slash != std::wstring::npos && slash > 2) {
        return JoinPath(desktopDir.substr(0, slash), L".yg_desktop_vault");
    }
    if (deskDrive != L'\0') {
        std::wstring root;
        root.push_back(deskDrive);
        root += L":\\.yg_desktop_vault";
        return root;
    }
    return JoinPath(g_dataDir, L"DesktopVault");
}

std::wstring GetStateFilePath() {
    return JoinPath(g_dataDir, L"desktop_tidy_state.dat");
}

// ==================== 状态文件原子持久化（断电/重启可恢复） ====================

bool SaveState(const TidyState& st) {
    std::string buf;
    buf.reserve(4096);
    auto appendLine = [&](const char* tag, const std::wstring& val) {
        buf += tag;
        buf.push_back('\t');
        buf += WideToUtf8(val);
        buf.push_back('\n');
    };
    buf += st.isHidden ? "HIDDEN\t1\n" : "HIDDEN\t0\n";
    appendLine("DESKTOP", st.desktopDir);
    appendLine("VAULT", st.vaultDir);
    if (!st.publicDesktopDir.empty()) appendLine("PUBDESKTOP", st.publicDesktopDir);
    if (!st.publicVaultDir.empty()) appendLine("PUBVAULT", st.publicVaultDir);
    for (const auto& m : st.movedItems) appendLine("MOVED", m);
    for (const auto& s : st.skippedItems) appendLine("SKIPPED", s);
    for (const auto& s : st.publicSkippedItems) appendLine("PUBSKIP", s);
    for (const auto& si : st.sysIconStates) {
        buf += "SYSICON\t" + std::to_string(si.origValue) + "\t" + WideToUtf8(si.clsid) + "\n";
    }
    for (const auto& p : st.iconPositions) {
        buf += "POS\t" + std::to_string(p.x) + "\t" + std::to_string(p.y) + "\t" + WideToUtf8(p.name) + "\n";
    }

    std::wstring path = GetStateFilePath();
    std::wstring tmpPath = path + L".tmp";
    HANDLE hFile = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    BOOL ok = WriteFile(hFile, buf.data(), static_cast<DWORD>(buf.size()), &written, nullptr) &&
              written == static_cast<DWORD>(buf.size());
    BOOL flushed = ok ? FlushFileBuffers(hFile) : FALSE;
    CloseHandle(hFile);
    if (!ok || !flushed) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    return MoveFileExW(tmpPath.c_str(), path.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
}

bool LoadState(TidyState& out) {
    out = {};
    HANDLE hFile = CreateFileW(GetStateFilePath().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER sz = {};
    if (!GetFileSizeEx(hFile, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 8 * 1024 * 1024) {
        CloseHandle(hFile);
        return false;
    }
    std::string raw(static_cast<size_t>(sz.QuadPart), '\0');
    DWORD read = 0;
    BOOL ok = ReadFile(hFile, &raw[0], static_cast<DWORD>(raw.size()), &read, nullptr);
    CloseHandle(hFile);
    if (!ok || read == 0) return false;
    raw.resize(read);

    size_t pos = 0;
    while (pos < raw.size()) {
        size_t nl = raw.find('\n', pos);
        if (nl == std::string::npos) nl = raw.size();
        std::string line = raw.substr(pos, nl - pos);
        pos = nl + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;

        size_t t1 = line.find('\t');
        if (t1 == std::string::npos) continue;
        std::string tag = line.substr(0, t1);
        std::string rest = line.substr(t1 + 1);

        if (tag == "HIDDEN") {
            out.isHidden = (rest == "1");
        } else if (tag == "DESKTOP") {
            out.desktopDir = Utf8ToWide(rest);
        } else if (tag == "VAULT") {
            out.vaultDir = Utf8ToWide(rest);
        } else if (tag == "PUBDESKTOP") {
            out.publicDesktopDir = Utf8ToWide(rest);
        } else if (tag == "PUBVAULT") {
            out.publicVaultDir = Utf8ToWide(rest);
        } else if (tag == "MOVED") {
            out.movedItems.push_back(Utf8ToWide(rest));
        } else if (tag == "SKIPPED") {
            out.skippedItems.push_back(Utf8ToWide(rest));
        } else if (tag == "PUBSKIP") {
            out.publicSkippedItems.push_back(Utf8ToWide(rest));
        } else if (tag == "SYSICON") {
            size_t t2 = rest.find('\t');
            if (t2 != std::string::npos) {
                SysIconOrigState rec;
                rec.origValue = std::atoi(rest.substr(0, t2).c_str());
                rec.clsid = Utf8ToWide(rest.substr(t2 + 1));
                if (!rec.clsid.empty()) out.sysIconStates.push_back(std::move(rec));
            }
        } else if (tag == "POS") {
            size_t t2 = rest.find('\t');
            size_t t3 = (t2 == std::string::npos) ? std::string::npos : rest.find('\t', t2 + 1);
            if (t2 != std::string::npos && t3 != std::string::npos) {
                IconPosItem item;
                item.x = std::atoi(rest.substr(0, t2).c_str());
                item.y = std::atoi(rest.substr(t2 + 1, t3 - t2 - 1).c_str());
                item.name = Utf8ToWide(rest.substr(t3 + 1));
                if (!item.name.empty()) out.iconPositions.push_back(std::move(item));
            }
        }
    }
    return true;
}

// ==================== IFolderView 桌面图标坐标保存与还原 ====================

bool AcquireDesktopFolderView(ComPtr<IFolderView>& outView, ComPtr<IShellFolder>& outFolder) {
    ComPtr<IShellWindows> shellWindows;
    if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER,
                                IID_PPV_ARGS(&shellWindows)))) {
        return false;
    }

    VARIANT vtEmpty = {};
    VariantInit(&vtEmpty);
    long hwnd = 0;
    ComPtr<IDispatch> disp;
    if (FAILED(shellWindows->FindWindowSW(&vtEmpty, &vtEmpty, SWC_DESKTOP, &hwnd,
                                          SWFO_NEEDDISPATCH, &disp)) || !disp) {
        return false;
    }

    ComPtr<IServiceProvider> sp;
    if (FAILED(disp.As(&sp))) return false;

    ComPtr<IShellBrowser> browser;
    if (FAILED(sp->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&browser)))) return false;

    ComPtr<IShellView> shellView;
    if (FAILED(browser->QueryActiveShellView(&shellView))) return false;

    if (FAILED(shellView.As(&outView))) return false;
    if (FAILED(outView->GetFolder(IID_PPV_ARGS(&outFolder)))) return false;
    return true;
}

std::wstring GetPidlFileName(IShellFolder* folder, PCUITEMID_CHILD pidl) {
    STRRET str = {};
    if (FAILED(folder->GetDisplayNameOf(pidl, SHGDN_INFOLDER | SHGDN_FORPARSING, &str))) {
        return {};
    }
    PWSTR buf = nullptr;
    if (FAILED(StrRetToStrW(&str, pidl, &buf)) || !buf) return {};
    std::wstring name(buf);
    CoTaskMemFree(buf);
    return name;
}

std::vector<IconPosItem> CaptureDesktopIconPositions() {
    std::vector<IconPosItem> result;
    ComPtr<IFolderView> view;
    ComPtr<IShellFolder> folder;
    if (!AcquireDesktopFolderView(view, folder)) return result;

    ComPtr<IEnumIDList> enumerator;
    if (FAILED(view->Items(SVGIO_ALLVIEW, IID_PPV_ARGS(&enumerator))) || !enumerator) return result;

    PITEMID_CHILD pidl = nullptr;
    ULONG fetched = 0;
    while (enumerator->Next(1, &pidl, &fetched) == S_OK && fetched == 1) {
        POINT pt = {};
        if (SUCCEEDED(view->GetItemPosition(pidl, &pt))) {
            std::wstring name = GetPidlFileName(folder.Get(), pidl);
            if (!name.empty()) {
                result.push_back({ std::move(name), pt.x, pt.y });
            }
        }
        CoTaskMemFree(pidl);
        pidl = nullptr;
    }
    return result;
}

bool IsDesktopAutoArrangeEnabled() {
    ComPtr<IFolderView> view;
    ComPtr<IShellFolder> folder;
    if (!AcquireDesktopFolderView(view, folder)) return false;
    ComPtr<IFolderView2> view2;
    if (FAILED(view.As(&view2))) return false;
    DWORD flags = 0;
    if (FAILED(view2->GetCurrentFolderFlags(&flags))) return false;
    return (flags & FWF_AUTOARRANGE) != 0;
}

size_t CountMatchedDesktopIcons(const std::vector<IconPosItem>& saved) {
    if (saved.empty()) return 0;
    ComPtr<IFolderView> view;
    ComPtr<IShellFolder> folder;
    if (!AcquireDesktopFolderView(view, folder)) return 0;

    std::unordered_set<std::wstring> nameSet;
    nameSet.reserve(saved.size());
    for (const auto& it : saved) {
        nameSet.insert(ToLowerW(it.name));
    }

    ComPtr<IEnumIDList> enumerator;
    if (FAILED(view->Items(SVGIO_ALLVIEW, IID_PPV_ARGS(&enumerator))) || !enumerator) return 0;

    size_t matched = 0;
    PITEMID_CHILD pidl = nullptr;
    ULONG fetched = 0;
    while (enumerator->Next(1, &pidl, &fetched) == S_OK && fetched == 1) {
        std::wstring name = GetPidlFileName(folder.Get(), pidl);
        if (nameSet.find(ToLowerW(name)) != nameSet.end()) {
            ++matched;
        }
        CoTaskMemFree(pidl);
        pidl = nullptr;
    }
    return matched;
}

size_t RestoreDesktopIconPositions(const std::vector<IconPosItem>& saved, bool onlyIfDrifted = false) {
    if (saved.empty()) return 0;
    ComPtr<IFolderView> view;
    ComPtr<IShellFolder> folder;
    if (!AcquireDesktopFolderView(view, folder)) return 0;

    ComPtr<IFolderView2> view2;
    DWORD origFlags = 0;
    bool hasFlags = SUCCEEDED(view.As(&view2)) && view2 && SUCCEEDED(view2->GetCurrentFolderFlags(&origFlags));
    if (hasFlags && (origFlags & FWF_AUTOARRANGE) != 0) {
        return saved.size(); // 系统开启自动排列时，图标位置完全由系统接管
    }

    std::unordered_map<std::wstring, POINT> posMap;
    posMap.reserve(saved.size());
    for (const auto& it : saved) {
        posMap[ToLowerW(it.name)] = { it.x, it.y };
    }

    ComPtr<IEnumIDList> enumerator;
    if (FAILED(view->Items(SVGIO_ALLVIEW, IID_PPV_ARGS(&enumerator))) || !enumerator) return 0;

    std::vector<PITEMID_CHILD> pidls;
    std::vector<POINT> pts;
    bool anyDrifted = false;
    PITEMID_CHILD pidl = nullptr;
    ULONG fetched = 0;
    while (enumerator->Next(1, &pidl, &fetched) == S_OK && fetched == 1) {
        std::wstring name = GetPidlFileName(folder.Get(), pidl);
        auto it = posMap.find(ToLowerW(name));
        if (it != posMap.end()) {
            POINT curPt = {};
            if (FAILED(view->GetItemPosition(pidl, &curPt)) ||
                std::abs(curPt.x - it->second.x) > 2 ||
                std::abs(curPt.y - it->second.y) > 2) {
                anyDrifted = true;
            }
            pidls.push_back(pidl);
            pts.push_back(it->second);
        } else {
            CoTaskMemFree(pidl);
        }
        pidl = nullptr;
    }

    size_t matched = pidls.size();
    if (!pidls.empty() && (!onlyIfDrifted || anyDrifted)) {
        // 关键修复：Windows 开启「将图标与网格对齐」(FWF_SNAPTOGRID) 时，批量恢复坐标若目标格被
        // 尚未移走的图标占用，Explorer 会把图标强行弹飞到附近空位导致位置全部打乱。
        // 正确做法：临时关闭 FWF_SNAPTOGRID + 暂停重绘 -> 一次性精准落位 -> 立刻恢复 FWF_SNAPTOGRID。
        bool hadSnapToGrid = hasFlags && ((origFlags & FWF_SNAPTOGRID) != 0);
        HWND hListView = FindDesktopListView();
        if (hListView) SendMessageW(hListView, WM_SETREDRAW, FALSE, 0);
        if (hadSnapToGrid) {
            view2->SetCurrentFolderFlags(FWF_SNAPTOGRID, 0);
        }

        std::vector<PCUITEMID_CHILD> constPidls(pidls.begin(), pidls.end());
        view->SelectAndPositionItems(static_cast<UINT>(constPidls.size()),
                                     constPidls.data(), pts.data(), SVSI_POSITIONITEM);

        if (hadSnapToGrid) {
            view2->SetCurrentFolderFlags(FWF_SNAPTOGRID, FWF_SNAPTOGRID);
        }
        // 清除定位产生的全选蓝框，保持桌面清爽
        view->SelectItem(-1, SVSI_DESELECTOTHERS);
        if (hListView) {
            SendMessageW(hListView, WM_SETREDRAW, TRUE, 0);
            InvalidateRect(hListView, nullptr, TRUE);
        }
    }
    for (auto* p : pidls) CoTaskMemFree(p);
    return matched;
}

// ==================== 目录枚举与归档文件夹命名 ====================

std::vector<std::wstring> ListDirEntries(const std::wstring& dir) {
    std::vector<std::wstring> out;
    WIN32_FIND_DATAW fd = {};
    HANDLE hFind = FindFirstFileW(JoinPath(dir, L"*").c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE) return out;
    do {
        std::wstring name(fd.cFileName);
        if (!IsIgnoredSystemDesktopFile(name)) {
            out.push_back(std::move(name));
        }
    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);
    return out;
}

std::wstring CreateUniqueBackupFolderName(const std::wstring& desktopDir) {
    SYSTEMTIME st = {};
    GetLocalTime(&st);
    wchar_t dateBuf[64] = {};
    swprintf_s(dateBuf, L"bakdesk_%04u%02u%02u", st.wYear, st.wMonth, st.wDay);
    std::wstring candidate(dateBuf);
    if (!PathExistsW(JoinPath(desktopDir, candidate))) return candidate;

    wchar_t timeBuf[64] = {};
    swprintf_s(timeBuf, L"bakdesk_%04u%02u%02u_%02u%02u%02u",
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    candidate = timeBuf;
    if (!PathExistsW(JoinPath(desktopDir, candidate))) return candidate;

    for (int seq = 2; seq < 1000; ++seq) {
        std::wstring alt = candidate + L"_" + std::to_wstring(seq);
        if (!PathExistsW(JoinPath(desktopDir, alt))) return alt;
    }
    return candidate + L"_new";
}

std::wstring MakeUniqueDestPath(const std::wstring& dir, const std::wstring& name) {
    std::wstring dst = JoinPath(dir, name);
    if (!PathExistsW(dst)) return dst;
    size_t dot = name.find_last_of(L'.');
    std::wstring stem = (dot != std::wstring::npos && dot > 0) ? name.substr(0, dot) : name;
    std::wstring ext  = (dot != std::wstring::npos && dot > 0) ? name.substr(dot) : L"";
    for (int i = 1; i < 1000; ++i) {
        std::wstring alt = JoinPath(dir, stem + L"_恢复" + (i == 1 ? L"" : std::to_wstring(i)) + ext);
        if (!PathExistsW(alt)) return alt;
    }
    return dst;
}

// ==================== 精美自绘 D2D 轻提示 Toast（遵守规则 10/11/13） ====================

void ReleaseToastD2D() {
    g_brush.Reset();
    g_rt.Reset();
}

void CloseToast() {
    if (g_toastHwnd && IsWindow(g_toastHwnd)) {
        KillTimer(g_toastHwnd, kTimerToastClose);
        DestroyWindow(g_toastHwnd);
    }
    g_toastHwnd = nullptr;
    ReleaseToastD2D();
    // 关窗后 30 秒空闲温和修剪工作集（规则第 13 条）
    if (g_workerHwnd && IsWindow(g_workerHwnd)) {
        SetTimer(g_workerHwnd, kTimerIdleTrim, 30000, nullptr);
    }
}

void ApplyToastAppearance(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    BYTE alpha = static_cast<BYTE>(std::clamp<int>(g_alpha, 160, 255));
    SetLayeredWindowAttributes(hwnd, 0, alpha, LWA_ALPHA);
    InvalidateRect(hwnd, nullptr, FALSE);
}

bool EnsureToastD2D(HWND hwnd) {
    if (g_rt) return true;
    if (!g_d2dFactory) {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, g_d2dFactory.GetAddressOf()))) return false;
    }
    if (!g_dwriteFactory) {
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(g_dwriteFactory.GetAddressOf())))) return false;
    }
    if (!g_fmtTitle) {
        g_dwriteFactory->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                          DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                          13.5f, L"zh-cn", g_fmtTitle.GetAddressOf());
        if (g_fmtTitle) {
            g_fmtTitle->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            g_fmtTitle->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
    if (!g_fmtDetail) {
        g_dwriteFactory->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                          DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                          11.5f, L"zh-cn", g_fmtDetail.GetAddressOf());
        if (g_fmtDetail) {
            g_fmtDetail->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            g_fmtDetail->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
    RECT rc = {};
    GetClientRect(hwnd, &rc);
    D2D1_SIZE_U sz = D2D1::SizeU(std::max<UINT32>(1, rc.right - rc.left),
                                 std::max<UINT32>(1, rc.bottom - rc.top));
    if (FAILED(g_d2dFactory->CreateHwndRenderTarget(
            D2D1::RenderTargetProperties(),
            D2D1::HwndRenderTargetProperties(hwnd, sz, D2D1_PRESENT_OPTIONS_IMMEDIATELY),
            g_rt.GetAddressOf()))) {
        return false;
    }
    g_rt->SetDpi(static_cast<float>(g_dpi), static_cast<float>(g_dpi));
    g_rt->CreateSolidColorBrush(D2D1::ColorF(0xFFFFFF), g_brush.GetAddressOf());
    return g_brush != nullptr;
}

void PaintToast(HWND hwnd) {
    PAINTSTRUCT ps = {};
    BeginPaint(hwnd, &ps);
    if (!EnsureToastD2D(hwnd)) {
        EndPaint(hwnd, &ps);
        return;
    }
    D2D1_SIZE_F sz = g_rt->GetSize();
    uint32_t bgHex     = g_isDark ? 0x1E222Au : 0xFFFFFFu;
    uint32_t borderHex = g_isDark ? 0x3A4150u : 0xDCE3EEu;
    uint32_t accentHex = g_toastIsHiddenState ? 0x3B82F6u : 0x10B981u;
    uint32_t titleHex  = g_isDark ? 0xF3F6FCu : 0x1E293Bu;
    uint32_t detailHex = g_isDark ? 0x9CA7B8u : 0x64748Bu;

    g_rt->BeginDraw();
    g_rt->Clear(D2D1::ColorF(bgHex));

    // 左侧状态色条
    g_brush->SetColor(D2D1::ColorF(accentHex));
    g_rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(10.0f, 12.0f, 14.0f, sz.height - 12.0f), 2.0f, 2.0f),
                               g_brush.Get());

    // 标题与副标题
    g_brush->SetColor(D2D1::ColorF(titleHex));
    g_rt->DrawTextW(g_toastTitle.c_str(), static_cast<UINT32>(g_toastTitle.size()), g_fmtTitle.Get(),
                    D2D1::RectF(24.0f, 10.0f, sz.width - 14.0f, 32.0f), g_brush.Get());

    g_brush->SetColor(D2D1::ColorF(detailHex));
    g_rt->DrawTextW(g_toastDetail.c_str(), static_cast<UINT32>(g_toastDetail.size()), g_fmtDetail.Get(),
                    D2D1::RectF(24.0f, 32.0f, sz.width - 14.0f, sz.height - 10.0f), g_brush.Get());

    // 细边框
    g_brush->SetColor(D2D1::ColorF(borderHex));
    g_rt->DrawRectangle(D2D1::RectF(0.5f, 0.5f, sz.width - 0.5f, sz.height - 0.5f), g_brush.Get(), 1.0f);

    if (g_rt->EndDraw() == D2DERR_RECREATE_TARGET) {
        ReleaseToastD2D();
    }
    EndPaint(hwnd, &ps);
}

LRESULT CALLBACK ToastWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        PaintToast(hwnd);
        return 0;
    case WM_LBUTTONUP:
    case WM_RBUTTONUP:
        CloseToast();
        return 0;
    case WM_TIMER:
        if (wParam == kTimerToastClose) {
            CloseToast();
            return 0;
        }
        break;
    case WM_DPICHANGED: {
        g_dpi = std::max<UINT>(96, HIWORD(wParam));
        const auto* rc = reinterpret_cast<const RECT*>(lParam);
        if (rc) {
            SetWindowPos(hwnd, nullptr, rc->left, rc->top, rc->right - rc->left, rc->bottom - rc->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
        if (g_rt) {
            RECT cr = {};
            GetClientRect(hwnd, &cr);
            g_rt->SetDpi(static_cast<float>(g_dpi), static_cast<float>(g_dpi));
            g_rt->Resize(D2D1::SizeU(std::max<UINT32>(1, cr.right - cr.left),
                                     std::max<UINT32>(1, cr.bottom - cr.top)));
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case SONIC_PLUGIN_MSG_APPEARANCE_CHANGED:
        g_isDark = (wParam != 0);
        g_alpha = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(lParam), 60, 255));
        ApplyToastAppearance(hwnd);
        return 0;
    case WM_DESTROY:
        if (hwnd == g_toastHwnd) {
            g_toastHwnd = nullptr;
            ReleaseToastD2D();
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void ShowToast(const std::wstring& title, const std::wstring& detail, bool isHiddenState) {
    if (g_workerHwnd) KillTimer(g_workerHwnd, kTimerIdleTrim);

    if (g_host.GetAppearance) {
        BOOL dk = FALSE;
        uint8_t al = 255;
        g_host.GetAppearance(&dk, &al);
        g_isDark = (dk != FALSE);
        g_alpha = al;
    }

    g_toastTitle = title;
    g_toastDetail = detail;
    g_toastIsHiddenState = isHiddenState;

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    if (!GetClassInfoExW(g_hInst, kToastWndCls, &wc)) {
        wc.lpfnWndProc = ToastWndProc;
        wc.hInstance = g_hInst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kToastWndCls;
        RegisterClassExW(&wc);
    }

    if (!g_toastHwnd || !IsWindow(g_toastHwnd)) {
        g_dpi = QueryDpiForHwnd(g_host.mainHwnd);
        RECT wa = {};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
        int wPx = static_cast<int>(DipToPx(400.0f));
        int hPx = static_cast<int>(DipToPx(64.0f));
        int marginPx = static_cast<int>(DipToPx(18.0f));
        int x = wa.right - wPx - marginPx;
        int y = wa.bottom - hPx - marginPx;

        g_toastHwnd = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
            kToastWndCls, L"桌面整理提示", WS_POPUP,
            x, y, wPx, hPx, nullptr, nullptr, g_hInst, nullptr);
        if (!g_toastHwnd) return;

        g_dpi = QueryDpiForHwnd(g_toastHwnd);
        // 规则第 13 条：先以 alpha=0 预绘首帧再显示，彻底杜绝黑帧闪烁
        SetLayeredWindowAttributes(g_toastHwnd, 0, 0, LWA_ALPHA);
        ShowWindow(g_toastHwnd, SW_SHOWNOACTIVATE);
        InvalidateRect(g_toastHwnd, nullptr, FALSE);
        UpdateWindow(g_toastHwnd);
    }

    ApplyToastAppearance(g_toastHwnd);
    InvalidateRect(g_toastHwnd, nullptr, FALSE);
    SetTimer(g_toastHwnd, kTimerToastClose, 2800, nullptr);
}

// ==================== 核心业务：一键隐藏 / 一键恢复 ====================

void PostTidyResultToUi(const std::wstring& title, const std::wstring& detail,
                        bool isHiddenState, bool scheduleRestorePos = false,
                        std::vector<IconPosItem> restorePositions = {}) {
    {
        std::lock_guard<std::mutex> lk(g_uiResultMutex);
        g_uiResult.title = title;
        g_uiResult.detail = detail;
        g_uiResult.isHiddenState = isHiddenState;
        g_uiResult.scheduleRestorePos = scheduleRestorePos;
        g_uiResult.restorePositions = std::move(restorePositions);
    }
    if (g_workerHwnd && IsWindow(g_workerHwnd)) {
        PostMessageW(g_workerHwnd, kMsgTidyDone, 0, 0);
    }
}

void DoHideDesktop() {
    std::wstring desktopDir = GetDesktopDir();
    std::wstring publicDesktopDir = GetPublicDesktopDir();
    if (desktopDir.size() <= 3) {
        PostTidyResultToUi(L"桌面整理失败", L"未能定位当前用户桌面目录", false);
        return;
    }

    std::vector<std::wstring> userItems = ListDirEntries(desktopDir);
    std::vector<std::wstring> pubItems = publicDesktopDir.empty() ? std::vector<std::wstring>{} : ListDirEntries(publicDesktopDir);

    // 1. 移走前通过 IFolderView 记录桌面各图标（含个人/公共/系统图标）的原始坐标
    TidyState st;
    st.desktopDir = desktopDir;
    st.vaultDir = ResolveSameVolumeVaultDir(desktopDir);
    st.publicDesktopDir = publicDesktopDir;
    st.publicVaultDir = publicDesktopDir.empty() ? L"" : ResolvePublicVaultDir(publicDesktopDir);
    st.iconPositions = CaptureDesktopIconPositions();

    // 2. 同卷秒级移入个人桌面收纳箱
    if (!userItems.empty()) {
        CreateDirectoryW(st.vaultDir.c_str(), nullptr);
        SetFileAttributesW(st.vaultDir.c_str(), FILE_ATTRIBUTE_HIDDEN);
        for (const auto& name : userItems) {
            std::wstring src = JoinPath(desktopDir, name);
            std::wstring dst = MakeUniqueDestPath(st.vaultDir, name);
            if (MoveFileExW(src.c_str(), dst.c_str(), 0)) {
                st.movedItems.push_back(name);
            } else {
                st.skippedItems.push_back(name);
            }
        }
        if (st.movedItems.empty()) {
            RemoveDirectoryW(st.vaultDir.c_str());
        }
    }

    // 3. 收纳公共桌面快捷方式（管理员直接秒移；普通权限弹一次 UAC 调用内置辅助模式完成）
    size_t pubMovedCount = 0;
    bool pubUacDenied = false;
    if (!pubItems.empty() && !st.publicVaultDir.empty()) {
        if (IsCurrentProcessElevated()) {
            CreateDirectoryW(st.publicVaultDir.c_str(), nullptr);
            SetFileAttributesW(st.publicVaultDir.c_str(), FILE_ATTRIBUTE_HIDDEN);
            for (const auto& name : pubItems) {
                std::wstring src = JoinPath(publicDesktopDir, name);
                std::wstring dst = MakeUniqueDestPath(st.publicVaultDir, name);
                if (MoveFileExW(src.c_str(), dst.c_str(), 0)) {
                    ++pubMovedCount;
                } else {
                    st.publicSkippedItems.push_back(name);
                }
            }
            if (pubMovedCount == 0) RemoveDirectoryW(st.publicVaultDir.c_str());
        } else {
            std::wstring args = L"--tidy-public-hide \"" + publicDesktopDir + L"\" \"" + st.publicVaultDir + L"\"";
            if (RunElevatedSelfHelper(args)) {
                pubMovedCount = ListDirEntries(st.publicVaultDir).size();
                st.publicSkippedItems = ListDirEntries(publicDesktopDir);
            } else {
                pubUacDenied = true;
                st.publicSkippedItems = pubItems;
            }
        }
    }

    // 4. 隐藏系统虚拟图标（此电脑 / 回收站 / 控制面板 / 用户文件 / 网络，无需管理员权限）
    HideSystemDesktopIcons(st.sysIconStates);

    st.isHidden = true;
    SaveState(st);
    RefreshDesktopView(desktopDir, publicDesktopDir);

    size_t totalMoved = st.movedItems.size() + pubMovedCount;
    std::wstring detail = L"已隐藏 " + std::to_wstring(totalMoved) + L" 项文件及系统图标，再次点击恢复";
    if (pubUacDenied) {
        detail = L"个人桌面与系统图标已隐藏（公共桌面已取消授权）";
    } else if (!st.skippedItems.empty()) {
        detail += L"（跳过 " + std::to_wstring(st.skippedItems.size()) + L" 项占用）";
    }
    PostTidyResultToUi(L"桌面已整理隐藏", detail, true);
}

void DoRestoreDesktop(TidyState& st) {
    std::wstring desktopDir = !st.desktopDir.empty() ? st.desktopDir : GetDesktopDir();
    std::wstring publicDesktopDir = !st.publicDesktopDir.empty() ? st.publicDesktopDir : GetPublicDesktopDir();
    if (desktopDir.size() <= 3 || st.vaultDir.size() <= 3 ||
        _wcsicmp(desktopDir.c_str(), st.vaultDir.c_str()) == 0) {
        RestoreSystemDesktopIcons(st.sysIconStates);
        st.isHidden = false;
        SaveState(st);
        RefreshDesktopView(desktopDir, publicDesktopDir);
        PostTidyResultToUi(L"桌面恢复异常", L"状态路径无效，已重置状态", false);
        return;
    }

    // 1. 找出隐藏期间在个人桌面新建的文件和文件夹（排除当时因占用留在桌面的 skippedItems）
    std::unordered_set<std::wstring> skippedSet;
    for (const auto& s : st.skippedItems) skippedSet.insert(ToLowerW(s));

    std::vector<std::wstring> curDesktopItems = ListDirEntries(desktopDir);
    std::vector<std::wstring> newItems;
    for (const auto& name : curDesktopItems) {
        if (skippedSet.find(ToLowerW(name)) == skippedSet.end()) {
            newItems.push_back(name);
        }
    }

    // 检查隐藏期间公共桌面是否有新增文件/快捷方式
    std::unordered_set<std::wstring> pubSkippedSet;
    for (const auto& s : st.publicSkippedItems) pubSkippedSet.insert(ToLowerW(s));
    std::vector<std::wstring> curPubItems = publicDesktopDir.empty() ? std::vector<std::wstring>{} : ListDirEntries(publicDesktopDir);
    std::vector<std::wstring> newPubItems;
    for (const auto& name : curPubItems) {
        if (pubSkippedSet.find(ToLowerW(name)) == pubSkippedSet.end()) {
            newPubItems.push_back(name);
        }
    }

    // 2. 若期间有新建项，先暂移到同盘临时归档目录（防同名冲突且不提前抢占桌面 (0,0) 坐标槽位）
    std::wstring bakFolderName;
    std::wstring bakFolderPath;
    std::wstring stagingBak;
    size_t archivedCount = 0;
    std::vector<std::wstring> vaultItems = ListDirEntries(st.vaultDir);

    if (!newItems.empty() || !newPubItems.empty()) {
        bakFolderName = CreateUniqueBackupFolderName(desktopDir);
        bakFolderPath = JoinPath(desktopDir, bakFolderName);
        if (!newItems.empty()) {
            CreateDirectoryW(st.vaultDir.c_str(), nullptr);
            stagingBak = JoinPath(st.vaultDir, L".yg_bak_staging");
            if (CreateDirectoryW(stagingBak.c_str(), nullptr)) {
                for (const auto& name : newItems) {
                    std::wstring src = JoinPath(desktopDir, name);
                    std::wstring dst = MakeUniqueDestPath(stagingBak, name);
                    if (MoveFileExW(src.c_str(), dst.c_str(), 0)) {
                        ++archivedCount;
                    }
                }
            }
        }
    }

    // 3. 将个人桌面收纳箱内所有原文件/文件夹 100% 移回桌面
    size_t restoredCount = 0;
    for (const auto& name : vaultItems) {
        if (_wcsicmp(name.c_str(), L".yg_bak_staging") == 0) continue;
        std::wstring src = JoinPath(st.vaultDir, name);
        std::wstring dst = MakeUniqueDestPath(desktopDir, name);
        if (MoveFileExW(src.c_str(), dst.c_str(), 0)) {
            ++restoredCount;
        }
    }
    if (!stagingBak.empty()) {
        if (archivedCount > 0) {
            MoveFileExW(stagingBak.c_str(), bakFolderPath.c_str(), 0);
        } else {
            RemoveDirectoryW(stagingBak.c_str());
        }
    }
    std::vector<std::wstring> remainUser = ListDirEntries(st.vaultDir);
    if (remainUser.empty()) {
        RemoveDirectoryW(st.vaultDir.c_str());
    }

    // 4. 恢复公共桌面收纳箱（管理员直接秒移；普通权限弹一次 UAC 恢复并归档期间公共桌面新增）
    std::vector<std::wstring> pubVaultItems = st.publicVaultDir.empty() ? std::vector<std::wstring>{} : ListDirEntries(st.publicVaultDir);
    bool pubUacDenied = false;
    if ((!pubVaultItems.empty() || !newPubItems.empty()) && !publicDesktopDir.empty() && !st.publicVaultDir.empty()) {
        if (IsCurrentProcessElevated()) {
            if (!newPubItems.empty() && !bakFolderPath.empty()) {
                CreateDirectoryW(bakFolderPath.c_str(), nullptr);
                for (const auto& name : newPubItems) {
                    std::wstring src = JoinPath(publicDesktopDir, name);
                    std::wstring dst = MakeUniqueDestPath(bakFolderPath, name);
                    if (MoveFileExW(src.c_str(), dst.c_str(), 0)) ++archivedCount;
                }
            }
            for (const auto& name : pubVaultItems) {
                std::wstring src = JoinPath(st.publicVaultDir, name);
                std::wstring dst = MakeUniqueDestPath(publicDesktopDir, name);
                if (MoveFileExW(src.c_str(), dst.c_str(), 0)) ++restoredCount;
            }
            if (ListDirEntries(st.publicVaultDir).empty()) {
                RemoveDirectoryW(st.publicVaultDir.c_str());
            }
        } else {
            // 写临时公共跳过清单（如有），传给提权辅助进程
            std::wstring skipFile = JoinPath(g_dataDir, L"desktop_tidy_pubskip.tmp");
            if (!st.publicSkippedItems.empty()) {
                std::string sbuf;
                for (const auto& s : st.publicSkippedItems) sbuf += WideToUtf8(s) + "\n";
                HANDLE hF = CreateFileW(skipFile.c_str(), GENERIC_WRITE, 0, nullptr,
                                        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (hF != INVALID_HANDLE_VALUE) {
                    DWORD w = 0;
                    WriteFile(hF, sbuf.data(), static_cast<DWORD>(sbuf.size()), &w, nullptr);
                    CloseHandle(hF);
                }
            } else {
                DeleteFileW(skipFile.c_str());
                skipFile.clear();
            }

            size_t beforePubVault = pubVaultItems.size();
            size_t beforeBak = bakFolderPath.empty() ? 0 : ListDirEntries(bakFolderPath).size();
            std::wstring bakArg = bakFolderPath.empty() ? L"-" : bakFolderPath;
            std::wstring args = L"--tidy-public-restore \"" + publicDesktopDir + L"\" \"" +
                                st.publicVaultDir + L"\" \"" + bakArg + L"\"";
            if (!skipFile.empty()) args += L" \"" + skipFile + L"\"";

            if (RunElevatedSelfHelper(args)) {
                size_t afterPubVault = ListDirEntries(st.publicVaultDir).size();
                if (beforePubVault >= afterPubVault) restoredCount += (beforePubVault - afterPubVault);
                if (!bakFolderPath.empty()) {
                    size_t afterBak = ListDirEntries(bakFolderPath).size();
                    if (afterBak > beforeBak) archivedCount += (afterBak - beforeBak);
                }
            } else {
                pubUacDenied = true;
            }
            if (!skipFile.empty()) DeleteFileW(skipFile.c_str());
        }
    }

    if (!bakFolderPath.empty() && archivedCount == 0 && ListDirEntries(bakFolderPath).empty()) {
        RemoveDirectoryW(bakFolderPath.c_str());
        bakFolderName.clear();
    }

    // 5. 还原系统虚拟图标（此电脑 / 回收站 / 控制面板等）
    RestoreSystemDesktopIcons(st.sysIconStates);

    std::vector<std::wstring> remainPub = st.publicVaultDir.empty() ? std::vector<std::wstring>{} : ListDirEntries(st.publicVaultDir);
    if (remainUser.empty() && remainPub.empty()) {
        st.isHidden = false;
        st.movedItems.clear();
        st.skippedItems.clear();
        st.publicSkippedItems.clear();
        st.sysIconStates.clear();
    } else {
        st.movedItems = remainUser;
    }

    std::vector<IconPosItem> restorePositions = st.iconPositions;
    if (!st.isHidden) st.iconPositions.clear();
    SaveState(st);

    RefreshDesktopView(desktopDir, publicDesktopDir);

    std::wstring detail = L"已还原 " + std::to_wstring(restoredCount) + L" 项原桌面文件及系统图标";
    if (pubUacDenied) {
        detail = L"个人桌面已恢复（公共桌面取消授权，可再次点击恢复）";
    } else if (archivedCount > 0 && !bakFolderName.empty()) {
        detail += L" · 新增 " + std::to_wstring(archivedCount) + L" 项已归档至 " + bakFolderName;
    }
    if (IsDesktopAutoArrangeEnabled()) {
        detail += L"（系统已开自动排列）";
    }
    PostTidyResultToUi(L"桌面已恢复原状", detail, false);

    // 直接在当前 STA 工作线程轮询 Explorer 刷新就绪并精准还原坐标（与实测 0 错位路径 100% 一致，
    // 避免绕道 HWND_MESSAGE 定时器丢失或被中断）
    if (!restorePositions.empty() && !IsDesktopAutoArrangeEnabled()) {
        const size_t totalSaved = restorePositions.size();
        const size_t expectedReady = std::max<size_t>(1, (totalSaved * 90) / 100);
        size_t lastMatched = 0;
        int stableTicks = 0;
        size_t finalMatched = 0;
        int tries = 0;
        bool cancelled = false;
        for (tries = 1; tries <= 40; ++tries) {
            if (g_cancelEvent && WaitForSingleObject(g_cancelEvent, 150) == WAIT_OBJECT_0) {
                cancelled = true;
                break;
            }
            if (!g_cancelEvent) Sleep(150);
            finalMatched = CountMatchedDesktopIcons(restorePositions);
            if (finalMatched >= expectedReady && finalMatched == lastMatched) {
                ++stableTicks;
            } else {
                lastMatched = finalMatched;
                stableTicks = 0;
            }
            if (finalMatched >= totalSaved || (finalMatched >= expectedReady && stableTicks >= 3)) {
                break;
            }
        }
        if (!cancelled) {
            RestoreDesktopIconPositions(restorePositions, false);
            if (!g_cancelEvent || WaitForSingleObject(g_cancelEvent, 600) != WAIT_OBJECT_0) {
                RestoreDesktopIconPositions(restorePositions, true);
            }
        }
    }
}

void ToggleDesktopTidy() {
    // 防重入 + 放入工作线程执行（避免等待 UAC 期间阻塞主线程心跳被误判卡死禁用）
    if (g_tidyBusy.exchange(true)) return;
    if (g_workerHwnd && IsWindow(g_workerHwnd)) {
        KillTimer(g_workerHwnd, kTimerRestorePos);
        KillTimer(g_workerHwnd, kTimerRestorePosFinal);
    }
    if (g_tidyThread.joinable()) g_tidyThread.join();
    g_tidyThread = std::thread([]() {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        TidyState st;
        bool hasState = LoadState(st);
        if (hasState && st.isHidden) {
            DoRestoreDesktop(st);
        } else {
            DoHideDesktop();
        }
        CoUninitialize();
        g_tidyBusy.store(false);
    });
}

// ==================== 隐藏定时器窗口（结果回传 + 轮询就绪坐标还原 + 30 秒空闲瘦身） ====================

LRESULT CALLBACK WorkerWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == kMsgTidyDone) {
        PendingTidyUiResult res;
        {
            std::lock_guard<std::mutex> lk(g_uiResultMutex);
            res = std::move(g_uiResult);
        }
        if (res.scheduleRestorePos && !res.restorePositions.empty()) {
            g_pendingRestorePositions = std::move(res.restorePositions);
            g_restorePosPollTries = 0;
            g_restoreLastMatched = 0;
            g_restoreStableTicks = 0;
            KillTimer(hwnd, kTimerRestorePosFinal);
            SetTimer(hwnd, kTimerRestorePos, 150, nullptr);
        }
        if (!res.title.empty()) {
            ShowToast(res.title, res.detail, res.isHiddenState);
        }
        return 0;
    }
    if (msg == WM_TIMER) {
        if (wParam == kTimerRestorePos) {
            if (g_pendingRestorePositions.empty()) {
                KillTimer(hwnd, kTimerRestorePos);
                return 0;
            }
            ++g_restorePosPollTries;
            // 先只读探测已刷新就绪的图标数量，避免在 Explorer F5 刷新（通常需 2~3 秒）完成前反复开关网格标志
            size_t matched = CountMatchedDesktopIcons(g_pendingRestorePositions);
            size_t totalSaved = g_pendingRestorePositions.size();
            size_t expectedReady = std::max<size_t>(1, (totalSaved * 90) / 100);
            if (matched >= expectedReady && matched == g_restoreLastMatched) {
                ++g_restoreStableTicks;
            } else {
                g_restoreLastMatched = matched;
                g_restoreStableTicks = 0;
            }
            bool allReady = (matched >= totalSaved);
            bool settled  = (matched >= expectedReady && g_restoreStableTicks >= 3);
            bool timedOut = (g_restorePosPollTries >= 40); // 最长等待 6 秒，充分覆盖 Explorer 异步刷新耗时
            if (allReady || settled || timedOut) {
                KillTimer(hwnd, kTimerRestorePos);
                RestoreDesktopIconPositions(g_pendingRestorePositions, false);
                // 600ms 后做一次幂等校准（仅在存在偏差 > 2px 时重设），彻底抵消尾帧重排
                SetTimer(hwnd, kTimerRestorePosFinal, 600, nullptr);
            }
            return 0;
        }
        if (wParam == kTimerRestorePosFinal) {
            KillTimer(hwnd, kTimerRestorePosFinal);
            if (!g_pendingRestorePositions.empty()) {
                RestoreDesktopIconPositions(g_pendingRestorePositions, true);
                g_pendingRestorePositions.clear();
                g_pendingRestorePositions.shrink_to_fit();
            }
            return 0;
        }
        if (wParam == kTimerIdleTrim) {
            KillTimer(hwnd, kTimerIdleTrim);
            if (!g_toastHwnd) {
                SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
            }
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ==================== 插件生命周期导出接口 ====================

BOOL WINAPI PluginOnLoad(const SonicHostAPI* host) {
    if (!host) return FALSE;
    g_host = *host;

    wchar_t dirBuf[MAX_PATH] = {};
    if (g_host.GetDataDir && g_host.GetDataDir(dirBuf, MAX_PATH) > 0) {
        g_dataDir = dirBuf;
    }

    if (g_host.GetAppearance) {
        BOOL dk = FALSE;
        uint8_t al = 255;
        g_host.GetAppearance(&dk, &al);
        g_isDark = (dk != FALSE);
        g_alpha = al;
    }

    g_cancelEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    if (!GetClassInfoExW(g_hInst, kWorkerWndCls, &wc)) {
        wc.lpfnWndProc = WorkerWndProc;
        wc.hInstance = g_hInst;
        wc.lpszClassName = kWorkerWndCls;
        RegisterClassExW(&wc);
    }
    g_workerHwnd = CreateWindowExW(0, kWorkerWndCls, L"", 0, 0, 0, 0, 0,
                                   HWND_MESSAGE, nullptr, g_hInst, nullptr);
    return TRUE;
}

void WINAPI PluginOnUnload() {
    if (g_cancelEvent) SetEvent(g_cancelEvent);
    if (g_tidyThread.joinable()) g_tidyThread.join();
    if (g_cancelEvent) {
        CloseHandle(g_cancelEvent);
        g_cancelEvent = nullptr;
    }
    CloseToast();
    if (g_workerHwnd && IsWindow(g_workerHwnd)) {
        KillTimer(g_workerHwnd, kTimerRestorePos);
        KillTimer(g_workerHwnd, kTimerRestorePosFinal);
        KillTimer(g_workerHwnd, kTimerIdleTrim);
        DestroyWindow(g_workerHwnd);
    }
    g_workerHwnd = nullptr;
    g_pendingRestorePositions.clear();
    ReleaseToastD2D();
    g_fmtTitle.Reset();
    g_fmtDetail.Reset();
    g_dwriteFactory.Reset();
    g_d2dFactory.Reset();
    UnregisterClassW(kToastWndCls, g_hInst);
    UnregisterClassW(kWorkerWndCls, g_hInst);
}

void WINAPI PluginOnClick(HWND /*hostHwnd*/, RECT /*anchorRect*/) {
    ToggleDesktopTidy();
}

void WINAPI PluginOnToggle(HWND /*hostHwnd*/) {
    ToggleDesktopTidy();
}

const SonicPluginAPI g_pluginApi = {
    SONIC_PLUGIN_API_VERSION,
    L"desktop_tidy",
    L"桌面整理",
    L"一键隐藏桌面文件，再点恢复并将期间新建文件归档至 bakdesk_日期 文件夹",
    L"1.0.0",
    PluginOnLoad,
    PluginOnUnload,
    PluginOnClick,
    PluginOnToggle
};

} // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_hInst = hModule;
        DisableThreadLibraryCalls(hModule);
    }
    return TRUE;
}

extern "C" __declspec(dllexport) const SonicPluginAPI* WINAPI SonicPlugin_GetAPI() {
    return &g_pluginApi;
}

// 供 rundll32.exe 提权调用的插件内置公共桌面辅助入口（100% 插件自包含，强制路径白名单校验防误用）
extern "C" __declspec(dllexport) void CALLBACK RunTidyPublicHelperW(
    HWND /*hwnd*/, HINSTANCE /*hinst*/, LPWSTR lpszCmdLine, int /*nCmdShow*/) {
    if (!lpszCmdLine || lpszCmdLine[0] == L'\0') return;
    std::wstring fullCmd = std::wstring(L"helper ") + lpszCmdLine;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(fullCmd.c_str(), &argc);
    if (!argv) return;

    auto trimSlash = [](std::wstring p) {
        while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
        return p;
    };

    // 严格路径白名单：仅允许操作真实的系统公共桌面与其对应的固定收纳目录，杜绝提权任意目录搬运
    std::wstring expectedPubDesktop = trimSlash(GetPublicDesktopDir());
    std::wstring expectedPubVault   = trimSlash(ResolvePublicVaultDir(expectedPubDesktop));
    std::wstring expectedUserDesk   = trimSlash(GetDesktopDir());

    if (argc >= 4 && wcscmp(argv[1], L"--tidy-public-hide") == 0) {
        std::wstring pubDesktop = trimSlash(argv[2]);
        std::wstring pubVault   = trimSlash(argv[3]);
        if (expectedPubDesktop.empty() ||
            _wcsicmp(pubDesktop.c_str(), expectedPubDesktop.c_str()) != 0 ||
            _wcsicmp(pubVault.c_str(), expectedPubVault.c_str()) != 0) {
            LocalFree(argv);
            return;
        }
        CreateDirectoryW(pubVault.c_str(), nullptr);
        SetFileAttributesW(pubVault.c_str(), FILE_ATTRIBUTE_HIDDEN);

        for (const auto& name : ListDirEntries(pubDesktop)) {
            std::wstring src = JoinPath(pubDesktop, name);
            std::wstring dst = MakeUniqueDestPath(pubVault, name);
            MoveFileExW(src.c_str(), dst.c_str(), 0);
        }
    } else if (argc >= 5 && wcscmp(argv[1], L"--tidy-public-restore") == 0) {
        std::wstring pubDesktop = trimSlash(argv[2]);
        std::wstring pubVault   = trimSlash(argv[3]);
        std::wstring bakFolder  = trimSlash(argv[4]);
        if (expectedPubDesktop.empty() ||
            _wcsicmp(pubDesktop.c_str(), expectedPubDesktop.c_str()) != 0 ||
            _wcsicmp(pubVault.c_str(), expectedPubVault.c_str()) != 0) {
            LocalFree(argv);
            return;
        }
        // 归档目录（非 "-" 时）必须位于用户桌面下且以 bakdesk_ 开头、不含路径穿越
        if (!bakFolder.empty() && bakFolder != L"-") {
            std::wstring bakPrefix = ToLowerW(expectedUserDesk + L"\\bakdesk_");
            std::wstring bakLow = ToLowerW(bakFolder);
            if (expectedUserDesk.empty() ||
                bakLow.rfind(bakPrefix, 0) != 0 ||
                bakFolder.find(L"..") != std::wstring::npos) {
                bakFolder = L"-";
            }
        }
        std::unordered_set<std::wstring> skipSet;

        if (argc >= 6 && argv[5][0] != L'\0') {
            HANDLE hSkip = CreateFileW(argv[5], GENERIC_READ, FILE_SHARE_READ, nullptr,
                                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hSkip != INVALID_HANDLE_VALUE) {
                LARGE_INTEGER sz = {};
                if (GetFileSizeEx(hSkip, &sz) && sz.QuadPart > 0 && sz.QuadPart < 1024 * 1024) {
                    std::string raw(static_cast<size_t>(sz.QuadPart), '\0');
                    DWORD rd = 0;
                    if (ReadFile(hSkip, &raw[0], static_cast<DWORD>(raw.size()), &rd, nullptr) && rd > 0) {
                        raw.resize(rd);
                        size_t pos = 0;
                        while (pos < raw.size()) {
                            size_t nl = raw.find('\n', pos);
                            if (nl == std::string::npos) nl = raw.size();
                            std::string line = raw.substr(pos, nl - pos);
                            pos = nl + 1;
                            if (!line.empty() && line.back() == '\r') line.pop_back();
                            if (!line.empty()) skipSet.insert(ToLowerW(Utf8ToWide(line)));
                        }
                    }
                }
                CloseHandle(hSkip);
            }
        }

        // 1. 隐藏期间在公共桌面新增的项归档到 bakdesk 文件夹
        if (!bakFolder.empty() && bakFolder != L"-") {
            bool createdBak = PathExistsW(bakFolder);
            for (const auto& name : ListDirEntries(pubDesktop)) {
                if (skipSet.find(ToLowerW(name)) != skipSet.end()) continue;
                if (!createdBak) {
                    CreateDirectoryW(bakFolder.c_str(), nullptr);
                    createdBak = PathExistsW(bakFolder);
                }
                if (createdBak) {
                    std::wstring src = JoinPath(pubDesktop, name);
                    std::wstring dst = MakeUniqueDestPath(bakFolder, name);
                    MoveFileExW(src.c_str(), dst.c_str(), 0);
                }
            }
        }

        // 2. 将公共桌面收纳箱内原快捷方式全部移回
        bool anyLeft = false;
        for (const auto& name : ListDirEntries(pubVault)) {
            std::wstring src = JoinPath(pubVault, name);
            std::wstring dst = MakeUniqueDestPath(pubDesktop, name);
            if (!MoveFileExW(src.c_str(), dst.c_str(), 0)) {
                anyLeft = true;
            }
        }
        if (!anyLeft) {
            RemoveDirectoryW(pubVault.c_str());
        }
    }

    LocalFree(argv);
}
