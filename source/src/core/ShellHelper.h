#pragma once

#include "core/Models.h"
#include <string>

namespace sonic {

class ShellHelper {
public:
    static std::wstring GetExePath();
    static std::wstring GetExeDir();
    static std::wstring GetDataDir();
    static std::wstring GetIconsDir();
    static std::wstring GetPluginsDir();

    static void EnsureDirExists(const std::wstring& dir);
    static bool PathExists(const std::wstring& path);
    static bool IsUrlPath(const std::wstring& path);
    static bool IsSystemActionPath(const std::wstring& path);
    // 相对路径（%FR%\ 表示软件当前目录）检测、展开与转换
    static bool IsAppRelativePath(const std::wstring& path);
    static std::wstring ExpandAppRelativePath(const std::wstring& path);
    static std::wstring TryConvertToAppRelativePath(const std::wstring& path, bool allowParentTraversal = false);
    static bool CanConvertToAppRelativePath(const std::wstring& path, bool allowParentTraversal = true);
    static std::wstring ResolveCommandExecutable(const std::wstring& cmd);
    static std::wstring GetParentDir(const std::wstring& path);
    static std::wstring GetFileNameWithoutExt(const std::wstring& path);
    static std::wstring GetExtensionLower(const std::wstring& path);

    // 扫描用户桌面 + 公共桌面所有项目（首次启动导入）
    static std::vector<std::wstring> CollectDesktopPaths();

    struct StartMenuEntry {
        std::wstring displayPath; // 如 "7-Zip / 7-Zip File Manager"
        std::wstring shortName;   // 如 "7-Zip File Manager"
        std::wstring lnkPath;     // .lnk 完整路径
    };

    // 扫描开始菜单全部快捷方式
    static std::vector<StartMenuEntry> CollectStartMenuShortcuts();

    // 解析 .lnk 快捷方式
    static bool ResolveShortcut(const std::wstring& lnkPath,
                                std::wstring& outTarget,
                                std::wstring& outArgs,
                                std::wstring& outWorkDir);

    // 从拖入的文件/快捷方式/文件夹构造 LaunchItem
    static LaunchItem BuildItemFromPath(const std::wstring& inputPath, uint64_t id);

    // 检测启动项目标是否存在（更新 item.isMissing）
    static bool CheckItemExists(LaunchItem& item);

    // 等价资源管理器双击启动
    static bool Launch(const LaunchItem& item, HWND ownerHwnd, bool runAsAdmin = false);

    // 打开文件所在位置并选中
    static void OpenContainingFolder(const std::wstring& path);

    // 弹出原生 Windows 资源管理器右键菜单（含全部 Shell 扩展项）
    static bool ShowExplorerContextMenu(HWND ownerHwnd, const std::wstring& filePath, POINT screenPt);

    // 启动独立文件（如 .exe / .py / 文件夹）
    static bool ExecuteFile(const std::wstring& filePath,
                            const std::wstring& args = L"",
                            const std::wstring& workDir = L"",
                            HWND ownerHwnd = nullptr);

    // UTF-8 与 UTF-16 互转
    static std::string WideToUtf8(const std::wstring& wide);
    static std::wstring Utf8ToWide(const std::string& utf8);

    // 开机自启与管理员权限
    static bool IsAutoStartEnabled();
    static bool SetAutoStart(bool enable);
    static bool IsProcessElevated();
    static bool RelaunchAsAdmin(const std::wstring& extraArgs = L"");
};

} // namespace sonic
