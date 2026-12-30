#pragma once

#include <windows.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// 插件 ABI 版本号，不兼容变更时递增
#define SONIC_PLUGIN_API_VERSION 1

// 宿主外观变化广播消息（插件顶层窗口可监听此消息实时刷新深浅主题与透明度）
#define SONIC_PLUGIN_MSG_APPEARANCE_CHANGED (WM_APP + 250)

// 宿主提供给 DLL 插件的回调接口表
typedef struct SonicHostAPI {
    uint32_t apiVersion;
    HWND mainHwnd;

    // 获取数据存储目录（如 "<exeDir>\data"），返回写入字符数
    uint32_t (WINAPI* GetDataDir)(wchar_t* buffer, uint32_t bufferChars);

    // 通知宿主：插件浮窗打开或关闭（防止主窗口贴边自动误收起）
    void (WINAPI* SetPopupActive)(BOOL active);

    // 通知宿主刷新底部插件栏显示
    void (WINAPI* RequestPluginBarRefresh)(void);

    // 获取主程序当前深浅主题与透明度（outIsDark: TRUE=深色, outAlpha: 102..255）
    void (WINAPI* GetAppearance)(BOOL* outIsDark, uint8_t* outAlpha);
} SonicHostAPI;

// DLL 插件元数据与生命周期回调表
typedef struct SonicPluginAPI {
    uint32_t apiVersion;
    const wchar_t* id;          // 唯一标识，如 L"clipboard_history"
    const wchar_t* name;        // 底部插件栏显示名称，如 L"剪贴板"
    const wchar_t* description; // 悬停提示
    const wchar_t* version;     // 版本号，如 L"1.0.0"

    // 插件加载时调用，返回 TRUE 表示成功
    BOOL (WINAPI* OnLoad)(const SonicHostAPI* host);

    // 插件卸载/热重载前调用，必须清理所有窗口、监听与线程
    void (WINAPI* OnUnload)(void);

    // 用户点击底部插件栏图标时触发，anchorRect 为按钮的屏幕坐标
    void (WINAPI* OnClick)(HWND hostHwnd, RECT anchorRect);

    // 可选：响应快捷键或外部命令触发
    void (WINAPI* OnToggle)(HWND hostHwnd);
} SonicPluginAPI;

// 每个原生 DLL 插件必须导出的入口函数原型
typedef const SonicPluginAPI* (WINAPI* SonicPluginGetAPIFn)(void);

#define SONIC_PLUGIN_EXPORT_NAME "SonicPlugin_GetAPI"

#ifdef __cplusplus
}
#endif
