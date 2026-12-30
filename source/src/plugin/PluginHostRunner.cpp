#include "plugin/PluginHostRunner.h"
#include "LauncherPluginAPI.h"

#include <objbase.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

namespace sonic {

namespace {

constexpr UINT kMsgHostClick = WM_APP + 201;
constexpr UINT kMsgHostToggle = WM_APP + 202;
constexpr UINT kMsgHostUnload = WM_APP + 203;
constexpr UINT kMsgHostPing = WM_APP + 204;
constexpr UINT kMsgHostAppearance = WM_APP + 205;
constexpr UINT kMsgNotifyPopupActive = WM_APP + 103;
constexpr UINT kMsgNotifyRefreshBar = WM_APP + 104;

std::wstring g_hostDataDir;
HWND g_hostMainHwnd = nullptr;
HWND g_hostCtrlHwnd = nullptr;
HANDLE g_hostPipe = INVALID_HANDLE_VALUE;
const SonicPluginAPI* g_hostApiPtr = nullptr;
std::mutex g_hostAnchorMutex;
RECT g_hostPendingAnchor = {};
std::atomic<bool> g_hostExiting{ false };
std::atomic<bool> g_hostIsDark{ false };
std::atomic<uint8_t> g_hostAlpha{ 255 };

uint32_t WINAPI HostGetDataDir(wchar_t* buffer, uint32_t bufferChars) {
    if (!buffer || bufferChars == 0) return static_cast<uint32_t>(g_hostDataDir.size() + 1);
    wcsncpy_s(buffer, bufferChars, g_hostDataDir.c_str(), _TRUNCATE);
    return static_cast<uint32_t>(wcslen(buffer));
}

void WINAPI HostSetPopupActive(BOOL active) {
    if (g_hostMainHwnd && IsWindow(g_hostMainHwnd)) {
        PostMessageW(g_hostMainHwnd, kMsgNotifyPopupActive, active ? 1 : 0, 0);
    }
}

void WINAPI HostRequestRefresh() {
    if (g_hostMainHwnd && IsWindow(g_hostMainHwnd)) {
        PostMessageW(g_hostMainHwnd, kMsgNotifyRefreshBar, 0, 0);
    }
}

void WINAPI HostGetAppearance(BOOL* outIsDark, uint8_t* outAlpha) {
    if (outIsDark) *outIsDark = g_hostIsDark.load() ? TRUE : FALSE;
    if (outAlpha) *outAlpha = g_hostAlpha.load();
}

BOOL CALLBACK BroadcastAppearanceEnumProc(HWND hwnd, LPARAM) {
    if (hwnd && hwnd != g_hostCtrlHwnd && IsWindow(hwnd)) {
        PostMessageW(hwnd, SONIC_PLUGIN_MSG_APPEARANCE_CHANGED,
                     g_hostIsDark.load() ? 1 : 0,
                     static_cast<LPARAM>(g_hostAlpha.load()));
    }
    return TRUE;
}

std::string HostWideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int sz = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (sz <= 0) return {};
    std::string out(sz, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &out[0], sz, nullptr, nullptr);
    return out;
}

bool WritePipeOverlapped(HANDLE hPipe, const void* data, DWORD len, DWORD timeoutMs) {
    if (hPipe == INVALID_HANDLE_VALUE) return false;
    OVERLAPPED ov = {};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ov.hEvent) return false;
    DWORD written = 0;
    BOOL ok = WriteFile(hPipe, data, len, &written, &ov);
    if (!ok && GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(ov.hEvent, timeoutMs) == WAIT_OBJECT_0) {
            ok = GetOverlappedResult(hPipe, &ov, &written, FALSE);
        } else {
            CancelIoEx(hPipe, &ov);
            GetOverlappedResult(hPipe, &ov, &written, TRUE);
        }
    }
    CloseHandle(ov.hEvent);
    return ok == TRUE;
}

const SonicPluginAPI* SafeHostGetApi(SonicPluginGetAPIFn fn) {
    if (!fn) return nullptr;
    __try {
        return fn();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

bool SafeHostOnClick(const SonicPluginAPI* api, RECT rc) {
    __try {
        if (api && api->OnClick) api->OnClick(nullptr, rc);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeHostOnToggle(const SonicPluginAPI* api) {
    __try {
        if (api && api->OnToggle) api->OnToggle(nullptr);
        else if (api && api->OnClick) { RECT rc = {}; api->OnClick(nullptr, rc); }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void SafeHostOnUnload(const SonicPluginAPI* api) {
    __try {
        if (api && api->OnUnload) api->OnUnload();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

LRESULT CALLBACK HostCtrlWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case kMsgHostClick: {
        RECT rc = {};
        {
            std::lock_guard<std::mutex> lk(g_hostAnchorMutex);
            rc = g_hostPendingAnchor;
        }
        if (g_hostApiPtr && !SafeHostOnClick(g_hostApiPtr, rc)) {
            g_hostExiting = true;
            PostQuitMessage(1);
        }
        return 0;
    }
    case kMsgHostToggle:
        if (g_hostApiPtr && !SafeHostOnToggle(g_hostApiPtr)) {
            g_hostExiting = true;
            PostQuitMessage(1);
        }
        return 0;
    case kMsgHostPing: {
        // 使用 OVERLAPPED 异步写回 PONG，避免与后台 ReadFile 产生同步管道死锁
        if (g_hostPipe != INVALID_HANDLE_VALUE && !g_hostExiting) {
            WritePipeOverlapped(g_hostPipe, "PONG\n", 5, 500);
        }
        return 0;
    }
    case kMsgHostAppearance:
        EnumThreadWindows(GetCurrentThreadId(), &BroadcastAppearanceEnumProc, 0);
        return 0;
    case WM_TIMER:
        if (wParam == 1) {
            KillTimer(hwnd, 1);
            SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
            return 0;
        }
        break;
    case kMsgHostUnload:
        g_hostExiting = true;
        SafeHostOnUnload(g_hostApiPtr);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

BOOL SafeLoadHostPlugin(const SonicPluginAPI* api, const SonicHostAPI* host) {
    __try {
        return api->OnLoad ? api->OnLoad(host) : TRUE;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return FALSE;
    }
}

} // namespace

int RunPluginHostMode(HINSTANCE hInstance, int argc, LPWSTR* argv) {
    // 禁用插件崩溃时的系统报错弹窗，直接静默退出由主进程感知并熔断
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);

    // 参数格式：YGLauncher.exe --plugin-host <shadowDll> <dataDir> <mainHwndHex> <pipeName>
    if (argc < 6) return 2;

    std::wstring dllPath = argv[2];
    g_hostDataDir = argv[3];
    g_hostMainHwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(wcstoull(argv[4], nullptr, 16)));
    std::wstring pipeName = argv[5];

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    HANDLE hPipe = INVALID_HANDLE_VALUE;
    for (int i = 0; i < 40; ++i) {
        // 必须开启 FILE_FLAG_OVERLAPPED，允许后台读线程与 UI 线程写 PONG 并发无死锁
        hPipe = CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                            OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (hPipe != INVALID_HANDLE_VALUE) break;
        Sleep(25);
    }
    if (hPipe == INVALID_HANDLE_VALUE) {
        CoUninitialize();
        return 3;
    }
    g_hostPipe = hPipe;

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = HostCtrlWndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = L"YGLauncherPluginHostCtrlWnd";
    RegisterClassExW(&wc);
    g_hostCtrlHwnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0,
                                     HWND_MESSAGE, nullptr, hInstance, nullptr);

    HMODULE hMod = LoadLibraryW(dllPath.c_str());
    if (!hMod) {
        CloseHandle(hPipe);
        CoUninitialize();
        return 4;
    }

    auto getApi = reinterpret_cast<SonicPluginGetAPIFn>(GetProcAddress(hMod, SONIC_PLUGIN_EXPORT_NAME));
    if (!getApi) {
        FreeLibrary(hMod);
        CloseHandle(hPipe);
        CoUninitialize();
        return 5;
    }

    g_hostApiPtr = SafeHostGetApi(getApi);
    if (!g_hostApiPtr || g_hostApiPtr->apiVersion != SONIC_PLUGIN_API_VERSION) {
        FreeLibrary(hMod);
        CloseHandle(hPipe);
        CoUninitialize();
        return 6;
    }

    SonicHostAPI hostApi = {};
    hostApi.apiVersion = SONIC_PLUGIN_API_VERSION;
    // 提供真实主窗口 HWND 仅用于插件识别比较（如避免 Ctrl+V 粘贴到启动器自身），严禁作为跨进程窗口 owner
    hostApi.mainHwnd = g_hostMainHwnd;
    hostApi.GetDataDir = &HostGetDataDir;
    hostApi.SetPopupActive = &HostSetPopupActive;
    hostApi.RequestPluginBarRefresh = &HostRequestRefresh;
    hostApi.GetAppearance = &HostGetAppearance;

    if (!SafeLoadHostPlugin(g_hostApiPtr, &hostApi)) {
        FreeLibrary(hMod);
        CloseHandle(hPipe);
        CoUninitialize();
        return 7;
    }

    auto cleanField = [](const wchar_t* s) -> std::string {
        if (!s) return "";
        std::string u = HostWideToUtf8(s);
        for (char& c : u) {
            if (c == '|' || c == '\r' || c == '\n') c = ' ';
        }
        return u;
    };
    std::string meta = "META|" + cleanField(g_hostApiPtr->id) + "|" +
                       cleanField(g_hostApiPtr->name) + "|" +
                       cleanField(g_hostApiPtr->description) + "\n";
    WritePipeOverlapped(hPipe, meta.data(), static_cast<DWORD>(meta.size()), 1500);
    // 延迟 30 秒空闲后再温和收缩工作集，避免启动刚完就把 D2D/插件代码页踢出导致首次打开有延迟
    SetTimer(g_hostCtrlHwnd, 1, 30000, nullptr);

    std::thread reader([&]() {
        std::string acc;
        char buf[512];
        HANDLE hReadEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        while (!g_hostExiting && hReadEvt) {
            OVERLAPPED ov = {};
            ov.hEvent = hReadEvt;
            ResetEvent(hReadEvt);
            DWORD read = 0;
            BOOL ok = ReadFile(hPipe, buf, sizeof(buf) - 1, &read, &ov);
            if (!ok) {
                if (GetLastError() == ERROR_IO_PENDING) {
                    if (WaitForSingleObject(hReadEvt, INFINITE) == WAIT_OBJECT_0) {
                        ok = GetOverlappedResult(hPipe, &ov, &read, FALSE);
                    }
                }
            }
            if (!ok || read == 0) {
                PostMessageW(g_hostCtrlHwnd, kMsgHostUnload, 0, 0);
                break;
            }
            acc.append(buf, read);
            size_t nl = 0;
            while ((nl = acc.find('\n')) != std::string::npos) {
                std::string line = acc.substr(0, nl);
                acc.erase(0, nl + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();

                if (line.rfind("CLICK ", 0) == 0) {
                    long l = 0, t = 0, r = 0, b = 0;
                    if (std::sscanf(line.c_str() + 6, "%ld %ld %ld %ld", &l, &t, &r, &b) == 4) {
                        {
                            std::lock_guard<std::mutex> lk(g_hostAnchorMutex);
                            g_hostPendingAnchor = { l, t, r, b };
                        }
                        PostMessageW(g_hostCtrlHwnd, kMsgHostClick, 0, 0);
                    }
                } else if (line == "TOGGLE") {
                    PostMessageW(g_hostCtrlHwnd, kMsgHostToggle, 0, 0);
                } else if (line.rfind("APPEARANCE ", 0) == 0) {
                    int dk = 0, al = 255;
                    if (std::sscanf(line.c_str() + 11, "%d %d", &dk, &al) == 2) {
                        g_hostIsDark.store(dk != 0);
                        g_hostAlpha.store(static_cast<uint8_t>(al < 60 ? 60 : (al > 255 ? 255 : al)));
                        PostMessageW(g_hostCtrlHwnd, kMsgHostAppearance, 0, 0);
                    }
                } else if (line == "PING") {
                    PostMessageW(g_hostCtrlHwnd, kMsgHostPing, 0, 0);
                } else if (line == "UNLOAD") {
                    PostMessageW(g_hostCtrlHwnd, kMsgHostUnload, 0, 0);
                    if (hReadEvt) CloseHandle(hReadEvt);
                    return;
                }
            }
        }
        if (hReadEvt) CloseHandle(hReadEvt);
    });

    MSG msg = {};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_hostExiting = true;
    g_hostPipe = INVALID_HANDLE_VALUE;
    CancelIoEx(hPipe, nullptr);
    // 先等待读管道线程退出，再关闭管道句柄，杜绝跨线程 CloseHandle 竞争
    if (reader.joinable()) reader.join();
    CloseHandle(hPipe);

    if (g_hostCtrlHwnd) DestroyWindow(g_hostCtrlHwnd);
    FreeLibrary(hMod);
    CoUninitialize();
    return 0;
}

} // namespace sonic
