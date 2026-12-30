#pragma once

#include <windows.h>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace sonic {

// 分组栏位置：上方 / 左侧
enum class GroupPosition : int {
    Top = 0,
    Left = 1
};

// 启动方式：单击（默认）/ 双击
enum class LaunchMode : int {
    SingleClick = 0,
    DoubleClick = 1
};

// 界面主题风格
enum class ThemeMode : int {
    Light = 0,
    Dark = 1,
    FollowSystem = 2
};

// 项目图标大小
enum class IconSizeLevel : int {
    Small = 0,    // 32 DIP
    Normal = 1,   // 44 DIP (默认)
    Large = 2,    // 56 DIP
    ExtraLarge = 3 // 68 DIP
};

// 展示方式
enum class ViewMode : int {
    Tile = 0,     // 平铺（默认）
    List = 1      // 列表
};

// 排序方式
enum class SortMode : int {
    ManualDrag = 0,  // 项目拖动排序（默认）
    ByName = 1,      // 项目名称排序
    ByLaunchCount = 2 // 启动次数排序
};

// 底部插件栏显示方式
enum class PluginDisplayMode : int {
    IconAndName = 0, // 图标 + 名称（默认）
    IconOnly = 1,    // 仅图标
    Hidden = 2       // 不显示插件栏
};

// 单个插件自定义外观与显隐配置
struct PluginCustomMeta {
    std::wstring customName;     // 自定义名称（空则用插件默认名）
    std::wstring customIconPath; // 自定义图标路径（空则用默认图标/徽标）
    bool hiddenInBar = false;    // 是否在底部插件栏隐藏（后台与快捷键依然有效）
};

// 贴边停靠方位
enum class DockEdge : int {
    None = 0,
    Top = 1,
    Left = 2,
    Right = 3
};

// 快捷键绑定
struct HotkeyBinding {
    uint32_t modifiers = 0; // MOD_ALT / MOD_CONTROL / MOD_SHIFT / MOD_WIN
    uint32_t vk = 0;        // 虚拟键码，0 表示未绑定

    bool IsValid() const { return vk != 0; }
};

// 单个启动项
struct LaunchItem {
    uint64_t id = 0;                 // 唯一 ID，对应 data/icons/<id>.png
    std::wstring name;               // 显示名称
    std::wstring rawPath;            // 原始拖入路径（如 .lnk 路径）
    std::wstring targetPath;         // 解析后的真实目标路径
    std::wstring arguments;          // 启动参数
    std::wstring workingDir;         // 工作目录
    std::wstring note;               // 备注
    HotkeyBinding hotkey;            // 专属全局快捷键
    bool runAsAdmin = false;         // 是否默认以管理员身份启动
    uint32_t launchCount = 0;        // 启动次数统计
    bool isMissing = false;          // 运行时检测：目标是否已删除/失效
};

// 分组
struct Group {
    uint64_t id = 0;
    std::wstring name;
    std::vector<LaunchItem> items;
};

// 插件类型
enum class PluginType : int {
    Dll = 0,
    Python = 1,
    Exe = 2
};

// 底部插件栏条目
struct PluginEntry {
    std::wstring id;                 // 唯一标识或规范化路径
    std::wstring name;               // 显示名称
    std::wstring description;        // 悬停说明
    std::wstring filePath;           // 原始文件路径
    PluginType type = PluginType::Exe;
    bool loaded = false;             // DLL/宿主是否运行中
    bool faulted = false;            // 是否因异常/崩溃被熔断隔离
    bool disabled = false;           // 是否已禁用（保留在设置列表，不加载不显示）
    bool customAdded = false;        // 是否由用户外部拖入（非 plugins/ 自动扫描）
};

// 全局应用配置
struct AppConfig {
    // --- 基础 ---
    HotkeyBinding toggleHotkey = { MOD_ALT, VK_SPACE }; // 呼出快捷键（默认 Alt+Space）
    bool runAsAdmin = true;                             // 管理员权限启动（双击默认提权，按实际启动权限同步初始态）
    bool alwaysOnTop = true;                            // 置顶启动器（默认开启）
    bool hideOnFullscreen = true;                       // 全屏模式保持隐藏（默认开启）
    bool autoDockHide = true;                           // 程序自动收缩（默认开启）
    bool snapToEdge = true;                             // 吸附边界（默认开启）

    // --- 界面 ---
    std::wstring appTitle = L"YG启动器";                 // 自定义标题
    int windowOpacity = 100;                            // 界面透明度 40~100
    ThemeMode themeMode = ThemeMode::Light;             // 界面风格（浅色/深色/跟随系统）
    GroupPosition groupPosition = GroupPosition::Top;   // 分组显示（上方/左侧）
    IconSizeLevel iconSize = IconSizeLevel::Normal;     // 图标大小（小/标准/大/超大）
    int itemSpacingDip = 10;                            // 项目间距 4~28 DIP
    ViewMode viewMode = ViewMode::Tile;                 // 展示方式（平铺/列表）
    std::wstring bgImagePath;                           // 皮肤背景图路径（jpg/png/bmp）
    int bgBlurRadius = 0;                               // 皮肤模糊度 0~20
    int bgOpacity = 35;                                 // 皮肤透明度 0~100
    SortMode sortMode = SortMode::ManualDrag;           // 项目排序（拖动/名称/启动次数）

    // --- 操作 ---
    LaunchMode launchMode = LaunchMode::SingleClick;    // 双击运行（默认关闭=单击）
    bool hideAfterLaunch = true;                        // 运行项目后隐藏（默认开启）
    bool hoverSwitchGroup = false;                      // 鼠标悬停切换分组（默认关闭）

    // --- 插件栏显示 ---
    PluginDisplayMode pluginDisplayMode = PluginDisplayMode::IconAndName;
    std::unordered_map<std::wstring, PluginCustomMeta> pluginCustomMeta; // 插件ID -> 自定义外观/显隐

    // --- 状态与窗口几何 ---
    int activeGroupIndex = 0;
    int windowX = CW_USEDEFAULT;
    int windowY = CW_USEDEFAULT;
    int windowWidthDip = 430;
    int windowHeightDip = 590;

    uint64_t nextId = 1001;
    std::vector<Group> groups;
    std::vector<std::wstring> customPluginPaths;
    std::vector<std::wstring> disabledPluginPaths; // 已卸载/不加载插件名单（保留原文件不删除）
    std::vector<std::wstring> pausedPluginPaths;   // 已禁用插件名单（仍保留在设置列表，可随时重新启用）
    std::unordered_map<std::wstring, HotkeyBinding> pluginHotkeys; // 插件ID/路径 -> 快捷键
};

// 辅助：格式化快捷键显示文本（如 "Alt + Space"）
inline std::wstring FormatHotkey(const HotkeyBinding& hk) {
    if (!hk.IsValid()) return L"未设置";
    std::wstring out;
    if (hk.modifiers & MOD_CONTROL) out += L"Ctrl + ";
    if (hk.modifiers & MOD_ALT)     out += L"Alt + ";
    if (hk.modifiers & MOD_SHIFT)   out += L"Shift + ";
    if (hk.modifiers & MOD_WIN)     out += L"Win + ";

    if (hk.vk == VK_SPACE) out += L"Space";
    else if (hk.vk == VK_TAB) out += L"Tab";
    else if (hk.vk == VK_RETURN) out += L"Enter";
    else if (hk.vk == VK_OEM_3) out += L"`";
    else if (hk.vk >= VK_F1 && hk.vk <= VK_F12) out += L"F" + std::to_wstring(hk.vk - VK_F1 + 1);
    else if ((hk.vk >= 'A' && hk.vk <= 'Z') || (hk.vk >= '0' && hk.vk <= '9')) {
        out.push_back(static_cast<wchar_t>(hk.vk));
    } else {
        UINT scan = MapVirtualKeyW(hk.vk, MAPVK_VK_TO_VSC);
        wchar_t name[32] = {};
        if (GetKeyNameTextW(static_cast<LONG>(scan << 16), name, _countof(name)) > 0) {
            out += name;
        } else {
            out += L"Key" + std::to_wstring(hk.vk);
        }
    }
    return out;
}

inline float GetIconDipSize(IconSizeLevel level) {
    switch (level) {
    case IconSizeLevel::Small:      return 32.0f;
    case IconSizeLevel::Normal:     return 44.0f;
    case IconSizeLevel::Large:      return 56.0f;
    case IconSizeLevel::ExtraLarge: return 68.0f;
    default:                        return 44.0f;
    }
}

} // namespace sonic
