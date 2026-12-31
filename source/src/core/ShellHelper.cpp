#include "core/ShellHelper.h"

#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <algorithm>
#include <cwctype>
#include <functional>
#include <unordered_set>

namespace sonic {

std::wstring ShellHelper::GetExePath() {
    wchar_t buf[MAX_PATH * 4] = {};
    DWORD len = GetModuleFileNameW(nullptr, buf, _countof(buf));
    return std::wstring(buf, len);
}

std::wstring ShellHelper::GetExeDir() {
    return GetParentDir(GetExePath());
}

std::wstring ShellHelper::GetDataDir() {
    std::wstring dir = GetExeDir() + L"\\data";
    EnsureDirExists(dir);
    return dir;
}

std::wstring ShellHelper::GetIconsDir() {
    std::wstring dir = GetDataDir() + L"\\icons";
    EnsureDirExists(dir);
    return dir;
}

std::wstring ShellHelper::GetPluginsDir() {
    std::wstring dir = GetExeDir() + L"\\plugins";
    EnsureDirExists(dir);
    return dir;
}

void ShellHelper::EnsureDirExists(const std::wstring& dir) {
    if (dir.empty()) return;
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
}

bool ShellHelper::PathExists(const std::wstring& path) {
    if (path.empty()) return false;
    std::wstring realPath = ExpandAppRelativePath(path);
    DWORD attr = GetFileAttributesW(realPath.c_str());
    return attr != INVALID_FILE_ATTRIBUTES;
}

bool ShellHelper::IsAppRelativePath(const std::wstring& path) {
    size_t i = 0;
    while (i < path.size() && (path[i] == L' ' || path[i] == L'\t' || path[i] == L'"')) ++i;
    if (i + 4 > path.size()) return false;
    if (_wcsnicmp(path.c_str() + i, L"%FR%", 4) != 0) return false;
    if (i + 4 == path.size()) return true;
    wchar_t next = path[i + 4];
    return next == L'\\' || next == L'/' || next == L'"' || next == L' ' || next == L'\t';
}

std::wstring ShellHelper::ExpandAppRelativePath(const std::wstring& path) {
    if (path.empty() || path.size() < 4) return path;
    std::wstring exeDir = GetExeDir();
    while (exeDir.size() > 3 && (exeDir.back() == L'\\' || exeDir.back() == L'/')) {
        exeDir.pop_back();
    }

    std::wstring out;
    out.reserve(path.size() + exeDir.size());
    bool replaced = false;
    for (size_t i = 0; i < path.size(); ) {
        if (i + 4 <= path.size() && _wcsnicmp(path.c_str() + i, L"%FR%", 4) == 0) {
            out += exeDir;
            // 若 exeDir 已以斜杠结尾（如 C:\）且后面紧跟 \，避免出现 C:\\xxx
            if (!exeDir.empty() && exeDir.back() == L'\\' &&
                i + 4 < path.size() && (path[i + 4] == L'\\' || path[i + 4] == L'/')) {
                i += 5;
            } else {
                i += 4;
            }
            replaced = true;
        } else {
            out.push_back(path[i++]);
        }
    }
    if (!replaced) return path;

    // 若是包含 ".." 的纯本地路径（无引号且非 URL），用 GetFullPathNameW 规范化
    if (out.find(L'"') == std::wstring::npos && out.find(L"..") != std::wstring::npos &&
        !IsUrlPath(out) && !IsSystemActionPath(out)) {
        wchar_t fullBuf[MAX_PATH * 4] = {};
        DWORD n = GetFullPathNameW(out.c_str(), _countof(fullBuf), fullBuf, nullptr);
        if (n > 0 && n < _countof(fullBuf)) {
            return std::wstring(fullBuf, n);
        }
    }
    return out;
}

std::wstring ShellHelper::TryConvertToAppRelativePath(const std::wstring& path, bool allowParentTraversal) {
    if (path.empty() || IsUrlPath(path) || IsSystemActionPath(path) || IsAppRelativePath(path)) {
        return path;
    }

    // 兼容带引号的命令行格式："C:\dir\app.exe" --arg
    std::wstring work = path;
    std::wstring tailArgs;
    bool quoted = false;
    if (!work.empty() && work.front() == L'"') {
        size_t closeQ = work.find(L'"', 1);
        if (closeQ != std::wstring::npos) {
            quoted = true;
            tailArgs = work.substr(closeQ + 1);
            work = work.substr(1, closeQ - 1);
        }
    }

    if (work.size() < 2 || work[1] != L':') {
        return path; // 非盘符本地绝对路径不转换
    }

    wchar_t fullBuf[MAX_PATH * 4] = {};
    DWORD nFull = GetFullPathNameW(work.c_str(), _countof(fullBuf), fullBuf, nullptr);
    if (nFull == 0 || nFull >= _countof(fullBuf)) return path;
    std::wstring fullPath(fullBuf, nFull);

    std::wstring exeDir = GetExeDir();
    wchar_t exeBuf[MAX_PATH * 4] = {};
    DWORD nExe = GetFullPathNameW(exeDir.c_str(), _countof(exeBuf), exeBuf, nullptr);
    if (nExe > 0 && nExe < _countof(exeBuf)) exeDir.assign(exeBuf, nExe);
    while (exeDir.size() > 3 && (exeDir.back() == L'\\' || exeDir.back() == L'/')) {
        exeDir.pop_back();
    }

    auto wrapResult = [&](const std::wstring& rel) -> std::wstring {
        return quoted ? (L"\"" + rel + L"\"" + tailArgs) : (rel + tailArgs);
    };

    // 1. 严格位于软件当前目录及子目录内 -> %FR%\...
    std::wstring prefix = exeDir;
    if (!prefix.empty() && prefix.back() != L'\\') prefix.push_back(L'\\');
    if (_wcsicmp(fullPath.c_str(), exeDir.c_str()) == 0) {
        return wrapResult(L"%FR%\\");
    }
    if (fullPath.size() > prefix.size() &&
        _wcsnicmp(fullPath.c_str(), prefix.c_str(), prefix.size()) == 0) {
        return wrapResult(L"%FR%\\" + fullPath.substr(prefix.size()));
    }

    // 2. 允许上级目录穿越且同盘符 -> %FR%\..\...
    if (allowParentTraversal &&
        std::towupper(fullPath[0]) == std::towupper(exeDir[0])) {
        wchar_t relBuf[MAX_PATH * 4] = {};
        if (PathRelativePathToW(relBuf, exeDir.c_str(), FILE_ATTRIBUTE_DIRECTORY, fullPath.c_str(), 0)) {
            std::wstring rel(relBuf);
            if (rel.rfind(L".\\", 0) == 0) rel = rel.substr(2);
            else if (rel == L".") rel.clear();
            return wrapResult(L"%FR%\\" + rel);
        }
    }
    return path;
}

bool ShellHelper::CanConvertToAppRelativePath(const std::wstring& path, bool allowParentTraversal) {
    if (path.empty() || IsUrlPath(path) || IsSystemActionPath(path) || IsAppRelativePath(path)) {
        return false;
    }
    std::wstring converted = TryConvertToAppRelativePath(path, allowParentTraversal);
    return converted != path && IsAppRelativePath(converted);
}

bool ShellHelper::IsUrlPath(const std::wstring& path) {
    if (path.size() < 4) return false;
    std::wstring low = path.substr(0, std::min<size_t>(path.size(), 16));
    std::transform(low.begin(), low.end(), low.begin(), [](wchar_t c) {
        return static_cast<wchar_t>(std::towlower(c));
    });
    return low.rfind(L"http://", 0) == 0 || low.rfind(L"https://", 0) == 0 ||
           low.rfind(L"www.", 0) == 0;
}

bool ShellHelper::IsSystemActionPath(const std::wstring& path) {
    if (path.size() < 6) return false;
    std::wstring low = path.substr(0, std::min<size_t>(path.size(), 16));
    std::transform(low.begin(), low.end(), low.begin(), [](wchar_t c) {
        return static_cast<wchar_t>(std::towlower(c));
    });
    return low.rfind(L"yg-action:", 0) == 0 || low.rfind(L"ms-settings:", 0) == 0 ||
           low.rfind(L"ms-screenclip:", 0) == 0 || low.rfind(L"shell:", 0) == 0;
}

std::wstring ShellHelper::ResolveCommandExecutable(const std::wstring& cmd) {
    if (cmd.empty()) return L"";
    std::wstring expanded = ExpandAppRelativePath(cmd);
    if (PathExists(expanded)) return expanded;

    // 限定在 System32 / Windows / 系统 PATH 中查找，避免优先搜索当前目录导致同名劫持
    wchar_t sysDir[MAX_PATH] = {};
    wchar_t winDir[MAX_PATH] = {};
    GetSystemDirectoryW(sysDir, MAX_PATH);
    GetWindowsDirectoryW(winDir, MAX_PATH);
    std::wstring searchPath = std::wstring(sysDir) + L";" + winDir;
    DWORD pathLen = GetEnvironmentVariableW(L"PATH", nullptr, 0);
    if (pathLen > 0) {
        std::wstring envPath(pathLen, L'\0');
        DWORD got = GetEnvironmentVariableW(L"PATH", &envPath[0], pathLen);
        if (got > 0) {
            envPath.resize(got);
            searchPath += L";" + envPath;
        }
    }

    wchar_t found[MAX_PATH * 4] = {};
    // 1. 直接按用户输入搜索（如 services.msc 或带扩展名的命令）
    if (SearchPathW(searchPath.c_str(), cmd.c_str(), nullptr, _countof(found), found, nullptr) > 0) {
        return found;
    }
    // 2. 自动补常见可执行后缀搜索（如 cmd -> cmd.exe, mstsc -> mstsc.exe）
    static const wchar_t* kExts[] = { L".exe", L".msc", L".bat", L".cmd", L".com" };
    for (const wchar_t* ext : kExts) {
        if (SearchPathW(searchPath.c_str(), cmd.c_str(), ext, _countof(found), found, nullptr) > 0) {
            return found;
        }
    }
    return L"";
}

std::vector<std::wstring> ShellHelper::CollectDesktopPaths() {
    std::vector<std::wstring> result;
    std::unordered_set<std::wstring> seenNames;
    std::wstring selfName = GetFileNameWithoutExt(GetExePath());

    auto scanDir = [&](const KNOWNFOLDERID& fid) {
        PWSTR folderPath = nullptr;
        if (FAILED(SHGetKnownFolderPath(fid, 0, nullptr, &folderPath)) || !folderPath) return;
        std::wstring dir(folderPath);
        CoTaskMemFree(folderPath);

        WIN32_FIND_DATAW fd = {};
        HANDLE hFind = FindFirstFileW((dir + L"\\*").c_str(), &fd);
        if (hFind == INVALID_HANDLE_VALUE) return;
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            if (fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_DIRECTORY)) continue;
            if (_wcsicmp(fd.cFileName, L"desktop.ini") == 0) continue;

            std::wstring full = dir + L"\\" + fd.cFileName;
            std::wstring base = GetFileNameWithoutExt(full);
            if (_wcsicmp(base.c_str(), selfName.c_str()) == 0) continue;

            std::wstring key = base;
            std::transform(key.begin(), key.end(), key.begin(), [](wchar_t c) {
                return static_cast<wchar_t>(std::towlower(c));
            });
            if (seenNames.insert(key).second) {
                result.push_back(std::move(full));
            }
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    };

    scanDir(FOLDERID_Desktop);
    scanDir(FOLDERID_PublicDesktop);

    std::sort(result.begin(), result.end(), [](const std::wstring& a, const std::wstring& b) {
        return StrCmpLogicalW(GetFileNameWithoutExt(a).c_str(), GetFileNameWithoutExt(b).c_str()) < 0;
    });
    return result;
}

std::vector<ShellHelper::StartMenuEntry> ShellHelper::CollectStartMenuShortcuts() {
    std::vector<StartMenuEntry> out;
    std::unordered_set<std::wstring> seen;

    std::function<void(const std::wstring&, const std::wstring&, int)> walk =
        [&](const std::wstring& dir, const std::wstring& relPrefix, int depth) {
            if (depth > 4 || out.size() >= 600) return;
            WIN32_FIND_DATAW fd = {};
            HANDLE hFind = FindFirstFileW((dir + L"\\*").c_str(), &fd);
            if (hFind == INVALID_HANDLE_VALUE) return;
            do {
                if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) continue;
                std::wstring full = dir + L"\\" + fd.cFileName;
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                    std::wstring nextPrefix = relPrefix.empty() ? std::wstring(fd.cFileName)
                                                                : (relPrefix + L" / " + fd.cFileName);
                    walk(full, nextPrefix, depth + 1);
                } else if (GetExtensionLower(full) == L".lnk") {
                    std::wstring shortName = GetFileNameWithoutExt(full);
                    std::wstring low = shortName;
                    std::transform(low.begin(), low.end(), low.begin(), [](wchar_t c) {
                        return static_cast<wchar_t>(std::towlower(c));
                    });
                    if (low.find(L"uninstall") != std::wstring::npos || low.find(L"卸载") != std::wstring::npos) continue;
                    std::wstring disp = relPrefix.empty() ? shortName : (relPrefix + L" / " + shortName);
                    std::wstring dedupKey = disp;
                    std::transform(dedupKey.begin(), dedupKey.end(), dedupKey.begin(), [](wchar_t c) {
                        return static_cast<wchar_t>(std::towlower(c));
                    });
                    if (seen.insert(dedupKey).second) {
                        out.push_back({ disp, shortName, full });
                    }
                }
            } while (FindNextFileW(hFind, &fd) && out.size() < 600);
            FindClose(hFind);
        };

    auto scanKnown = [&](const KNOWNFOLDERID& fid) {
        PWSTR p = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(fid, 0, nullptr, &p)) && p) {
            walk(p, L"", 0);
            CoTaskMemFree(p);
        }
    };
    scanKnown(FOLDERID_Programs);
    scanKnown(FOLDERID_CommonPrograms);

    std::sort(out.begin(), out.end(), [](const StartMenuEntry& a, const StartMenuEntry& b) {
        return StrCmpLogicalW(a.displayPath.c_str(), b.displayPath.c_str()) < 0;
    });
    return out;
}

std::wstring ShellHelper::GetParentDir(const std::wstring& path) {
    if (path.empty()) return L"";
    size_t pos = path.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return L"";
    if (pos == 2 && path[1] == L':') return path.substr(0, 3);
    return path.substr(0, pos);
}

std::wstring ShellHelper::GetFileNameWithoutExt(const std::wstring& path) {
    if (path.empty()) return L"";
    std::wstring trimmed = path;
    while (!trimmed.empty() && (trimmed.back() == L'\\' || trimmed.back() == L'/')) {
        trimmed.pop_back();
    }
    size_t slash = trimmed.find_last_of(L"\\/");
    std::wstring file = (slash == std::wstring::npos) ? trimmed : trimmed.substr(slash + 1);
    std::wstring realPath = ExpandAppRelativePath(path);
    DWORD attr = GetFileAttributesW(realPath.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        return file.empty() ? trimmed : file;
    }
    size_t dot = file.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0) {
        return file.substr(0, dot);
    }
    return file;
}

std::wstring ShellHelper::GetExtensionLower(const std::wstring& path) {
    size_t slash = path.find_last_of(L"\\/");
    size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash)) {
        return L"";
    }
    std::wstring ext = path.substr(dot);
    std::transform(ext.begin(), ext.end(), ext.begin(), [](wchar_t c) {
        return static_cast<wchar_t>(std::towlower(c));
    });
    return ext;
}

bool ShellHelper::ResolveShortcut(const std::wstring& lnkPath,
                                  std::wstring& outTarget,
                                  std::wstring& outArgs,
                                  std::wstring& outWorkDir) {
    IShellLinkW* psl = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_IShellLinkW, reinterpret_cast<void**>(&psl));
    if (FAILED(hr) || !psl) return false;

    bool ok = false;
    IPersistFile* ppf = nullptr;
    hr = psl->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&ppf));
    if (SUCCEEDED(hr) && ppf) {
        if (SUCCEEDED(ppf->Load(lnkPath.c_str(), STGM_READ))) {
            wchar_t target[MAX_PATH * 4] = {};
            wchar_t args[MAX_PATH * 4] = {};
            wchar_t workDir[MAX_PATH * 4] = {};
            WIN32_FIND_DATAW wfd = {};

            if (SUCCEEDED(psl->GetPath(target, _countof(target), &wfd, SLGP_RAWPATH)) && target[0] != L'\0') {
                // 展开环境变量（如 %windir%）
                wchar_t expanded[MAX_PATH * 4] = {};
                if (ExpandEnvironmentStringsW(target, expanded, _countof(expanded)) > 0) {
                    outTarget = expanded;
                } else {
                    outTarget = target;
                }
                ok = true;
            }
            if (SUCCEEDED(psl->GetArguments(args, _countof(args)))) {
                outArgs = args;
            }
            if (SUCCEEDED(psl->GetWorkingDirectory(workDir, _countof(workDir)))) {
                wchar_t expanded[MAX_PATH * 4] = {};
                if (workDir[0] != L'\0' && ExpandEnvironmentStringsW(workDir, expanded, _countof(expanded)) > 0) {
                    outWorkDir = expanded;
                } else {
                    outWorkDir = workDir;
                }
            }
        }
        ppf->Release();
    }
    psl->Release();
    return ok;
}

LaunchItem ShellHelper::BuildItemFromPath(const std::wstring& inputPath, uint64_t id) {
    LaunchItem item;
    item.id = id;
    item.rawPath = inputPath;
    item.name = GetFileNameWithoutExt(inputPath);

    std::wstring ext = GetExtensionLower(inputPath);
    if (ext == L".lnk") {
        std::wstring target, args, workDir;
        if (ResolveShortcut(inputPath, target, args, workDir)) {
            item.targetPath = target;
            item.arguments = args;
            item.workingDir = workDir;
        } else {
            item.targetPath = inputPath;
        }
    } else {
        item.targetPath = inputPath;
    }

    if (item.workingDir.empty() && !item.targetPath.empty()) {
        std::wstring realTarget = ExpandAppRelativePath(item.targetPath);
        DWORD attr = GetFileAttributesW(realTarget.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
            item.workingDir = item.targetPath;
        } else {
            item.workingDir = GetParentDir(item.targetPath);
        }
    }

    // 若拖入的文件位于软件当前目录及子目录内，自动转为 %FR%\ 相对路径
    item.rawPath = TryConvertToAppRelativePath(item.rawPath, false);
    item.targetPath = TryConvertToAppRelativePath(item.targetPath, false);
    item.workingDir = TryConvertToAppRelativePath(item.workingDir, false);

    CheckItemExists(item);
    return item;
}

bool ShellHelper::CheckItemExists(LaunchItem& item) {
    if (IsUrlPath(item.targetPath) || IsUrlPath(item.rawPath) ||
        IsSystemActionPath(item.targetPath) || IsSystemActionPath(item.rawPath)) {
        item.isMissing = false;
        return true;
    }
    bool rawOk = !item.rawPath.empty() && PathExists(item.rawPath);
    bool targetOk = !item.targetPath.empty() && PathExists(item.targetPath);
    if (!rawOk && !targetOk) {
        // 支持 PATH/系统目录短命令（如 cmd、mstsc、wt）不误判为缺失
        const std::wstring& cmd = !item.targetPath.empty() ? item.targetPath : item.rawPath;
        if (!cmd.empty()) {
            if (!ResolveCommandExecutable(cmd).empty()) {
                targetOk = true;
            } else if (cmd.find(L'\\') == std::wstring::npos &&
                       cmd.find(L'/') == std::wstring::npos &&
                       cmd.find(L':') == std::wstring::npos) {
                targetOk = true;
            }
        }
    }
    item.isMissing = !(rawOk || targetOk);
    return !item.isMissing;
}

bool ShellHelper::Launch(const LaunchItem& item, HWND ownerHwnd, bool runAsAdmin) {
    // 内置系统动作（睡眠、关机、重启、注销、清空回收站、音量控制）
    std::wstring actTarget = !item.targetPath.empty() ? item.targetPath : item.rawPath;
    if (actTarget.rfind(L"yg-action:", 0) == 0) {
        std::wstring act = actTarget.substr(10);
        if (act == L"volume_mute") {
            keybd_event(VK_VOLUME_MUTE, 0, 0, 0);
            keybd_event(VK_VOLUME_MUTE, 0, KEYEVENTF_KEYUP, 0);
            return true;
        }
        if (act == L"volume_up") {
            keybd_event(VK_VOLUME_UP, 0, 0, 0);
            keybd_event(VK_VOLUME_UP, 0, KEYEVENTF_KEYUP, 0);
            return true;
        }
        if (act == L"volume_down") {
            keybd_event(VK_VOLUME_DOWN, 0, 0, 0);
            keybd_event(VK_VOLUME_DOWN, 0, KEYEVENTF_KEYUP, 0);
            return true;
        }
        if (act == L"empty_recycle_bin") {
            HRESULT hr = SHEmptyRecycleBinW(ownerHwnd, nullptr, 0);
            return SUCCEEDED(hr);
        }
        if (act == L"sleep") {
            if (MessageBoxW(ownerHwnd, L"确定要让电脑进入睡眠吗？", L"睡眠确认",
                            MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) {
                return false;
            }
            HMODULE hPowr = LoadLibraryW(L"powrprof.dll");
            if (hPowr) {
                using FnSetSuspendState = BOOLEAN(WINAPI*)(BOOLEAN, BOOLEAN, BOOLEAN);
                auto fn = reinterpret_cast<FnSetSuspendState>(GetProcAddress(hPowr, "SetSuspendState"));
                BOOL ok = fn ? fn(FALSE, FALSE, FALSE) : FALSE;
                FreeLibrary(hPowr);
                return ok != FALSE;
            }
            return false;
        }
        if (act == L"shutdown" || act == L"restart" || act == L"logoff") {
            const wchar_t* prompt = (act == L"shutdown") ? L"确定要关闭电脑吗？"
                                  : (act == L"restart")  ? L"确定要重新启动电脑吗？"
                                                         : L"确定要注销当前用户吗？";
            if (MessageBoxW(ownerHwnd, prompt, L"系统操作确认",
                            MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
                return false;
            }
            if (act == L"logoff") {
                return ExitWindowsEx(EWX_LOGOFF, 0) != FALSE;
            }
            wchar_t sysDir[MAX_PATH] = {};
            GetSystemDirectoryW(sysDir, MAX_PATH);
            std::wstring exe = std::wstring(sysDir) + L"\\shutdown.exe";
            const wchar_t* args = (act == L"shutdown") ? L"/s /t 0" : L"/r /t 0";
            return reinterpret_cast<INT_PTR>(ShellExecuteW(ownerHwnd, L"open", exe.c_str(), args, nullptr, SW_HIDE)) > 32;
        }
        return false;
    }

    // URL 网址或系统 URI（ms-settings: / ms-screenclip: / shell:）直接交系统 Shell 打开
    if (IsUrlPath(item.targetPath) || IsUrlPath(item.rawPath) ||
        IsSystemActionPath(item.targetPath) || IsSystemActionPath(item.rawPath)) {
        std::wstring url = !item.targetPath.empty() ? item.targetPath : item.rawPath;
        if (url.rfind(L"www.", 0) == 0 || url.rfind(L"WWW.", 0) == 0) {
            url = L"https://" + url;
        }
        return reinterpret_cast<INT_PTR>(ShellExecuteW(ownerHwnd, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) > 32;
    }

    bool useAdmin = runAsAdmin || item.runAsAdmin;
    std::wstring fileToRun;
    std::wstring args;
    std::wstring workDir;

    // 策略：与资源管理器双击一致
    // 1. 如果是 .lnk 且原快捷方式仍存在，且未要求额外自定义参数、非强行 runas，直接由 Shell 执行 .lnk，保留完整 Shell 元数据
    std::wstring expRaw = ExpandAppRelativePath(item.rawPath);
    std::wstring expTarget = ExpandAppRelativePath(item.targetPath);
    std::wstring expWorkDir = ExpandAppRelativePath(item.workingDir);
    std::wstring rawExt = GetExtensionLower(expRaw);
    if (!useAdmin && rawExt == L".lnk" && item.arguments.empty() && PathExists(expRaw)) {
        fileToRun = expRaw;
        if (!expWorkDir.empty() && PathExists(expWorkDir)) {
            workDir = expWorkDir;
        } else if (!expTarget.empty()) {
            workDir = GetParentDir(expTarget);
        }
    } else {
        fileToRun = !expTarget.empty() ? expTarget : expRaw;
        args = item.arguments;
        if (!expWorkDir.empty() && PathExists(expWorkDir)) {
            workDir = expWorkDir;
        } else {
            workDir = GetParentDir(fileToRun);
        }
    }

    if (fileToRun.empty()) return false;

    if (useAdmin) {
        // 允许 UAC (consent.exe) 直接置前弹出，避免焦点在外部窗口时 UAC 只在任务栏闪烁
        if (ownerHwnd && IsWindow(ownerHwnd)) {
            SetForegroundWindow(ownerHwnd);
        }
        AllowSetForegroundWindow(ASFW_ANY);
    }

    SHELLEXECUTEINFOW sei = {};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_UNICODE | SEE_MASK_FLAG_NO_UI | (useAdmin ? 0 : SEE_MASK_ASYNCOK);
    sei.hwnd = ownerHwnd;
    sei.lpVerb = useAdmin ? L"runas" : nullptr; // nullptr = 系统默认双击动词
    sei.lpFile = fileToRun.c_str();
    sei.lpParameters = args.empty() ? nullptr : args.c_str();
    sei.lpDirectory = workDir.empty() ? nullptr : workDir.c_str();
    sei.nShow = SW_SHOWNORMAL;

    return ShellExecuteExW(&sei) == TRUE;
}

void ShellHelper::OpenContainingFolder(const std::wstring& path) {
    if (path.empty()) return;
    std::wstring realPath = ExpandAppRelativePath(path);
    std::wstring param = L"/select,\"" + realPath + L"\"";
    ShellExecuteW(nullptr, L"open", L"explorer.exe", param.c_str(), nullptr, SW_SHOWNORMAL);
}

namespace {

struct ShellMenuProxyCtx {
    IContextMenu2* cm2 = nullptr;
    IContextMenu3* cm3 = nullptr;
};

LRESULT CALLBACK ShellMenuProxyWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* ctx = reinterpret_cast<ShellMenuProxyCtx*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (ctx) {
        if (ctx->cm3) {
            LRESULT lr = 0;
            if (SUCCEEDED(ctx->cm3->HandleMenuMsg2(msg, wParam, lParam, &lr))) {
                return lr;
            }
        } else if (ctx->cm2) {
            if (msg == WM_INITMENUPOPUP || msg == WM_DRAWITEM || msg == WM_MEASUREITEM) {
                if (SUCCEEDED(ctx->cm2->HandleMenuMsg(msg, wParam, lParam))) {
                    return (msg == WM_INITMENUPOPUP) ? 0 : TRUE;
                }
            }
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

bool ShellHelper::ShowExplorerContextMenu(HWND ownerHwnd, const std::wstring& filePath, POINT screenPt) {
    std::wstring realPath = ExpandAppRelativePath(filePath);
    if (realPath.empty() || !PathExists(realPath)) return false;

    PIDLIST_ABSOLUTE pidlFull = nullptr;
    if (FAILED(SHParseDisplayName(realPath.c_str(), nullptr, &pidlFull, 0, nullptr)) || !pidlFull) {
        return false;
    }

    IShellFolder* parentFolder = nullptr;
    PCUITEMID_CHILD pidlChild = nullptr;
    HRESULT hr = SHBindToParent(pidlFull, IID_IShellFolder,
                                reinterpret_cast<void**>(&parentFolder), &pidlChild);
    if (FAILED(hr) || !parentFolder || !pidlChild) {
        CoTaskMemFree(pidlFull);
        return false;
    }

    IContextMenu* cm = nullptr;
    hr = parentFolder->GetUIObjectOf(ownerHwnd, 1, &pidlChild, IID_IContextMenu,
                                     nullptr, reinterpret_cast<void**>(&cm));
    parentFolder->Release();
    if (FAILED(hr) || !cm) {
        CoTaskMemFree(pidlFull);
        return false;
    }

    ShellMenuProxyCtx proxyCtx;
    cm->QueryInterface(IID_IContextMenu2, reinterpret_cast<void**>(&proxyCtx.cm2));
    cm->QueryInterface(IID_IContextMenu3, reinterpret_cast<void**>(&proxyCtx.cm3));

    static const wchar_t* kProxyClass = L"YGLauncherShellMenuProxy";
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    if (!GetClassInfoExW(hInst, kProxyClass, &wc)) {
        wc.lpfnWndProc = ShellMenuProxyWndProc;
        wc.hInstance = hInst;
        wc.lpszClassName = kProxyClass;
        RegisterClassExW(&wc);
    }

    // 创建透明消息代理窗口，确保“发送到”“打开方式”等 Shell 动态子菜单正常展开与绘制
    HWND proxyHwnd = CreateWindowExW(0, kProxyClass, L"", WS_POPUP,
                                     0, 0, 0, 0, ownerHwnd, nullptr, hInst, nullptr);
    if (proxyHwnd) {
        SetWindowLongPtrW(proxyHwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&proxyCtx));
    }

    HMENU hMenu = CreatePopupMenu();
    bool invoked = false;
    if (hMenu && SUCCEEDED(cm->QueryContextMenu(hMenu, 0, 1, 0x7FFF, CMF_NORMAL | CMF_EXPLORE))) {
        HWND menuOwner = proxyHwnd ? proxyHwnd : ownerHwnd;
        SetForegroundWindow(menuOwner);
        UINT cmd = TrackPopupMenuEx(hMenu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                    screenPt.x, screenPt.y, menuOwner, nullptr);
        PostMessageW(menuOwner, WM_NULL, 0, 0);
        if (cmd >= 1) {
            CMINVOKECOMMANDINFOEX ici = {};
            ici.cbSize = sizeof(ici);
            ici.fMask = CMIC_MASK_UNICODE | CMIC_MASK_PTINVOKE;
            if (GetKeyState(VK_CONTROL) & 0x8000) ici.fMask |= CMIC_MASK_CONTROL_DOWN;
            if (GetKeyState(VK_SHIFT) & 0x8000)   ici.fMask |= CMIC_MASK_SHIFT_DOWN;
            ici.hwnd = ownerHwnd;
            ici.lpVerb = MAKEINTRESOURCEA(cmd - 1);
            ici.lpVerbW = MAKEINTRESOURCEW(cmd - 1);
            ici.nShow = SW_SHOWNORMAL;
            ici.ptInvoke = screenPt;
            AllowSetForegroundWindow(ASFW_ANY);
            invoked = SUCCEEDED(cm->InvokeCommand(reinterpret_cast<LPCMINVOKECOMMANDINFO>(&ici)));
        }
    }

    if (hMenu) DestroyMenu(hMenu);
    if (proxyHwnd) DestroyWindow(proxyHwnd);
    if (proxyCtx.cm3) proxyCtx.cm3->Release();
    if (proxyCtx.cm2) proxyCtx.cm2->Release();
    cm->Release();
    CoTaskMemFree(pidlFull);
    return invoked;
}

bool ShellHelper::ExecuteFile(const std::wstring& filePath,
                              const std::wstring& args,
                              const std::wstring& workDir,
                              HWND ownerHwnd) {
    std::wstring realFile = ExpandAppRelativePath(filePath);
    if (realFile.empty()) return false;
    std::wstring dir = workDir.empty() ? GetParentDir(realFile) : ExpandAppRelativePath(workDir);

    SHELLEXECUTEINFOW sei = {};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_UNICODE | SEE_MASK_ASYNCOK;
    sei.hwnd = ownerHwnd;
    sei.lpVerb = nullptr;
    sei.lpFile = realFile.c_str();
    sei.lpParameters = args.empty() ? nullptr : args.c_str();
    sei.lpDirectory = dir.empty() ? nullptr : dir.c_str();
    sei.nShow = SW_SHOWNORMAL;

    return ShellExecuteExW(&sei) == TRUE;
}

std::string ShellHelper::WideToUtf8(const std::wstring& wide) {
    if (wide.empty()) return {};
    int size = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                                   nullptr, 0, nullptr, nullptr);
    if (size <= 0) return {};
    std::string out(size, '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                        &out[0], size, nullptr, nullptr);
    return out;
}

std::wstring ShellHelper::Utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) return {};
    int size = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                                   nullptr, 0);
    if (size <= 0) return {};
    std::wstring out(size, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                        &out[0], size);
    return out;
}

static constexpr const wchar_t* kRunRegPath = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static constexpr const wchar_t* kRunValueName = L"YGLauncher";

bool ShellHelper::IsAutoStartEnabled() {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunRegPath, 0, KEY_READ, &hKey) != ERROR_SUCCESS) {
        return false;
    }
    DWORD type = 0;
    DWORD size = 0;
    LONG res = RegQueryValueExW(hKey, kRunValueName, nullptr, &type, nullptr, &size);
    RegCloseKey(hKey);
    return res == ERROR_SUCCESS && type == REG_SZ && size > 0;
}

bool ShellHelper::SetAutoStart(bool enable) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunRegPath, 0, KEY_WRITE, &hKey) != ERROR_SUCCESS) {
        return false;
    }
    LONG res = ERROR_SUCCESS;
    if (enable) {
        std::wstring cmd = L"\"" + GetExePath() + L"\" --minimized";
        res = RegSetValueExW(hKey, kRunValueName, 0, REG_SZ,
                             reinterpret_cast<const BYTE*>(cmd.c_str()),
                             static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        res = RegDeleteValueW(hKey, kRunValueName);
        if (res == ERROR_FILE_NOT_FOUND) res = ERROR_SUCCESS;
    }
    RegCloseKey(hKey);
    return res == ERROR_SUCCESS;
}

bool ShellHelper::IsProcessElevated() {
    HANDLE hToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hToken)) {
        return false;
    }
    TOKEN_ELEVATION elev = {};
    DWORD retLen = 0;
    bool elevated = false;
    if (GetTokenInformation(hToken, TokenElevation, &elev, sizeof(elev), &retLen)) {
        elevated = (elev.TokenIsElevated != 0);
    }
    CloseHandle(hToken);
    return elevated;
}

bool ShellHelper::RelaunchAsAdmin(const std::wstring& extraArgs) {
    std::wstring exe = GetExePath();
    SHELLEXECUTEINFOW sei = {};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOASYNC;
    sei.lpVerb = L"runas";
    sei.lpFile = exe.c_str();
    sei.lpParameters = extraArgs.empty() ? nullptr : extraArgs.c_str();
    sei.lpDirectory = GetExeDir().c_str();
    sei.nShow = SW_SHOWNORMAL;
    return ShellExecuteExW(&sei) == TRUE;
}

} // namespace sonic
