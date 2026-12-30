#include "core/ShellHelper.h"
#include "plugin/PluginHostRunner.h"
#include "ui/MainWindow.h"
#include <windows.h>
#include <objbase.h>
#include <commctrl.h>
#include <shellapi.h>
#include <string>

namespace {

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

    // 2. 单实例检测
    HANDLE hMutex = CreateMutexW(nullptr, TRUE, L"Local\\YGLauncher_SingleInstance_Mutex");
    if (hMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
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
