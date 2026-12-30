#include "LauncherPluginAPI.h"

#include <d2d1.h>
#include <dwrite.h>
#include <dwmapi.h>
#include <psapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wincodec.h>
#include <windowsx.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <string>
#include <unordered_map>
#include <vector>

#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMWCP_ROUND
#define DWMWCP_ROUND 2
#endif

namespace {

using Microsoft::WRL::ComPtr;

enum class ClipKind : uint32_t {
    Text = 0,
    Image = 1,
    Files = 2
};

enum class FilterTab : int {
    All = 0,
    Text = 1,
    Image = 2,
    Files = 3,
    Pinned = 4,
    Trash = 5
};

struct ClipRecord {
    uint64_t id = 0;
    ClipKind kind = ClipKind::Text;
    std::wstring text;                // 文本内容，或文件列表摘要，或图片描述
    std::vector<std::wstring> files;  // CF_HDROP 文件路径列表
    std::wstring imageFileName;       // 保存在 data/clipboard_imgs/<name>
    uint32_t imgW = 0;
    uint32_t imgH = 0;
    uint64_t imgHash = 0;             // 简易像素哈希用于图片去重
    std::wstring sourceApp;           // 来源进程名（如 Code / chrome）
    std::wstring timeStr;
    bool pinned = false;
    bool deleted = false;             // true 表示在回收站（后悔药）中
};

constexpr size_t kMaxActiveRecords = 150;
constexpr size_t kMaxTrashRecords = 60;
constexpr const wchar_t* kListenerClass = L"YGLauncherClipListenerWnd";
constexpr const wchar_t* kPopupClass = L"YGLauncherClipPopupWnd";
constexpr int kSearchId = 3001;

// 布局常量（DIP）
constexpr float kPopupW = 390.0f;
constexpr float kPopupH = 470.0f;
constexpr float kHeaderH = 36.0f;
constexpr float kSearchAreaH = 34.0f;
constexpr float kTabBarH = 32.0f;
constexpr float kListTop = kHeaderH + kSearchAreaH + kTabBarH;
constexpr float kRowH = 58.0f;
constexpr float kMergeBarH = 38.0f;

HINSTANCE g_hInst = nullptr;
SonicHostAPI g_host = {};
HWND g_listenerHwnd = nullptr;
HWND g_popupHwnd = nullptr;
HWND g_searchHwnd = nullptr;
WNDPROC g_origSearchProc = nullptr;
HFONT g_searchFont = nullptr;
HBRUSH g_searchBgBrush = nullptr;
HWND g_prevForegroundHwnd = nullptr;
bool g_isDark = false;
uint8_t g_alpha = 255;

struct ClipPalette {
    uint32_t bg, headerBg, border, textPrimary, textMuted, accent;
    uint32_t tabActiveBg, tabHoverBg, cardHoverBg, cardSelBg, mergeSelBg, rowLine;
    uint32_t editBg, closeHoverBg, closeHoverFg, badgeBg, mergeBarBg;
};

ClipPalette GetClipPalette() {
    if (g_isDark) {
        return {
            0x1E2025, 0x252830, 0x3A3F4B, 0xF3F4F6, 0x9CA3AF, 0x60A5FA,
            0x1E3A5F, 0x2D313B, 0x2A2E38, 0x252A34, 0x1E3A5F, 0x2A2E37,
            0x272B34, 0x4C1D24, 0xF87171, 0x313642, 0x222733
        };
    }
    return {
        0xFFFFFF, 0xF7F7F7, 0xEAEAEA, 0x1F1F1F, 0x888888, 0x2563EB,
        0xEBF3FF, 0xF3F4F6, 0xF1F5FA, 0xF6F8FB, 0xE0EEFF, 0xF2F2F2,
        0xFFFFFF, 0xFEE2E2, 0xDC2626, 0xEDEDED, 0xF5F8FF
    };
}

void SyncClipAppearanceFromHost() {
    if (g_host.GetAppearance) {
        BOOL dk = FALSE;
        uint8_t al = 255;
        g_host.GetAppearance(&dk, &al);
        g_isDark = (dk != FALSE);
        g_alpha = al;
    }
}

void ApplyClipAppearance(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (!(ex & WS_EX_LAYERED)) SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex | WS_EX_LAYERED);
    SetLayeredWindowAttributes(hwnd, 0, g_alpha, LWA_ALPHA);
    if (g_searchBgBrush) { DeleteObject(g_searchBgBrush); g_searchBgBrush = nullptr; }
    InvalidateRect(hwnd, nullptr, TRUE);
    if (g_searchHwnd && IsWindow(g_searchHwnd)) InvalidateRect(g_searchHwnd, nullptr, TRUE);
}

uint64_t g_nextRecordId = 1;
std::vector<ClipRecord> g_records;
std::vector<size_t> g_filteredIndices;
std::vector<uint64_t> g_multiSelectedIds; // 按点击顺序记录多选 ID（用于按序合并粘贴）
int g_lastClickedRow = -1;

FilterTab g_activeTab = FilterTab::All;
std::wstring g_filterText;
bool g_ignoreNextClipboard = false;
float g_scrollY = 0.0f;
int g_hoverRow = -1;
int g_selectedRow = 0;
int g_hoverTab = -1;
bool g_hoverClose = false;
UINT g_dpi = 96;

D2D1_RECT_F g_tabRects[6] = {};
D2D1_RECT_F g_rcClearBtn = {};
D2D1_RECT_F g_rcCloseBtn = {};
D2D1_RECT_F g_rcMergeBtn = {};
D2D1_RECT_F g_rcCancelMergeBtn = {};
D2D1_RECT_F g_rcScrollTrack = {};
D2D1_RECT_F g_rcScrollThumb = {};
bool g_draggingScroll = false;
bool g_hoverScroll = false;
float g_scrollDragStartY = 0.0f;
float g_scrollDragStartOffset = 0.0f;

ComPtr<IWICImagingFactory> g_wicFactory;
ComPtr<ID2D1Factory> g_d2dFactory;
ComPtr<IDWriteFactory> g_dwriteFactory;
ComPtr<ID2D1HwndRenderTarget> g_rt;
ComPtr<ID2D1SolidColorBrush> g_brush;
ComPtr<IDWriteTextFormat> g_fmtTitle;
ComPtr<IDWriteTextFormat> g_fmtBody;
ComPtr<IDWriteTextFormat> g_fmtMeta;
ComPtr<IDWriteTextFormat> g_fmtTab;
ComPtr<IDWriteTextFormat> g_fmtBadge;
std::unordered_map<uint64_t, ComPtr<ID2D1Bitmap>> g_thumbCache;

D2D1_COLOR_F Hex(uint32_t rgb, float a = 1.0f) {
    return D2D1::ColorF(
        static_cast<float>((rgb >> 16) & 0xFF) / 255.0f,
        static_cast<float>((rgb >> 8) & 0xFF) / 255.0f,
        static_cast<float>(rgb & 0xFF) / 255.0f, a);
}

float PxToDip(float px) { return px * (96.0f / static_cast<float>(g_dpi)); }
float DipToPx(float dip) { return dip * (static_cast<float>(g_dpi) / 96.0f); }
bool PtInD2DRect(float x, float y, const D2D1_RECT_F& r) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

std::wstring GetDataDir() {
    wchar_t dir[MAX_PATH * 4] = {};
    if (g_host.GetDataDir && g_host.GetDataDir(dir, _countof(dir)) > 0) {
        return std::wstring(dir);
    }
    return L"";
}

std::wstring GetHistoryFilePath() {
    std::wstring d = GetDataDir();
    return d.empty() ? L"" : (d + L"\\clipboard_history.dat");
}

std::wstring GetImagesDir() {
    std::wstring d = GetDataDir();
    if (d.empty()) return L"";
    std::wstring imgDir = d + L"\\clipboard_imgs";
    SHCreateDirectoryExW(nullptr, imgDir.c_str(), nullptr);
    return imgDir;
}

std::wstring GetImageFullPath(const std::wstring& fileName) {
    if (fileName.empty()) return L"";
    return GetImagesDir() + L"\\" + fileName;
}

bool EnsureWic() {
    if (g_wicFactory) return true;
    return SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&g_wicFactory)));
}

std::wstring CurrentTimeStr() {
    SYSTEMTIME st = {};
    GetLocalTime(&st);
    wchar_t buf[32] = {};
    swprintf_s(buf, L"%02d:%02d:%02d", st.wHour, st.wMinute, st.wSecond);
    return buf;
}

std::wstring ToLower(const std::wstring& s) {
    std::wstring out = s;
    std::transform(out.begin(), out.end(), out.begin(), [](wchar_t c) {
        return static_cast<wchar_t>(std::towlower(c));
    });
    return out;
}

std::wstring CollapsePreview(const std::wstring& text) {
    std::wstring out;
    out.reserve(std::min<size_t>(text.size(), 160));
    bool prevSpace = false;
    for (wchar_t c : text) {
        if (out.size() >= 140) break;
        if (c == L'\r' || c == L'\n' || c == L'\t') {
            if (!prevSpace) {
                out.push_back(L' ');
                prevSpace = true;
            }
        } else {
            out.push_back(c);
            prevSpace = false;
        }
    }
    return out;
}

std::wstring QuerySourceAppName() {
    HWND owner = GetClipboardOwner();
    if (!owner) owner = GetForegroundWindow();
    if (!owner) return L"";

    DWORD pid = 0;
    GetWindowThreadProcessId(owner, &pid);
    if (pid == 0) return L"";

    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return L"";

    wchar_t path[MAX_PATH * 2] = {};
    DWORD size = _countof(path);
    std::wstring name;
    if (QueryFullProcessImageNameW(hProc, 0, path, &size)) {
        std::wstring full(path, size);
        size_t slash = full.find_last_of(L"\\/");
        name = (slash == std::wstring::npos) ? full : full.substr(slash + 1);
        size_t dot = name.find_last_of(L'.');
        if (dot != std::wstring::npos) name = name.substr(0, dot);
    }
    CloseHandle(hProc);
    return name;
}

// ==================== 原子持久化 ====================

void SaveHistory() {
    std::wstring path = GetHistoryFilePath();
    if (path.empty()) return;
    std::wstring tmpPath = path + L".tmp";

    HANDLE hFile = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return;

    bool writeOk = true;
    auto writeRaw = [&](const void* data, DWORD bytes) {
        if (!writeOk || bytes == 0) return;
        DWORD w = 0;
        if (!WriteFile(hFile, data, bytes, &w, nullptr) || w != bytes) {
            writeOk = false;
        }
    };
    auto writeU32 = [&](uint32_t v) { writeRaw(&v, sizeof(v)); };
    auto writeU64 = [&](uint64_t v) { writeRaw(&v, sizeof(v)); };
    auto writeStr = [&](const std::wstring& s) {
        uint32_t len = static_cast<uint32_t>(s.size());
        writeU32(len);
        if (len > 0) {
            writeRaw(s.data(), len * sizeof(wchar_t));
        }
    };

    writeU32(0x504C4353); // magic "SCLP"
    writeU32(2);          // version 2 (Tools3000 升级版)
    writeU64(g_nextRecordId);
    writeU32(static_cast<uint32_t>(g_records.size()));

    for (const auto& r : g_records) {
        writeU64(r.id);
        writeU32(static_cast<uint32_t>(r.kind));
        writeU32((r.pinned ? 1u : 0u) | (r.deleted ? 2u : 0u));
        writeU32(r.imgW);
        writeU32(r.imgH);
        writeU64(r.imgHash);
        writeStr(r.timeStr);
        writeStr(r.sourceApp);
        writeStr(r.imageFileName);
        writeStr(r.text);
        writeU32(static_cast<uint32_t>(r.files.size()));
        for (const auto& f : r.files) {
            writeStr(f);
        }
    }

    BOOL flushed = writeOk ? FlushFileBuffers(hFile) : FALSE;
    CloseHandle(hFile);
    if (!writeOk || !flushed) {
        DeleteFileW(tmpPath.c_str());
        return;
    }
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        CopyFileW(path.c_str(), (path + L".bak").c_str(), FALSE);
    }
    MoveFileExW(tmpPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}

bool LoadHistoryFromFile(const std::wstring& filePath) {
    g_records.clear();
    if (filePath.empty()) return false;
    HANDLE hFile = CreateFileW(filePath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    auto readU32 = [&](uint32_t& v) -> bool {
        DWORD r = 0; return ReadFile(hFile, &v, sizeof(v), &r, nullptr) && r == sizeof(v);
    };
    auto readU64 = [&](uint64_t& v) -> bool {
        DWORD r = 0; return ReadFile(hFile, &v, sizeof(v), &r, nullptr) && r == sizeof(v);
    };
    auto readStr = [&](std::wstring& s) -> bool {
        uint32_t len = 0;
        if (!readU32(len) || len > 1024 * 1024) return false;
        s.resize(len);
        if (len == 0) return true;
        DWORD r = 0;
        return ReadFile(hFile, &s[0], len * sizeof(wchar_t), &r, nullptr) && r == len * sizeof(wchar_t);
    };

    bool valid = false;
    uint32_t magic = 0, ver = 0;
    if (readU32(magic) && magic == 0x504C4353 && readU32(ver)) {
        if (ver == 2) {
            uint64_t nextId = 1;
            uint32_t count = 0;
            if (readU64(nextId) && readU32(count)) {
                valid = true;
                g_nextRecordId = std::max<uint64_t>(1, nextId);
                count = std::min<uint32_t>(count, static_cast<uint32_t>(kMaxActiveRecords + kMaxTrashRecords));
                for (uint32_t i = 0; i < count; ++i) {
                    ClipRecord rec;
                    uint32_t kind = 0, flags = 0, fileCount = 0;
                    if (!readU64(rec.id) || !readU32(kind) || !readU32(flags) ||
                        !readU32(rec.imgW) || !readU32(rec.imgH) || !readU64(rec.imgHash) ||
                        !readStr(rec.timeStr) || !readStr(rec.sourceApp) ||
                        !readStr(rec.imageFileName) || !readStr(rec.text) || !readU32(fileCount)) {
                        valid = false;
                        break;
                    }
                    rec.kind = static_cast<ClipKind>(kind);
                    rec.pinned = (flags & 1u) != 0;
                    rec.deleted = (flags & 2u) != 0;
                    fileCount = std::min<uint32_t>(fileCount, 100u);
                    for (uint32_t fi = 0; fi < fileCount; ++fi) {
                        std::wstring f;
                        if (!readStr(f)) {
                            valid = false;
                            break;
                        }
                        rec.files.push_back(std::move(f));
                    }
                    if (!valid) break;
                    if (rec.id >= g_nextRecordId) g_nextRecordId = rec.id + 1;
                    g_records.push_back(std::move(rec));
                }
            }
        } else if (ver == 1) {
            // 兼容旧版 v1 历史记录
            uint32_t count = 0;
            if (readU32(count)) {
                valid = true;
                count = std::min<uint32_t>(count, 100u);
                for (uint32_t i = 0; i < count; ++i) {
                    uint32_t pinned = 0;
                    ClipRecord rec;
                    if (!readU32(pinned) || !readStr(rec.timeStr) || !readStr(rec.text)) {
                        valid = false;
                        break;
                    }
                    rec.id = g_nextRecordId++;
                    rec.kind = ClipKind::Text;
                    rec.pinned = pinned != 0;
                    g_records.push_back(std::move(rec));
                }
            }
        }
    }
    CloseHandle(hFile);
    if (!valid) g_records.clear();
    return valid;
}

void LoadHistory() {
    std::wstring path = GetHistoryFilePath();
    if (path.empty()) return;
    if (LoadHistoryFromFile(path)) return;
    // 主历史文件损坏或缺失时，自动回退读取 .bak 备份
    LoadHistoryFromFile(path + L".bak");
}

void DeleteRecordImageFile(const ClipRecord& rec) {
    if (!rec.imageFileName.empty()) {
        DeleteFileW(GetImageFullPath(rec.imageFileName).c_str());
    }
    g_thumbCache.erase(rec.id);
}

// ==================== 图片 WIC 编解码 ====================

bool SaveHBitmapAsPng(HBITMAP hBmp, const std::wstring& outPngPath,
                      uint32_t& outW, uint32_t& outH, uint64_t& outHash) {
    if (!hBmp || !EnsureWic()) return false;

    ComPtr<IWICBitmap> wicBmp;
    if (FAILED(g_wicFactory->CreateBitmapFromHBITMAP(hBmp, nullptr, WICBitmapIgnoreAlpha, &wicBmp))) {
        return false;
    }

    UINT w = 0, h = 0;
    wicBmp->GetSize(&w, &h);
    if (w == 0 || h == 0) return false;
    outW = w;
    outH = h;

    // 计算轻量采样哈希用于图片去重
    uint64_t hash = 1469598103934665603ULL ^ (static_cast<uint64_t>(w) << 16) ^ h;
    ComPtr<IWICBitmapLock> lock;
    WICRect lockRect = { 0, 0, static_cast<INT>(w), static_cast<INT>(h) };
    if (SUCCEEDED(wicBmp->Lock(&lockRect, WICBitmapLockRead, &lock))) {
        UINT bufSize = 0;
        BYTE* ptr = nullptr;
        if (SUCCEEDED(lock->GetDataPointer(&bufSize, &ptr)) && ptr && bufSize > 0) {
            UINT step = std::max<UINT>(1, bufSize / 512);
            for (UINT i = 0; i < bufSize; i += step) {
                hash ^= ptr[i];
                hash *= 1099511628211ULL;
            }
        }
    }
    outHash = hash;

    ComPtr<IWICStream> stream;
    if (FAILED(g_wicFactory->CreateStream(&stream))) return false;
    if (FAILED(stream->InitializeFromFilename(outPngPath.c_str(), GENERIC_WRITE))) return false;

    ComPtr<IWICBitmapEncoder> encoder;
    if (FAILED(g_wicFactory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder))) return false;
    if (FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache))) return false;

    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(encoder->CreateNewFrame(&frame, nullptr))) return false;
    if (FAILED(frame->Initialize(nullptr))) return false;
    frame->SetSize(w, h);
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    frame->SetPixelFormat(&fmt);

    if (FAILED(frame->WriteSource(wicBmp.Get(), nullptr))) return false;
    if (FAILED(frame->Commit())) return false;
    if (FAILED(encoder->Commit())) return false;
    return true;
}

ID2D1Bitmap* GetThumbnailBitmap(uint64_t id, const std::wstring& fileName) {
    if (!g_rt || fileName.empty()) return nullptr;
    auto it = g_thumbCache.find(id);
    if (it != g_thumbCache.end()) return it->second.Get();

    if (!EnsureWic()) return nullptr;
    std::wstring full = GetImageFullPath(fileName);
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(g_wicFactory->CreateDecoderFromFilename(
            full.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder))) {
        return nullptr;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) return nullptr;

    // 缩放到缩略图尺寸，大幅省显存
    UINT w = 0, h = 0;
    frame->GetSize(&w, &h);
    ComPtr<IWICBitmapSource> src = frame;
    if (w > 128 || h > 96) {
        double scale = std::min(128.0 / std::max<UINT>(1, w), 96.0 / std::max<UINT>(1, h));
        UINT tw = std::max<UINT>(1, static_cast<UINT>(w * scale));
        UINT th = std::max<UINT>(1, static_cast<UINT>(h * scale));
        ComPtr<IWICBitmapScaler> scaler;
        if (SUCCEEDED(g_wicFactory->CreateBitmapScaler(&scaler)) &&
            SUCCEEDED(scaler->Initialize(frame.Get(), tw, th, WICBitmapInterpolationModeFant))) {
            src = scaler;
        }
    }

    ComPtr<IWICFormatConverter> conv;
    if (FAILED(g_wicFactory->CreateFormatConverter(&conv))) return nullptr;
    if (FAILED(conv->Initialize(src.Get(), GUID_WICPixelFormat32bppPBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeMedianCut))) {
        return nullptr;
    }

    ComPtr<ID2D1Bitmap> bmp;
    if (FAILED(g_rt->CreateBitmapFromWicBitmap(conv.Get(), nullptr, &bmp))) return nullptr;
    ID2D1Bitmap* raw = bmp.Get();
    g_thumbCache[id] = std::move(bmp);
    return raw;
}

// ==================== 过滤与多选 ====================

int FindMultiSelectOrder(uint64_t id) {
    for (size_t i = 0; i < g_multiSelectedIds.size(); ++i) {
        if (g_multiSelectedIds[i] == id) return static_cast<int>(i) + 1;
    }
    return 0;
}

void ToggleMultiSelect(uint64_t id) {
    auto it = std::find(g_multiSelectedIds.begin(), g_multiSelectedIds.end(), id);
    if (it != g_multiSelectedIds.end()) {
        g_multiSelectedIds.erase(it);
    } else {
        g_multiSelectedIds.push_back(id);
    }
}

void RebuildFiltered() {
    g_filteredIndices.clear();
    std::wstring q = ToLower(g_filterText);

    auto matchesTab = [](const ClipRecord& r) -> bool {
        if (g_activeTab == FilterTab::Trash) return r.deleted;
        if (r.deleted) return false;
        switch (g_activeTab) {
        case FilterTab::All:    return true;
        case FilterTab::Text:   return r.kind == ClipKind::Text;
        case FilterTab::Image:  return r.kind == ClipKind::Image;
        case FilterTab::Files:  return r.kind == ClipKind::Files;
        case FilterTab::Pinned: return r.pinned;
        default: return true;
        }
    };

    // 置顶项优先排前（回收站按时间倒序）
    int passes = (g_activeTab == FilterTab::Trash) ? 1 : 2;
    for (int pass = 0; pass < passes; ++pass) {
        bool wantPinned = (pass == 0);
        for (size_t i = 0; i < g_records.size(); ++i) {
            const auto& r = g_records[i];
            if (!matchesTab(r)) continue;
            if (passes == 2 && r.pinned != wantPinned) continue;
            if (q.empty() ||
                ToLower(r.text).find(q) != std::wstring::npos ||
                ToLower(r.sourceApp).find(q) != std::wstring::npos) {
                g_filteredIndices.push_back(i);
            }
        }
    }

    if (g_selectedRow >= static_cast<int>(g_filteredIndices.size())) {
        g_selectedRow = std::max(0, static_cast<int>(g_filteredIndices.size()) - 1);
    }
    if (g_lastClickedRow >= static_cast<int>(g_filteredIndices.size())) {
        g_lastClickedRow = -1;
    }
}

void PruneRecordLimits() {
    size_t activeCount = 0;
    size_t trashCount = 0;
    for (const auto& r : g_records) {
        if (r.deleted) ++trashCount;
        else ++activeCount;
    }

    while (activeCount > kMaxActiveRecords) {
        bool removed = false;
        for (int i = static_cast<int>(g_records.size()) - 1; i >= 0; --i) {
            if (!g_records[i].deleted && !g_records[i].pinned) {
                DeleteRecordImageFile(g_records[i]);
                g_records.erase(g_records.begin() + i);
                --activeCount;
                removed = true;
                break;
            }
        }
        if (!removed) break;
    }

    while (trashCount > kMaxTrashRecords) {
        bool removed = false;
        for (int i = static_cast<int>(g_records.size()) - 1; i >= 0; --i) {
            if (g_records[i].deleted) {
                DeleteRecordImageFile(g_records[i]);
                g_records.erase(g_records.begin() + i);
                --trashCount;
                removed = true;
                break;
            }
        }
        if (!removed) break;
    }
}

// ==================== 剪贴板捕获与回写 ====================

void CaptureClipboardNow() {
    if (g_ignoreNextClipboard) {
        g_ignoreNextClipboard = false;
        return;
    }

    std::wstring srcApp = QuerySourceAppName();
    ClipRecord rec;
    rec.id = g_nextRecordId++;
    rec.timeStr = CurrentTimeStr();
    rec.sourceApp = srcApp;
    bool captured = false;

    bool opened = false;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (OpenClipboard(g_listenerHwnd)) { opened = true; break; }
        Sleep(15);
    }
    if (opened) {
        if (IsClipboardFormatAvailable(CF_HDROP)) {
            HDROP hDrop = static_cast<HDROP>(GetClipboardData(CF_HDROP));
            if (hDrop) {
                UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
                for (UINT i = 0; i < count && i < 50; ++i) {
                    UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
                    std::wstring p(len, L'\0');
                    DragQueryFileW(hDrop, i, &p[0], len + 1);
                    rec.files.push_back(std::move(p));
                }
                if (!rec.files.empty()) {
                    rec.kind = ClipKind::Files;
                    rec.text = L"[文件×" + std::to_wstring(rec.files.size()) + L"] " + rec.files[0];
                    captured = true;
                }
            }
        } else if (IsClipboardFormatAvailable(CF_UNICODETEXT)) {
            HANDLE hData = GetClipboardData(CF_UNICODETEXT);
            if (hData) {
                const wchar_t* ptr = static_cast<const wchar_t*>(GlobalLock(hData));
                if (ptr && ptr[0] != L'\0') {
                    rec.kind = ClipKind::Text;
                    rec.text = ptr;
                    if (rec.text.size() > 65536) rec.text.resize(65536);
                    captured = true;
                }
                if (ptr) GlobalUnlock(hData);
            }
        } else if (IsClipboardFormatAvailable(CF_BITMAP) || IsClipboardFormatAvailable(CF_DIB)) {
            HBITMAP hBmp = nullptr;
            bool ownBmp = false;
            if (IsClipboardFormatAvailable(CF_BITMAP)) {
                hBmp = static_cast<HBITMAP>(GetClipboardData(CF_BITMAP));
            }
            if (!hBmp && IsClipboardFormatAvailable(CF_DIB)) {
                HANDLE hDib = GetClipboardData(CF_DIB);
                if (hDib) {
                    SIZE_T dibBytes = GlobalSize(hDib);
                    auto* bmi = static_cast<const BITMAPINFO*>(GlobalLock(hDib));
                    if (bmi && dibBytes >= sizeof(BITMAPINFOHEADER) &&
                        bmi->bmiHeader.biSize >= sizeof(BITMAPINFOHEADER) &&
                        bmi->bmiHeader.biSize <= dibBytes) {
                        const BITMAPINFOHEADER& hdr = bmi->bmiHeader;
                        LONG absH = (hdr.biHeight < 0) ? -hdr.biHeight : hdr.biHeight;
                        WORD bpp = hdr.biBitCount;
                        bool validDims = (hdr.biWidth > 0 && hdr.biWidth <= 16384 &&
                                          absH > 0 && absH <= 16384 &&
                                          (bpp == 1 || bpp == 4 || bpp == 8 || bpp == 16 || bpp == 24 || bpp == 32));
                        SIZE_T colorTableBytes = 0;
                        if (validDims) {
                            if (bpp <= 8) {
                                DWORD maxColors = (1u << bpp);
                                DWORD colors = (hdr.biClrUsed > 0 && hdr.biClrUsed <= maxColors) ? hdr.biClrUsed : maxColors;
                                colorTableBytes = static_cast<SIZE_T>(colors) * sizeof(RGBQUAD);
                            } else if (hdr.biCompression == BI_BITFIELDS &&
                                       hdr.biSize == sizeof(BITMAPINFOHEADER)) {
                                // 仅 40 字节标准头在头后附加 3 DWORD 掩码；V4/V5 头已内嵌在 biSize 中
                                colorTableBytes = 3 * sizeof(DWORD);
                            }
                            SIZE_T headerAndPalette = static_cast<SIZE_T>(hdr.biSize) + colorTableBytes;
                            bool pixelLenOk = (headerAndPalette <= dibBytes);
                            if (pixelLenOk && (hdr.biCompression == BI_RGB || hdr.biCompression == BI_BITFIELDS)) {
                                SIZE_T rowStride = ((static_cast<SIZE_T>(hdr.biWidth) * bpp + 31) / 32) * 4;
                                SIZE_T needPixels = rowStride * static_cast<SIZE_T>(absH);
                                pixelLenOk = (needPixels <= dibBytes - headerAndPalette);
                            }
                            if (pixelLenOk) {
                                const BYTE* bits = reinterpret_cast<const BYTE*>(bmi) + headerAndPalette;
                                HDC hdcScreen = GetDC(nullptr);
                                hBmp = CreateDIBitmap(hdcScreen, &hdr, CBM_INIT, bits, bmi, DIB_RGB_COLORS);
                                ReleaseDC(nullptr, hdcScreen);
                                ownBmp = (hBmp != nullptr);
                            }
                        }
                    }
                    if (bmi) GlobalUnlock(hDib);
                }
            }
            if (hBmp) {
                std::wstring imgFile = L"clip_" + std::to_wstring(rec.id) + L".png";
                std::wstring fullPath = GetImageFullPath(imgFile);
                if (SaveHBitmapAsPng(hBmp, fullPath, rec.imgW, rec.imgH, rec.imgHash)) {
                    rec.kind = ClipKind::Image;
                    rec.imageFileName = imgFile;
                    rec.text = L"[图片 " + std::to_wstring(rec.imgW) + L"×" + std::to_wstring(rec.imgH) + L"]";
                    captured = true;
                }
                if (ownBmp) DeleteObject(hBmp);
            }
        }
        CloseClipboard();
    }

    if (!captured) return;

    // 智能去重（活跃记录内）
    bool wasPinned = false;
    for (auto it = g_records.begin(); it != g_records.end(); ++it) {
        if (it->deleted) continue;
        bool same = false;
        if (rec.kind == ClipKind::Text && it->kind == ClipKind::Text && it->text == rec.text) {
            same = true;
        } else if (rec.kind == ClipKind::Files && it->kind == ClipKind::Files && it->files == rec.files) {
            same = true;
        } else if (rec.kind == ClipKind::Image && it->kind == ClipKind::Image &&
                   it->imgW == rec.imgW && it->imgH == rec.imgH && it->imgHash == rec.imgHash) {
            same = true;
        }
        if (same) {
            wasPinned = it->pinned;
            if (rec.kind == ClipKind::Image) {
                // 复用旧图文件，删掉刚保存的重复图
                DeleteFileW(GetImageFullPath(rec.imageFileName).c_str());
                rec.imageFileName = it->imageFileName;
                rec.id = it->id;
            }
            g_records.erase(it);
            break;
        }
    }

    rec.pinned = wasPinned;
    g_records.insert(g_records.begin(), std::move(rec));
    PruneRecordLimits();
    SaveHistory();

    if (g_popupHwnd && IsWindowVisible(g_popupHwnd)) {
        RebuildFiltered();
        InvalidateRect(g_popupHwnd, nullptr, FALSE);
    }
}

bool WriteTextToClipboard(const std::wstring& text) {
    if (!OpenClipboard(g_listenerHwnd)) return false;
    g_ignoreNextClipboard = true;
    EmptyClipboard();
    size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    bool ok = false;
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hMem) {
        void* dst = GlobalLock(hMem);
        if (dst) {
            std::memcpy(dst, text.c_str(), bytes);
            GlobalUnlock(hMem);
            if (SetClipboardData(CF_UNICODETEXT, hMem)) {
                ok = true;
            } else {
                GlobalFree(hMem);
            }
        } else {
            GlobalFree(hMem);
        }
    }
    CloseClipboard();
    return ok;
}

bool WriteFilesToClipboard(const std::vector<std::wstring>& files) {
    if (files.empty() || !OpenClipboard(g_listenerHwnd)) return false;
    size_t totalChars = 1; // 结尾双 \0
    for (const auto& f : files) totalChars += f.size() + 1;

    size_t bytes = sizeof(DROPFILES) + totalChars * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
    if (!hMem) {
        CloseClipboard();
        return false;
    }

    bool ok = false;
    auto* df = static_cast<DROPFILES*>(GlobalLock(hMem));
    if (df) {
        df->pFiles = sizeof(DROPFILES);
        df->fWide = TRUE;
        wchar_t* dst = reinterpret_cast<wchar_t*>(reinterpret_cast<BYTE*>(df) + sizeof(DROPFILES));
        for (const auto& f : files) {
            std::memcpy(dst, f.c_str(), (f.size() + 1) * sizeof(wchar_t));
            dst += f.size() + 1;
        }
        *dst = L'\0';
        GlobalUnlock(hMem);

        g_ignoreNextClipboard = true;
        EmptyClipboard();
        if (SetClipboardData(CF_HDROP, hMem)) {
            ok = true;
        } else {
            GlobalFree(hMem);
        }
    } else {
        GlobalFree(hMem);
    }
    CloseClipboard();
    return ok;
}

bool WriteImageToClipboard(const std::wstring& imageFileName) {
    if (imageFileName.empty() || !EnsureWic()) return false;
    std::wstring full = GetImageFullPath(imageFileName);

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(g_wicFactory->CreateDecoderFromFilename(
            full.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder))) {
        return false;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) return false;

    ComPtr<IWICFormatConverter> conv;
    if (FAILED(g_wicFactory->CreateFormatConverter(&conv))) return false;
    if (FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeMedianCut))) {
        return false;
    }

    UINT w = 0, h = 0;
    if (FAILED(conv->GetSize(&w, &h)) || w == 0 || h == 0 || w > 16384 || h > 16384) return false;
    size_t stride = static_cast<size_t>(w) * 4;
    size_t pixelBytes = stride * static_cast<size_t>(h);
    if (pixelBytes == 0 || pixelBytes > 256ULL * 1024 * 1024) return false;
    std::vector<BYTE> topDown(pixelBytes);
    if (FAILED(conv->CopyPixels(nullptr, static_cast<UINT>(stride), static_cast<UINT>(pixelBytes), topDown.data()))) return false;

    // 构造 CF_DIB（bottom-up）
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + pixelBytes);
    if (!hMem) return false;
    BYTE* dst = static_cast<BYTE*>(GlobalLock(hMem));
    if (!dst) {
        GlobalFree(hMem);
        return false;
    }

    BITMAPINFOHEADER bih = {};
    bih.biSize = sizeof(bih);
    bih.biWidth = static_cast<LONG>(w);
    bih.biHeight = static_cast<LONG>(h); // 正数表示自底向上
    bih.biPlanes = 1;
    bih.biBitCount = 32;
    bih.biCompression = BI_RGB;
    bih.biSizeImage = static_cast<DWORD>(pixelBytes);
    std::memcpy(dst, &bih, sizeof(bih));

    BYTE* dstPixels = dst + sizeof(bih);
    for (size_t y = 0; y < h; ++y) {
        std::memcpy(dstPixels + (static_cast<size_t>(h) - 1 - y) * stride, topDown.data() + y * stride, stride);
    }
    GlobalUnlock(hMem);

    if (!OpenClipboard(g_listenerHwnd)) {
        GlobalFree(hMem);
        return false;
    }
    g_ignoreNextClipboard = true;
    EmptyClipboard();
    bool ok = (SetClipboardData(CF_DIB, hMem) != nullptr);
    if (!ok) GlobalFree(hMem);
    CloseClipboard();
    return ok;
}

void ReleasePopupResources() {
    g_multiSelectedIds.clear();
    g_thumbCache.clear(); // 释放缩略图缓存
    g_brush.Reset();
    g_rt.Reset();         // 释放 Direct2D RenderTarget 离屏画布
    if (g_searchFont) {
        DeleteObject(g_searchFont);
        g_searchFont = nullptr;
    }
    if (g_searchBgBrush) {
        DeleteObject(g_searchBgBrush);
        g_searchBgBrush = nullptr;
    }
    g_hoverClose = false;
    g_hoverRow = -1;
    g_hoverTab = -1;
    g_draggingScroll = false;
    g_hoverScroll = false;
    g_rcScrollTrack = {};
    g_rcScrollThumb = {};
}

void HidePopup() {
    HWND h = g_popupHwnd;
    g_popupHwnd = nullptr;
    g_searchHwnd = nullptr;
    // 先销毁窗口（子 EDIT 销毁过程仍需调用 g_origSearchProc），完成后再清空过程指针并释放资源
    if (h && IsWindow(h)) {
        DestroyWindow(h);
    }
    g_origSearchProc = nullptr;
    ReleasePopupResources();
    // 延迟 30 秒空闲再修剪工作集，避免连续开关剪贴板窗口发生缺页延迟（规则第 13 条）
    if (g_listenerHwnd && IsWindow(g_listenerHwnd)) {
        SetTimer(g_listenerHwnd, 201, 30000, nullptr);
    }
    if (g_host.SetPopupActive) {
        g_host.SetPopupActive(FALSE);
    }
}

void SendCtrlVToPreviousWindow() {
    if (!g_prevForegroundHwnd || !IsWindow(g_prevForegroundHwnd) ||
        g_prevForegroundHwnd == g_popupHwnd || g_prevForegroundHwnd == g_host.mainHwnd) {
        return;
    }
    SetForegroundWindow(g_prevForegroundHwnd);
    Sleep(45);
    // 校验目标窗口确实已获得前台焦点后再发送 Ctrl+V，防止误粘贴到错误窗口
    if (GetForegroundWindow() != g_prevForegroundHwnd) {
        return;
    }

    INPUT inputs[4] = {};
    inputs[0].type = INPUT_KEYBOARD; inputs[0].ki.wVk = VK_CONTROL;
    inputs[1].type = INPUT_KEYBOARD; inputs[1].ki.wVk = 'V';
    inputs[2].type = INPUT_KEYBOARD; inputs[2].ki.wVk = 'V';        inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;
    inputs[3].type = INPUT_KEYBOARD; inputs[3].ki.wVk = VK_CONTROL; inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(4, inputs, sizeof(INPUT));
}

void PasteRecord(const ClipRecord& rec, bool autoPaste) {
    bool ok = false;
    if (rec.kind == ClipKind::Text) ok = WriteTextToClipboard(rec.text);
    else if (rec.kind == ClipKind::Files) ok = WriteFilesToClipboard(rec.files);
    else if (rec.kind == ClipKind::Image) ok = WriteImageToClipboard(rec.imageFileName);

    HidePopup();
    if (ok && autoPaste) {
        SendCtrlVToPreviousWindow();
    }
}

void ExecuteMergePaste(bool autoPaste) {
    if (g_multiSelectedIds.empty()) return;
    std::wstring merged;
    for (uint64_t id : g_multiSelectedIds) {
        for (const auto& r : g_records) {
            if (r.id == id && !r.deleted) {
                if (!merged.empty()) merged += L"\r\n";
                if (r.kind == ClipKind::Files) {
                    for (size_t fi = 0; fi < r.files.size(); ++fi) {
                        if (fi > 0) merged += L"\r\n";
                        merged += r.files[fi];
                    }
                } else {
                    merged += r.text;
                }
                break;
            }
        }
    }
    if (!merged.empty()) {
        WriteTextToClipboard(merged);
        HidePopup();
        if (autoPaste) SendCtrlVToPreviousWindow();
    }
}

// ==================== Direct2D 自绘渲染 ====================

bool EnsurePopupD2D(HWND hwnd) {
    if (g_rt) return true;
    if (!g_d2dFactory) {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, g_d2dFactory.GetAddressOf()))) return false;
    }
    if (!g_dwriteFactory) {
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(g_dwriteFactory.GetAddressOf())))) return false;
    }
    if (!g_fmtTitle) {
        auto makeFmt = [&](float sz, DWRITE_FONT_WEIGHT w, DWRITE_TEXT_ALIGNMENT align, ComPtr<IDWriteTextFormat>& out) {
            g_dwriteFactory->CreateTextFormat(L"Microsoft YaHei UI", nullptr, w,
                                              DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                              sz, L"zh-CN", &out);
            if (out) {
                out->SetTextAlignment(align);
                out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                ComPtr<IDWriteInlineObject> ell;
                if (SUCCEEDED(g_dwriteFactory->CreateEllipsisTrimmingSign(out.Get(), &ell))) {
                    DWRITE_TRIMMING tr = { DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
                    out->SetTrimming(&tr, ell.Get());
                }
            }
        };
        makeFmt(13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, g_fmtTitle);
        makeFmt(12.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, g_fmtBody);
        makeFmt(10.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, g_fmtMeta);
        makeFmt(11.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER, g_fmtTab);
        makeFmt(10.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, g_fmtBadge);
    }

    RECT rc = {};
    GetClientRect(hwnd, &rc);
    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE);
    props.dpiX = static_cast<float>(g_dpi);
    props.dpiY = static_cast<float>(g_dpi);
    if (FAILED(g_d2dFactory->CreateHwndRenderTarget(
            props,
            D2D1::HwndRenderTargetProperties(hwnd, D2D1::SizeU(rc.right - rc.left, rc.bottom - rc.top)),
            &g_rt))) {
        return false;
    }
    g_rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    g_rt->CreateSolidColorBrush(Hex(0x000000), &g_brush);
    return true;
}

void PaintPopup(HWND hwnd) {
    PAINTSTRUCT ps = {};
    BeginPaint(hwnd, &ps);
    if (!EnsurePopupD2D(hwnd)) {
        EndPaint(hwnd, &ps);
        return;
    }

    RECT rc = {};
    GetClientRect(hwnd, &rc);
    float w = PxToDip(static_cast<float>(rc.right - rc.left));
    float h = PxToDip(static_cast<float>(rc.bottom - rc.top));
    bool showMergeBar = g_multiSelectedIds.size() >= 2;
    float listBottom = showMergeBar ? (h - kMergeBarH) : h;

    ClipPalette pal = GetClipPalette();
    g_rt->BeginDraw();
    g_rt->Clear(Hex(pal.bg));

    // 1. 顶部标题栏
    g_brush->SetColor(Hex(pal.headerBg));
    g_rt->FillRectangle(D2D1::RectF(0, 0, w, kHeaderH), g_brush.Get());
    g_brush->SetColor(Hex(pal.border));
    g_rt->DrawLine(D2D1::Point2F(0, kHeaderH - 0.5f), D2D1::Point2F(w, kHeaderH - 0.5f), g_brush.Get(), 1.0f);

    std::wstring title = L"剪切板 · " + std::to_wstring(g_filteredIndices.size()) + L" 条";
    g_brush->SetColor(Hex(pal.textPrimary));
    g_rt->DrawTextW(title.c_str(), static_cast<UINT32>(title.size()), g_fmtTitle.Get(),
                    D2D1::RectF(12, 0, w - 122, kHeaderH), g_brush.Get());

    // 右上角清空/清空回收站按钮
    const wchar_t* clearLabel = (g_activeTab == FilterTab::Trash) ? L"清空回收站" : L"清空非置顶";
    g_rcClearBtn = D2D1::RectF(w - 116, 6, w - 40, kHeaderH - 6);
    g_brush->SetColor(Hex(pal.accent));
    g_rt->DrawTextW(clearLabel, static_cast<UINT32>(wcslen(clearLabel)), g_fmtTab.Get(), g_rcClearBtn, g_brush.Get());

    // 右上角关闭按钮 ×
    g_rcCloseBtn = D2D1::RectF(w - 34, 5, w - 8, kHeaderH - 5);
    if (g_hoverClose) {
        g_brush->SetColor(Hex(pal.closeHoverBg));
        g_rt->FillRoundedRectangle(D2D1::RoundedRect(g_rcCloseBtn, 5.0f, 5.0f), g_brush.Get());
    }
    float cx = (g_rcCloseBtn.left + g_rcCloseBtn.right) * 0.5f;
    float cy = (g_rcCloseBtn.top + g_rcCloseBtn.bottom) * 0.5f;
    float cr = 4.5f;
    g_brush->SetColor(Hex(g_hoverClose ? pal.closeHoverFg : pal.textMuted));
    g_rt->DrawLine(D2D1::Point2F(cx - cr, cy - cr), D2D1::Point2F(cx + cr, cy + cr), g_brush.Get(), 1.4f);
    g_rt->DrawLine(D2D1::Point2F(cx + cr, cy - cr), D2D1::Point2F(cx - cr, cy + cr), g_brush.Get(), 1.4f);

    // 2. 分类标签栏（Tools3000 风格）
    const wchar_t* tabLabels[6] = { L"全部", L"文本", L"图片", L"文件", L"置顶", L"回收站" };
    float tabY = kHeaderH + kSearchAreaH;
    float tabW = (w - 20.0f) / 6.0f;
    for (int i = 0; i < 6; ++i) {
        g_tabRects[i] = D2D1::RectF(10.0f + i * tabW + 2.0f, tabY + 3.0f,
                                    10.0f + (i + 1) * tabW - 2.0f, tabY + kTabBarH - 5.0f);
        bool active = (static_cast<int>(g_activeTab) == i);
        bool hovered = (g_hoverTab == i);
        if (active || hovered) {
            g_brush->SetColor(Hex(active ? pal.tabActiveBg : pal.tabHoverBg));
            g_rt->FillRoundedRectangle(D2D1::RoundedRect(g_tabRects[i], 6.0f, 6.0f), g_brush.Get());
        }
        g_brush->SetColor(Hex(active ? pal.accent : (i == 5 ? 0xD97777 : pal.textMuted)));
        g_rt->DrawTextW(tabLabels[i], static_cast<UINT32>(wcslen(tabLabels[i])),
                        g_fmtTab.Get(), g_tabRects[i], g_brush.Get());
    }
    g_brush->SetColor(Hex(pal.border));
    g_rt->DrawLine(D2D1::Point2F(0, kListTop - 0.5f), D2D1::Point2F(w, kListTop - 0.5f), g_brush.Get(), 1.0f);

    // 3. 历史列表区域
    g_rt->PushAxisAlignedClip(D2D1::RectF(0, kListTop, w, listBottom), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    if (g_filteredIndices.empty()) {
        g_brush->SetColor(Hex(pal.textMuted));
        const wchar_t* emptyTip = (g_activeTab == FilterTab::Trash)
            ? L"回收站为空（删除的记录会暂存于此）"
            : L"暂无记录（复制文本、截图或文件将自动收录）";
        g_rt->DrawTextW(emptyTip, static_cast<UINT32>(wcslen(emptyTip)), g_fmtBody.Get(),
                        D2D1::RectF(16, kListTop + 20, w - 16, kListTop + 50), g_brush.Get());
    } else {
        for (size_t i = 0; i < g_filteredIndices.size(); ++i) {
            float y = kListTop + static_cast<float>(i) * kRowH - g_scrollY;
            if (y + kRowH < kListTop || y > listBottom) continue;

            const auto& rec = g_records[g_filteredIndices[i]];
            int mergeOrd = FindMultiSelectOrder(rec.id);
            bool isHover = (static_cast<int>(i) == g_hoverRow);
            bool isSel = (static_cast<int>(i) == g_selectedRow);

            D2D1_RECT_F card = D2D1::RectF(8, y + 3, w - 8, y + kRowH - 3);
            if (mergeOrd > 0) {
                g_brush->SetColor(Hex(pal.mergeSelBg));
                g_rt->FillRoundedRectangle(D2D1::RoundedRect(card, 7, 7), g_brush.Get());
                g_brush->SetColor(Hex(pal.accent));
                g_rt->DrawRoundedRectangle(D2D1::RoundedRect(card, 7, 7), g_brush.Get(), 1.0f);
            } else if (isHover || isSel) {
                g_brush->SetColor(Hex(isHover ? pal.cardHoverBg : pal.cardSelBg));
                g_rt->FillRoundedRectangle(D2D1::RoundedRect(card, 7, 7), g_brush.Get());
            }

            // 左侧序号徽标（多选显示合并顺序，否则前9条显示 Alt+1..9 瞬贴序号）
            float contentX = 16.0f;
            if (mergeOrd > 0) {
                D2D1_RECT_F br = D2D1::RectF(14, y + 19, 32, y + 37);
                g_brush->SetColor(Hex(pal.accent));
                g_rt->FillRoundedRectangle(D2D1::RoundedRect(br, 9, 9), g_brush.Get());
                std::wstring ord = std::to_wstring(mergeOrd);
                g_brush->SetColor(Hex(0xFFFFFF));
                g_rt->DrawTextW(ord.c_str(), static_cast<UINT32>(ord.size()), g_fmtBadge.Get(), br, g_brush.Get());
                contentX = 38.0f;
            } else if (i < 9 && g_activeTab != FilterTab::Trash) {
                D2D1_RECT_F br = D2D1::RectF(14, y + 20, 30, y + 36);
                g_brush->SetColor(Hex(pal.badgeBg));
                g_rt->FillRoundedRectangle(D2D1::RoundedRect(br, 4, 4), g_brush.Get());
                std::wstring num = std::to_wstring(i + 1);
                g_brush->SetColor(Hex(pal.textMuted));
                g_rt->DrawTextW(num.c_str(), static_cast<UINT32>(num.size()), g_fmtBadge.Get(), br, g_brush.Get());
                contentX = 36.0f;
            }

            // 图片缩略图或内容摘要
            if (rec.kind == ClipKind::Image) {
                D2D1_RECT_F imgRect = D2D1::RectF(contentX, y + 8, contentX + 60.0f, y + kRowH - 8);
                ID2D1Bitmap* thumb = GetThumbnailBitmap(rec.id, rec.imageFileName);
                if (thumb) {
                    g_rt->DrawBitmap(thumb, imgRect, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                    g_brush->SetColor(Hex(pal.border));
                    g_rt->DrawRectangle(imgRect, g_brush.Get(), 0.8f);
                } else {
                    g_brush->SetColor(Hex(pal.badgeBg));
                    g_rt->FillRoundedRectangle(D2D1::RoundedRect(imgRect, 4, 4), g_brush.Get());
                }
                contentX += 68.0f;
            }

            // 主内容行
            std::wstring preview = (rec.pinned ? L"★ " : L"") + CollapsePreview(rec.text);
            g_brush->SetColor(Hex(pal.textPrimary));
            g_rt->DrawTextW(preview.c_str(), static_cast<UINT32>(preview.size()), g_fmtBody.Get(),
                            D2D1::RectF(contentX, y + 7, w - 16, y + 30), g_brush.Get());

            // 底部元信息行：类型/来源应用标签 + 时间 + 长度
            std::wstring meta = rec.timeStr;
            if (!rec.sourceApp.empty()) meta += L"  ·  " + rec.sourceApp;
            if (rec.kind == ClipKind::Text) meta += L"  ·  " + std::to_wstring(rec.text.size()) + L"字";
            if (g_activeTab == FilterTab::Trash) meta += L"  ·  单击恢复";
            g_brush->SetColor(Hex(pal.textMuted));
            g_rt->DrawTextW(meta.c_str(), static_cast<UINT32>(meta.size()), g_fmtMeta.Get(),
                            D2D1::RectF(contentX, y + 32, w - 16, y + 50), g_brush.Get());

            g_brush->SetColor(Hex(pal.rowLine));
            g_rt->DrawLine(D2D1::Point2F(14, y + kRowH - 0.5f), D2D1::Point2F(w - 14, y + kRowH - 0.5f),
                           g_brush.Get(), 0.8f);
        }

        // 右侧自绘滚动条（支持悬停高亮、按住拖动与点击轨道跳转）
        float contentH = static_cast<float>(g_filteredIndices.size()) * kRowH;
        float viewH = listBottom - kListTop;
        if (contentH > viewH && viewH > 20.0f) {
            float thumbH = std::max(28.0f, viewH * (viewH / contentH));
            float maxScroll = contentH - viewH;
            if (g_scrollY > maxScroll) g_scrollY = maxScroll;
            float thumbY = kListTop + (viewH - thumbH) * (g_scrollY / std::max(1.0f, maxScroll));
            g_rcScrollTrack = D2D1::RectF(w - 13.0f, kListTop, w - 2.0f, listBottom);
            g_rcScrollThumb = D2D1::RectF(w - 11.0f, thumbY, w - 3.0f, thumbY + thumbH);
            bool activeSb = g_draggingScroll || g_hoverScroll;
            g_brush->SetColor(Hex(activeSb ? pal.accent : pal.textMuted, activeSb ? 0.85f : 0.45f));
            float drawL = activeSb ? (w - 10.5f) : (w - 9.0f);
            float drawR = activeSb ? (w - 3.0f)  : (w - 3.5f);
            float r = (drawR - drawL) * 0.5f;
            g_rt->FillRoundedRectangle(D2D1::RoundedRect(
                D2D1::RectF(drawL, thumbY, drawR, thumbY + thumbH), r, r), g_brush.Get());
        } else {
            g_rcScrollTrack = {};
            g_rcScrollThumb = {};
        }
    }

    g_rt->PopAxisAlignedClip();

    // 4. 底部多选合并粘贴操作条
    if (showMergeBar) {
        g_brush->SetColor(Hex(pal.mergeBarBg));
        g_rt->FillRectangle(D2D1::RectF(0, listBottom, w, h), g_brush.Get());
        g_brush->SetColor(Hex(pal.border));
        g_rt->DrawLine(D2D1::Point2F(0, listBottom + 0.5f), D2D1::Point2F(w, listBottom + 0.5f), g_brush.Get(), 1.0f);

        g_rcMergeBtn = D2D1::RectF(12, listBottom + 6, w - 82, h - 6);
        g_brush->SetColor(Hex(pal.accent));
        g_rt->FillRoundedRectangle(D2D1::RoundedRect(g_rcMergeBtn, 6, 6), g_brush.Get());
        std::wstring mergeTxt = L"按序合并粘贴 (" + std::to_wstring(g_multiSelectedIds.size()) + L" 项 · Enter)";
        g_brush->SetColor(Hex(0xFFFFFF));
        g_rt->DrawTextW(mergeTxt.c_str(), static_cast<UINT32>(mergeTxt.size()), g_fmtTab.Get(),
                        g_rcMergeBtn, g_brush.Get());

        g_rcCancelMergeBtn = D2D1::RectF(w - 74, listBottom + 6, w - 12, h - 6);
        g_brush->SetColor(Hex(pal.badgeBg));
        g_rt->FillRoundedRectangle(D2D1::RoundedRect(g_rcCancelMergeBtn, 6, 6), g_brush.Get());
        g_brush->SetColor(Hex(pal.textPrimary));
        const wchar_t* cancelTxt = L"取消";
        g_rt->DrawTextW(cancelTxt, 2, g_fmtTab.Get(), g_rcCancelMergeBtn, g_brush.Get());
    }

    // 外边框
    g_brush->SetColor(Hex(pal.border));
    g_rt->DrawRectangle(D2D1::RectF(0.5f, 0.5f, w - 0.5f, h - 0.5f), g_brush.Get(), 1.0f);

    if (g_rt->EndDraw() == D2DERR_RECREATE_TARGET) {
        g_thumbCache.clear();
        g_brush.Reset();
        g_rt.Reset();
    }
    EndPaint(hwnd, &ps);
}

// 搜索框子类化：无缝支持 ↑/↓ 选择、Enter 粘贴/合并、Alt+1..9 瞬贴、Esc 关闭
LRESULT CALLBACK SearchEditSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) {
        if (wParam == VK_ESCAPE) {
            HidePopup();
            return 0;
        }
        if (wParam == VK_DOWN) {
            if (!g_filteredIndices.empty()) {
                g_selectedRow = std::min(g_selectedRow + 1, static_cast<int>(g_filteredIndices.size()) - 1);
                InvalidateRect(g_popupHwnd, nullptr, FALSE);
            }
            return 0;
        }
        if (wParam == VK_UP) {
            if (!g_filteredIndices.empty()) {
                g_selectedRow = std::max(0, g_selectedRow - 1);
                InvalidateRect(g_popupHwnd, nullptr, FALSE);
            }
            return 0;
        }
        if (wParam == VK_RETURN) {
            if (g_multiSelectedIds.size() >= 2) {
                ExecuteMergePaste(true);
            } else if (g_selectedRow >= 0 && g_selectedRow < static_cast<int>(g_filteredIndices.size())) {
                size_t recIdx = g_filteredIndices[g_selectedRow];
                if (g_activeTab == FilterTab::Trash) {
                    g_records[recIdx].deleted = false;
                    SaveHistory();
                    RebuildFiltered();
                    InvalidateRect(g_popupHwnd, nullptr, FALSE);
                } else {
                    PasteRecord(g_records[recIdx], true);
                }
            }
            return 0;
        }
        // Alt + 1..9 瞬间粘贴
        if (msg == WM_SYSKEYDOWN && wParam >= '1' && wParam <= '9' && g_activeTab != FilterTab::Trash) {
            size_t idx = static_cast<size_t>(wParam - '1');
            if (idx < g_filteredIndices.size()) {
                PasteRecord(g_records[g_filteredIndices[idx]], true);
                return 0;
            }
        }
    }
    return g_origSearchProc
               ? CallWindowProcW(g_origSearchProc, hwnd, msg, wParam, lParam)
               : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK ListenerWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_CLIPBOARDUPDATE) {
        CaptureClipboardNow();
        return 0;
    }
    if (msg == WM_TIMER && wParam == 201) {
        KillTimer(hwnd, 201);
        if (!g_popupHwnd) {
            SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK PopupWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_NCCALCSIZE:
        if (wParam == TRUE) return 0;
        break;
    case WM_NCHITTEST: {
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ScreenToClient(hwnd, &pt);
        float xDip = PxToDip(static_cast<float>(pt.x));
        float yDip = PxToDip(static_cast<float>(pt.y));
        if (yDip >= 0.0f && yDip <= kHeaderH &&
            !PtInD2DRect(xDip, yDip, g_rcClearBtn) &&
            !PtInD2DRect(xDip, yDip, g_rcCloseBtn)) {
            return HTCAPTION;
        }
        return HTCLIENT;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        PaintPopup(hwnd);
        return 0;
    case WM_LBUTTONDOWN: {
        float xDip = PxToDip(static_cast<float>(GET_X_LPARAM(lParam)));
        float yDip = PxToDip(static_cast<float>(GET_Y_LPARAM(lParam)));
        if (g_rcScrollTrack.bottom > g_rcScrollTrack.top && PtInD2DRect(xDip, yDip, g_rcScrollTrack)) {
            float viewH = g_rcScrollTrack.bottom - g_rcScrollTrack.top;
            float contentH = static_cast<float>(g_filteredIndices.size()) * kRowH;
            float maxScroll = std::max(0.0f, contentH - viewH);
            float thumbH = g_rcScrollThumb.bottom - g_rcScrollThumb.top;
            float usableH = std::max(1.0f, viewH - thumbH);
            if (!PtInD2DRect(xDip, yDip, g_rcScrollThumb)) {
                float ratio = std::clamp((yDip - g_rcScrollTrack.top - thumbH * 0.5f) / usableH, 0.0f, 1.0f);
                g_scrollY = ratio * maxScroll;
            }
            g_draggingScroll = true;
            g_scrollDragStartY = yDip;
            g_scrollDragStartOffset = g_scrollY;
            SetCapture(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        return 0;
    }
    case WM_CAPTURECHANGED:
        if (g_draggingScroll) {
            g_draggingScroll = false;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_MOUSEMOVE: {
        float xDip = PxToDip(static_cast<float>(GET_X_LPARAM(lParam)));
        float yDip = PxToDip(static_cast<float>(GET_Y_LPARAM(lParam)));
        if (g_draggingScroll) {
            float viewH = std::max(1.0f, g_rcScrollTrack.bottom - g_rcScrollTrack.top);
            float contentH = static_cast<float>(g_filteredIndices.size()) * kRowH;
            float maxScroll = std::max(0.0f, contentH - viewH);
            float thumbH = g_rcScrollThumb.bottom - g_rcScrollThumb.top;
            float usableH = std::max(1.0f, viewH - thumbH);
            g_scrollY = std::clamp(g_scrollDragStartOffset + ((yDip - g_scrollDragStartY) / usableH) * maxScroll,
                                   0.0f, maxScroll);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        RECT rc = {};
        GetClientRect(hwnd, &rc);
        float hDip = PxToDip(static_cast<float>(rc.bottom - rc.top));
        float listBottom = g_multiSelectedIds.size() >= 2 ? (hDip - kMergeBarH) : hDip;

        bool newClose = PtInD2DRect(xDip, yDip, g_rcCloseBtn);
        bool newScroll = (g_rcScrollTrack.bottom > g_rcScrollTrack.top) && PtInD2DRect(xDip, yDip, g_rcScrollTrack);
        int newTab = -1;
        for (int i = 0; i < 6; ++i) {
            if (PtInD2DRect(xDip, yDip, g_tabRects[i])) { newTab = i; break; }
        }
        int newHover = -1;
        if (!newScroll && yDip >= kListTop && yDip < listBottom) {
            int row = static_cast<int>((yDip - kListTop + g_scrollY) / kRowH);
            if (row >= 0 && row < static_cast<int>(g_filteredIndices.size())) {
                newHover = row;
            }
        }
        if (newHover != g_hoverRow || newTab != g_hoverTab || newClose != g_hoverClose || newScroll != g_hoverScroll) {
            g_hoverRow = newHover;
            g_hoverTab = newTab;
            g_hoverClose = newClose;
            g_hoverScroll = newScroll;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        if (g_draggingScroll) {
            g_draggingScroll = false;
            ReleaseCapture();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        float xDip = PxToDip(static_cast<float>(GET_X_LPARAM(lParam)));
        float yDip = PxToDip(static_cast<float>(GET_Y_LPARAM(lParam)));
        RECT rc = {};
        GetClientRect(hwnd, &rc);
        float hDip = PxToDip(static_cast<float>(rc.bottom - rc.top));
        float listBottom = g_multiSelectedIds.size() >= 2 ? (hDip - kMergeBarH) : hDip;

        // 0. 右上角关闭按钮（直接销毁窗口释放渲染资源）
        if (PtInD2DRect(xDip, yDip, g_rcCloseBtn)) {
            HidePopup();
            return 0;
        }

        // 1. 右上角清空按钮
        if (PtInD2DRect(xDip, yDip, g_rcClearBtn)) {
            if (g_activeTab == FilterTab::Trash) {
                for (auto it = g_records.begin(); it != g_records.end();) {
                    if (it->deleted) {
                        DeleteRecordImageFile(*it);
                        it = g_records.erase(it);
                    } else {
                        ++it;
                    }
                }
            } else {
                for (auto& r : g_records) {
                    if (!r.deleted && !r.pinned) r.deleted = true;
                }
            }
            g_multiSelectedIds.clear();
            g_lastClickedRow = -1;
            SaveHistory();
            RebuildFiltered();
            g_scrollY = 0.0f;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        // 2. 分类标签切换
        for (int i = 0; i < 6; ++i) {
            if (PtInD2DRect(xDip, yDip, g_tabRects[i])) {
                g_activeTab = static_cast<FilterTab>(i);
                g_scrollY = 0.0f;
                g_selectedRow = 0;
                g_lastClickedRow = -1;
                g_multiSelectedIds.clear();
                RebuildFiltered();
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
        }

        // 3. 底部合并粘贴按钮
        if (g_multiSelectedIds.size() >= 2) {
            if (PtInD2DRect(xDip, yDip, g_rcMergeBtn)) {
                ExecuteMergePaste(true);
                return 0;
            }
            if (PtInD2DRect(xDip, yDip, g_rcCancelMergeBtn)) {
                g_multiSelectedIds.clear();
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
        }

        // 4. 列表项点击（支持 Ctrl 多选 / Shift 连选 / 单击恢复或自动粘贴）
        if (yDip >= kListTop && yDip < listBottom) {
            int row = static_cast<int>((yDip - kListTop + g_scrollY) / kRowH);
            if (row >= 0 && row < static_cast<int>(g_filteredIndices.size())) {
                size_t recIdx = g_filteredIndices[row];
                if (g_activeTab == FilterTab::Trash) {
                    g_records[recIdx].deleted = false;
                    SaveHistory();
                    RebuildFiltered();
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }

                bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                if (ctrl) {
                    ToggleMultiSelect(g_records[recIdx].id);
                    g_lastClickedRow = row;
                    InvalidateRect(hwnd, nullptr, FALSE);
                } else if (shift && g_lastClickedRow >= 0 &&
                           g_lastClickedRow < static_cast<int>(g_filteredIndices.size())) {
                    int lo = std::max(0, std::min(g_lastClickedRow, row));
                    int hi = std::min(static_cast<int>(g_filteredIndices.size()) - 1, std::max(g_lastClickedRow, row));
                    for (int r = lo; r <= hi; ++r) {
                        uint64_t id = g_records[g_filteredIndices[r]].id;
                        if (FindMultiSelectOrder(id) == 0) g_multiSelectedIds.push_back(id);
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                } else {
                    g_lastClickedRow = row;
                    PasteRecord(g_records[recIdx], true);
                }
            }
        }
        return 0;
    }
    case WM_RBUTTONUP: {
        float yDip = PxToDip(static_cast<float>(GET_Y_LPARAM(lParam)));
        if (yDip < kListTop) return 0;
        int row = static_cast<int>((yDip - kListTop + g_scrollY) / kRowH);
        if (row < 0 || row >= static_cast<int>(g_filteredIndices.size())) return 0;
        size_t initIdx = g_filteredIndices[row];
        if (initIdx >= g_records.size()) return 0;
        // 仅记录唯一 ID，防止菜单等待期间新复制导致 g_records 下标错位或越界
        uint64_t targetRecId = g_records[initIdx].id;
        bool wasPinned = g_records[initIdx].pinned;

        HMENU hMenu = CreatePopupMenu();
        if (g_activeTab == FilterTab::Trash) {
            AppendMenuW(hMenu, MF_STRING, 10, L"从回收站恢复");
            AppendMenuW(hMenu, MF_STRING, 11, L"彻底永久删除");
        } else {
            AppendMenuW(hMenu, MF_STRING, 1, L"粘贴到原窗口");
            AppendMenuW(hMenu, MF_STRING, 2, L"仅复制到剪贴板");
            AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(hMenu, MF_STRING, 3, wasPinned ? L"取消置顶" : L"置顶此条");
            AppendMenuW(hMenu, MF_STRING, 4, FindMultiSelectOrder(targetRecId) > 0
                                                 ? L"移出多选合并" : L"加入多选合并 (Ctrl+点击)");
            AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(hMenu, MF_STRING, 5, L"移入回收站");
        }

        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ClientToScreen(hwnd, &pt);
        UINT cmd = TrackPopupMenu(hMenu, TPM_RETURNCMD, pt.x, pt.y, 0, hwnd, nullptr);
        DestroyMenu(hMenu);
        if (cmd == 0) return 0;

        // 菜单返回后按 ID 重新查找最新下标
        int foundIdx = -1;
        for (size_t i = 0; i < g_records.size(); ++i) {
            if (g_records[i].id == targetRecId) { foundIdx = static_cast<int>(i); break; }
        }
        if (foundIdx < 0) return 0;
        size_t recIdx = static_cast<size_t>(foundIdx);

        if (cmd == 1) PasteRecord(g_records[recIdx], true);
        else if (cmd == 2) PasteRecord(g_records[recIdx], false);
        else if (cmd == 3) {
            g_records[recIdx].pinned = !g_records[recIdx].pinned;
            SaveHistory();
            RebuildFiltered();
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (cmd == 4) {
            ToggleMultiSelect(targetRecId);
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (cmd == 5) {
            g_records[recIdx].deleted = true;
            g_records[recIdx].pinned = false;
            SaveHistory();
            RebuildFiltered();
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (cmd == 10) {
            g_records[recIdx].deleted = false;
            SaveHistory();
            RebuildFiltered();
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (cmd == 11) {
            DeleteRecordImageFile(g_records[recIdx]);
            g_records.erase(g_records.begin() + recIdx);
            SaveHistory();
            RebuildFiltered();
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_MOUSEWHEEL: {
        int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        g_scrollY += (static_cast<float>(-delta) / 120.0f) * kRowH;
        RECT rc = {};
        GetClientRect(hwnd, &rc);
        float hDip = PxToDip(static_cast<float>(rc.bottom - rc.top));
        float listBottom = g_multiSelectedIds.size() >= 2 ? (hDip - kMergeBarH) : hDip;
        float viewH = std::max(1.0f, listBottom - kListTop);
        float maxScroll = std::max(0.0f, static_cast<float>(g_filteredIndices.size()) * kRowH - viewH);
        if (g_scrollY < 0.0f) g_scrollY = 0.0f;
        if (g_scrollY > maxScroll) g_scrollY = maxScroll;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_COMMAND: {
        if (LOWORD(wParam) == kSearchId && HIWORD(wParam) == EN_CHANGE && g_searchHwnd) {
            int len = GetWindowTextLengthW(g_searchHwnd);
            std::wstring text(len, L'\0');
            if (len > 0) GetWindowTextW(g_searchHwnd, &text[0], len + 1);
            g_filterText = text;
            g_scrollY = 0.0f;
            g_selectedRow = 0;
            RebuildFiltered();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        break;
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
        if (g_searchHwnd) {
            if (g_searchFont) DeleteObject(g_searchFont);
            g_searchFont = CreateFontW(-MulDiv(9, static_cast<int>(g_dpi), 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                       CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
            SendMessageW(g_searchHwnd, WM_SETFONT, reinterpret_cast<WPARAM>(g_searchFont), TRUE);
            MoveWindow(g_searchHwnd,
                       static_cast<int>(DipToPx(10.0f)),
                       static_cast<int>(DipToPx(kHeaderH + 5.0f)),
                       static_cast<int>(DipToPx(kPopupW - 20.0f)),
                       static_cast<int>(DipToPx(24.0f)), TRUE);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case SONIC_PLUGIN_MSG_APPEARANCE_CHANGED:
        g_isDark = (wParam != 0);
        g_alpha = static_cast<uint8_t>(lParam < 60 ? 60 : (lParam > 255 ? 255 : lParam));
        ApplyClipAppearance(hwnd);
        return 0;
    case WM_CTLCOLOREDIT: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        ClipPalette pal = GetClipPalette();
        COLORREF bgCol = RGB((pal.editBg >> 16) & 0xFF, (pal.editBg >> 8) & 0xFF, pal.editBg & 0xFF);
        COLORREF fgCol = RGB((pal.textPrimary >> 16) & 0xFF, (pal.textPrimary >> 8) & 0xFF, pal.textPrimary & 0xFF);
        SetBkColor(hdc, bgCol);
        SetTextColor(hdc, fgCol);
        if (!g_searchBgBrush) g_searchBgBrush = CreateSolidBrush(bgCol);
        return reinterpret_cast<LRESULT>(g_searchBgBrush);
    }
    case WM_CLOSE:
        HidePopup();
        return 0;
    case WM_DESTROY:
        if (hwnd == g_popupHwnd) {
            g_popupHwnd = nullptr;
            g_searchHwnd = nullptr;
            ReleasePopupResources();
            if (g_host.SetPopupActive) {
                g_host.SetPopupActive(FALSE);
            }
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void ShowOrTogglePopup(HWND hostHwnd, const RECT* anchorScreen) {
    if (g_popupHwnd && IsWindowVisible(g_popupHwnd)) {
        HidePopup();
        return;
    }

    // 记录唤出前的真实前台窗口，用于一键自动回贴 Ctrl+V
    HWND fg = GetForegroundWindow();
    if (fg && fg != g_popupHwnd) {
        g_prevForegroundHwnd = fg;
    }

    HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
    g_dpi = 96;
    if (hUser32) {
        using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
        auto fn = reinterpret_cast<GetDpiForWindowFn>(GetProcAddress(hUser32, "GetDpiForWindow"));
        HWND dpiRef = (g_popupHwnd && IsWindow(g_popupHwnd)) ? g_popupHwnd : (hostHwnd ? hostHwnd : fg);
        if (fn && dpiRef) g_dpi = std::max<UINT>(96, fn(dpiRef));
    }

    int wPx = static_cast<int>(std::round(DipToPx(kPopupW)));
    int hPx = static_cast<int>(std::round(DipToPx(kPopupH)));

    if (!g_popupHwnd) {
        WNDCLASSEXW wc = {};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = PopupWndProc;
        wc.hInstance = g_hInst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kPopupClass;
        RegisterClassExW(&wc);

        SyncClipAppearanceFromHost();
        g_popupHwnd = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED,
            kPopupClass, L"剪切板",
            WS_POPUP | WS_CLIPCHILDREN,
            0, 0, wPx, hPx,
            nullptr, nullptr, g_hInst, nullptr);
        if (g_popupHwnd) {
            // 先设为全透明，待首帧 D2D 绘制完毕后再瞬间显现，彻底消除黑框闪烁
            SetLayeredWindowAttributes(g_popupHwnd, 0, 0, LWA_ALPHA);
        }

        MARGINS m = { 1, 1, 1, 1 };
        DwmExtendFrameIntoClientArea(g_popupHwnd, &m);
        DWORD corner = DWMWCP_ROUND;
        DwmSetWindowAttribute(g_popupHwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));

        g_searchHwnd = CreateWindowExW(
            WS_EX_CLIENTEDGE, L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
            static_cast<int>(DipToPx(10.0f)),
            static_cast<int>(DipToPx(kHeaderH + 5.0f)),
            wPx - static_cast<int>(DipToPx(20.0f)),
            static_cast<int>(DipToPx(24.0f)),
            g_popupHwnd,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(kSearchId)),
            g_hInst, nullptr);

        g_origSearchProc = reinterpret_cast<WNDPROC>(
            SetWindowLongPtrW(g_searchHwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(SearchEditSubclassProc)));

        g_searchFont = CreateFontW(-MulDiv(9, static_cast<int>(g_dpi), 72), 0, 0, 0, FW_NORMAL,
                                   FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                   CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS,
                                   L"Microsoft YaHei UI");
        SendMessageW(g_searchHwnd, WM_SETFONT, reinterpret_cast<WPARAM>(g_searchFont), TRUE);
        SendMessageW(g_searchHwnd, EM_SETCUEBANNER, TRUE,
                     reinterpret_cast<LPARAM>(L"搜索内容或来源应用... (Alt+1~9瞬贴 / Ctrl多选合并)"));
    }

    int x = 0, y = 0;
    if (anchorScreen) {
        x = anchorScreen->left;
        y = anchorScreen->top - hPx - static_cast<int>(DipToPx(6.0f));
    } else {
        POINT pt = {};
        GetCursorPos(&pt);
        x = pt.x - wPx / 2;
        y = pt.y - hPx / 2;
    }

    POINT refPt = { x, y };
    HMONITOR hMon = MonitorFromPoint(refPt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { sizeof(mi) };
    if (GetMonitorInfoW(hMon, &mi)) {
        if (x + wPx > mi.rcWork.right) x = mi.rcWork.right - wPx - 6;
        if (x < mi.rcWork.left) x = mi.rcWork.left + 6;
        if (y < mi.rcWork.top) y = mi.rcWork.top + 6;
        if (y + hPx > mi.rcWork.bottom) y = mi.rcWork.bottom - hPx - 6;
    }

    g_filterText.clear();
    if (g_searchHwnd) SetWindowTextW(g_searchHwnd, L"");
    g_scrollY = 0.0f;
    g_hoverRow = -1;
    g_selectedRow = 0;
    g_multiSelectedIds.clear();
    RebuildFiltered();

    if (g_host.SetPopupActive) g_host.SetPopupActive(TRUE);
    EnsurePopupD2D(g_popupHwnd);
    SetWindowPos(g_popupHwnd, HWND_TOPMOST, x, y, wPx, hPx, SWP_SHOWWINDOW);
    InvalidateRect(g_popupHwnd, nullptr, FALSE);
    UpdateWindow(g_popupHwnd);
    SetLayeredWindowAttributes(g_popupHwnd, 0, g_alpha, LWA_ALPHA);
    SetForegroundWindow(g_popupHwnd);
    if (g_searchHwnd) SetFocus(g_searchHwnd);
}

BOOL WINAPI PluginOnLoad(const SonicHostAPI* host) {
    if (!host || host->apiVersion != SONIC_PLUGIN_API_VERSION) return FALSE;
    g_host = *host;
    EnsureWic();
    // 预热 D2D / DWrite 工厂，消除首次弹窗时的工厂初始化延迟
    if (!g_d2dFactory) {
        D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, g_d2dFactory.GetAddressOf());
    }
    if (!g_dwriteFactory) {
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                            reinterpret_cast<IUnknown**>(g_dwriteFactory.GetAddressOf()));
    }
    LoadHistory();

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = ListenerWndProc;
    wc.hInstance = g_hInst;
    wc.lpszClassName = kListenerClass;
    RegisterClassExW(&wc);

    g_listenerHwnd = CreateWindowExW(0, kListenerClass, L"", 0, 0, 0, 0, 0,
                                     HWND_MESSAGE, nullptr, g_hInst, nullptr);
    if (g_listenerHwnd) {
        AddClipboardFormatListener(g_listenerHwnd);
    }
    return TRUE;
}

void WINAPI PluginOnUnload() {
    HidePopup();
    if (g_listenerHwnd) {
        RemoveClipboardFormatListener(g_listenerHwnd);
        DestroyWindow(g_listenerHwnd);
        g_listenerHwnd = nullptr;
    }
    if (g_popupHwnd) {
        DestroyWindow(g_popupHwnd);
        g_popupHwnd = nullptr;
        g_searchHwnd = nullptr;
    }
    if (g_searchFont) {
        DeleteObject(g_searchFont);
        g_searchFont = nullptr;
    }
    if (g_searchBgBrush) {
        DeleteObject(g_searchBgBrush);
        g_searchBgBrush = nullptr;
    }
    g_thumbCache.clear();
    g_brush.Reset();
    g_rt.Reset();
    g_fmtTitle.Reset();
    g_fmtBody.Reset();
    g_fmtMeta.Reset();
    g_fmtTab.Reset();
    g_fmtBadge.Reset();
    g_dwriteFactory.Reset();
    g_d2dFactory.Reset();
    g_wicFactory.Reset();

    UnregisterClassW(kListenerClass, g_hInst);
    UnregisterClassW(kPopupClass, g_hInst);
}

void WINAPI PluginOnClick(HWND hostHwnd, RECT anchorRect) {
    ShowOrTogglePopup(hostHwnd, &anchorRect);
}

void WINAPI PluginOnToggle(HWND hostHwnd) {
    ShowOrTogglePopup(hostHwnd, nullptr);
}

const SonicPluginAPI g_api = {
    SONIC_PLUGIN_API_VERSION,
    L"clipboard_history",
    L"剪切板",
    L"参考 Tools3000：分类筛选、图片/文件支持、回收站后悔药、Alt+1~9瞬贴、Ctrl多选合并粘贴",
    L"1.1.0",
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
