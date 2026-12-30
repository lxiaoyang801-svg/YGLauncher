#include "ui/D2DRenderer.h"
#include <algorithm>
#include <cmath>

namespace sonic {

using Microsoft::WRL::ComPtr;

D2DRenderer::D2DRenderer() = default;
D2DRenderer::~D2DRenderer() = default;

D2D1_COLOR_F D2DRenderer::Hex(uint32_t rgb, float alpha) {
    return D2D1::ColorF(
        static_cast<float>((rgb >> 16) & 0xFF) / 255.0f,
        static_cast<float>((rgb >> 8) & 0xFF) / 255.0f,
        static_cast<float>(rgb & 0xFF) / 255.0f,
        alpha);
}

bool D2DRenderer::Initialize() {
    if (!m_factory) {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, m_factory.GetAddressOf()))) {
            return false;
        }
    }
    if (!m_dwrite) {
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(m_dwrite.GetAddressOf())))) {
            return false;
        }
    }
    return CreateTextFormats();
}

void D2DRenderer::ApplyEllipsisTrimming(IDWriteTextFormat* fmt) {
    if (!fmt || !m_dwrite) return;
    ComPtr<IDWriteInlineObject> ellipsis;
    if (SUCCEEDED(m_dwrite->CreateEllipsisTrimmingSign(fmt, &ellipsis))) {
        DWRITE_TRIMMING trimming = {};
        trimming.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
        fmt->SetTrimming(&trimming, ellipsis.Get());
    }
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
}

bool D2DRenderer::CreateTextFormats() {
    const wchar_t* fontName = L"Microsoft YaHei UI";
    auto makeFmt = [&](float size, DWRITE_FONT_WEIGHT weight, DWRITE_TEXT_ALIGNMENT align,
                       ComPtr<IDWriteTextFormat>& out) -> bool {
        if (FAILED(m_dwrite->CreateTextFormat(fontName, nullptr, weight,
                                              DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                              size, L"zh-CN", &out))) {
            return false;
        }
        out->SetTextAlignment(align);
        out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        ApplyEllipsisTrimming(out.Get());
        return true;
    };

    return makeFmt(14.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, m_fmtTitle) &&
           makeFmt(11.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, m_fmtBadge) &&
           makeFmt(13.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, m_fmtTab) &&
           makeFmt(13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, m_fmtTabActive) &&
           makeFmt(13.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, m_fmtTabLeft) &&
           makeFmt(13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, m_fmtTabLeftActive) &&
           makeFmt(12.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, m_fmtItem) &&
           makeFmt(11.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, m_fmtPlugin) &&
           makeFmt(12.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, m_fmtHint);
}

bool D2DRenderer::EnsureRenderTarget(HWND hwnd, UINT dpi) {
    if (m_rt) return true;
    if (!m_factory && !Initialize()) return false;

    RECT rc = {};
    GetClientRect(hwnd, &rc);
    D2D1_SIZE_U size = D2D1::SizeU(
        static_cast<UINT32>(rc.right - rc.left > 0 ? rc.right - rc.left : 1),
        static_cast<UINT32>(rc.bottom - rc.top > 0 ? rc.bottom - rc.top : 1));

    // 采用 D2D 软件光栅化：视觉抗锯齿完全一致，但避免加载 D3D11/显卡驱动栈，节省 ~25MB 私有内存与启动耗时
    D2D1_RENDER_TARGET_PROPERTIES rtProps = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE);
    rtProps.dpiX = static_cast<float>(dpi);
    rtProps.dpiY = static_cast<float>(dpi);

    HRESULT hr = m_factory->CreateHwndRenderTarget(
        rtProps,
        D2D1::HwndRenderTargetProperties(hwnd, size, D2D1_PRESENT_OPTIONS_NONE),
        &m_rt);
    if (FAILED(hr)) return false;

    m_rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    m_rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    m_rt->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::Black), &m_brush);
    return true;
}

void D2DRenderer::Resize(UINT widthPx, UINT heightPx) {
    if (m_rt && widthPx > 0 && heightPx > 0) {
        m_rt->Resize(D2D1::SizeU(widthPx, heightPx));
    }
}

void D2DRenderer::SetDpi(UINT dpi) {
    if (m_rt) {
        m_rt->SetDpi(static_cast<float>(dpi), static_cast<float>(dpi));
    }
}

void D2DRenderer::DiscardDeviceResources() {
    m_brush.Reset();
    m_rt.Reset();
}

ID2D1SolidColorBrush* D2DRenderer::Brush(D2D1_COLOR_F color) {
    if (m_brush) {
        m_brush->SetColor(color);
    }
    return m_brush.Get();
}

float D2DRenderer::MeasureTextWidth(const std::wstring& text, IDWriteTextFormat* fmt, float maxWidth) {
    if (!m_dwrite || !fmt || text.empty()) return 0.0f;
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(m_dwrite->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()),
                                          fmt, maxWidth, 40.0f, &layout))) {
        return 0.0f;
    }
    DWRITE_TEXT_METRICS metrics = {};
    if (SUCCEEDED(layout->GetMetrics(&metrics))) {
        return metrics.widthIncludingTrailingWhitespace;
    }
    return 0.0f;
}

void D2DRenderer::DrawCatLogo(float x, float y, float size, D2D1_COLOR_F color) {
    if (!m_rt) return;
    auto* br = Brush(color);
    float cx = x + size * 0.5f;
    float cy = y + size * 0.56f;
    float rx = size * 0.40f;
    float ry = size * 0.34f;
    float sw = 1.4f;

    // 脸部椭圆
    m_rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rx, ry), br, sw);

    // 左猫耳
    m_rt->DrawLine(D2D1::Point2F(cx - rx * 0.78f, cy - ry * 0.45f),
                   D2D1::Point2F(cx - rx * 0.82f, y + size * 0.08f), br, sw);
    m_rt->DrawLine(D2D1::Point2F(cx - rx * 0.82f, y + size * 0.08f),
                   D2D1::Point2F(cx - rx * 0.28f, cy - ry * 0.88f), br, sw);

    // 右猫耳
    m_rt->DrawLine(D2D1::Point2F(cx + rx * 0.78f, cy - ry * 0.45f),
                   D2D1::Point2F(cx + rx * 0.82f, y + size * 0.08f), br, sw);
    m_rt->DrawLine(D2D1::Point2F(cx + rx * 0.82f, y + size * 0.08f),
                   D2D1::Point2F(cx + rx * 0.28f, cy - ry * 0.88f), br, sw);

    // 双眼
    float eyeR = size * 0.055f;
    m_rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - rx * 0.36f, cy - ry * 0.05f), eyeR, eyeR), br);
    m_rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + rx * 0.36f, cy - ry * 0.05f), eyeR, eyeR), br);

    // 小嘴/鼻
    m_rt->DrawLine(D2D1::Point2F(cx - rx * 0.14f, cy + ry * 0.25f),
                   D2D1::Point2F(cx + rx * 0.14f, cy + ry * 0.25f), br, 1.1f);
}

void D2DRenderer::DrawSearchIcon(float cx, float cy, float size, D2D1_COLOR_F color) {
    if (!m_rt) return;
    auto* br = Brush(color);
    float r = size * 0.32f;
    float ox = cx - size * 0.08f;
    float oy = cy - size * 0.08f;
    m_rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(ox, oy), r, r), br, 1.35f);
    float d = r * 0.72f;
    m_rt->DrawLine(D2D1::Point2F(ox + d, oy + d),
                   D2D1::Point2F(cx + size * 0.38f, cy + size * 0.38f), br, 1.45f);
}

void D2DRenderer::DrawMenuIcon(float cx, float cy, float size, D2D1_COLOR_F color) {
    if (!m_rt) return;
    auto* br = Brush(color);
    float hw = size * 0.38f;
    float dy = size * 0.24f;
    m_rt->DrawLine(D2D1::Point2F(cx - hw, cy - dy), D2D1::Point2F(cx + hw, cy - dy), br, 1.35f);
    m_rt->DrawLine(D2D1::Point2F(cx - hw, cy),      D2D1::Point2F(cx + hw, cy),      br, 1.35f);
    m_rt->DrawLine(D2D1::Point2F(cx - hw, cy + dy), D2D1::Point2F(cx + hw, cy + dy), br, 1.35f);
}

void D2DRenderer::DrawCloseIcon(float cx, float cy, float size, D2D1_COLOR_F color) {
    if (!m_rt) return;
    auto* br = Brush(color);
    float h = size * 0.32f;
    m_rt->DrawLine(D2D1::Point2F(cx - h, cy - h), D2D1::Point2F(cx + h, cy + h), br, 1.35f);
    m_rt->DrawLine(D2D1::Point2F(cx + h, cy - h), D2D1::Point2F(cx - h, cy + h), br, 1.35f);
}

void D2DRenderer::DrawRefreshIcon(float cx, float cy, float size, D2D1_COLOR_F color) {
    if (!m_rt) return;
    auto* br = Brush(color);
    float r = size * 0.34f;
    m_rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), br, 1.3f);
    // 右上角小箭头提示刷新
    m_rt->DrawLine(D2D1::Point2F(cx + r - 2.0f, cy - r + 1.0f),
                   D2D1::Point2F(cx + r + 2.0f, cy - r + 4.5f), br, 1.3f);
}

void D2DRenderer::DrawFolderIcon(float cx, float cy, float size, D2D1_COLOR_F color) {
    if (!m_rt) return;
    auto* br = Brush(color);
    float hw = size * 0.40f;
    float hh = size * 0.30f;
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
        D2D1::RectF(cx - hw, cy - hh + 2.0f, cx + hw, cy + hh), 1.5f, 1.5f);
    m_rt->DrawRoundedRectangle(rr, br, 1.3f);
    m_rt->DrawLine(D2D1::Point2F(cx - hw, cy - hh + 2.0f),
                   D2D1::Point2F(cx - hw * 0.15f, cy - hh - 1.5f), br, 1.3f);
}

void D2DRenderer::DrawMissingBadge(float cx, float cy, float radius) {
    if (!m_rt) return;
    // 白色外描边 + 红色圆形底 + 白色感叹号
    m_rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), radius + 1.5f, radius + 1.5f),
                      Brush(Hex(0xFFFFFF)));
    m_rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), radius, radius),
                      Brush(Hex(0xE53E3E)));
    auto* white = Brush(Hex(0xFFFFFF));
    m_rt->DrawLine(D2D1::Point2F(cx, cy - radius * 0.48f),
                   D2D1::Point2F(cx, cy + radius * 0.12f), white, 1.7f);
    m_rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy + radius * 0.46f), 1.0f, 1.0f), white);
}

void D2DRenderer::DrawMissingPlaceholder(const D2D1_RECT_F& rect) {
    if (!m_rt) return;
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rect, 8.0f, 8.0f);
    m_rt->FillRoundedRectangle(rr, Brush(Hex(0xF0F0F0)));
    m_rt->DrawRoundedRectangle(rr, Brush(Hex(0xD0D0D0)), 1.0f);

    float cx = (rect.left + rect.right) * 0.5f;
    float cy = (rect.top + rect.bottom) * 0.5f;
    float s = (rect.right - rect.left) * 0.22f;
    auto* br = Brush(Hex(0xA0A0A0));
    m_rt->DrawLine(D2D1::Point2F(cx - s, cy - s), D2D1::Point2F(cx + s, cy + s), br, 1.8f);
    m_rt->DrawLine(D2D1::Point2F(cx + s, cy - s), D2D1::Point2F(cx - s, cy + s), br, 1.8f);
}

void D2DRenderer::DrawWebIconPlaceholder(const D2D1_RECT_F& rect) {
    if (!m_rt) return;
    float w = rect.right - rect.left;
    float h = rect.bottom - rect.top;
    float cx = (rect.left + rect.right) * 0.5f;
    float cy = (rect.top + rect.bottom) * 0.5f;

    // 现代清爽蓝底圆角卡片 + 白色经纬地球矢量图标
    D2D1_ROUNDED_RECT bg = D2D1::RoundedRect(rect, w * 0.24f, h * 0.24f);
    m_rt->FillRoundedRectangle(bg, Brush(Hex(0x2563EB)));

    float r = std::min(w, h) * 0.31f;
    float sw = std::max(1.3f, r * 0.11f);
    auto* white = Brush(Hex(0xFFFFFF, 0.95f));

    // 外球圆与经线椭圆
    m_rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), white, sw);
    m_rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r * 0.48f, r), white, sw * 0.85f);
    // 赤道与上下纬线
    m_rt->DrawLine(D2D1::Point2F(cx - r, cy), D2D1::Point2F(cx + r, cy), white, sw * 0.85f);
    float dy = r * 0.52f;
    float dx = r * 0.85f;
    m_rt->DrawLine(D2D1::Point2F(cx - dx, cy - dy), D2D1::Point2F(cx + dx, cy - dy), white, sw * 0.78f);
    m_rt->DrawLine(D2D1::Point2F(cx - dx, cy + dy), D2D1::Point2F(cx + dx, cy + dy), white, sw * 0.78f);
}

void D2DRenderer::DrawPluginTypeIcon(const D2D1_RECT_F& rect, int pluginType, bool loaded, bool isClipboard) {
    if (!m_rt) return;

    // 居中正方形绘制，保证 1:1 比例不拉伸变形
    float w = rect.right - rect.left;
    float h = rect.bottom - rect.top;
    float s = std::min(w, h);
    float cx = (rect.left + rect.right) * 0.5f;
    float cy = (rect.top + rect.bottom) * 0.5f;
    D2D1_RECT_F sq = D2D1::RectF(cx - s * 0.5f, cy - s * 0.5f, cx + s * 0.5f, cy + s * 0.5f);

    uint32_t bgHex = 0x4F46E5; // 现代靛蓝（通用 DLL 插件）
    if (isClipboard) {
        bgHex = loaded ? 0x2563EB : 0x9CA3AF; // 清爽科技蓝（剪贴板）
    } else if (pluginType == 0) {
        bgHex = loaded ? 0x4F46E5 : 0x9CA3AF;
    } else if (pluginType == 1) {
        bgHex = 0x059669; // 翡翠绿（Python 脚本）
    } else {
        bgHex = 0x64748B;
    }

    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(sq, s * 0.26f, s * 0.26f);
    m_rt->FillRoundedRectangle(rr, Brush(Hex(bgHex)));

    auto* white = Brush(Hex(0xFFFFFF));
    auto* whiteSoft = Brush(Hex(0xFFFFFF, 0.85f));

    if (isClipboard) {
        // 精致剪贴板矢量图标：外框纸板 + 顶部夹子 + 两条文字线
        D2D1_RECT_F board = D2D1::RectF(sq.left + s * 0.24f, sq.top + s * 0.26f,
                                        sq.right - s * 0.24f, sq.bottom - s * 0.18f);
        m_rt->DrawRoundedRectangle(D2D1::RoundedRect(board, s * 0.08f, s * 0.08f), white, std::max(1.1f, s * 0.07f));
        // 顶部小夹子
        D2D1_RECT_F clip = D2D1::RectF(cx - s * 0.16f, sq.top + s * 0.17f,
                                       cx + s * 0.16f, sq.top + s * 0.31f);
        m_rt->FillRoundedRectangle(D2D1::RoundedRect(clip, s * 0.06f, s * 0.06f), white);
        // 纸板内两条横线
        float lx1 = sq.left + s * 0.35f;
        float lx2 = sq.right - s * 0.35f;
        float ly1 = sq.top + s * 0.50f;
        float ly2 = sq.top + s * 0.66f;
        m_rt->DrawLine(D2D1::Point2F(lx1, ly1), D2D1::Point2F(lx2, ly1), whiteSoft, std::max(1.0f, s * 0.065f));
        m_rt->DrawLine(D2D1::Point2F(lx1, ly2), D2D1::Point2F(lx2 - s * 0.10f, ly2), whiteSoft, std::max(1.0f, s * 0.065f));
    } else if (pluginType == 0) {
        // 现代扩展模块矢量图标（3 宫格 + 右上角微偏移扩展块，替代土气 DLL 文字）
        float b = s * 0.21f;
        float gap = s * 0.08f;
        float ox = cx - b - gap * 0.5f;
        float oy = cy - b - gap * 0.5f;
        float cr = s * 0.05f;
        // 左上、左下、右下三个基础模块
        m_rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(ox, oy, ox + b, oy + b), cr, cr), white);
        m_rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(ox, oy + b + gap, ox + b, oy + b * 2 + gap), cr, cr), white);
        m_rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(ox + b + gap, oy + b + gap, ox + b * 2 + gap, oy + b * 2 + gap), cr, cr), white);
        // 右上角向外微偏移的扩展模块
        float shift = s * 0.055f;
        m_rt->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(ox + b + gap + shift, oy - shift, ox + b * 2 + gap + shift, oy + b - shift), cr, cr), whiteSoft);
    } else if (pluginType == 1) {
        // Python / 脚本矢量图标：>_
        float sw = std::max(1.2f, s * 0.08f);
        m_rt->DrawLine(D2D1::Point2F(sq.left + s * 0.25f, sq.top + s * 0.34f),
                       D2D1::Point2F(sq.left + s * 0.46f, cy), white, sw);
        m_rt->DrawLine(D2D1::Point2F(sq.left + s * 0.46f, cy),
                       D2D1::Point2F(sq.left + s * 0.25f, sq.bottom - s * 0.34f), white, sw);
        m_rt->DrawLine(D2D1::Point2F(sq.left + s * 0.52f, sq.bottom - s * 0.32f),
                       D2D1::Point2F(sq.right - s * 0.22f, sq.bottom - s * 0.32f), whiteSoft, sw);
    } else {
        // 通用小方块图标
        D2D1_RECT_F inner = D2D1::RectF(sq.left + s * 0.28f, sq.top + s * 0.28f,
                                        sq.right - s * 0.28f, sq.bottom - s * 0.28f);
        m_rt->DrawRoundedRectangle(D2D1::RoundedRect(inner, s * 0.08f, s * 0.08f), white, std::max(1.2f, s * 0.08f));
    }
}

} // namespace sonic
