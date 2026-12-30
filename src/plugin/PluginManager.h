#pragma once

#include "LauncherPluginAPI.h"
#include "core/Models.h"
#include <windows.h>
#include <atomic>
#include <functional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace sonic {

// 插件管理器：全面采用进程外沙箱宿主 (YGLauncher.exe --plugin-host + Windows Job Object 内存上限/防孤儿/崩溃自动禁用)
// 支持 DLL Shadow Copy 热加载、.py / .exe / .lnk / 文件与文件夹插件
class PluginManager {
public:
    static constexpr UINT kMsgPluginsChanged = WM_APP + 102;
    static constexpr UINT kMsgPluginPopupActive = WM_APP + 103;
    static constexpr UINT kMsgPluginBarRefresh = WM_APP + 104;
    static constexpr UINT kMsgPluginProcessExited = WM_APP + 107;

    PluginManager();
    ~PluginManager();

    void Initialize(HWND mainHwnd,
                    std::function<void(bool)> onPopupActiveChanged,
                    std::function<void()> onRefreshRequested,
                    std::function<void(const std::wstring& filePath)> onPluginAutoDisabled = nullptr);
    void Shutdown();

    void ScanAndLoadAll(const std::vector<std::wstring>& customPaths,
                        const std::vector<std::wstring>& disabledPaths,
                        const std::vector<std::wstring>& pausedPaths = {});
    bool ReloadPlugin(size_t index);
    void ReloadAllDllPlugins();
    void UnloadPlugin(size_t index);

    // 启用或禁用插件（禁用后仍保留在设置列表，不加载运行、不显示在底部栏）
    bool SetPluginDisabled(size_t index, bool disabled, std::vector<std::wstring>& pausedPaths);

    // 导入外部插件（复制到 plugins/ 目录，若在不加载/禁用名单中则自动恢复加载）
    bool ImportPluginFile(const std::wstring& srcPath,
                          std::vector<std::wstring>& disabledPaths,
                          std::vector<std::wstring>* pausedPaths = nullptr);

    // 卸载插件：停止运行并记录到不加载名单，不删除 plugins/ 目录原文件
    bool UninstallPlugin(size_t index,
                         std::vector<std::wstring>& customPaths,
                         std::vector<std::wstring>& disabledPaths,
                         std::vector<std::wstring>& pausedPaths);

    void TriggerPlugin(size_t index, HWND hostHwnd, RECT anchorRectScreen);
    bool TriggerPluginById(const std::wstring& pluginId, HWND hostHwnd);

    // 按需探活（仅在插件界面打开或刚触发交互后的短窗口内调用，平时待机 0 心跳）
    void CheckPluginHealth();
    bool HasActiveProbeWork() const;
    void SetPopupActiveState(bool active);
    void SetAppearance(bool isDark, uint8_t alpha);
    void OnPluginProcessExited(uint64_t instanceToken);

    const std::vector<PluginEntry>& Entries() const { return m_entries; }

private:
    struct LoadedDll {
        // 进程外沙箱句柄
        HANDLE hProcess = nullptr;
        DWORD processId = 0;
        HANDLE hJob = nullptr;
        HANDLE hPipe = INVALID_HANDLE_VALUE;
        HANDLE hWaitObj = nullptr;
        void* waitCtx = nullptr;
        uint64_t instanceToken = 0;
        bool outOfProcess = false;
        bool pingPending = false;
        int missedPongs = 0;
        ULONGLONG activeProbeUntilTick = 0;

        // 进程内回退句柄
        HMODULE module = nullptr;
        const SonicPluginAPI* api = nullptr;

        std::wstring shadowPath;
        FILETIME lastWriteTime = {};
    };

    struct CrashTracker {
        ULONGLONG windowStartTick = 0;
        int crashCount = 0;
        bool circuitOpen = false;
    };

    void CleanupRuntimeDir();
    bool LoadDllForEntry(size_t index);
    bool LaunchOutOfProcessHost(size_t index, const std::wstring& shadowPath);
    bool LoadInProcessFallback(size_t index, const std::wstring& shadowPath);
    void UnloadDllInternal(LoadedDll& dll, bool forceKill = false);
    bool SendPipeCommand(LoadedDll& dll, const std::string& cmd);
    void DisableFaultedPlugin(size_t index);
    void RecordCrash(const std::wstring& filePath);
    void ResetCrashTracker(const std::wstring& filePath);
    bool IsCircuitOpen(const std::wstring& filePath) const;

    void ParsePythonMetadata(const std::wstring& pyPath, std::wstring& outName, std::wstring& outDesc);
    void LaunchPythonScript(const std::wstring& pyPath);
    void StartDirectoryWatcher();
    void StopDirectoryWatcher();
    static FILETIME GetFileLastWriteTime(const std::wstring& path);
    static bool SameFileTime(const FILETIME& a, const FILETIME& b);
    static std::wstring NormalizePathKey(const std::wstring& path);

    static uint32_t WINAPI HostGetDataDir(wchar_t* buffer, uint32_t bufferChars);
    static void WINAPI HostSetPopupActive(BOOL active);
    static void WINAPI HostRequestRefresh();

    static PluginManager* s_instance;

    HWND m_mainHwnd = nullptr;
    SonicHostAPI m_hostApi = {};
    std::function<void(bool)> m_onPopupActive;
    std::function<void()> m_onRefreshRequested;
    std::function<void(const std::wstring&)> m_onPluginAutoDisabled;

    std::vector<PluginEntry> m_entries;
    std::vector<LoadedDll> m_dllStates;
    std::unordered_map<std::wstring, CrashTracker> m_crashTrackers;
    std::atomic<uint64_t> m_shadowCounter{ 1 };
    uint64_t m_instanceSeq = 1;
    bool m_popupActive = false;
    bool m_isDark = false;
    uint8_t m_alpha = 255;

    std::atomic<bool> m_stopWatch{ false };
    HANDLE m_watchDirHandle = INVALID_HANDLE_VALUE;
    std::thread m_watchThread;
};

} // namespace sonic
