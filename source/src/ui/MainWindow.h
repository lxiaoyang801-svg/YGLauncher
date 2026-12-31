#pragma once

#include "core/IconCache.h"
#include "core/Models.h"
#include "core/TrayIcon.h"
#include "plugin/PluginManager.h"
#include "ui/D2DRenderer.h"
#include "ui/SettingsWindow.h"
#include "ui/Theme.h"

#include <windows.h>
#include <string>
#include <unordered_map>
#include <vector>

struct IDropTarget;

namespace sonic {

class MainWindow {
public:
    static constexpr const wchar_t* kWindowClassName = L"YGLauncherMainWindow";
    static constexpr UINT kMsgActivateInstance = WM_APP + 100;

    MainWindow();
    ~MainWindow();

    bool Create(HINSTANCE hInstance, bool startMinimized);
    HWND Handle() const { return m_hwnd; }
    void OnOleDropFiles(const std::vector<std::wstring>& paths, float dropYDip);
    void OnOleDropUrlText(const std::wstring& rawText, float dropYDip);
    void SetOleDropHoverPluginBar(bool overPluginBar);

private:
    enum class HitZone {
        None,
        TitleBar,
        BtnSearch,
        BtnMenu,
        BtnClose,
        GroupTab,
        GroupBarEmpty,
        GridItem,
        GridEmpty,
        ScrollbarTrack,
        ScrollbarThumb,
        PluginItem,
        PluginOverflow,
        PluginBarEmpty
    };

    struct HitResult {
        HitZone zone = HitZone::None;
        int index = -1;
    };

    struct VisibleItemRef {
        int groupIndex = 0;
        int itemIndex = 0;
    };

    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT WndProc(UINT msg, WPARAM wParam, LPARAM lParam);

    // 初始化、DPI、视觉特效与热键
    void ApplyWindowStyleAndRoundCorners();
    void ApplyWindowEffects();
    void RegisterAllHotkeys();
    void UnregisterAllHotkeys();
    UINT QueryWindowDpi() const;
    float DipToPx(float dip) const { return dip * (static_cast<float>(m_dpi) / 96.0f); }
    float PxToDip(float px) const { return px * (96.0f / static_cast<float>(m_dpi)); }

    // 布局计算（全 DIP 坐标）
    void RecalculateLayout();
    void RebuildVisibleItems();
    void ClampScrollOffset();
    HitResult HitTestDip(float xDip, float yDip) const;

    // 渲染
    void OnPaint();
    void DrawBackgroundSkin(ID2D1HwndRenderTarget* rt, const ThemePalette& pal);
    void DrawTitleBar(ID2D1HwndRenderTarget* rt, const ThemePalette& pal);
    void DrawGroupBar(ID2D1HwndRenderTarget* rt, const ThemePalette& pal);
    void DrawItemGrid(ID2D1HwndRenderTarget* rt, const ThemePalette& pal);
    void DrawScrollbar(ID2D1HwndRenderTarget* rt, const ThemePalette& pal);
    void DrawPluginBar(ID2D1HwndRenderTarget* rt, const ThemePalette& pal);

    // 交互
    void OnMouseMove(float xDip, float yDip);
    void OnLButtonDown(float xDip, float yDip);
    void OnLButtonUp(float xDip, float yDip);
    void OnLButtonDblClk(float xDip, float yDip);
    void OnRButtonUp(float xDip, float yDip);
    void OnMouseWheel(int delta);
    void OnDropFiles(HDROP hDrop);
    void StepDragAnimation();
    void StartDragAnimTimer();
    void StopDragAnimTimer();
    void CancelActiveDrag();

    // 搜索栏与悬停信息卡片
    void ToggleSearchBox(bool show);
    void UpdateSearchBoxBounds();
    void ShowItemTooltip(int visibleIdx);
    void HideItemTooltip();
    void ClosePluginOverflowPopup();
    static LRESULT CALLBACK SearchEditSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK TooltipWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK OverflowPopupWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    // 设置中心与菜单
    void OpenSettingsWindow();
    void ShowTrayMenu();
    void ShowGroupContextMenu(int groupIndex, POINT screenPt);
    void ShowGroupEmptyContextMenu(POINT screenPt);
    void ShowItemContextMenu(VisibleItemRef ref, POINT screenPt);
    void ShowGridEmptyContextMenu(POINT screenPt);
    void ShowPluginContextMenu(int pluginIndex, POINT screenPt, HWND menuOwner = nullptr);
    void ShowPluginOverflowMenu();
    std::wstring GetPluginDisplayName(const PluginEntry& entry) const;

    // 业务操作
    void ActivateAndShow();
    void HideToTray();
    void ResetWindowGeometry();
    void LaunchItemRef(const VisibleItemRef& ref, bool runAsAdmin);
    void CheckCurrentGroupMissingStatus();
    void AddFilesToCurrentGroup(const std::vector<std::wstring>& paths);
    void AddCustomPlugins(const std::vector<std::wstring>& paths);
    void PinLaunchItemToPluginBar(const VisibleItemRef& ref);
    void FetchFaviconAsync(uint64_t itemId, const std::wstring& url);
    void SwitchActiveGroup(int groupIndex);
    void ScheduleSaveConfig();
    void SaveConfigNow();

    // 贴边自动隐藏与全屏检测
    void DetectDockEdge();
    void OnDockTimer();
    bool IsOtherAppFullscreen() const;
    void CollapseToDockEdge();
    void ExpandFromDockEdge();
    void UpdateTopmostState();
    bool IsDockAutoHideBlocked() const;

    // 内存瘦身
    void TrimWorkingSet();

    HINSTANCE m_hInstance = nullptr;
    HWND m_hwnd = nullptr;
    HWND m_hwndSearch = nullptr;
    WNDPROC m_origSearchProc = nullptr;
    HFONT m_searchFont = nullptr;
    HBRUSH m_searchBgBrush = nullptr;
    COLORREF m_searchBgColor = CLR_INVALID;
    UINT m_dpi = 96;

    // 图标悬停详情卡片浮窗（对齐图 3）
    HWND m_tooltipHwnd = nullptr;
    int m_tooltipVisibleIdx = -1;
    int m_pendingTooltipIdx = -1;
    std::wstring m_tipTitle;
    std::wstring m_tipPath;
    std::wstring m_tipCount;
    std::wstring m_tipNote;
    bool m_tipIsDark = false;

    AppConfig m_config;
    D2DRenderer m_renderer;
    IconCache m_iconCache;
    TrayIcon m_tray;
    PluginManager m_plugins;
    SettingsWindow m_settingsWindow;

    // 动态热键映射
    std::unordered_map<int, std::wstring> m_hotkeyToPluginId;
    std::unordered_map<int, uint64_t> m_hotkeyToItemId;

    // 搜索与过滤
    bool m_searchOpen = false;
    std::wstring m_searchQuery;
    std::vector<VisibleItemRef> m_visibleItems;

    // 布局缓存（DIP）
    float m_widthDip = 430.0f;
    float m_heightDip = 590.0f;
    D2D1_RECT_F m_rcTitle = {};
    D2D1_RECT_F m_rcSearchCapsule = {};
    D2D1_RECT_F m_rcBtnSearch = {};
    D2D1_RECT_F m_rcBtnMenu = {};
    D2D1_RECT_F m_rcBtnClose = {};
    D2D1_RECT_F m_rcGroupBar = {};
    D2D1_RECT_F m_rcGrid = {};
    D2D1_RECT_F m_rcPluginBar = {};
    D2D1_RECT_F m_rcPluginOverflow = {};
    std::vector<D2D1_RECT_F> m_groupTabRects;
    std::vector<D2D1_RECT_F> m_itemCellRects;
    std::vector<D2D1_RECT_F> m_pluginItemRects;
    std::vector<size_t> m_visiblePluginIndices;  // 对应 m_pluginItemRects 在 m_plugins.Entries() 中的索引
    std::vector<size_t> m_overflowPluginIndices; // 排不下的溢出插件索引

    // 滚动状态
    float m_scrollY = 0.0f;
    float m_contentHeight = 0.0f;
    D2D1_RECT_F m_rcScrollTrack = {};
    D2D1_RECT_F m_rcScrollThumb = {};
    bool m_draggingScroll = false;
    float m_scrollDragStartY = 0.0f;
    float m_scrollDragStartOffset = 0.0f;

    // 悬停、选中、拖拽排序状态
    HitResult m_hover;
    int m_selectedVisibleIdx = -1;
    bool m_trackingMouse = false;
    bool m_menuActive = false;
    bool m_pluginPopupActive = false;
    HWND m_overflowPopupHwnd = nullptr;
    int m_overflowHoverIdx = -1;
    bool m_overflowMenuOpen = false;

    enum class DragKind { None, GridItem, GroupTab, PluginItem };

    int m_pressItemIdx = -1;
    DragKind m_pressKind = DragKind::None;
    DragKind m_dragKind = DragKind::None;
    float m_pressStartX = 0.0f;
    float m_pressStartY = 0.0f;
    float m_dragCurX = 0.0f;
    float m_dragCurY = 0.0f;
    bool m_isDraggingItem = false;
    int m_dragTargetIdx = -1;
    bool m_dragOverPluginBar = false;
    bool m_oleDropOverPluginBar = false;
    bool m_dragAnimRunning = false;
    std::vector<D2D1_POINT_2F> m_itemAnimOffsets;
    std::vector<D2D1_POINT_2F> m_groupAnimOffsets;
    std::vector<D2D1_POINT_2F> m_pluginAnimOffsets;
    int m_pendingHoverGroupIdx = -1;
    IDropTarget* m_dropTarget = nullptr;

    // 贴边与全屏隐藏状态
    DockEdge m_dockEdge = DockEdge::None;
    bool m_isDockedHidden = false;
    bool m_holdExpandedUntilBlur = false;
    ULONGLONG m_holdExpandProtectUntilTick = 0;
    bool m_hiddenByFullscreen = false;
    RECT m_expandedRectPx = {};
    ULONGLONG m_mouseLeaveTick = 0;
    ULONGLONG m_lastHealthCheckTick = 0;

    // 无灰边八向拖拽缩放状态
    int m_resizeEdge = 0; // bitmask: 1=L, 2=R, 4=T, 8=B
    POINT m_resizeStartPt = {};
    RECT m_resizeStartRect = {};
    int DetectResizeEdgePx(int clientX, int clientY) const;
    void UpdateResizeCursor(int edge) const;

    static constexpr UINT_PTR kTimerDockCheck = 1;
    static constexpr UINT_PTR kTimerTrimMemory = 2;
    static constexpr UINT_PTR kTimerSaveConfig = 3;
    static constexpr UINT_PTR kTimerHoverGroup = 4;
    static constexpr UINT_PTR kTimerItemTooltip = 5;
    static constexpr UINT_PTR kTimerStartupTrim = 6;
    static constexpr UINT_PTR kTimerDragAnim = 7;
    static constexpr UINT kMsgSearchBlurCheck = WM_APP + 105;
    static constexpr UINT kMsgFaviconReady = WM_APP + 106;
    static constexpr UINT kMsgDeferredInit = WM_APP + 108;
    static constexpr int kHotkeyToggleWindow = 1;
    static constexpr int kHotkeyPluginBase = 100;
    static constexpr int kHotkeyItemBase = 1000;
};

} // namespace sonic
