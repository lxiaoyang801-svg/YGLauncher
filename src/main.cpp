#include "core/ShellHelper.h"
#include "plugin/PluginHostRunner.h"
#include "ui/MainWindow.h"
#include <windows.h>
#include <objbase.h>
#include <commctrl.h>
#include <shellapi.h>
#include <string>
#include <unordered_set>
#include <vector>

namespace {

bool TidyPathExists(const std::wstring& p) {
    return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES;
}

std::wstring TidyJoin(const std::wstring& dir, const std::wstring& name) {
    if (dir.empty()) return name;
    if (dir.back() == L'\\' || dir.back() == L'/') return dir + name;
    return dir + L"\\" + name;
}

std::wstring TidyUniqueDst(const std::wstring& dir, const std::wstring& name, const wchar_t* suffix) {
    std::wstring dst = TidyJoin(dir, name);
    if (!TidyPathExists(dst)) return dst;
    size_t dot = name.find_last_of(L'.');
    std::wstring stem = (dot != std::wstring::npos && dot > 0) ? name.substr(0, dot) : name;
    std::wstring ext  = (dot != std::wstring::npos && dot > 0) ? name.substr(dot) : L"";
    for (int i = 1; i < 1000; ++i) {
        std::wstring alt = TidyJoin(dir, stem + suffix + (i == 1 ? L"" : std::to_wstring(i)) + ext);
        if (!TidyPathExists(alt)) return alt;
    }
    return dst;
}

std::wstring TidyToLower(std::wstring s) {
    for (auto& ch : s) {
        if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
    return s;
}

// 桌面整理插件的轻量提权辅助模式（零控制台黑框，仅操作公共桌面快捷方式目录）
int RunDesktopTidyHelperMode(int argc, LPWSTR* argv) {
    if (argc >= 4 && wcscmp(argv[1], L"--tidy-public-hide") == 0) {
        std::wstring pubDesktop = argv[2];
        std::wstring pubVault   = argv[3];
        CreateDirectoryW(pubVault.c_str(), nullptr);
        SetFileAttributesW(pubVault.c_str(), FILE_ATTRIBUTE_HIDDEN);

        WIN32_FIND_DATAW fd = {};
        HANDLE hFind = FindFirstFileW(TidyJoin(pubDesktop, L"*").c_str(), &fd);
        if (hFind != INVALID_HANDLE_VALUE) {
            do {
                std::wstring name(fd.cFileName);
                if (name == L"." || name == L".." || _wcsicmp(name.c_str(), L"desktop.ini") == 0) continue;
                std::wstring src = TidyJoin(pubDesktop, name);
                std::wstring dst = TidyUniqueDst(pubVault, name, L"_bak");
                MoveFileExW(src.c_str(), dst.c_str(), 0);
            } while (FindNextFileW(hFind, &fd));
            FindClose(hFind);
        }
        return 0;
    }

    if (argc >= 5 && wcscmp(argv[1], L"--tidy-public-restore") == 0) {
        std::wstring pubDesktop = argv[2];
        std::wstring pubVault   = argv[3];
        std::wstring bakFolder  = argv[4];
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
                            if (!line.empty()) skipSet.insert(TidyToLower(sonic::ShellHelper::Utf8ToWide(line)));
                        }
                    }
                }
                CloseHandle(hSkip);
            }
        }

        // 1. 隐藏期间在公共桌面新增的快捷方式/文件，归档到 bakdesk 文件夹
        if (!bakFolder.empty() && bakFolder != L"-") {
            WIN32_FIND_DATAW fd = {};
            HANDLE hFind = FindFirstFileW(TidyJoin(pubDesktop, L"*").c_str(), &fd);
            if (hFind != INVALID_HANDLE_VALUE) {
                bool createdBak = TidyPathExists(bakFolder);
                do {
                    std::wstring name(fd.cFileName);
                    if (name == L"." || name == L".." || _wcsicmp(name.c_str(), L"desktop.ini") == 0) continue;
                    if (skipSet.find(TidyToLower(name)) != skipSet.end()) continue;
                    if (!createdBak) {
                        CreateDirectoryW(bakFolder.c_str(), nullptr);
                        createdBak = TidyPathExists(bakFolder);
                    }
                    if (createdBak) {
                        std::wstring src = TidyJoin(pubDesktop, name);
                        std::wstring dst = TidyUniqueDst(bakFolder, name, L"_新");
                        MoveFileExW(src.c_str(), dst.c_str(), 0);
                    }
                } while (FindNextFileW(hFind, &fd));
                FindClose(hFind);
            }
        }

        // 2. 将收纳箱内原公共桌面项全部移回
        WIN32_FIND_DATAW fd = {};
        HANDLE hFind = FindFirstFileW(TidyJoin(pubVault, L"*").c_str(), &fd);
        bool anyLeft = false;
        if (hFind != INVALID_HANDLE_VALUE) {
            do {
                std::wstring name(fd.cFileName);
                if (name == L"." || name == L"..") continue;
                std::wstring src = TidyJoin(pubVault, name);
                std::wstring dst = TidyUniqueDst(pubDesktop, name, L"_恢复");
                if (!MoveFileExW(src.c_str(), dst.c_str(), 0)) {
                    anyLeft = true;
                }
            } while (FindNextFileW(hFind, &fd));
            FindClose(hFind);
        }
        if (!anyLeft) {
            RemoveDirectoryW(pubVault.c_str());
        }
        return 0;
    }
    return 1;
}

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
    if (argv && argc >= 2 &&
        (wcscmp(argv[1], L"--tidy-public-hide") == 0 || wcscmp(argv[1], L"--tidy-public-restore") == 0)) {
        int rc = RunDesktopTidyHelperMode(argc, argv);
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
