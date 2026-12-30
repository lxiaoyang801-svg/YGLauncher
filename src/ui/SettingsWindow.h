#pragma once

#include "core/Models.h"
#include "plugin/PluginManager.h"
#include <d2d1.h>
#include <windows.h>
#include <functional>
#include <string>

namespace sonic {

// 单页可滚动、顶部锚点导航、全部修改实时生效（无保存按钮）的 Direct2D 自绘设置中心
class SettingsWindow {
public:
    struct Callbacks {
        std::function<void(bool needHotkeyRefresh, bool needLayoutRefresh)> onConfigChanged;
        std::function<void()> onResetWindowGeometry;
        std::function<void()> onReloadPlugins;
        std::function<void(const std::wstring& srcPath)> onImportPlugin;
        std::function<void(size_t index, bool disabled)> onSetPluginDisabled;
        std::function<void(size_t index)> onUninstallPlugin;
        std::function<void()> onOpenPluginsDir;
        std::function<void()> onOpenDataDir;
        std::function<void()> onExportConfig;
        std::function<void()> onImportConfig;
        std::function<void()> onResetAllSettings;
    };

    SettingsWindow();
    ~SettingsWindow();

    void OpenOrFocus(HWND ownerHwnd, AppConfig* config, PluginManager* plugins, const Callbacks& cb);
    void RefreshView();
    void Close();
    bool IsOpen() const { return m_hwnd != nullptr && IsWindow(m_hwnd) && IsWindowVisible(m_hwnd); }

private:
    struct ControlRect {
        int id = 0;
        int param = 0;
        D2D1_RECT_F rect = {}; // 内容坐标系（未减 scrollY）
    };

    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT WndProc(UINT msg, WPARAM wParam, LPARAM lParam);

    UINT QueryDpi(HWND hwnd) const;
    float DipToPx(float dip) const { return dip * (static_cast<float>(m_dpi) / 96.0f); }
    float PxToDip(float px) const { return px * (96.0f / static_cast<float>(m_dpi)); }

    void RebuildLayout();
    void ClampScroll();
    void UpdateTitleEditPosition();
    void ApplyOpacity();
    void OnPaint();
    void HandleClick(float xDip, float yDip);
    void HandleSliderDrag(float xDip);
    void HandleHotkeyCapture(WPARAM vk);

    HWND m_owner = nullptr;
    HWND m_hwnd = nullptr;
    HWND m_titleEdit = nullptr;
    HFONT m_editFont = nullptr;
    HBRUSH m_editBgBrush = nullptr;
    UINT m_dpi = 96;

    AppConfig* m_config = nullptr;
    PluginManager* m_plugins = nullptr;
    Callbacks m_cb;

    bool m_autoStart = false;
    float m_scrollY = 0.0f;
    float m_contentHeight = 900.0f;
    float m_sectionY[5] = {};
    int m_activeNav = 0;
    int m_hoverNav = -1;
    int m_hoverCtrlId = 0;
    int m_hoverCtrlParam = 0;
    bool m_hoverClose = false;

    // 插件列表内嵌滚动状态（插件较多时独立滚动显示）
    float m_pluginScrollY = 0.0f;
    float m_pluginContentH = 0.0f;
    D2D1_RECT_F m_rcPluginListContent = {};
    bool m_draggingPluginScroll = false;
    float m_pluginScrollDragOffset = 0.0f;
    std::vector<ControlRect> m_pluginControls; // 相对于插件列表框内部的坐标（未减 m_pluginScrollY）

    // 滑块拖动状态
    int m_draggingSliderId = 0;
    D2D1_RECT_F m_draggingSliderRect = {};

    // 快捷键录制状态：0=未录制，1=录制主呼出热键，2=录制插件热键（m_recordingPluginKey）
    int m_recordingMode = 0;
    std::wstring m_recordingPluginKey;

    D2D1_RECT_F m_rcClose = {};
    D2D1_RECT_F m_rcNav[5] = {};
    D2D1_RECT_F m_rcTitleEditContent = {};
    std::vector<ControlRect> m_controls;

    // 内部 D2D 资源指针（在 .cpp 中管理）
    struct D2DState;
    D2DState* m_d2d = nullptr;
};

} // namespace sonic
