#include "core/ShellHelper.h"
#include "plugin/PluginHostRunner.h"
#include "ui/MainWindow.h"
#include <windows.h>
#include <objbase.h>
#include <commctrl.h>
#include <shellapi.h>
#include <string>

namespace {

// 轻量预读 config.json 中的 runAsAdmin 开关（默认 false，仅当明确设为 true 时双击自动提权）
bool ShouldAutoElevateFromConfig() {
    std::wstring cfgPath = sonic::ShellHelper::GetDataDir() + L"\\config.json";
    HANDLE hFile = CreateFileW(cfgPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;
    char buf[4096] = {};
    DWORD rd = 0;
    BOOL ok = ReadFile(hFile, buf, sizeof(buf) - 1, &rd, nullptr);
    CloseHandle(hFile);
    if (!ok || rd == 0) return false;
    std::string head(buf, rd);
    size_t pos = head.find("\"runAsAdmin\"");
    if (pos == std::string::npos) return false;
    size_t colon = head.find(':', pos + 12);
    if (colon == std::string::npos) return false;
    while (colon + 1 < head.size() && (head[colon + 1] == ' ' || head[colon + 1] == '\t')) ++colon;
    return head.compare(colon + 1, 4, "true") == 0;
}

void EnablePerMonitorDpiV2() {
    HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
    if (!hUser32) return;
    using SetDpiCtxFn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
    auto fn = reinterpret_cast<SetDpiCtxFn>(GetProcAddress(hUser32, "SetProcessDpiAwarenessContext"));
    if (fn) {
        fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    }
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR lpCmdLine, int) {
    // 1. 尽早启用 Per-Monitor DPI Aware V2
    EnablePerMonitorDpiV2();

    // 1.5 单文件多模式：检测是否为内部插件沙箱子进程自拉起
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv && argc >= 2 && wcscmp(argv[1], L"--plugin-host") == 0) {
        int rc = sonic::RunPluginHostMode(hInstance, argc, argv);
        LocalFree(argv);
        return rc;
    }
    if (argv) LocalFree(argv);

    bool isElevateRestart = (lpCmdLine && wcsstr(lpCmdLine, L"--elevate-restart") != nullptr);
    bool noElevate = (lpCmdLine && wcsstr(lpCmdLine, L"--no-elevate") != nullptr);

    // 2. 单实例检测（若正在提权重启则等待旧普通进程退出释放互斥锁）
    HANDLE hMutex = nullptr;
    for (int retry = 0; retry < (isElevateRestart ? 30 : 1); ++retry) {
        hMutex = CreateMutexW(nullptr, TRUE, L"Local\\YGLauncher_SingleInstance_Mutex");
        if (hMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
            if (isElevateRestart && retry < 29) {
                CloseHandle(hMutex);
                hMutex = nullptr;
                Sleep(100);
                continue;
            }
            HWND existing = FindWindowW(sonic::MainWindow::kWindowClassName, nullptr);
            if (existing) {
                DWORD existingPid = 0;
                GetWindowThreadProcessId(existing, &existingPid);
                if (existingPid != 0) {
                    AllowSetForegroundWindow(existingPid);
                }
                PostMessageW(existing, sonic::MainWindow::kMsgActivateInstance, 0, 0);
            }
            CloseHandle(hMutex);
            return 0;
        }
        break;
    }

    // 2.5 默认管理员权限启动：若配置开启且当前未提权，释放锁并自我提权重启
    if (!noElevate && !sonic::ShellHelper::IsProcessElevated() && ShouldAutoElevateFromConfig()) {
        if (hMutex) { CloseHandle(hMutex); hMutex = nullptr; }
        std::wstring args = lpCmdLine ? lpCmdLine : L"";
        if (sonic::ShellHelper::RelaunchAsAdmin(args)) {
            return 0;
        }
        // 用户在 UAC 弹窗点了取消：重新加锁以普通权限继续运行（不死循环）
        hMutex = CreateMutexW(nullptr, TRUE, L"Local\\YGLauncher_SingleInstance_Mutex");
    }

    // 3. 初始化 COM 与通用控件
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);

    bool startMinimized = (lpCmdLine && wcsstr(lpCmdLine, L"--minimized") != nullptr);

    sonic::MainWindow mainWindow;
    int exitCode = 0;
    if (mainWindow.Create(hInstance, startMinimized)) {
        MSG msg = {};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        exitCode = static_cast<int>(msg.wParam);
    }

    CoUninitialize();
    if (hMutex) CloseHandle(hMutex);
    return exitCode;
}
