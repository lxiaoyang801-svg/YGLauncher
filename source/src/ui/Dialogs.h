#pragma once

#include "core/Models.h"
#include <windows.h>
#include <string>

namespace sonic {

class Dialogs {
public:
    // 同步全局界面风格与透明度（所有自建弹窗自动跟随）
    static void SetAppearance(ThemeMode mode, int opacityPercent);

    // 轻量级文本输入弹窗（支持新建分组、重命名、自定义软件名称等）
    static bool PromptTextInput(HWND owner,
                                const std::wstring& title,
                                const std::wstring& label,
                                const std::wstring& initialValue,
                                std::wstring& outValue);

    // 警告确认弹窗（如删除分组二次确认，跟随全局主题与透明度）
    static bool ConfirmWarning(HWND owner,
                               const std::wstring& title,
                               const std::wstring& message);

    // 编辑项目 / 添加网址 / 添加命令行统一弹窗
    static bool EditLaunchItem(HWND owner, LaunchItem& inOutItem,
                               bool forceUrlMode = false,
                               const std::wstring& dialogTitle = L"",
                               bool forceCmdMode = false);

    // 插件设置弹窗（自定义名称与自定义图标）
    static bool EditPluginAppearance(HWND owner, const std::wstring& defaultName, PluginCustomMeta& inOutMeta);

    // 选择文件夹（现代目录对话框）
    static bool BrowseForFolder(HWND owner, const std::wstring& title, std::wstring& outPath);

    // 单对话框同时支持选择文件或文件夹（双击文件夹进入，点「选择此文件夹」选中文件夹）
    static bool BrowseForFileOrFolder(HWND owner, const std::wstring& title, std::wstring& outPath);

    // 批量勾选列表弹窗（用于「添加系统功能」与「从开始菜单添加」）
    struct ChecklistCandidate {
        std::wstring label;     // 列表展示文字（如 "此电脑   打开此电脑" 或 "7-Zip / 7-Zip File Manager"）
        std::wstring iconPath;  // 用于提取小图标的路径（可为空）
    };
    static bool PickChecklistItems(HWND owner,
                                   const std::wstring& title,
                                   const std::wstring& headerHint,
                                   bool showSearchBox,
                                   const std::vector<ChecklistCandidate>& candidates,
                                   std::vector<size_t>& outSelectedIndices);

    // 打开文件选择框
    static bool BrowseForFile(HWND owner,
                              const std::wstring& title,
                              const wchar_t* filter,
                              std::wstring& outPath);

    // 保存文件选择框（用于导出配置）
    static bool SaveFileDialog(HWND owner,
                               const std::wstring& title,
                               const wchar_t* filter,
                               const std::wstring& defaultName,
                               std::wstring& outPath);
};

} // namespace sonic
