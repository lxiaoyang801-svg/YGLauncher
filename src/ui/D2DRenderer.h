#pragma once

#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>
#include <string>

namespace sonic {

class D2DRenderer {
public:
    D2DRenderer();
    ~D2DRenderer();

    bool Initialize();
    bool EnsureRenderTarget(HWND hwnd, UINT dpi);
    void Resize(UINT widthPx, UINT heightPx);
    void SetDpi(UINT dpi);
    void DiscardDeviceResources();

    ID2D1HwndRenderTarget* RT() const { return m_rt.Get(); }
    IDWriteFactory* DWrite() const { return m_dwrite.Get(); }
    ID2D1SolidColorBrush* Brush(D2D1_COLOR_F color);

    IDWriteTextFormat* TitleFormat() const { return m_fmtTitle.Get(); }
    IDWriteTextFormat* BadgeFormat() const { return m_fmtBadge.Get(); }
    IDWriteTextFormat* TabFormat(bool active) const { return active ? m_fmtTabActive.Get() : m_fmtTab.Get(); }
    IDWriteTextFormat* TabLeftFormat(bool active) const { return active ? m_fmtTabLeftActive.Get() : m_fmtTabLeft.Get(); }
    IDWriteTextFormat* ItemFormat() const { return m_fmtItem.Get(); }
    IDWriteTextFormat* PluginFormat() const { return m_fmtPlugin.Get(); }
    IDWriteTextFormat* HintFormat() const { return m_fmtHint.Get(); }

    // 测量单行文字宽度（DIP）
    float MeasureTextWidth(const std::wstring& text, IDWriteTextFormat* fmt, float maxWidth = 1000.0f);

    // 常用自绘矢量图标
    void DrawCatLogo(float x, float y, float size, D2D1_COLOR_F color);
    void DrawSearchIcon(float cx, float cy, float size, D2D1_COLOR_F color);
    void DrawMenuIcon(float cx, float cy, float size, D2D1_COLOR_F color);
    void DrawCloseIcon(float cx, float cy, float size, D2D1_COLOR_F color);
    void DrawRefreshIcon(float cx, float cy, float size, D2D1_COLOR_F color);
    void DrawFolderIcon(float cx, float cy, float size, D2D1_COLOR_F color);
    void DrawMissingBadge(float cx, float cy, float radius);
    void DrawMissingPlaceholder(const D2D1_RECT_F& rect);
    void DrawWebIconPlaceholder(const D2D1_RECT_F& rect);
    void DrawPluginTypeIcon(const D2D1_RECT_F& rect, int pluginType, bool loaded, bool isClipboard = false);

    static D2D1_COLOR_F Hex(uint32_t rgb, float alpha = 1.0f);

private:
    bool CreateTextFormats();
    void ApplyEllipsisTrimming(IDWriteTextFormat* fmt);

    Microsoft::WRL::ComPtr<ID2D1Factory> m_factory;
    Microsoft::WRL::ComPtr<IDWriteFactory> m_dwrite;
    Microsoft::WRL::ComPtr<ID2D1HwndRenderTarget> m_rt;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> m_brush;

    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_fmtTitle;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_fmtBadge;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_fmtTab;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_fmtTabActive;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_fmtTabLeft;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_fmtTabLeftActive;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_fmtItem;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_fmtPlugin;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_fmtHint;
};

} // namespace sonic
