#include "FileIndexEngine.h"
#include "LauncherPluginAPI.h"

#include <windows.h>
#include <windowsx.h>
#include <d2d1.h>
#include <dwrite.h>
#include <dwmapi.h>
#include <psapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

constexpr const wchar_t* kWndClass = L"YGFileQuickSearchWnd";
constexpr int kSearchEditId = 3101;
constexpr UINT_PTR kTimerSearchDebounce = 1;
constexpr UINT kMsgIndexUpdated = WM_APP + 51;

constexpr float kDefaultW = 780.0f;
constexpr float kDefaultH = 540.0f;
constexpr float kMinW = 560.0f;
constexpr float kMinH = 380.0f;
constexpr float kTitleH = 38.0f;
constexpr float kSearchBarH = 44.0f;
constexpr float kTabBarH = 32.0f;
constexpr float kColHeaderH = 28.0f;
constexpr float kStatusBarH = 28.0f;
constexpr float kRowH = 32.0f;
constexpr float kPreviewW = 280.0f;

HINSTANCE g_hInst = nullptr;
SonicHostAPI g_host = {};
fqs::FileIndexEngine g_engine;

HWND g_hwnd = nullptr;
HWND g_editHwnd = nullptr;
WNDPROC g_origEditProc = nullptr;
HFONT g_editFont = nullptr;
HBRUSH g_editBgBrush = nullptr;
UINT g_dpi = 96;
bool g_isDark = false;
uint8_t g_alpha = 255;

struct FqsPalette {
    uint32_t bg, headerBg, border, textPrimary, textMuted, accent;
    uint32_t tabActiveBg, tabHoverBg, rowSelBg, rowHoverBg, rowLine;
    uint32_t editBg, previewBg, closeHoverBg, closeHoverFg, btnHoverBg;
};

FqsPalette GetFqsPalette() {
    if (g_isDark) {
        return {
            0x1E2025, 0x252830, 0x3A3F4B, 0xF3F4F6, 0x9CA3AF, 0x60A5FA,
            0x1E3A5F, 0x2D313B, 0x233857, 0x2A2E38, 0x2A2E37,
            0x272B34, 0x1A1C21, 0x4C1D24, 0xF87171, 0x313642
        };
    }
    return {
        0xFFFFFF, 0xF7F8FA, 0xE5E7EB, 0x111827, 0x64748B, 0x2563EB,
        0xEBF3FF, 0xF3F4F6, 0xE6F0FF, 0xF3F6FA, 0xF1F5F9,
        0xFFFFFF, 0xFAFBFD, 0xFEE2E2, 0xDC2626, 0xECEFF4
    };
}

void SyncAppearanceFromHost() {
    if (g_host.GetAppearance) {
        BOOL dk = FALSE;
        uint8_t al = 255;
        g_host.GetAppearance(&dk, &al);
        g_isDark = (dk != FALSE);
        g_alpha = al;
    }
}

void ApplyWindowAppearance(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (!(ex & WS_EX_LAYERED)) {
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex | WS_EX_LAYERED);
    }
    SetLayeredWindowAttributes(hwnd, 0, g_alpha, LWA_ALPHA);
    if (g_editBgBrush) { DeleteObject(g_editBgBrush); g_editBgBrush = nullptr; }
    InvalidateRect(hwnd, nullptr, TRUE);
    if (g_editHwnd && IsWindow(g_editHwnd)) {
        InvalidateRect(g_editHwnd, nullptr, TRUE);
    }
}

// 查询与结果状态
std::wstring g_queryText;
fqs::FilterMode g_filterMode = fqs::FilterMode::All;
bool g_useRegex = false;
fqs::SortColumn g_sortCol = fqs::SortColumn::Name;
bool g_sortAsc = true;
bool g_hasManualSort = false;
std::atomic<uint64_t> g_searchGen{ 0 };
std::vector<fqs::SearchHit> g_hits;
double g_lastSearchMs = 0.0;

// 列表滚动与交互状态
float g_scrollY = 0.0f;
int g_selectedRow = 0;
int g_hoverRow = -1;
int g_hoverTab = -1;
bool g_hoverClose = false;
bool g_hoverRebuild = false;
bool g_hoverRegex = false;
bool g_hoverPreviewBtn = false;

// 预览面板状态（QuickLook 轻量预览）
bool g_previewOpen = false;
std::wstring g_previewPath;
std::wstring g_previewText;
ComPtr<ID2D1Bitmap> g_previewImage;

// 点击区域缓存（DIP）
D2D1_RECT_F g_rcCloseBtn = {};
D2D1_RECT_F g_rcRebuildBtn = {};
D2D1_RECT_F g_rcPreviewToggle = {};
D2D1_RECT_F g_rcRegexBtn = {};
D2D1_RECT_F g_tabRects[8] = {};
D2D1_RECT_F g_colRects[4] = {};

// D2D / WIC / 图标缓存（关窗即全部释放）
ComPtr<IWICImagingFactory> g_wicFactory;
ComPtr<ID2D1Factory> g_d2dFactory;
ComPtr<IDWriteFactory> g_dwriteFactory;
ComPtr<ID2D1HwndRenderTarget> g_rt;
ComPtr<ID2D1SolidColorBrush> g_brush;
ComPtr<IDWriteTextFormat> g_fmtTitle;
ComPtr<IDWriteTextFormat> g_fmtBody;
ComPtr<IDWriteTextFormat> g_fmtMeta;
ComPtr<IDWriteTextFormat> g_fmtCenter;
ComPtr<IDWriteTextFormat> g_fmtCode;
std::unordered_map<std::wstring, ComPtr<ID2D1Bitmap>> g_extIconCache;

D2D1_COLOR_F Hex(uint32_t rgb, float a = 1.0f) {
    return D2D1::ColorF(
        static_cast<float>((rgb >> 16) & 0xFF) / 255.0f,
        static_cast<float>((rgb >> 8) & 0xFF) / 255.0f,
        static_cast<float>(rgb & 0xFF) / 255.0f, a);
}

float PxToDip(float px) { return px * (96.0f / static_cast<float>(g_dpi)); }
float DipToPx(float dip) { return dip * (static_cast<float>(g_dpi) / 96.0f); }
bool PtInRectF(float x, float y, const D2D1_RECT_F& r) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

float ListTopDip() { return kTitleH + kSearchBarH + kTabBarH + kColHeaderH; }

bool EnsureWic() {
    if (g_wicFactory) return true;
    return SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&g_wicFactory)));
}

std::wstring GetSnapshotFilePath() {
    if (!g_host.GetDataDir) return L"";
    wchar_t buf[MAX_PATH] = {};
    uint32_t len = g_host.GetDataDir(buf, MAX_PATH);
    if (len == 0) return L"";
    std::wstring dir(buf, len);
    std::wstring sub = dir + L"\\plugins";
    CreateDirectoryW(sub.c_str(), nullptr);
    sub += L"\\file_quick_search";
    CreateDirectoryW(sub.c_str(), nullptr);
    return sub + L"\\index.bin";
}

// ==================== 文件操作与剪贴板 ====================

bool CopyTextToClipboard(const std::wstring& text) {
    if (!OpenClipboard(g_hwnd)) return false;
    EmptyClipboard();
    size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!hMem) { CloseClipboard(); return false; }
    void* ptr = GlobalLock(hMem);
    if (ptr) {
        std::memcpy(ptr, text.c_str(), bytes);
        GlobalUnlock(hMem);
    }
    bool ok = (SetClipboardData(CF_UNICODETEXT, hMem) != nullptr);
    if (!ok) GlobalFree(hMem);
    CloseClipboard();
    return ok;
}

bool CopyFileToClipboard(const std::wstring& path) {
    if (path.empty() || !OpenClipboard(g_hwnd)) return false;
    EmptyClipboard();
    size_t totalBytes = sizeof(DROPFILES) + (path.size() + 2) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, totalBytes);
    if (!hMem) { CloseClipboard(); return false; }
    auto* df = static_cast<DROPFILES*>(GlobalLock(hMem));
    if (df) {
        df->pFiles = sizeof(DROPFILES);
        df->fWide = TRUE;
        wchar_t* dst = reinterpret_cast<wchar_t*>(reinterpret_cast<BYTE*>(df) + sizeof(DROPFILES));
        std::memcpy(dst, path.c_str(), path.size() * sizeof(wchar_t));
        GlobalUnlock(hMem);
    }
    bool ok = (SetClipboardData(CF_HDROP, hMem) != nullptr);
    if (!ok) GlobalFree(hMem);
    CloseClipboard();
    return ok;
}

void OpenSelectedItem(bool revealInFolder, bool runAsAdmin = false) {
    if (g_selectedRow < 0 || g_selectedRow >= static_cast<int>(g_hits.size())) return;
    const auto& hit = g_hits[g_selectedRow];
    if (revealInFolder) {
        std::wstring param = L"/select,\"" + hit.fullPath + L"\"";
        ShellExecuteW(nullptr, L"open", L"explorer.exe", param.c_str(), nullptr, SW_SHOWNORMAL);
    } else {
        ShellExecuteW(nullptr, runAsAdmin ? L"runas" : L"open",
                      hit.fullPath.c_str(), nullptr,
                      hit.isDir ? nullptr : hit.dirPath.c_str(), SW_SHOWNORMAL);
    }
}

void ShowFileProperties(const std::wstring& path) {
    SHELLEXECUTEINFOW sei = {};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_INVOKEIDLIST;
    sei.hwnd = g_hwnd;
    sei.lpVerb = L"properties";
    sei.lpFile = path.c_str();
    sei.nShow = SW_SHOW;
    ShellExecuteExW(&sei);
}

bool DeleteToRecycleBin(const std::wstring& path) {
    std::wstring zz = path;
    zz.push_back(L'\0');
    zz.push_back(L'\0');
    SHFILEOPSTRUCTW op = {};
    op.hwnd = g_hwnd;
    op.wFunc = FO_DELETE;
    op.pFrom = zz.c_str();
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT;
    return SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted;
}

// ==================== 轻量快速预览（QuickLook） ====================

std::wstring GetLowerExt(const std::wstring& name) {
    size_t dot = name.rfind(L'.');
    if (dot == std::wstring::npos || dot + 1 >= name.size()) return L"";
    std::wstring ext = name.substr(dot + 1);
    for (auto& c : ext) {
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c + (L'a' - L'A'));
    }
    return ext;
}

void UpdatePreviewForSelection() {
    g_previewImage.Reset();
    g_previewText.clear();
    g_previewPath.clear();
    if (!g_previewOpen) return;
    if (g_selectedRow < 0 || g_selectedRow >= static_cast<int>(g_hits.size())) return;

    auto& hit = g_hits[g_selectedRow];
    fqs::FileIndexEngine::EnsureHitMetadata(hit);
    g_previewPath = hit.fullPath;

    if (hit.isDir) {
        g_previewText = L"类型：文件夹\r\n路径：" + hit.fullPath + L"\r\n修改时间：" + hit.timeText;
        return;
    }

    std::wstring ext = GetLowerExt(hit.name);
    if (hit.category == fqs::FileCategory::Image && g_rt && EnsureWic()) {
        ComPtr<IWICBitmapDecoder> dec;
        if (SUCCEEDED(g_wicFactory->CreateDecoderFromFilename(
                hit.fullPath.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec))) {
            ComPtr<IWICBitmapFrameDecode> frame;
            if (SUCCEEDED(dec->GetFrame(0, &frame))) {
                ComPtr<IWICFormatConverter> conv;
                if (SUCCEEDED(g_wicFactory->CreateFormatConverter(&conv)) &&
                    SUCCEEDED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA,
                                               WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeMedianCut))) {
                    g_rt->CreateBitmapFromWicBitmap(conv.Get(), nullptr, &g_previewImage);
                }
            }
        }
        g_previewText = hit.name + L"\r\n大小：" + hit.sizeText + L"\r\n修改：" + hit.timeText;
        return;
    }

    // 常见文本/代码文件读取前 6KB 预览
    bool isTextLike = (ext == L"txt" || ext == L"md" || ext == L"json" || ext == L"xml" || ext == L"ini" ||
                       ext == L"log" || ext == L"csv" || ext == L"bat" || ext == L"cmd" || ext == L"ps1" ||
                       ext == L"cpp" || ext == L"h" || ext == L"hpp" || ext == L"c" || ext == L"py" ||
                       ext == L"js" || ext == L"ts" || ext == L"css" || ext == L"html" || ext == L"yaml" ||
                       ext == L"yml" || ext == L"toml" || ext == L"cmake");
    if (isTextLike) {
        HANDLE hFile = CreateFileW(hit.fullPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile != INVALID_HANDLE_VALUE) {
            char buf[6144] = {};
            DWORD readBytes = 0;
            if (ReadFile(hFile, buf, sizeof(buf) - 1, &readBytes, nullptr) && readBytes > 0) {
                int startOff = (readBytes >= 3 && static_cast<unsigned char>(buf[0]) == 0xEF &&
                                static_cast<unsigned char>(buf[1]) == 0xBB &&
                                static_cast<unsigned char>(buf[2]) == 0xBF) ? 3 : 0;
                int wlen = MultiByteToWideChar(CP_UTF8, 0, buf + startOff, static_cast<int>(readBytes - startOff), nullptr, 0);
                if (wlen > 0) {
                    g_previewText.resize(wlen);
                    MultiByteToWideChar(CP_UTF8, 0, buf + startOff, static_cast<int>(readBytes - startOff), &g_previewText[0], wlen);
                }
            }
            CloseHandle(hFile);
        }
        if (g_previewText.empty()) {
            g_previewText = L"(空文件或无法以 UTF-8 预览)";
        }
        return;
    }

    g_previewText = L"名称：" + hit.name + L"\r\n大小：" + hit.sizeText +
                    L"\r\n修改时间：" + hit.timeText + L"\r\n路径：\r\n" + hit.dirPath +
                    L"\r\n\r\n提示：按 Enter 打开文件，Ctrl+Enter 定位文件夹";
}

// ==================== 搜索执行与排序 ====================

void ApplyManualSort() {
    if (!g_hasManualSort || g_hits.size() <= 1) return;
    if (g_sortCol == fqs::SortColumn::Size || g_sortCol == fqs::SortColumn::Modified) {
        size_t limit = std::min<size_t>(g_hits.size(), 600);
        for (size_t i = 0; i < limit; ++i) {
            fqs::FileIndexEngine::EnsureHitMetadata(g_hits[i]);
        }
    }
    std::stable_sort(g_hits.begin(), g_hits.end(), [](const fqs::SearchHit& a, const fqs::SearchHit& b) {
        int cmp = 0;
        switch (g_sortCol) {
        case fqs::SortColumn::Name:
            cmp = _wcsicmp(a.name.c_str(), b.name.c_str());
            break;
        case fqs::SortColumn::Path:
            cmp = _wcsicmp(a.dirPath.c_str(), b.dirPath.c_str());
            break;
        case fqs::SortColumn::Size:
            cmp = (a.fileSize < b.fileSize) ? -1 : (a.fileSize > b.fileSize ? 1 : 0);
            break;
        case fqs::SortColumn::Modified:
            cmp = CompareFileTime(&a.lastWriteTime, &b.lastWriteTime);
            break;
        }
        return g_sortAsc ? (cmp < 0) : (cmp > 0);
    });
}

void RunSearchNow() {
    uint64_t gen = g_searchGen.fetch_add(1) + 1;
    g_engine.Search(g_queryText, g_filterMode, g_useRegex, gen, g_searchGen, g_hits, g_lastSearchMs, 1500);
    if (g_hasManualSort) {
        ApplyManualSort();
    }
    g_scrollY = 0.0f;
    g_selectedRow = g_hits.empty() ? -1 : 0;
    g_hoverRow = -1;
    if (g_previewOpen) UpdatePreviewForSelection();
    if (g_hwnd) InvalidateRect(g_hwnd, nullptr, FALSE);
}

void EnsureRowVisible(int row) {
    if (!g_hwnd || row < 0) return;
    RECT rc = {};
    GetClientRect(g_hwnd, &rc);
    float hDip = PxToDip(static_cast<float>(rc.bottom - rc.top));
    float viewH = std::max(kRowH, hDip - ListTopDip() - kStatusBarH);
    float rowTop = static_cast<float>(row) * kRowH;
    float rowBottom = rowTop + kRowH;
    if (rowTop < g_scrollY) g_scrollY = rowTop;
    else if (rowBottom > g_scrollY + viewH) g_scrollY = rowBottom - viewH;
}

// ==================== Direct2D 资源与系统小图标懒加载 ====================

void ReleaseWindowD2DResources() {
    g_extIconCache.clear();
    g_previewImage.Reset();
    g_brush.Reset();
    g_rt.Reset();
    if (g_editFont) {
        DeleteObject(g_editFont);
        g_editFont = nullptr;
    }
    if (g_editBgBrush) {
        DeleteObject(g_editBgBrush);
        g_editBgBrush = nullptr;
    }
}

void CloseSearchWindow() {
    HWND h = g_hwnd;
    g_hwnd = nullptr;
    g_editHwnd = nullptr;
    g_origEditProc = nullptr;
    g_hits.clear();
    g_hits.shrink_to_fit();
    g_previewOpen = false;
    g_previewText.clear();
    g_previewPath.clear();
    ReleaseWindowD2DResources();
    if (h && IsWindow(h)) {
        DestroyWindow(h);
    }
    SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
    if (g_host.SetPopupActive) {
        g_host.SetPopupActive(FALSE);
    }
}

bool EnsureD2D(HWND hwnd) {
    if (g_rt) return true;
    if (!g_d2dFactory) {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, g_d2dFactory.GetAddressOf()))) return false;
    }
    if (!g_dwriteFactory) {
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(g_dwriteFactory.GetAddressOf())))) return false;
        auto makeFmt = [&](float sz, DWRITE_FONT_WEIGHT w, DWRITE_TEXT_ALIGNMENT align,
                           DWRITE_WORD_WRAPPING wrap, ComPtr<IDWriteTextFormat>& out) {
            g_dwriteFactory->CreateTextFormat(L"Microsoft YaHei UI", nullptr, w,
                                              DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                              sz, L"zh-CN", &out);
            if (out) {
                out->SetTextAlignment(align);
                out->SetParagraphAlignment(wrap == DWRITE_WORD_WRAPPING_NO_WRAP
                    ? DWRITE_PARAGRAPH_ALIGNMENT_CENTER : DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                out->SetWordWrapping(wrap);
                if (wrap == DWRITE_WORD_WRAPPING_NO_WRAP) {
                    ComPtr<IDWriteInlineObject> ell;
                    if (SUCCEEDED(g_dwriteFactory->CreateEllipsisTrimmingSign(out.Get(), &ell))) {
                        DWRITE_TRIMMING tr = { DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
                        out->SetTrimming(&tr, ell.Get());
                    }
                }
            }
        };
        makeFmt(13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_WORD_WRAPPING_NO_WRAP, g_fmtTitle);
        makeFmt(12.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_WORD_WRAPPING_NO_WRAP, g_fmtBody);
        makeFmt(11.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_WORD_WRAPPING_NO_WRAP, g_fmtMeta);
        makeFmt(11.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_WORD_WRAPPING_NO_WRAP, g_fmtCenter);
        makeFmt(11.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_WORD_WRAPPING_WRAP, g_fmtCode);
    }

    RECT rc = {};
    GetClientRect(hwnd, &rc);
    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE);
    props.dpiX = static_cast<float>(g_dpi);
    props.dpiY = static_cast<float>(g_dpi);
    if (FAILED(g_d2dFactory->CreateHwndRenderTarget(
            props,
            D2D1::HwndRenderTargetProperties(hwnd, D2D1::SizeU(std::max<UINT32>(1, rc.right - rc.left),
                                                               std::max<UINT32>(1, rc.bottom - rc.top))),
            &g_rt))) {
        return false;
    }
    g_rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    g_rt->CreateSolidColorBrush(Hex(0x000000), &g_brush);
    return true;
}

ID2D1Bitmap* GetExtSmallIcon(const fqs::SearchHit& hit) {
    if (!g_rt || !EnsureWic()) return nullptr;
    std::wstring key = hit.isDir ? L"<dir>" : (L"." + GetLowerExt(hit.name));
    auto it = g_extIconCache.find(key);
    if (it != g_extIconCache.end()) return it->second.Get();
    if (g_extIconCache.size() > 160) g_extIconCache.clear();

    SHFILEINFOW sfi = {};
    DWORD attrs = hit.isDir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    std::wstring probe = hit.isDir ? L"folder" : (L"file" + key);
    if (SHGetFileInfoW(probe.c_str(), attrs, &sfi, sizeof(sfi),
                       SHGFI_ICON | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES) && sfi.hIcon) {
        ComPtr<IWICBitmap> wicBmp;
        ComPtr<IWICFormatConverter> conv;
        ComPtr<ID2D1Bitmap> d2dBmp;
        if (SUCCEEDED(g_wicFactory->CreateBitmapFromHICON(sfi.hIcon, &wicBmp)) &&
            SUCCEEDED(g_wicFactory->CreateFormatConverter(&conv)) &&
            SUCCEEDED(conv->Initialize(wicBmp.Get(), GUID_WICPixelFormat32bppPBGRA,
                                       WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeMedianCut))) {
            g_rt->CreateBitmapFromWicBitmap(conv.Get(), nullptr, &d2dBmp);
        }
        DestroyIcon(sfi.hIcon);
        if (d2dBmp) {
            ID2D1Bitmap* raw = d2dBmp.Get();
            g_extIconCache[key] = std::move(d2dBmp);
            return raw;
        }
    }
    g_extIconCache[key] = nullptr;
    return nullptr;
}

void LayoutSearchEdit(HWND hwnd) {
    if (!g_editHwnd || !hwnd) return;
    RECT rc = {};
    GetClientRect(hwnd, &rc);
    float wDip = PxToDip(static_cast<float>(rc.right - rc.left));
    MoveWindow(g_editHwnd,
               static_cast<int>(std::round(DipToPx(18.0f))),
               static_cast<int>(std::round(DipToPx(kTitleH + 10.0f))),
               std::max(120, static_cast<int>(std::round(DipToPx(wDip - 74.0f)))),
               static_cast<int>(std::round(DipToPx(24.0f))),
               TRUE);
}

void PaintWindow(HWND hwnd) {
    PAINTSTRUCT ps = {};
    BeginPaint(hwnd, &ps);
    if (!EnsureD2D(hwnd)) {
        EndPaint(hwnd, &ps);
        return;
    }

    RECT rc = {};
    GetClientRect(hwnd, &rc);
    float w = PxToDip(static_cast<float>(rc.right - rc.left));
    float h = PxToDip(static_cast<float>(rc.bottom - rc.top));
    float listRight = (g_previewOpen && w > 540.0f) ? (w - kPreviewW) : w;
    float listTop = ListTopDip();
    float listBottom = h - kStatusBarH;

    FqsPalette pal = GetFqsPalette();
    g_rt->BeginDraw();
    g_rt->Clear(Hex(pal.bg));

    // 1. 顶部标题栏
    g_brush->SetColor(Hex(pal.headerBg));
    g_rt->FillRectangle(D2D1::RectF(0, 0, w, kTitleH), g_brush.Get());
    g_brush->SetColor(Hex(pal.border));
    g_rt->DrawLine(D2D1::Point2F(0, kTitleH - 0.5f), D2D1::Point2F(w, kTitleH - 0.5f), g_brush.Get(), 1.0f);

    g_brush->SetColor(Hex(pal.textPrimary));
    const wchar_t* titleTxt = L"文件快搜";
    g_rt->DrawTextW(titleTxt, static_cast<UINT32>(wcslen(titleTxt)), g_fmtTitle.Get(),
                    D2D1::RectF(14, 0, 160, kTitleH), g_brush.Get());

    // 标题栏按钮：预览切换、重建索引、关闭 ×
    g_rcCloseBtn = D2D1::RectF(w - 34, 6, w - 8, kTitleH - 6);
    g_rcRebuildBtn = D2D1::RectF(w - 114, 6, w - 42, kTitleH - 6);
    g_rcPreviewToggle = D2D1::RectF(w - 188, 6, w - 122, kTitleH - 6);

    if (g_previewOpen || g_hoverPreviewBtn) {
        g_brush->SetColor(Hex(g_previewOpen ? pal.tabActiveBg : pal.btnHoverBg));
        g_rt->FillRoundedRectangle(D2D1::RoundedRect(g_rcPreviewToggle, 5, 5), g_brush.Get());
    }
    g_brush->SetColor(Hex(g_previewOpen ? pal.accent : pal.textMuted));
    const wchar_t* prevLbl = g_previewOpen ? L"预览:开" : L"预览";
    g_rt->DrawTextW(prevLbl, static_cast<UINT32>(wcslen(prevLbl)), g_fmtCenter.Get(), g_rcPreviewToggle, g_brush.Get());

    if (g_hoverRebuild) {
        g_brush->SetColor(Hex(pal.btnHoverBg));
        g_rt->FillRoundedRectangle(D2D1::RoundedRect(g_rcRebuildBtn, 5, 5), g_brush.Get());
    }
    g_brush->SetColor(Hex(pal.accent));
    const wchar_t* rebLbl = L"重建索引";
    g_rt->DrawTextW(rebLbl, static_cast<UINT32>(wcslen(rebLbl)), g_fmtCenter.Get(), g_rcRebuildBtn, g_brush.Get());

    if (g_hoverClose) {
        g_brush->SetColor(Hex(pal.closeHoverBg));
        g_rt->FillRoundedRectangle(D2D1::RoundedRect(g_rcCloseBtn, 5, 5), g_brush.Get());
    }
    float cx = (g_rcCloseBtn.left + g_rcCloseBtn.right) * 0.5f;
    float cy = (g_rcCloseBtn.top + g_rcCloseBtn.bottom) * 0.5f;
    g_brush->SetColor(Hex(g_hoverClose ? pal.closeHoverFg : pal.textMuted));
    g_rt->DrawLine(D2D1::Point2F(cx - 4.5f, cy - 4.5f), D2D1::Point2F(cx + 4.5f, cy + 4.5f), g_brush.Get(), 1.4f);
    g_rt->DrawLine(D2D1::Point2F(cx + 4.5f, cy - 4.5f), D2D1::Point2F(cx - 4.5f, cy + 4.5f), g_brush.Get(), 1.4f);

    // 2. 搜索框圆角外壳 + 右侧 .* 正则开关
    D2D1_RECT_F searchCapsule = D2D1::RectF(12, kTitleH + 6, w - 50, kTitleH + kSearchBarH - 6);
    g_brush->SetColor(Hex(pal.editBg));
    g_rt->FillRoundedRectangle(D2D1::RoundedRect(searchCapsule, 8, 8), g_brush.Get());
    g_brush->SetColor(Hex(pal.border));
    g_rt->DrawRoundedRectangle(D2D1::RoundedRect(searchCapsule, 8, 8), g_brush.Get(), 1.0f);

    g_rcRegexBtn = D2D1::RectF(w - 44, kTitleH + 6, w - 12, kTitleH + kSearchBarH - 6);
    g_brush->SetColor(Hex(g_useRegex ? pal.accent : (g_hoverRegex ? pal.btnHoverBg : pal.tabHoverBg)));
    g_rt->FillRoundedRectangle(D2D1::RoundedRect(g_rcRegexBtn, 7, 7), g_brush.Get());
    g_brush->SetColor(Hex(g_useRegex ? 0xFFFFFF : pal.textMuted));
    g_rt->DrawTextW(L".*", 2, g_fmtCenter.Get(), g_rcRegexBtn, g_brush.Get());

    // 3. 分类标签栏
    const wchar_t* tabs[8] = { L"全部", L"文件", L"文件夹", L"文档", L"图片", L"视频", L"压缩包", L"程序" };
    float tabY = kTitleH + kSearchBarH;
    float tabX = 12.0f;
    for (int i = 0; i < 8; ++i) {
        float tw = (i == 2 || i == 6) ? 58.0f : 48.0f;
        g_tabRects[i] = D2D1::RectF(tabX, tabY + 3, tabX + tw, tabY + kTabBarH - 4);
        tabX += tw + 5.0f;
        bool active = (static_cast<int>(g_filterMode) == i);
        bool hovered = (g_hoverTab == i);
        if (active || hovered) {
            g_brush->SetColor(Hex(active ? pal.tabActiveBg : pal.tabHoverBg));
            g_rt->FillRoundedRectangle(D2D1::RoundedRect(g_tabRects[i], 6, 6), g_brush.Get());
        }
        g_brush->SetColor(Hex(active ? pal.accent : pal.textMuted));
        g_rt->DrawTextW(tabs[i], static_cast<UINT32>(wcslen(tabs[i])), g_fmtCenter.Get(), g_tabRects[i], g_brush.Get());
    }

    // 4. 列头（名称 / 路径 / 大小 / 修改时间）
    float hdrY = kTitleH + kSearchBarH + kTabBarH;
    g_brush->SetColor(Hex(pal.headerBg));
    g_rt->FillRectangle(D2D1::RectF(0, hdrY, listRight, hdrY + kColHeaderH), g_brush.Get());
    g_brush->SetColor(Hex(pal.border));
    g_rt->DrawLine(D2D1::Point2F(0, hdrY + 0.5f), D2D1::Point2F(w, hdrY + 0.5f), g_brush.Get(), 1.0f);
    g_rt->DrawLine(D2D1::Point2F(0, listTop - 0.5f), D2D1::Point2F(listRight, listTop - 0.5f), g_brush.Get(), 1.0f);

    float sizeW = 76.0f;
    float timeW = 114.0f;
    float nameW = std::max(140.0f, (listRight - sizeW - timeW) * 0.42f);
    float pathW = std::max(80.0f, listRight - nameW - sizeW - timeW);

    g_colRects[0] = D2D1::RectF(0, hdrY, nameW, listTop);
    g_colRects[1] = D2D1::RectF(nameW, hdrY, nameW + pathW, listTop);
    g_colRects[2] = D2D1::RectF(nameW + pathW, hdrY, nameW + pathW + sizeW, listTop);
    g_colRects[3] = D2D1::RectF(nameW + pathW + sizeW, hdrY, listRight, listTop);

    const wchar_t* colNames[4] = { L"名称", L"路径", L"大小", L"修改时间" };
    for (int c = 0; c < 4; ++c) {
        std::wstring lbl = colNames[c];
        if (g_hasManualSort && static_cast<int>(g_sortCol) == c) {
            lbl += g_sortAsc ? L" ▲" : L" ▼";
        }
        g_brush->SetColor(Hex(pal.textMuted));
        D2D1_RECT_F r = g_colRects[c];
        r.left += (c == 0 ? 14.0f : 6.0f);
        r.right -= 6.0f;
        g_rt->DrawTextW(lbl.c_str(), static_cast<UINT32>(lbl.size()), g_fmtMeta.Get(), r, g_brush.Get());
    }

    // 5. 虚拟滚动结果列表
    g_rt->PushAxisAlignedClip(D2D1::RectF(0, listTop, listRight, listBottom), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    if (g_hits.empty()) {
        fqs::IndexStatus st = g_engine.GetStatus();
        std::wstring tip = st.totalEntries == 0
            ? L"正在后台建立文件索引，请稍候几秒..."
            : L"没有找到匹配的文件（支持多关键字、拼音首字母、* ? 通配符、目录 # 文件名）";
        g_brush->SetColor(Hex(pal.textMuted));
        g_rt->DrawTextW(tip.c_str(), static_cast<UINT32>(tip.size()), g_fmtBody.Get(),
                        D2D1::RectF(18, listTop + 20, listRight - 18, listTop + 50), g_brush.Get());
    } else {
        int firstRow = std::max(0, static_cast<int>(g_scrollY / kRowH));
        int visCount = static_cast<int>((listBottom - listTop) / kRowH) + 2;
        int endRow = std::min(static_cast<int>(g_hits.size()), firstRow + visCount);

        for (int i = firstRow; i < endRow; ++i) {
            auto& hit = g_hits[i];
            fqs::FileIndexEngine::EnsureHitMetadata(hit);

            float y = listTop + static_cast<float>(i) * kRowH - g_scrollY;
            bool sel = (i == g_selectedRow);
            bool hov = (i == g_hoverRow);
            if (sel || hov) {
                g_brush->SetColor(Hex(sel ? pal.rowSelBg : pal.rowHoverBg));
                g_rt->FillRectangle(D2D1::RectF(0, y, listRight, y + kRowH), g_brush.Get());
            }

            // 小图标
            ID2D1Bitmap* icon = GetExtSmallIcon(hit);
            float iconX = 12.0f;
            float iconY = y + (kRowH - 16.0f) * 0.5f;
            if (icon) {
                g_rt->DrawBitmap(icon, D2D1::RectF(iconX, iconY, iconX + 16.0f, iconY + 16.0f),
                                 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            }

            // 名称
            g_brush->SetColor(Hex(pal.textPrimary));
            g_rt->DrawTextW(hit.name.c_str(), static_cast<UINT32>(hit.name.size()), g_fmtBody.Get(),
                            D2D1::RectF(34.0f, y, g_colRects[0].right - 6.0f, y + kRowH), g_brush.Get());

            // 路径
            g_brush->SetColor(Hex(pal.textMuted));
            g_rt->DrawTextW(hit.dirPath.c_str(), static_cast<UINT32>(hit.dirPath.size()), g_fmtMeta.Get(),
                            D2D1::RectF(g_colRects[1].left + 6.0f, y, g_colRects[1].right - 6.0f, y + kRowH), g_brush.Get());

            // 大小
            g_rt->DrawTextW(hit.sizeText.c_str(), static_cast<UINT32>(hit.sizeText.size()), g_fmtMeta.Get(),
                            D2D1::RectF(g_colRects[2].left + 6.0f, y, g_colRects[2].right - 6.0f, y + kRowH), g_brush.Get());

            // 修改时间
            g_rt->DrawTextW(hit.timeText.c_str(), static_cast<UINT32>(hit.timeText.size()), g_fmtMeta.Get(),
                            D2D1::RectF(g_colRects[3].left + 6.0f, y, g_colRects[3].right - 10.0f, y + kRowH), g_brush.Get());

            g_brush->SetColor(Hex(pal.rowLine));
            g_rt->DrawLine(D2D1::Point2F(12, y + kRowH - 0.5f), D2D1::Point2F(listRight - 10, y + kRowH - 0.5f),
                           g_brush.Get(), 0.8f);
        }

        // 轻量右侧滚动条指示
        float contentH = static_cast<float>(g_hits.size()) * kRowH;
        float viewH = listBottom - listTop;
        if (contentH > viewH && viewH > 20.0f) {
            float thumbH = std::max(24.0f, viewH * (viewH / contentH));
            float maxScroll = contentH - viewH;
            float thumbY = listTop + (viewH - thumbH) * (g_scrollY / std::max(1.0f, maxScroll));
            g_brush->SetColor(Hex(pal.border));
            g_rt->FillRoundedRectangle(D2D1::RoundedRect(
                D2D1::RectF(listRight - 7, thumbY, listRight - 2, thumbY + thumbH), 2.5f, 2.5f), g_brush.Get());
        }
    }
    g_rt->PopAxisAlignedClip();

    // 6. 右侧快速预览面板（QuickLook）
    if (g_previewOpen && w > 540.0f) {
        g_brush->SetColor(Hex(pal.previewBg));
        g_rt->FillRectangle(D2D1::RectF(listRight, hdrY, w, listBottom), g_brush.Get());
        g_brush->SetColor(Hex(pal.border));
        g_rt->DrawLine(D2D1::Point2F(listRight + 0.5f, hdrY), D2D1::Point2F(listRight + 0.5f, listBottom),
                       g_brush.Get(), 1.0f);

        g_rt->PushAxisAlignedClip(D2D1::RectF(listRight + 10, hdrY + 8, w - 10, listBottom - 8),
                                  D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        float py = hdrY + 10.0f;
        if (g_previewImage) {
            D2D1_SIZE_F sz = g_previewImage->GetSize();
            float maxW = kPreviewW - 24.0f;
            float maxH = 220.0f;
            float scale = std::min(maxW / std::max(1.0f, sz.width), maxH / std::max(1.0f, sz.height));
            scale = std::min(scale, 1.0f);
            float dw = sz.width * scale;
            float dh = sz.height * scale;
            float dx = listRight + (kPreviewW - dw) * 0.5f;
            g_rt->DrawBitmap(g_previewImage.Get(), D2D1::RectF(dx, py, dx + dw, py + dh),
                             1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            py += dh + 12.0f;
        }
        if (!g_previewText.empty()) {
            g_brush->SetColor(Hex(pal.textPrimary));
            g_rt->DrawTextW(g_previewText.c_str(), static_cast<UINT32>(g_previewText.size()), g_fmtCode.Get(),
                            D2D1::RectF(listRight + 12, py, w - 12, listBottom - 10), g_brush.Get());
        }
        g_rt->PopAxisAlignedClip();
    }

    // 7. 底部状态栏
    g_brush->SetColor(Hex(pal.headerBg));
    g_rt->FillRectangle(D2D1::RectF(0, listBottom, w, h), g_brush.Get());
    g_brush->SetColor(Hex(pal.border));
    g_rt->DrawLine(D2D1::Point2F(0, listBottom + 0.5f), D2D1::Point2F(w, listBottom + 0.5f), g_brush.Get(), 1.0f);

    fqs::IndexStatus st = g_engine.GetStatus();
    wchar_t msBuf[32] = {};
    swprintf_s(msBuf, L"%.1f ms", g_lastSearchMs);
    std::wstring status = st.statusText + L"   |   匹配 " + std::to_wstring(g_hits.size()) +
                          L" 条 (" + msBuf + L")   |   Enter 打开 · Ctrl+Enter 定位 · F3 预览";
    g_brush->SetColor(Hex(pal.textMuted));
    g_rt->DrawTextW(status.c_str(), static_cast<UINT32>(status.size()), g_fmtMeta.Get(),
                    D2D1::RectF(12, listBottom, w - 12, h), g_brush.Get());

    // 外边框
    g_brush->SetColor(Hex(pal.border));
    g_rt->DrawRectangle(D2D1::RectF(0.5f, 0.5f, w - 0.5f, h - 0.5f), g_brush.Get(), 1.0f);

    if (g_rt->EndDraw() == D2DERR_RECREATE_TARGET) {
        ReleaseWindowD2DResources();
    }
    EndPaint(hwnd, &ps);
}

// 搜索框子类化：导航、打开、定位、复制、预览、Esc 关闭
LRESULT CALLBACK SearchEditProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_KEYDOWN) {
        bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        if (wParam == VK_ESCAPE) {
            CloseSearchWindow();
            return 0;
        }
        if (wParam == VK_DOWN) {
            if (!g_hits.empty()) {
                g_selectedRow = std::min(g_selectedRow + 1, static_cast<int>(g_hits.size()) - 1);
                EnsureRowVisible(g_selectedRow);
                if (g_previewOpen) UpdatePreviewForSelection();
                InvalidateRect(g_hwnd, nullptr, FALSE);
            }
            return 0;
        }
        if (wParam == VK_UP) {
            if (!g_hits.empty()) {
                g_selectedRow = std::max(0, g_selectedRow - 1);
                EnsureRowVisible(g_selectedRow);
                if (g_previewOpen) UpdatePreviewForSelection();
                InvalidateRect(g_hwnd, nullptr, FALSE);
            }
            return 0;
        }
        if (wParam == VK_NEXT || wParam == VK_PRIOR) {
            if (!g_hits.empty()) {
                int step = (wParam == VK_NEXT) ? 10 : -10;
                g_selectedRow = std::max(0, std::min(static_cast<int>(g_hits.size()) - 1, g_selectedRow + step));
                EnsureRowVisible(g_selectedRow);
                if (g_previewOpen) UpdatePreviewForSelection();
                InvalidateRect(g_hwnd, nullptr, FALSE);
            }
            return 0;
        }
        if (wParam == VK_RETURN) {
            OpenSelectedItem(ctrl, false);
            return 0;
        }
        if (wParam == VK_F3) {
            g_previewOpen = !g_previewOpen;
            UpdatePreviewForSelection();
            InvalidateRect(g_hwnd, nullptr, FALSE);
            return 0;
        }
        if (ctrl && shift && wParam == 'C') {
            if (g_selectedRow >= 0 && g_selectedRow < static_cast<int>(g_hits.size())) {
                CopyTextToClipboard(g_hits[g_selectedRow].fullPath);
            }
            return 0;
        }
    }
    return CallWindowProcW(g_origEditProc, hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK MainWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_NCCALCSIZE:
        if (wParam == TRUE) return 0;
        break;
    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        mmi->ptMinTrackSize.x = static_cast<LONG>(std::round(DipToPx(kMinW)));
        mmi->ptMinTrackSize.y = static_cast<LONG>(std::round(DipToPx(kMinH)));
        return 0;
    }
    case WM_NCHITTEST: {
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        RECT wr = {};
        GetWindowRect(hwnd, &wr);
        int b = static_cast<int>(std::round(DipToPx(6.0f)));
        bool left = pt.x < wr.left + b;
        bool right = pt.x >= wr.right - b;
        bool top = pt.y < wr.top + b;
        bool bottom = pt.y >= wr.bottom - b;
        if (top && left) return HTTOPLEFT;
        if (top && right) return HTTOPRIGHT;
        if (bottom && left) return HTBOTTOMLEFT;
        if (bottom && right) return HTBOTTOMRIGHT;
        if (left) return HTLEFT;
        if (right) return HTRIGHT;
        if (top) return HTTOP;
        if (bottom) return HTBOTTOM;

        ScreenToClient(hwnd, &pt);
        float xDip = PxToDip(static_cast<float>(pt.x));
        float yDip = PxToDip(static_cast<float>(pt.y));
        if (yDip >= 0.0f && yDip <= kTitleH &&
            !PtInRectF(xDip, yDip, g_rcCloseBtn) &&
            !PtInRectF(xDip, yDip, g_rcRebuildBtn) &&
            !PtInRectF(xDip, yDip, g_rcPreviewToggle)) {
            return HTCAPTION;
        }
        return HTCLIENT;
    }
    case WM_SIZE:
        LayoutSearchEdit(hwnd);
        if (g_rt) {
            RECT rc = {};
            GetClientRect(hwnd, &rc);
            g_rt->Resize(D2D1::SizeU(std::max<UINT32>(1, rc.right - rc.left),
                                     std::max<UINT32>(1, rc.bottom - rc.top)));
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        PaintWindow(hwnd);
        return 0;
    case WM_TIMER:
        if (wParam == kTimerSearchDebounce) {
            KillTimer(hwnd, kTimerSearchDebounce);
            RunSearchNow();
            return 0;
        }
        break;
    case kMsgIndexUpdated:
        RunSearchNow();
        return 0;
    case SONIC_PLUGIN_MSG_APPEARANCE_CHANGED:
        g_isDark = (wParam != 0);
        g_alpha = static_cast<uint8_t>(lParam < 60 ? 60 : (lParam > 255 ? 255 : lParam));
        ApplyWindowAppearance(hwnd);
        return 0;
    case WM_CTLCOLOREDIT: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        FqsPalette pal = GetFqsPalette();
        COLORREF bgCol = RGB((pal.editBg >> 16) & 0xFF, (pal.editBg >> 8) & 0xFF, pal.editBg & 0xFF);
        COLORREF fgCol = RGB((pal.textPrimary >> 16) & 0xFF, (pal.textPrimary >> 8) & 0xFF, pal.textPrimary & 0xFF);
        SetBkColor(hdc, bgCol);
        SetTextColor(hdc, fgCol);
        if (!g_editBgBrush) g_editBgBrush = CreateSolidBrush(bgCol);
        return reinterpret_cast<LRESULT>(g_editBgBrush);
    }
    case WM_COMMAND:
        if (LOWORD(wParam) == kSearchEditId && HIWORD(wParam) == EN_CHANGE && g_editHwnd) {
            int len = GetWindowTextLengthW(g_editHwnd);
            std::wstring txt(len, L'\0');
            if (len > 0) GetWindowTextW(g_editHwnd, &txt[0], len + 1);
            g_queryText = std::move(txt);
            SetTimer(hwnd, kTimerSearchDebounce, 35, nullptr);
            return 0;
        }
        break;
    case WM_MOUSEMOVE: {
        float xDip = PxToDip(static_cast<float>(GET_X_LPARAM(lParam)));
        float yDip = PxToDip(static_cast<float>(GET_Y_LPARAM(lParam)));
        RECT rc = {};
        GetClientRect(hwnd, &rc);
        float wDip = PxToDip(static_cast<float>(rc.right - rc.left));
        float hDip = PxToDip(static_cast<float>(rc.bottom - rc.top));
        float listRight = (g_previewOpen && wDip > 540.0f) ? (wDip - kPreviewW) : wDip;

        bool nc = PtInRectF(xDip, yDip, g_rcCloseBtn);
        bool nr = PtInRectF(xDip, yDip, g_rcRebuildBtn);
        bool np = PtInRectF(xDip, yDip, g_rcPreviewToggle);
        bool nx = PtInRectF(xDip, yDip, g_rcRegexBtn);
        int nt = -1;
        for (int i = 0; i < 8; ++i) {
            if (PtInRectF(xDip, yDip, g_tabRects[i])) { nt = i; break; }
        }
        int nh = -1;
        if (xDip < listRight && yDip >= ListTopDip() && yDip < hDip - kStatusBarH) {
            int row = static_cast<int>((yDip - ListTopDip() + g_scrollY) / kRowH);
            if (row >= 0 && row < static_cast<int>(g_hits.size())) nh = row;
        }
        if (nc != g_hoverClose || nr != g_hoverRebuild || np != g_hoverPreviewBtn ||
            nx != g_hoverRegex || nt != g_hoverTab || nh != g_hoverRow) {
            g_hoverClose = nc;
            g_hoverRebuild = nr;
            g_hoverPreviewBtn = np;
            g_hoverRegex = nx;
            g_hoverTab = nt;
            g_hoverRow = nh;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        float xDip = PxToDip(static_cast<float>(GET_X_LPARAM(lParam)));
        float yDip = PxToDip(static_cast<float>(GET_Y_LPARAM(lParam)));
        RECT rc = {};
        GetClientRect(hwnd, &rc);
        float wDip = PxToDip(static_cast<float>(rc.right - rc.left));
        float hDip = PxToDip(static_cast<float>(rc.bottom - rc.top));
        float listRight = (g_previewOpen && wDip > 540.0f) ? (wDip - kPreviewW) : wDip;

        if (PtInRectF(xDip, yDip, g_rcCloseBtn)) {
            CloseSearchWindow();
            return 0;
        }
        if (PtInRectF(xDip, yDip, g_rcRebuildBtn)) {
            g_engine.RebuildAsync();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (PtInRectF(xDip, yDip, g_rcPreviewToggle)) {
            g_previewOpen = !g_previewOpen;
            UpdatePreviewForSelection();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (PtInRectF(xDip, yDip, g_rcRegexBtn)) {
            g_useRegex = !g_useRegex;
            RunSearchNow();
            return 0;
        }
        for (int i = 0; i < 8; ++i) {
            if (PtInRectF(xDip, yDip, g_tabRects[i])) {
                g_filterMode = static_cast<fqs::FilterMode>(i);
                RunSearchNow();
                return 0;
            }
        }
        for (int c = 0; c < 4; ++c) {
            if (PtInRectF(xDip, yDip, g_colRects[c])) {
                auto col = static_cast<fqs::SortColumn>(c);
                if (g_hasManualSort && g_sortCol == col) g_sortAsc = !g_sortAsc;
                else { g_sortCol = col; g_sortAsc = true; g_hasManualSort = true; }
                ApplyManualSort();
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
        }
        if (xDip < listRight && yDip >= ListTopDip() && yDip < hDip - kStatusBarH) {
            int row = static_cast<int>((yDip - ListTopDip() + g_scrollY) / kRowH);
            if (row >= 0 && row < static_cast<int>(g_hits.size())) {
                g_selectedRow = row;
                SetFocus(hwnd); // 允许在列表焦点下直接按 Space 预览 / Ctrl+C 复制文件
                if (g_previewOpen) UpdatePreviewForSelection();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }
        return 0;
    }
    case WM_LBUTTONDBLCLK: {
        float xDip = PxToDip(static_cast<float>(GET_X_LPARAM(lParam)));
        float yDip = PxToDip(static_cast<float>(GET_Y_LPARAM(lParam)));
        RECT rc = {};
        GetClientRect(hwnd, &rc);
        float wDip = PxToDip(static_cast<float>(rc.right - rc.left));
        float hDip = PxToDip(static_cast<float>(rc.bottom - rc.top));
        float listRight = (g_previewOpen && wDip > 540.0f) ? (wDip - kPreviewW) : wDip;
        if (xDip < listRight && yDip >= ListTopDip() && yDip < hDip - kStatusBarH) {
            int row = static_cast<int>((yDip - ListTopDip() + g_scrollY) / kRowH);
            if (row >= 0 && row < static_cast<int>(g_hits.size())) {
                g_selectedRow = row;
                OpenSelectedItem(false, false);
            }
        }
        return 0;
    }
    case WM_RBUTTONUP: {
        float xDip = PxToDip(static_cast<float>(GET_X_LPARAM(lParam)));
        float yDip = PxToDip(static_cast<float>(GET_Y_LPARAM(lParam)));
        RECT rc = {};
        GetClientRect(hwnd, &rc);
        float wDip = PxToDip(static_cast<float>(rc.right - rc.left));
        float hDip = PxToDip(static_cast<float>(rc.bottom - rc.top));
        float listRight = (g_previewOpen && wDip > 540.0f) ? (wDip - kPreviewW) : wDip;
        if (xDip >= listRight || yDip < ListTopDip() || yDip >= hDip - kStatusBarH) return 0;

        int row = static_cast<int>((yDip - ListTopDip() + g_scrollY) / kRowH);
        if (row < 0 || row >= static_cast<int>(g_hits.size())) return 0;
        g_selectedRow = row;
        InvalidateRect(hwnd, nullptr, FALSE);

        // 拷贝路径快照，避免菜单模态期间索引刷新导致引用失效
        std::wstring fullPath = g_hits[row].fullPath;
        bool isDir = g_hits[row].isDir;
        bool isProg = (!isDir && g_hits[row].category == fqs::FileCategory::Program);

        HMENU hMenu = CreatePopupMenu();
        AppendMenuW(hMenu, MF_STRING, 1, L"打开 (Enter)");
        if (isProg) AppendMenuW(hMenu, MF_STRING, 2, L"以管理员身份运行");
        AppendMenuW(hMenu, MF_STRING, 3, L"打开所在文件夹 (Ctrl+Enter)");
        AppendMenuW(hMenu, MF_STRING, 4, g_previewOpen ? L"关闭快速预览 (Space)" : L"快速预览 (Space)");
        AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(hMenu, MF_STRING, 5, L"复制文件 (Ctrl+C)");
        AppendMenuW(hMenu, MF_STRING, 6, L"复制完整路径 (Ctrl+Shift+C)");
        AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(hMenu, MF_STRING, 7, L"删除到回收站");
        AppendMenuW(hMenu, MF_STRING, 8, L"属性");

        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ClientToScreen(hwnd, &pt);
        UINT cmd = TrackPopupMenu(hMenu, TPM_RETURNCMD, pt.x, pt.y, 0, hwnd, nullptr);
        DestroyMenu(hMenu);

        if (cmd == 1) OpenSelectedItem(false, false);
        else if (cmd == 2) OpenSelectedItem(false, true);
        else if (cmd == 3) OpenSelectedItem(true, false);
        else if (cmd == 4) { g_previewOpen = !g_previewOpen; UpdatePreviewForSelection(); InvalidateRect(hwnd, nullptr, FALSE); }
        else if (cmd == 5) CopyFileToClipboard(fullPath);
        else if (cmd == 6) CopyTextToClipboard(fullPath);
        else if (cmd == 7) {
            if (DeleteToRecycleBin(fullPath)) {
                g_engine.RebuildAsync();
            }
        } else if (cmd == 8) {
            ShowFileProperties(fullPath);
        }
        return 0;
    }
    case WM_KEYDOWN: {
        bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        if (wParam == VK_ESCAPE) { CloseSearchWindow(); return 0; }
        if (wParam == VK_SPACE || wParam == VK_F3) {
            g_previewOpen = !g_previewOpen;
            UpdatePreviewForSelection();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == VK_RETURN) { OpenSelectedItem(ctrl, false); return 0; }
        if (wParam == VK_DOWN && !g_hits.empty()) {
            g_selectedRow = std::min(g_selectedRow + 1, static_cast<int>(g_hits.size()) - 1);
            EnsureRowVisible(g_selectedRow);
            if (g_previewOpen) UpdatePreviewForSelection();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == VK_UP && !g_hits.empty()) {
            g_selectedRow = std::max(0, g_selectedRow - 1);
            EnsureRowVisible(g_selectedRow);
            if (g_previewOpen) UpdatePreviewForSelection();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (ctrl && wParam == 'C' && g_selectedRow >= 0 && g_selectedRow < static_cast<int>(g_hits.size())) {
            if (shift) CopyTextToClipboard(g_hits[g_selectedRow].fullPath);
            else CopyFileToClipboard(g_hits[g_selectedRow].fullPath);
            return 0;
        }
        if (ctrl && wParam == 'F' && g_editHwnd) {
            SetFocus(g_editHwnd);
            SendMessageW(g_editHwnd, EM_SETSEL, 0, -1);
            return 0;
        }
        break;
    }
    case WM_MOUSEWHEEL: {
        int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        g_scrollY += (static_cast<float>(-delta) / 120.0f) * (kRowH * 3.0f);
        RECT rc = {};
        GetClientRect(hwnd, &rc);
        float hDip = PxToDip(static_cast<float>(rc.bottom - rc.top));
        float viewH = std::max(1.0f, hDip - ListTopDip() - kStatusBarH);
        float maxScroll = std::max(0.0f, static_cast<float>(g_hits.size()) * kRowH - viewH);
        if (g_scrollY < 0.0f) g_scrollY = 0.0f;
        if (g_scrollY > maxScroll) g_scrollY = maxScroll;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_DPICHANGED: {
        g_dpi = std::max<UINT>(96, HIWORD(wParam));
        const auto* suggested = reinterpret_cast<const RECT*>(lParam);
        if (suggested) {
            SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                         suggested->right - suggested->left, suggested->bottom - suggested->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
        if (g_rt) {
            RECT rc = {};
            GetClientRect(hwnd, &rc);
            g_rt->SetDpi(static_cast<float>(g_dpi), static_cast<float>(g_dpi));
            g_rt->Resize(D2D1::SizeU(std::max<UINT32>(1, rc.right - rc.left),
                                     std::max<UINT32>(1, rc.bottom - rc.top)));
        }
        if (g_editHwnd) {
            if (g_editFont) DeleteObject(g_editFont);
            g_editFont = CreateFontW(-MulDiv(10, static_cast<int>(g_dpi), 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                     DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                     CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
            SendMessageW(g_editHwnd, WM_SETFONT, reinterpret_cast<WPARAM>(g_editFont), TRUE);
            LayoutSearchEdit(hwnd);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_CLOSE:
        CloseSearchWindow();
        return 0;
    case WM_DESTROY:
        if (hwnd == g_hwnd) {
            g_hwnd = nullptr;
            g_editHwnd = nullptr;
            g_origEditProc = nullptr;
            ReleaseWindowD2DResources();
            if (g_host.SetPopupActive) g_host.SetPopupActive(FALSE);
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void ShowOrToggleWindow(HWND hostHwnd) {
    if (g_hwnd && IsWindow(g_hwnd)) {
        CloseSearchWindow();
        return;
    }

    POINT pt = {};
    GetCursorPos(&pt);
    HMONITOR hMon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { sizeof(mi) };
    GetMonitorInfoW(hMon, &mi);

    g_dpi = 96;
    if (HMODULE hUser32 = GetModuleHandleW(L"user32.dll")) {
        using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
        auto fn = reinterpret_cast<GetDpiForWindowFn>(GetProcAddress(hUser32, "GetDpiForWindow"));
        if (fn && hostHwnd && IsWindow(hostHwnd)) g_dpi = std::max<UINT>(96, fn(hostHwnd));
    }

    int wPx = static_cast<int>(std::round(DipToPx(kDefaultW)));
    int hPx = static_cast<int>(std::round(DipToPx(kDefaultH)));
    int x = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - wPx) / 2;
    int y = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - hPx) / 3;

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = MainWndProc;
    wc.hInstance = g_hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kWndClass;
    RegisterClassExW(&wc);

    SyncAppearanceFromHost();
    // 独立无 owner 窗口（绝不把主进程 HWND 设为 owner，避免跨进程 AttachThreadInput 牵连主程序）
    g_hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED,
        kWndClass, L"文件快搜",
        WS_POPUP | WS_CLIPCHILDREN,
        x, y, wPx, hPx,
        nullptr, nullptr, g_hInst, nullptr);
    if (!g_hwnd) return;
    SetLayeredWindowAttributes(g_hwnd, 0, g_alpha, LWA_ALPHA);

    // 再次用窗口自身 DPI 校准（多屏不同缩放场景）
    if (HMODULE hUser32 = GetModuleHandleW(L"user32.dll")) {
        using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
        auto fn = reinterpret_cast<GetDpiForWindowFn>(GetProcAddress(hUser32, "GetDpiForWindow"));
        if (fn) {
            UINT realDpi = std::max<UINT>(96, fn(g_hwnd));
            if (realDpi != g_dpi) {
                g_dpi = realDpi;
                wPx = static_cast<int>(std::round(DipToPx(kDefaultW)));
                hPx = static_cast<int>(std::round(DipToPx(kDefaultH)));
                SetWindowPos(g_hwnd, nullptr, x, y, wPx, hPx, SWP_NOZORDER | SWP_NOACTIVATE);
            }
        }
    }

    MARGINS m = { 1, 1, 1, 1 };
    DwmExtendFrameIntoClientArea(g_hwnd, &m);
    DWORD corner = DWMWCP_ROUND;
    DwmSetWindowAttribute(g_hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));

    g_editHwnd = CreateWindowExW(
        0, L"EDIT", g_queryText.c_str(),
        WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
        0, 0, 100, 24,
        g_hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kSearchEditId)), g_hInst, nullptr);
    g_origEditProc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(g_editHwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(SearchEditProc)));
    g_editFont = CreateFontW(-MulDiv(10, static_cast<int>(g_dpi), 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    SendMessageW(g_editHwnd, WM_SETFONT, reinterpret_cast<WPARAM>(g_editFont), TRUE);
    SendMessageW(g_editHwnd, EM_SETCUEBANNER, TRUE,
                 reinterpret_cast<LPARAM>(L"输入关键词搜索（空格多词 / * ? 通配符 / 目录 # 文件名）..."));
    LayoutSearchEdit(g_hwnd);

    if (g_host.SetPopupActive) g_host.SetPopupActive(TRUE);
    ShowWindow(g_hwnd, SW_SHOW);
    SetForegroundWindow(g_hwnd);
    if (g_editHwnd) {
        SetFocus(g_editHwnd);
        SendMessageW(g_editHwnd, EM_SETSEL, 0, -1);
    }
    RunSearchNow();
}

// ==================== 插件 ABI 入口 ====================

BOOL WINAPI PluginOnLoad(const SonicHostAPI* host) {
    if (!host || host->apiVersion != SONIC_PLUGIN_API_VERSION) return FALSE;
    g_host = *host;
    EnsureWic();
    std::wstring snapPath = GetSnapshotFilePath();
    g_engine.Start(snapPath, []() {
        HWND h = g_hwnd;
        if (h && IsWindow(h)) {
            PostMessageW(h, kMsgIndexUpdated, 0, 0);
        }
    });
    return TRUE;
}

void WINAPI PluginOnUnload() {
    CloseSearchWindow();
    g_engine.Stop();
    g_fmtTitle.Reset();
    g_fmtBody.Reset();
    g_fmtMeta.Reset();
    g_fmtCenter.Reset();
    g_fmtCode.Reset();
    g_dwriteFactory.Reset();
    g_d2dFactory.Reset();
    g_wicFactory.Reset();
    UnregisterClassW(kWndClass, g_hInst);
}

void WINAPI PluginOnClick(HWND hostHwnd, RECT) {
    ShowOrToggleWindow(hostHwnd);
}

void WINAPI PluginOnToggle(HWND hostHwnd) {
    ShowOrToggleWindow(hostHwnd);
}

const SonicPluginAPI g_api = {
    SONIC_PLUGIN_API_VERSION,
    L"file_quick_search",
    L"文件快搜",
    L"极速全盘文件搜索（NTFS MFT / 目录缓存 / 多词通配符正则 / 路径过滤 / 快速预览）",
    L"1.0.0",
    &PluginOnLoad,
    &PluginOnUnload,
    &PluginOnClick,
    &PluginOnToggle
};

} // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_hInst = hModule;
        DisableThreadLibraryCalls(hModule);
    }
    return TRUE;
}

extern "C" __declspec(dllexport) const SonicPluginAPI* WINAPI SonicPlugin_GetAPI() {
    return &g_api;
}
