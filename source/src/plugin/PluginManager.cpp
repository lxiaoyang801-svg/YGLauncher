#include "plugin/PluginManager.h"
#include "core/ShellHelper.h"

#include <algorithm>
#include <cstdio>
#include <cwctype>
#include <unordered_set>

namespace sonic {

namespace {

// 为插件子进程创建带硬内存限制与自动销毁的 Job Object
HANDLE CreateSandboxJobObject(size_t memoryLimitBytes) {
    HANDLE hJob = CreateJobObjectW(nullptr, nullptr);
    if (!hJob) return nullptr;

    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli = {};
    jeli.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_PROCESS_MEMORY;
    jeli.ProcessMemoryLimit = memoryLimitBytes;
    SetInformationJobObject(hJob, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
    return hJob;
}

} // namespace

PluginManager::PluginManager() = default;
PluginManager::~PluginManager() { Shutdown(); }

std::wstring PluginManager::NormalizePathKey(const std::wstring& path) {
    std::wstring key = ShellHelper::ExpandAppRelativePath(path);
    std::transform(key.begin(), key.end(), key.begin(), [](wchar_t c) {
        return static_cast<wchar_t>(std::towlower(c));
    });
    return key;
}

void PluginManager::Initialize(HWND mainHwnd,
                               std::function<void(bool)> onPopupActiveChanged,
                               std::function<void()> onRefreshRequested,
                               std::function<void(const std::wstring& filePath)> onPluginAutoDisabled) {
    m_mainHwnd = mainHwnd;
    m_onPopupActive = std::move(onPopupActiveChanged);
    m_onRefreshRequested = std::move(onRefreshRequested);
    m_onPluginAutoDisabled = std::move(onPluginAutoDisabled);

    CleanupRuntimeDir();
    StartDirectoryWatcher();
}

void PluginManager::Shutdown() {
    StopDirectoryWatcher();
    for (auto& dll : m_dllStates) {
        UnloadDllInternal(dll);
    }
    m_dllStates.clear();
    m_entries.clear();
}

void PluginManager::CleanupRuntimeDir() {
    std::wstring rtDir = ShellHelper::GetPluginsDir() + L"\\.runtime";
    ShellHelper::EnsureDirExists(rtDir);
    SetFileAttributesW(rtDir.c_str(), FILE_ATTRIBUTE_HIDDEN);

    WIN32_FIND_DATAW fd = {};
    HANDLE hFind = FindFirstFileW((rtDir + L"\\*").c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                DeleteFileW((rtDir + L"\\" + fd.cFileName).c_str());
            }
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }
}

FILETIME PluginManager::GetFileLastWriteTime(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA data = {};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) {
        return data.ftLastWriteTime;
    }
    return FILETIME{};
}

bool PluginManager::SameFileTime(const FILETIME& a, const FILETIME& b) {
    return a.dwLowDateTime == b.dwLowDateTime && a.dwHighDateTime == b.dwHighDateTime;
}

void PluginManager::RecordCrash(const std::wstring& filePath) {
    auto& tr = m_crashTrackers[NormalizePathKey(filePath)];
    ULONGLONG now = GetTickCount64();
    if (tr.windowStartTick == 0 || now - tr.windowStartTick > 60000) {
        tr.windowStartTick = now;
        tr.crashCount = 1;
    } else {
        ++tr.crashCount;
    }
    if (tr.crashCount >= 3) {
        tr.circuitOpen = true;
    }
}

void PluginManager::ResetCrashTracker(const std::wstring& filePath) {
    m_crashTrackers.erase(NormalizePathKey(filePath));
}

bool PluginManager::IsCircuitOpen(const std::wstring& filePath) const {
    auto it = m_crashTrackers.find(NormalizePathKey(filePath));
    return it != m_crashTrackers.end() && it->second.circuitOpen;
}

bool PluginManager::SendPipeCommand(LoadedDll& dll, const std::string& cmd) {
    if (dll.hPipe == INVALID_HANDLE_VALUE) return false;
    if (dll.hProcess && WaitForSingleObject(dll.hProcess, 0) == WAIT_OBJECT_0) return false;
    std::string payload = cmd + "\n";
    OVERLAPPED ov = {};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ov.hEvent) return false;
    DWORD written = 0;
    BOOL ok = WriteFile(dll.hPipe, payload.data(), static_cast<DWORD>(payload.size()), &written, &ov);
    if (!ok) {
        if (GetLastError() == ERROR_IO_PENDING) {
            DWORD wait = WaitForSingleObject(ov.hEvent, 500);
            if (wait == WAIT_OBJECT_0) {
                ok = GetOverlappedResult(dll.hPipe, &ov, &written, FALSE);
            } else {
                CancelIoEx(dll.hPipe, &ov);
                GetOverlappedResult(dll.hPipe, &ov, &written, TRUE);
                ok = FALSE;
            }
        }
    }
    CloseHandle(ov.hEvent);
    return ok == TRUE;
}

void PluginManager::DisableFaultedPlugin(size_t index) {
    if (index >= m_entries.size() || index >= m_dllStates.size()) return;
    UnloadDllInternal(m_dllStates[index], true);
    m_entries[index].loaded = false;
    m_entries[index].faulted = true;
    m_entries[index].disabled = true;
    RecordCrash(m_entries[index].filePath);
    if (m_onPluginAutoDisabled) {
        m_onPluginAutoDisabled(m_entries[index].filePath);
    }
}

struct ProcessExitWaitCtx {
    HWND mainHwnd = nullptr;
    uint64_t token = 0;
};

VOID CALLBACK OnProcessExitWaitCallback(PVOID lpParameter, BOOLEAN) {
    auto* ctx = reinterpret_cast<ProcessExitWaitCtx*>(lpParameter);
    if (ctx && ctx->mainHwnd && IsWindow(ctx->mainHwnd)) {
        PostMessageW(ctx->mainHwnd, PluginManager::kMsgPluginProcessExited,
                     static_cast<WPARAM>(ctx->token), 0);
    }
}

void PluginManager::UnloadDllInternal(LoadedDll& dll, bool forceKill) {
    if (dll.hWaitObj) {
        // 等待可能正在执行的微秒级 PostMessage 回调结束，再安全释放 waitCtx（0 泄漏、无竞态）
        UnregisterWaitEx(dll.hWaitObj, INVALID_HANDLE_VALUE);
        dll.hWaitObj = nullptr;
    }
    if (dll.waitCtx) {
        delete reinterpret_cast<ProcessExitWaitCtx*>(dll.waitCtx);
        dll.waitCtx = nullptr;
    }
    dll.instanceToken = 0;

    if (dll.outOfProcess) {
        if (dll.hPipe != INVALID_HANDLE_VALUE) {
            if (!forceKill) {
                SendPipeCommand(dll, "UNLOAD");
            }
            CloseHandle(dll.hPipe);
            dll.hPipe = INVALID_HANDLE_VALUE;
        }
        if (dll.hProcess) {
            if (forceKill || WaitForSingleObject(dll.hProcess, 150) == WAIT_TIMEOUT) {
                TerminateProcess(dll.hProcess, 1);
                WaitForSingleObject(dll.hProcess, 150);
            }
            CloseHandle(dll.hProcess);
            dll.hProcess = nullptr;
        }
        dll.processId = 0;
        if (dll.hJob) {
            CloseHandle(dll.hJob);
            dll.hJob = nullptr;
        }
        dll.outOfProcess = false;
        dll.pingPending = false;
        dll.missedPongs = 0;
        dll.activeProbeUntilTick = 0;
    }

    if (!dll.shadowPath.empty()) {
        DeleteFileW(dll.shadowPath.c_str());
        dll.shadowPath.clear();
    }
}

bool PluginManager::LaunchOutOfProcessHost(size_t index, const std::wstring& shadowPath) {
    // 方案 A：使用自身 YGLauncher.exe --plugin-host 自拉起轻量沙箱子进程，磁盘仅单文件
    std::wstring hostExe = ShellHelper::GetExePath();
    if (!ShellHelper::PathExists(hostExe)) return false;

    auto& entry = m_entries[index];
    auto& state = m_dllStates[index];

    std::wstring pipeName = L"\\\\.\\pipe\\YGPluginHost_" +
                            std::to_wstring(GetCurrentProcessId()) + L"_" +
                            std::to_wstring(m_shadowCounter++);

    HANDLE hPipe = CreateNamedPipeW(
        pipeName.c_str(),
        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
        1, 4096, 4096, 0, nullptr);
    if (hPipe == INVALID_HANDLE_VALUE) return false;

    wchar_t hwndHex[32] = {};
    swprintf_s(hwndHex, L"%llx", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(m_mainHwnd)));

    std::wstring cmd = L"\"" + hostExe + L"\" --plugin-host \"" + shadowPath + L"\" \"" +
                       ShellHelper::GetDataDir() + L"\" " + hwndHex + L" \"" + pipeName + L"\"";
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(hostExe.c_str(), cmdBuf.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
                        ShellHelper::GetExeDir().c_str(), &si, &pi)) {
        CloseHandle(hPipe);
        return false;
    }

    // 绑定 Windows Job Object（默认 512MB 防雪崩安全兜底上限 + 主程序退出自动清理全部子/孙进程）
    HANDLE hJob = CreateSandboxJobObject(512ULL * 1024 * 1024);
    if (hJob) {
        if (!AssignProcessToJobObject(hJob, pi.hProcess)) {
            // 若旧系统嵌套 Job 失败，释放未绑定的 Job 句柄避免泄漏
            CloseHandle(hJob);
            hJob = nullptr;
        }
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);

    // 异步等待子进程连接命名管道（同时监控子进程退出，彻底杜绝 DllMain 崩溃导致主线程卡死）
    bool connected = false;
    OVERLAPPED connOv = {};
    connOv.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (connOv.hEvent) {
        if (ConnectNamedPipe(hPipe, &connOv)) {
            connected = true;
        } else {
            DWORD err = GetLastError();
            if (err == ERROR_PIPE_CONNECTED) {
                connected = true;
            } else if (err == ERROR_IO_PENDING) {
                HANDLE waits[2] = { connOv.hEvent, pi.hProcess };
                DWORD wr = WaitForMultipleObjects(2, waits, FALSE, 2500);
                if (wr == WAIT_OBJECT_0) {
                    DWORD dummy = 0;
                    connected = (GetOverlappedResult(hPipe, &connOv, &dummy, FALSE) == TRUE);
                } else {
                    CancelIoEx(hPipe, &connOv);
                    DWORD dummy = 0;
                    GetOverlappedResult(hPipe, &connOv, &dummy, TRUE);
                }
            }
        }
        CloseHandle(connOv.hEvent);
    }
    if (!connected) {
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hProcess);
        if (hJob) CloseHandle(hJob);
        CloseHandle(hPipe);
        return false;
    }

    // 轮询等待元数据行到达，避免子进程异常卡死主线程
    std::string metaLine;
    ULONGLONG startTick = GetTickCount64();
    while (GetTickCount64() - startTick < 2500) {
        DWORD avail = 0;
        if (PeekNamedPipe(hPipe, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
            char buf[512] = {};
            OVERLAPPED rdOv = {};
            rdOv.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            DWORD read = 0;
            BOOL ok = ReadFile(hPipe, buf, std::min<DWORD>(avail, sizeof(buf) - 1), &read, &rdOv);
            if (!ok && GetLastError() == ERROR_IO_PENDING && rdOv.hEvent) {
                if (WaitForSingleObject(rdOv.hEvent, 300) == WAIT_OBJECT_0) {
                    ok = GetOverlappedResult(hPipe, &rdOv, &read, FALSE);
                } else {
                    CancelIoEx(hPipe, &rdOv);
                    GetOverlappedResult(hPipe, &rdOv, &read, TRUE);
                }
            }
            if (rdOv.hEvent) CloseHandle(rdOv.hEvent);
            if (ok && read > 0) {
                metaLine.append(buf, read);
                size_t nl = metaLine.find('\n');
                if (nl != std::string::npos) {
                    metaLine.resize(nl);
                    break;
                }
            }
        }
        if (WaitForSingleObject(pi.hProcess, 15) == WAIT_OBJECT_0) {
            break; // 子进程初始化失败退出
        }
    }

    if (metaLine.rfind("META|", 0) != 0) {
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hProcess);
        if (hJob) CloseHandle(hJob);
        CloseHandle(hPipe);
        return false;
    }

    // 解析 META|id|name|desc
    size_t p1 = metaLine.find('|', 5);
    size_t p2 = (p1 != std::string::npos) ? metaLine.find('|', p1 + 1) : std::string::npos;
    if (p1 != std::string::npos && p2 != std::string::npos) {
        std::wstring id = ShellHelper::Utf8ToWide(metaLine.substr(5, p1 - 5));
        std::wstring name = ShellHelper::Utf8ToWide(metaLine.substr(p1 + 1, p2 - p1 - 1));
        std::wstring desc = ShellHelper::Utf8ToWide(metaLine.substr(p2 + 1));
        if (!id.empty()) entry.id = id;
        if (!name.empty()) entry.name = name;
        if (!desc.empty()) entry.description = desc;
    }

    state.outOfProcess = true;
    state.hProcess = pi.hProcess;
    state.processId = pi.dwProcessId;
    state.hJob = hJob;
    state.hPipe = hPipe;
    state.shadowPath = shadowPath;
    state.lastWriteTime = GetFileLastWriteTime(entry.filePath);
    state.instanceToken = ++m_instanceSeq;
    state.pingPending = false;
    state.missedPongs = 0;
    state.activeProbeUntilTick = 0;

    // 注册内核事件监听进程退出：0% CPU、0 轮询，崩溃/爆内存强杀 1ms 内自动回调
    auto* ctx = new ProcessExitWaitCtx{ m_mainHwnd, state.instanceToken };
    if (RegisterWaitForSingleObject(&state.hWaitObj, pi.hProcess, &OnProcessExitWaitCallback,
                                    ctx, INFINITE, WT_EXECUTEONLYONCE)) {
        state.waitCtx = ctx;
    } else {
        delete ctx;
    }

    entry.loaded = true;
    entry.faulted = false;
    // 启动后立即同步当前主程序深浅主题与透明度
    {
        char appCmd[48] = {};
        std::snprintf(appCmd, sizeof(appCmd), "APPEARANCE %d %u\n", m_isDark ? 1 : 0, static_cast<unsigned>(m_alpha));
        SendPipeCommand(state, appCmd);
    }
    return true;
}

void PluginManager::SetAppearance(bool isDark, uint8_t alpha) {
    m_isDark = isDark;
    m_alpha = alpha;
    char appCmd[48] = {};
    std::snprintf(appCmd, sizeof(appCmd), "APPEARANCE %d %u\n", m_isDark ? 1 : 0, static_cast<unsigned>(m_alpha));
    for (auto& st : m_dllStates) {
        if (st.outOfProcess && st.hPipe != INVALID_HANDLE_VALUE) {
            SendPipeCommand(st, appCmd);
        }
    }
}

bool PluginManager::LoadDllForEntry(size_t index) {
    if (index >= m_entries.size() || m_entries[index].type != PluginType::Dll) return false;

    auto& entry = m_entries[index];
    if (entry.disabled) return false;
    auto& state = m_dllStates[index];
    UnloadDllInternal(state);
    entry.loaded = false;

    if (IsCircuitOpen(entry.filePath)) {
        entry.faulted = true;
        return false;
    }
    if (!ShellHelper::PathExists(entry.filePath)) return false;

    std::wstring rtDir = ShellHelper::GetPluginsDir() + L"\\.runtime";
    ShellHelper::EnsureDirExists(rtDir);
    std::wstring baseName = ShellHelper::GetFileNameWithoutExt(entry.filePath);
    std::wstring shadowPath = rtDir + L"\\" + baseName + L"_" +
                              std::to_wstring(GetTickCount64()) + L"_" +
                              std::to_wstring(m_shadowCounter++) + L".dll";

    if (!CopyFileW(entry.filePath.c_str(), shadowPath.c_str(), FALSE)) return false;

    // 强制仅在进程外沙箱宿主隔离运行（绝不把崩溃/异常 DLL 回退加载进主进程）
    if (LaunchOutOfProcessHost(index, shadowPath)) return true;

    DeleteFileW(shadowPath.c_str());
    DisableFaultedPlugin(index);
    return false;
}

void PluginManager::SetPopupActiveState(bool active) {
    m_popupActive = active;
    if (!active) {
        // 浮窗关闭回到待机态，清除挂起心跳计数，避免下次打开误计
        for (auto& st : m_dllStates) {
            st.pingPending = false;
            st.missedPongs = 0;
        }
    }
}

bool PluginManager::HasActiveProbeWork() const {
    ULONGLONG now = GetTickCount64();
    for (size_t i = 0; i < m_entries.size() && i < m_dllStates.size(); ++i) {
        if (m_entries[i].type != PluginType::Dll || !m_entries[i].loaded) continue;
        if (!m_dllStates[i].outOfProcess) continue;
        if (m_popupActive || now <= m_dllStates[i].activeProbeUntilTick) {
            return true;
        }
    }
    return false;
}

void PluginManager::OnPluginProcessExited(uint64_t instanceToken) {
    if (instanceToken == 0) return;
    for (size_t i = 0; i < m_entries.size() && i < m_dllStates.size(); ++i) {
        if (m_dllStates[i].instanceToken == instanceToken && m_entries[i].loaded) {
            DisableFaultedPlugin(i);
            if (m_onRefreshRequested) m_onRefreshRequested();
            return;
        }
    }
}

void PluginManager::CheckPluginHealth() {
    bool changed = false;
    ULONGLONG now = GetTickCount64();
    for (size_t i = 0; i < m_entries.size() && i < m_dllStates.size(); ++i) {
        if (m_entries[i].type != PluginType::Dll || !m_entries[i].loaded) continue;
        auto& st = m_dllStates[i];
        if (!st.outOfProcess || !st.hProcess) continue;

        // 仅对活跃期（浮窗打开中）或交互后短窗口内的插件执行按需探活，闲置插件 0 通信
        if (!m_popupActive && now > st.activeProbeUntilTick) {
            st.pingPending = false;
            st.missedPongs = 0;
            continue;
        }

        if (WaitForSingleObject(st.hProcess, 0) == WAIT_OBJECT_0) {
            DisableFaultedPlugin(i);
            changed = true;
            continue;
        }

        bool gotPong = false;
        DWORD avail = 0;
        while (st.hPipe != INVALID_HANDLE_VALUE &&
               PeekNamedPipe(st.hPipe, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
            char buf[256] = {};
            OVERLAPPED rdOv = {};
            rdOv.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            DWORD read = 0;
            BOOL ok = ReadFile(st.hPipe, buf, std::min<DWORD>(avail, sizeof(buf) - 1), &read, &rdOv);
            if (!ok && GetLastError() == ERROR_IO_PENDING && rdOv.hEvent) {
                if (WaitForSingleObject(rdOv.hEvent, 100) == WAIT_OBJECT_0) {
                    ok = GetOverlappedResult(st.hPipe, &rdOv, &read, FALSE);
                } else {
                    CancelIoEx(st.hPipe, &rdOv);
                    GetOverlappedResult(st.hPipe, &rdOv, &read, TRUE);
                }
            }
            if (rdOv.hEvent) CloseHandle(rdOv.hEvent);
            if (!ok || read == 0) break;
            if (std::string(buf, read).find("PONG") != std::string::npos) {
                gotPong = true;
            }
        }
        if (st.pingPending) {
            if (gotPong) st.missedPongs = 0;
            else st.missedPongs++;
        }
        if (st.missedPongs >= 3 || !SendPipeCommand(st, "PING")) {
            DisableFaultedPlugin(i);
            changed = true;
        } else {
            st.pingPending = true;
        }
    }
    if (changed && m_onRefreshRequested) {
        m_onRefreshRequested();
    }
}

void PluginManager::ParsePythonMetadata(const std::wstring& pyPath, std::wstring& outName, std::wstring& outDesc) {
    outName = ShellHelper::GetFileNameWithoutExt(pyPath);
    outDesc = L"Python 插件: " + pyPath;

    HANDLE hFile = CreateFileW(pyPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return;

    char buf[1024] = {};
    DWORD read = 0;
    ReadFile(hFile, buf, sizeof(buf) - 1, &read, nullptr);
    CloseHandle(hFile);

    std::string head(buf, read);
    size_t start = 0;
    for (int lineIdx = 0; lineIdx < 15 && start < head.size(); ++lineIdx) {
        size_t end = head.find('\n', start);
        std::string line = (end == std::string::npos) ? head.substr(start) : head.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();

        auto extractTag = [&](const std::string& tag, std::wstring& target) {
            size_t pos = line.find(tag);
            if (pos != std::string::npos) {
                std::string val = line.substr(pos + tag.size());
                while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.erase(val.begin());
                if (!val.empty()) target = ShellHelper::Utf8ToWide(val);
            }
        };
        extractTag("@name:", outName);
        extractTag("@desc:", outDesc);

        if (end == std::string::npos) break;
        start = end + 1;
    }
}

void PluginManager::ScanAndLoadAll(const std::vector<std::wstring>& customPaths,
                                   const std::vector<std::wstring>& disabledPaths,
                                   const std::vector<std::wstring>& pausedPaths) {
    struct Candidate {
        std::wstring path;
        PluginType type;
        bool custom;
        bool paused;
    };
    std::vector<Candidate> candidates;
    std::unordered_set<std::wstring> seen;
    std::unordered_set<std::wstring> disabledSet;
    for (const auto& dp : disabledPaths) {
        disabledSet.insert(NormalizePathKey(dp));
    }
    std::unordered_set<std::wstring> pausedSet;
    for (const auto& pp : pausedPaths) {
        pausedSet.insert(NormalizePathKey(pp));
    }

    auto tryAdd = [&](const std::wstring& rawPath, bool custom) {
        if (rawPath.empty()) return;
        std::wstring path = ShellHelper::ExpandAppRelativePath(rawPath);
        bool diskExists = ShellHelper::PathExists(path);
        bool isVirtualOrCmd = custom && (ShellHelper::IsSystemActionPath(path) ||
                                         ShellHelper::IsUrlPath(path) ||
                                         !ShellHelper::ResolveCommandExecutable(path).empty() ||
                                         path.find(L' ') != std::wstring::npos);
        if (!diskExists && !isVirtualOrCmd) return;
        std::wstring normKey = NormalizePathKey(path);
        if (disabledSet.count(normKey)) return;

        DWORD attr = diskExists ? GetFileAttributesW(path.c_str()) : INVALID_FILE_ATTRIBUTES;
        bool isDir = (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
        std::wstring ext = (diskExists && !isDir) ? ShellHelper::GetExtensionLower(path) : L"";
        PluginType type;
        if (diskExists && !isDir && ext == L".dll") type = PluginType::Dll;
        else if (diskExists && !isDir && (ext == L".py" || ext == L".pyw")) type = PluginType::Python;
        else if (custom || (diskExists && !isDir && (ext == L".exe" || ext == L".bat" || ext == L".cmd" || ext == L".lnk"))) type = PluginType::Exe;
        else return;

        if (seen.insert(normKey).second) {
            candidates.push_back({ path, type, custom, pausedSet.count(normKey) > 0 });
        }
    };

    std::wstring plugDir = ShellHelper::GetPluginsDir();
    WIN32_FIND_DATAW fd = {};
    HANDLE hFind = FindFirstFileW((plugDir + L"\\*").c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                tryAdd(plugDir + L"\\" + fd.cFileName, false);
            }
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }

    for (const auto& cp : customPaths) {
        tryAdd(cp, true);
    }

    std::vector<PluginEntry> newEntries;
    std::vector<LoadedDll> newStates;

    for (const auto& c : candidates) {
        int oldIdx = -1;
        for (size_t i = 0; i < m_entries.size(); ++i) {
            if (_wcsicmp(m_entries[i].filePath.c_str(), c.path.c_str()) == 0) {
                oldIdx = static_cast<int>(i);
                break;
            }
        }

        if (c.type == PluginType::Dll && !c.paused && oldIdx >= 0 && m_entries[oldIdx].loaded) {
            FILETIME curTime = GetFileLastWriteTime(c.path);
            if (SameFileTime(curTime, m_dllStates[oldIdx].lastWriteTime)) {
                PluginEntry e = m_entries[oldIdx];
                e.customAdded = c.custom;
                e.disabled = false;
                newEntries.push_back(std::move(e));
                newStates.push_back(std::move(m_dllStates[oldIdx]));
                m_dllStates[oldIdx] = LoadedDll{};
                continue;
            }
        }

        PluginEntry entry;
        entry.id = c.path;
        entry.filePath = c.path;
        entry.type = c.type;
        entry.customAdded = c.custom;
        entry.disabled = c.paused;
        entry.faulted = IsCircuitOpen(c.path) || (oldIdx >= 0 && m_entries[oldIdx].faulted && c.paused);

        if (c.type == PluginType::Python) {
            ParsePythonMetadata(c.path, entry.name, entry.description);
        } else {
            DWORD attr = GetFileAttributesW(c.path.c_str());
            if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
                std::wstring trimmed = c.path;
                while (trimmed.size() > 1 && (trimmed.back() == L'\\' || trimmed.back() == L'/')) trimmed.pop_back();
                size_t slash = trimmed.find_last_of(L"\\/");
                entry.name = (slash == std::wstring::npos) ? trimmed : trimmed.substr(slash + 1);
            } else {
                entry.name = ShellHelper::GetFileNameWithoutExt(c.path);
            }
            entry.description = c.path;
        }

        newEntries.push_back(std::move(entry));
        newStates.push_back(LoadedDll{});
    }

    for (auto& oldDll : m_dllStates) {
        UnloadDllInternal(oldDll);
    }

    m_entries = std::move(newEntries);
    m_dllStates = std::move(newStates);

    for (size_t i = 0; i < m_entries.size(); ++i) {
        if (m_entries[i].type == PluginType::Dll && !m_entries[i].disabled && !m_entries[i].loaded && !m_entries[i].faulted) {
            LoadDllForEntry(i);
        }
    }
}

bool PluginManager::SetPluginDisabled(size_t index, bool disabled, std::vector<std::wstring>& pausedPaths) {
    if (index >= m_entries.size()) return false;
    auto& entry = m_entries[index];
    std::wstring normKey = NormalizePathKey(entry.filePath);

    pausedPaths.erase(std::remove_if(pausedPaths.begin(), pausedPaths.end(), [&](const std::wstring& p) {
        return NormalizePathKey(p) == normKey;
    }), pausedPaths.end());

    if (disabled) {
        pausedPaths.push_back(entry.filePath);
        if (entry.type == PluginType::Dll) {
            UnloadDllInternal(m_dllStates[index], false);
            entry.loaded = false;
        }
        entry.disabled = true;
        return true;
    } else {
        entry.disabled = false;
        entry.faulted = false;
        ResetCrashTracker(entry.filePath);
        if (entry.type == PluginType::Dll) {
            return LoadDllForEntry(index);
        }
        return true;
    }
}

bool PluginManager::ReloadPlugin(size_t index) {
    if (index >= m_entries.size()) return false;
    ResetCrashTracker(m_entries[index].filePath);
    m_entries[index].faulted = false;
    if (m_entries[index].type == PluginType::Dll) {
        return LoadDllForEntry(index);
    }
    if (m_entries[index].type == PluginType::Python) {
        ParsePythonMetadata(m_entries[index].filePath, m_entries[index].name, m_entries[index].description);
        return true;
    }
    return true;
}

void PluginManager::ReloadAllDllPlugins() {
    for (size_t i = 0; i < m_entries.size(); ++i) {
        if (m_entries[i].type == PluginType::Dll) {
            ResetCrashTracker(m_entries[i].filePath);
            m_entries[i].faulted = false;
            LoadDllForEntry(i);
        }
    }
}

void PluginManager::UnloadPlugin(size_t index) {
    if (index >= m_entries.size()) return;
    if (m_entries[index].type == PluginType::Dll) {
        UnloadDllInternal(m_dllStates[index]);
        m_entries[index].loaded = false;
    }
}

bool PluginManager::ImportPluginFile(const std::wstring& srcPath,
                                     std::vector<std::wstring>& disabledPaths,
                                     std::vector<std::wstring>* pausedPaths) {
    if (!ShellHelper::PathExists(srcPath)) return false;
    std::wstring ext = ShellHelper::GetExtensionLower(srcPath);
    if (ext != L".dll" && ext != L".py" && ext != L".pyw" && ext != L".exe" && ext != L".bat") {
        return false;
    }
    size_t slash = srcPath.find_last_of(L"\\/");
    std::wstring fileName = (slash == std::wstring::npos) ? srcPath : srcPath.substr(slash + 1);
    std::wstring dstPath = ShellHelper::GetPluginsDir() + L"\\" + fileName;
    if (_wcsicmp(srcPath.c_str(), dstPath.c_str()) != 0) {
        if (!CopyFileW(srcPath.c_str(), dstPath.c_str(), FALSE)) {
            return false;
        }
    }
    // 如果该插件之前被卸载或禁用过，重新导入时自动移出名单恢复加载
    std::wstring dstKey = NormalizePathKey(dstPath);
    std::wstring srcKey = NormalizePathKey(srcPath);
    disabledPaths.erase(std::remove_if(disabledPaths.begin(), disabledPaths.end(), [&](const std::wstring& p) {
        std::wstring k = NormalizePathKey(p);
        return k == dstKey || k == srcKey;
    }), disabledPaths.end());
    if (pausedPaths) {
        pausedPaths->erase(std::remove_if(pausedPaths->begin(), pausedPaths->end(), [&](const std::wstring& p) {
            std::wstring k = NormalizePathKey(p);
            return k == dstKey || k == srcKey;
        }), pausedPaths->end());
    }
    return true;
}

bool PluginManager::UninstallPlugin(size_t index,
                                    std::vector<std::wstring>& customPaths,
                                    std::vector<std::wstring>& disabledPaths,
                                    std::vector<std::wstring>& pausedPaths) {
    if (index >= m_entries.size()) return false;
    std::wstring filePath = m_entries[index].filePath;
    bool isCustom = m_entries[index].customAdded;

    // 1. 先彻底停止插件运行（结束沙箱进程或卸载 DLL）
    if (m_entries[index].type == PluginType::Dll) {
        UnloadDllInternal(m_dllStates[index]);
    }
    ResetCrashTracker(filePath);

    // 同步清理禁用名单中的旧路径
    std::wstring normKey = NormalizePathKey(filePath);
    pausedPaths.erase(std::remove_if(pausedPaths.begin(), pausedPaths.end(), [&](const std::wstring& p) {
        return NormalizePathKey(p) == normKey;
    }), pausedPaths.end());

    // 2. 不删除 plugins/ 目录里的原文件：外部插件移出 customPaths，内置目录插件加入不加载名单
    if (isCustom) {
        customPaths.erase(std::remove_if(customPaths.begin(), customPaths.end(), [&](const std::wstring& p) {
            return NormalizePathKey(p) == normKey;
        }), customPaths.end());
    } else {
        bool alreadyDisabled = false;
        for (const auto& dp : disabledPaths) {
            if (NormalizePathKey(dp) == normKey) {
                alreadyDisabled = true;
                break;
            }
        }
        if (!alreadyDisabled) {
            disabledPaths.push_back(ShellHelper::TryConvertToAppRelativePath(filePath, false));
        }
    }

    ScanAndLoadAll(customPaths, disabledPaths, pausedPaths);
    return true;
}

namespace {

bool IsValidRealPythonExe(const std::wstring& path) {
    if (path.empty()) return false;
    std::wstring low = path;
    std::transform(low.begin(), low.end(), low.begin(), [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
    // 排除 Windows 微软商店 0 字节 App Execution Alias 假占位符
    if (low.find(L"\\microsoft\\windowsapps\\") != std::wstring::npos) return false;
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return false;
    if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return false;
    return (fad.nFileSizeHigh > 0 || fad.nFileSizeLow > 0);
}

std::wstring FindRealPythonExecutable(bool preferWindowless) {
    const wchar_t* exeName = preferWindowless ? L"pythonw.exe" : L"python.exe";
    const wchar_t* fallbackName = L"python.exe";

    auto searchInPath = [](const wchar_t* name) -> std::wstring {
        // 显式仅搜索系统 PATH 环境变量，避免传 nullptr 默认优先搜索当前目录导致同名劫持
        DWORD pathLen = GetEnvironmentVariableW(L"PATH", nullptr, 0);
        if (pathLen == 0) return L"";
        std::wstring envPath(pathLen, L'\0');
        DWORD got = GetEnvironmentVariableW(L"PATH", &envPath[0], pathLen);
        if (got == 0) return L"";
        envPath.resize(got);
        wchar_t buf[MAX_PATH * 2] = {};
        if (SearchPathW(envPath.c_str(), name, nullptr, _countof(buf), buf, nullptr) > 0) {
            std::wstring p(buf);
            if (IsValidRealPythonExe(p)) return p;
        }
        return L"";
    };

    std::wstring found = searchInPath(exeName);
    if (!found.empty()) return found;
    if (preferWindowless) {
        found = searchInPath(fallbackName);
        if (!found.empty()) return found;
    }

    // 探测常见 Python 安装目录
    auto scanRoot = [&](const std::wstring& baseDir, const wchar_t* pattern) -> std::wstring {
        WIN32_FIND_DATAW fd = {};
        HANDLE h = FindFirstFileW((baseDir + L"\\" + pattern).c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return L"";
        std::wstring best;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                std::wstring cand = baseDir + L"\\" + fd.cFileName + L"\\" + exeName;
                if (IsValidRealPythonExe(cand)) { best = cand; break; }
                if (preferWindowless) {
                    cand = baseDir + L"\\" + fd.cFileName + L"\\" + fallbackName;
                    if (IsValidRealPythonExe(cand)) { best = cand; break; }
                }
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
        return best;
    };

    wchar_t envBuf[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", envBuf, MAX_PATH) > 0) {
        found = scanRoot(std::wstring(envBuf) + L"\\Programs\\Python", L"Python*");
        if (!found.empty()) return found;
    }
    found = scanRoot(L"C:", L"Python*");
    if (!found.empty()) return found;

    if (GetEnvironmentVariableW(L"USERPROFILE", envBuf, MAX_PATH) > 0) {
        std::wstring up(envBuf);
        for (const wchar_t* sub : { L"\\anaconda3\\", L"\\miniconda3\\" }) {
            std::wstring cand = up + sub + exeName;
            if (IsValidRealPythonExe(cand)) return cand;
        }
    }
    return searchInPath(L"py.exe");
}

} // namespace

void PluginManager::LaunchPythonScript(const std::wstring& pyPath) {
    std::wstring workDir = ShellHelper::GetParentDir(pyPath);
    std::wstring ext = ShellHelper::GetExtensionLower(pyPath);
    bool isPyw = (ext == L".pyw");

    std::wstring pyExe = FindRealPythonExecutable(isPyw);
    if (pyExe.empty()) {
        MessageBoxW(m_mainHwnd,
                    L"未检测到本机 Python 运行环境。\n请先安装 Python（建议勾选 Add to PATH）后再运行 .py 插件脚本。",
                    L"YG启动器", MB_OK | MB_ICONWARNING);
        return;
    }

    std::wstring cmd = L"\"" + pyExe + L"\" \"" + pyPath + L"\"";

    SetEnvironmentVariableW(L"YG_DATA_DIR", ShellHelper::GetDataDir().c_str());
    SetEnvironmentVariableW(L"YG_PLUGIN_DIR", ShellHelper::GetPluginsDir().c_str());

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');

    // .py 正常弹出可见控制台（跑完自动关闭）；.pyw 无控制台直接运行 GUI
    DWORD createFlags = isPyw ? 0 : CREATE_NEW_CONSOLE;
    if (CreateProcessW(pyExe.c_str(), cmdBuf.data(), nullptr, nullptr, FALSE,
                       createFlags, nullptr,
                       workDir.empty() ? nullptr : workDir.c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    } else {
        ShellHelper::ExecuteFile(pyPath, L"", workDir, m_mainHwnd);
    }
}

void PluginManager::TriggerPlugin(size_t index, HWND hostHwnd, RECT anchorRectScreen) {
    if (index >= m_entries.size()) return;

    auto& entry = m_entries[index];
    if (entry.disabled) return;
    if (entry.type == PluginType::Dll) {
        if (!entry.loaded) {
            ResetCrashTracker(entry.filePath);
            entry.faulted = false;
            if (!LoadDllForEntry(index)) return;
        }
        auto& st = m_dllStates[index];
        if (st.outOfProcess) {
            // 授予插件沙箱子进程前台置前权限，确保其浮窗能正常激活输入及回贴原窗口
            if (st.processId != 0) AllowSetForegroundWindow(st.processId);
            char cmd[128];
            std::snprintf(cmd, sizeof(cmd), "CLICK %ld %ld %ld %ld",
                          anchorRectScreen.left, anchorRectScreen.top,
                          anchorRectScreen.right, anchorRectScreen.bottom);
            if (!SendPipeCommand(st, cmd)) {
                DisableFaultedPlugin(index);
                if (m_onRefreshRequested) m_onRefreshRequested();
            } else {
                // 触发交互后开启按需探活窗口，检测是否陷入死循环卡死
                st.activeProbeUntilTick = GetTickCount64() + 15000;
            }
        }
    } else if (entry.type == PluginType::Python) {
        LaunchPythonScript(entry.filePath);
    } else {
        // 统一走 ShellHelper::Launch，原生支持程序/文件/文件夹/网址/命令行及 yg-action 系统功能（如音量加减）
        LaunchItem tmp;
        tmp.rawPath = entry.filePath;
        tmp.targetPath = entry.filePath;
        tmp.name = entry.name;
        ShellHelper::Launch(tmp, false, hostHwnd);
    }
}

bool PluginManager::TriggerPluginById(const std::wstring& pluginId, HWND hostHwnd) {
    for (size_t i = 0; i < m_entries.size(); ++i) {
        if (_wcsicmp(m_entries[i].id.c_str(), pluginId.c_str()) == 0 ||
            _wcsicmp(m_entries[i].filePath.c_str(), pluginId.c_str()) == 0) {
            auto& entry = m_entries[i];
            if (entry.disabled) return false;
            if (entry.type == PluginType::Dll) {
                if (!entry.loaded) {
                    ResetCrashTracker(entry.filePath);
                    entry.faulted = false;
                    if (!LoadDllForEntry(i)) return false;
                }
                auto& st = m_dllStates[i];
                if (st.outOfProcess) {
                    if (st.processId != 0) AllowSetForegroundWindow(st.processId);
                    if (!SendPipeCommand(st, "TOGGLE")) {
                        DisableFaultedPlugin(i);
                        if (m_onRefreshRequested) m_onRefreshRequested();
                        return false;
                    }
                    st.activeProbeUntilTick = GetTickCount64() + 15000;
                    return true;
                }
                return false;
            } else {
                RECT rc = {};
                TriggerPlugin(i, hostHwnd, rc);
                return true;
            }
        }
    }
    return false;
}

void PluginManager::StartDirectoryWatcher() {
    StopDirectoryWatcher();
    m_stopWatch = false;
    std::wstring dir = ShellHelper::GetPluginsDir();

    m_watchDirHandle = CreateFileW(
        dir.c_str(),
        FILE_LIST_DIRECTORY,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
        nullptr);

    if (m_watchDirHandle == INVALID_HANDLE_VALUE) return;

    m_watchStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!m_watchStopEvent) {
        CloseHandle(m_watchDirHandle);
        m_watchDirHandle = INVALID_HANDLE_VALUE;
        return;
    }

    m_watchThread = std::thread([this]() {
        HANDLE hIoEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!hIoEvent) return;
        BYTE buffer[4096];
        while (!m_stopWatch) {
            OVERLAPPED ov = {};
            ov.hEvent = hIoEvent;
            ResetEvent(hIoEvent);
            BOOL ok = ReadDirectoryChangesW(
                m_watchDirHandle, buffer, sizeof(buffer), FALSE,
                FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE,
                nullptr, &ov, nullptr);
            if (!ok && GetLastError() != ERROR_IO_PENDING) break;

            HANDLE waits[2] = { m_watchStopEvent, hIoEvent };
            DWORD wr = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
            if (wr != WAIT_OBJECT_0 + 1 || m_stopWatch) {
                CancelIoEx(m_watchDirHandle, &ov);
                DWORD dummy = 0;
                GetOverlappedResult(m_watchDirHandle, &ov, &dummy, TRUE);
                break;
            }
            DWORD bytesReturned = 0;
            if (!GetOverlappedResult(m_watchDirHandle, &ov, &bytesReturned, FALSE)) break;
            if (bytesReturned > 0 && m_mainHwnd && IsWindow(m_mainHwnd)) {
                if (WaitForSingleObject(m_watchStopEvent, 300) == WAIT_OBJECT_0) break;
                if (!m_stopWatch && IsWindow(m_mainHwnd)) {
                    PostMessageW(m_mainHwnd, kMsgPluginsChanged, 0, 0);
                }
            }
        }
        CloseHandle(hIoEvent);
    });
}

void PluginManager::StopDirectoryWatcher() {
    m_stopWatch = true;
    if (m_watchStopEvent) {
        SetEvent(m_watchStopEvent);
    }
    if (m_watchDirHandle != INVALID_HANDLE_VALUE) {
        CancelIoEx(m_watchDirHandle, nullptr);
    }
    // 必须先等待监听线程彻底退出，再关闭目录句柄与事件句柄，杜绝句柄竞争
    if (m_watchThread.joinable()) {
        m_watchThread.join();
    }
    if (m_watchDirHandle != INVALID_HANDLE_VALUE) {
        CloseHandle(m_watchDirHandle);
        m_watchDirHandle = INVALID_HANDLE_VALUE;
    }
    if (m_watchStopEvent) {
        CloseHandle(m_watchStopEvent);
        m_watchStopEvent = nullptr;
    }
}

} // namespace sonic
