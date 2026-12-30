#include "ContentSearchEngine.h"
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
#include <shobjidl.h>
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
constexpr const wchar_t* kIdleWndClass = L"YGFileQuickSearchIdleWnd";
constexpr int kSearchEditId = 3101;
constexpr UINT_PTR kTimerSearchDebounce = 1;
constexpr UINT_PTR kTimerIdleTrim = 202;
constexpr UINT kMsgIndexUpdated = WM_APP + 51;
constexpr UINT kMsgContentUpdated = WM_APP + 53;

constexpr float kDefaultW = 800.0f;
constexpr float kDefaultH = 550.0f;
constexpr float kMinW = 580.0f;
constexpr float kMinH = 390.0f;
constexpr float kTitleH = 38.0f;
constexpr float kSearchBarH = 44.0f;
constexpr float kTabBarH = 32.0f;
constexpr float kColHeaderH = 28.0f;
constexpr float kStatusBarH = 28.0f;
constexpr float kRowH = 32.0f;
constexpr float kPreviewW = 280.0f;

enum class SearchMode : int {
    FileName = 0,
    DocContent = 1
};

HINSTANCE g_hInst = nullptr;
SonicHostAPI g_host = {};
fqs::FileIndexEngine g_engine;
fqs::ContentSearchEngine g_contentEngine;

HWND g_idleHwnd = nullptr; // 负责 30 秒空闲温和瘦身定时器（不阻塞开窗）
HWND g_hwnd = nullptr;
HWND g_editHwnd = nullptr;
WNDPROC g_origEditProc = nullptr;
HFONT g_editFont = nullptr;
HBRUSH g_editBgBrush = nullptr;
UINT g_dpi = 96;
bool g_isDark = false;
uint8_t g_alpha = 255;

// 文件对话框快跳目标句柄（呼出前检测到前台是 #32770 打开/另存为对话框时记录）
HWND g_targetFileDialog = nullptr;

// 搜索模式与查询状态
SearchMode g_mode = SearchMode::FileName;
std::wstring g_queryText;
std::wstring g_fileQueryText;
std::wstring g_docQueryText;
bool g_suppressEditChange = false;
std::wstring g_contentRootDir;
fqs::FilterMode g_filterMode = fqs::FilterMode::All;
bool g_useRegex = false;
fqs::SortColumn g_sortCol = fqs::SortColumn::Name;
bool g_sortAsc = true;
bool g_hasManualSort = false;
std::atomic<uint64_t> g_searchGen{ 0 };
std::vector<fqs::SearchHit> g_hits;
double g_lastSearchMs = 0.0;

// 文档内容搜结果
std::vector<fqs::ContentHit> g_contentHits;
fqs::ContentSearchStats g_contentStats;

// 列表滚动与交互状态
float g_scrollY = 0.0f;
int g_selectedRow = 0;
int g_hoverRow = -1;
int g_hoverTab = -1;
bool g_hoverClose = false;
bool g_hoverRebuild = false;
bool g_hoverAdminChk = false;
bool g_hoverRegex = false;
bool g_hoverPreviewBtn = false;
bool g_hoverBrowseDir = false;
bool g_hoverRunContent = false;

// 管理员临时提权 MFT 建索偏好（持久化到插件数据目录，与主程序零耦合）
std::atomic<bool> g_useAdminMft{ false };
bool g_adminMftTriggeredThisSession = false;
std::atomic<bool> g_adminBuildRunning{ false };
std::atomic<HWND> g_hwndAtomic{ nullptr };
HANDLE g_adminCancelEvent = nullptr;
std::thread g_adminBuildThread;

// 预览面板状态（QuickLook 轻量预览）
bool g_previewOpen = false;
std::wstring g_previewPath;
std::wstring g_previewText;
ComPtr<ID2D1Bitmap> g_previewImage;

// 点击区域缓存（DIP）
D2D1_RECT_F g_rcModeFile = {};
D2D1_RECT_F g_rcModeDoc = {};
D2D1_RECT_F g_rcCloseBtn = {};
D2D1_RECT_F g_rcRebuildBtn = {};
D2D1_RECT_F g_rcAdminChk = {};
D2D1_RECT_F g_rcPreviewToggle = {};
D2D1_RECT_F g_rcRegexBtn = {};
D2D1_RECT_F g_rcBrowseDirBtn = {};
D2D1_RECT_F g_rcRunContentBtn = {};
D2D1_RECT_F g_tabRects[8] = {};
D2D1_RECT_F g_colRects[4] = {};
D2D1_RECT_F g_rcScrollTrack = {};
D2D1_RECT_F g_rcScrollThumb = {};
bool g_draggingScroll = false;
bool g_hoverScroll = false;
float g_scrollDragStartY = 0.0f;
float g_scrollDragStartOffset = 0.0f;

// D2D / WIC / 图标缓存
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
std::unordered_map<std::wstring, HICON> g_extHIconCache;         // 跨窗口复用，避免重复调 SHGetFileInfoW
std::unordered_map<std::wstring, ComPtr<ID2D1Bitmap>> g_extIconCache;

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

D2D1_COLOR_F Hex(uint32_t rgb, float a = 1.0f) {
    return D2D1::ColorF(
        static_cast<float>((rgb >> 16) & 0xFF) / 255.0f,
        static_cast<float>((rgb >> 8) & 0xFF) / 255.0f,
        static_cast<float>(rgb & 0xFF) / 255.0f, a);
}

float PxToDip(float px) { return px * (96.0f / static_cast<float>(g_dpi)); }
float DipToPx(float dip) { return dip * (static_cast<float>(g_dpi) / 96.0f); }
UINT QueryHwndDpi(HWND hwnd, UINT fallback = 96) {
    if (!hwnd || !IsWindow(hwnd)) return fallback;
    if (HMODULE hUser32 = GetModuleHandleW(L"user32.dll")) {
        using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
        auto fn = reinterpret_cast<GetDpiForWindowFn>(GetProcAddress(hUser32, "GetDpiForWindow"));
        if (fn) return std::max<UINT>(96, fn(hwnd));
    }
    return fallback;
}
bool PtInRectF(float x, float y, const D2D1_RECT_F& r) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}
float ListTopDip() { return kTitleH + kSearchBarH + kTabBarH + kColHeaderH; }

size_t CurrentResultCount() {
    return (g_mode == SearchMode::FileName) ? g_hits.size() : g_contentHits.size();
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
    if (!(ex & WS_EX_LAYERED)) SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex | WS_EX_LAYERED);
    SetLayeredWindowAttributes(hwnd, 0, g_alpha, LWA_ALPHA);
    if (g_editBgBrush) { DeleteObject(g_editBgBrush); g_editBgBrush = nullptr; }
    InvalidateRect(hwnd, nullptr, TRUE);
    if (g_editHwnd && IsWindow(g_editHwnd)) InvalidateRect(g_editHwnd, nullptr, TRUE);
}

bool EnsureWic() {
    if (g_wicFactory) return true;
    return SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&g_wicFactory)));
}

std::wstring GetPluginDataSubDir() {
    if (!g_host.GetDataDir) return L"";
    wchar_t buf[MAX_PATH] = {};
    uint32_t len = g_host.GetDataDir(buf, MAX_PATH);
    if (len == 0) return L"";
    std::wstring sub = std::wstring(buf, len) + L"\\plugins";
    CreateDirectoryW(sub.c_str(), nullptr);
    sub += L"\\file_quick_search";
    CreateDirectoryW(sub.c_str(), nullptr);
    return sub;
}

std::wstring GetNormalSnapshotPath() {
    std::wstring dir = GetPluginDataSubDir();
    return dir.empty() ? L"" : (dir + L"\\index_normal.bin");
}

std::wstring GetMftSnapshotPath() {
    std::wstring dir = GetPluginDataSubDir();
    return dir.empty() ? L"" : (dir + L"\\index_mft.bin");
}

std::wstring GetPrefsFilePath() {
    std::wstring dir = GetPluginDataSubDir();
    return dir.empty() ? L"" : (dir + L"\\file_quick_search_prefs.dat");
}

// 兼容迁移旧版单文件 index.bin：根据头部 usedMft 标志自动归位到 index_mft.bin 或 index_normal.bin
void MigrateLegacySnapshotIfNeeded() {
    std::wstring dir = GetPluginDataSubDir();
    if (dir.empty()) return;
    std::wstring oldPath = dir + L"\\index.bin";
    HANDLE h = CreateFileW(oldPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    uint32_t hdr[3] = {};
    DWORD rd = 0;
    BOOL ok = ReadFile(h, hdr, sizeof(hdr), &rd, nullptr) && rd == sizeof(hdr);
    CloseHandle(h);
    if (!ok) return;
    std::wstring target = (hdr[2] != 0) ? GetMftSnapshotPath() : GetNormalSnapshotPath();
    if (!target.empty() && GetFileAttributesW(target.c_str()) == INVALID_FILE_ATTRIBUTES) {
        MoveFileExW(oldPath.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
}

void EnsureDefaultContentDir() {
    if (!g_contentRootDir.empty()) return;
    PWSTR p = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &p)) && p) {
        g_contentRootDir = p;
        CoTaskMemFree(p);
    } else if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &p)) && p) {
        g_contentRootDir = p;
        CoTaskMemFree(p);
    }
}

// ==================== 文件对话框快跳（#32770 打开/另存为弹窗识别与跳转） ====================

HWND FindFileDialogEditControl(HWND dlg) {
    if (!dlg || !IsWindow(dlg)) return nullptr;
    HWND comboEx = FindWindowExW(dlg, nullptr, L"ComboBoxEx32", nullptr);
    if (comboEx) {
        HWND combo = FindWindowExW(comboEx, nullptr, L"ComboBox", nullptr);
        if (combo) {
            HWND ed = FindWindowExW(combo, nullptr, L"Edit", nullptr);
            if (ed) return ed;
        }
    }
    HWND ed = GetDlgItem(dlg, 1148);
    if (ed && IsWindow(ed)) {
        wchar_t cls[32] = {};
        GetClassNameW(ed, cls, _countof(cls));
        if (_wcsicmp(cls, L"Edit") == 0) return ed;
        HWND sub = FindWindowExW(ed, nullptr, L"ComboBox", nullptr);
        if (sub) {
            HWND subEd = FindWindowExW(sub, nullptr, L"Edit", nullptr);
            if (subEd) return subEd;
        }
    }
    ed = GetDlgItem(dlg, 1152);
    if (ed && IsWindow(ed)) return ed;
    return nullptr;
}

bool IsSystemFileDialog(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd)) return false;
    wchar_t cls[64] = {};
    if (GetClassNameW(hwnd, cls, _countof(cls)) == 0) return false;
    if (wcscmp(cls, L"#32770") != 0) return false;
    return FindFileDialogEditControl(hwnd) != nullptr;
}

void CloseSearchWindow();

bool JumpToTargetFileDialog(const std::wstring& targetPath) {
    HWND dlg = g_targetFileDialog;
    if (!dlg || !IsWindow(dlg)) return false;
    HWND edit = FindFileDialogEditControl(dlg);
    if (!edit) return false;

    CloseSearchWindow();
    SetForegroundWindow(dlg);
    Sleep(30);
    SendMessageW(edit, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(targetPath.c_str()));
    // 触发文件对话框的“确定/打开”按钮完成目录跳转或文件选中
    HWND okBtn = GetDlgItem(dlg, IDOK);
    if (okBtn && IsWindow(okBtn)) {
        PostMessageW(dlg, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), reinterpret_cast<LPARAM>(okBtn));
    } else {
        PostMessageW(edit, WM_KEYDOWN, VK_RETURN, 0);
        PostMessageW(edit, WM_KEYUP, VK_RETURN, 0);
    }
    return true;
}

bool BrowseFolderDialog(HWND owner, std::wstring& outPath) {
    ComPtr<IFileDialog> pfd;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&pfd)))) {
        return false;
    }
    DWORD opts = 0;
    pfd->GetOptions(&opts);
    pfd->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    pfd->SetTitle(L"选择要搜索文档内容的文件夹");
    if (SUCCEEDED(pfd->Show(owner))) {
        ComPtr<IShellItem> item;
        if (SUCCEEDED(pfd->GetResult(&item))) {
            PWSTR p = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) {
                outPath = p;
                CoTaskMemFree(p);
                return true;
            }
        }
    }
    return false;
}

// ==================== 文件操作与剪贴板 ====================

bool CopyTextToClipboard(const std::wstring& text) {
    if (!OpenClipboard(g_hwnd)) return false;
    EmptyClipboard();
    size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!hMem) { CloseClipboard(); return false; }
    void* ptr = GlobalLock(hMem);
    if (ptr) { std::memcpy(ptr, text.c_str(), bytes); GlobalUnlock(hMem); }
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

bool GetSelectedItemPaths(std::wstring& outFull, std::wstring& outDir, bool& outIsDir) {
    if (g_mode == SearchMode::FileName) {
        if (g_selectedRow < 0 || g_selectedRow >= static_cast<int>(g_hits.size())) return false;
        outFull = g_hits[g_selectedRow].fullPath;
        outDir = g_hits[g_selectedRow].dirPath;
        outIsDir = g_hits[g_selectedRow].isDir;
        return true;
    }
    if (g_selectedRow < 0 || g_selectedRow >= static_cast<int>(g_contentHits.size())) return false;
    outFull = g_contentHits[g_selectedRow].fullPath;
    outDir = g_contentHits[g_selectedRow].dirPath;
    outIsDir = false;
    return true;
}

void OpenSelectedItem(bool revealInFolder, bool runAsAdmin = false) {
    std::wstring full, dir;
    bool isDir = false;
    if (!GetSelectedItemPaths(full, dir, isDir)) return;

    // 记录打开/定位次数，驱动空搜索常用文件置顶（对齐 Everything Run Count）
    g_engine.RecordOpen(full);

    // 文件对话框快跳模式：按 Enter 直接跳转到打开/另存为对话框
    if (!revealInFolder && !runAsAdmin && g_targetFileDialog && IsWindow(g_targetFileDialog)) {
        if (JumpToTargetFileDialog(full)) return;
    }

    if (revealInFolder) {
        std::wstring param = L"/select,\"" + full + L"\"";
        ShellExecuteW(nullptr, L"open", L"explorer.exe", param.c_str(), nullptr, SW_SHOWNORMAL);
    } else {
        ShellExecuteW(nullptr, runAsAdmin ? L"runas" : L"open",
                      full.c_str(), nullptr, isDir ? nullptr : dir.c_str(), SW_SHOWNORMAL);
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

    if (g_mode == SearchMode::DocContent) {
        if (g_selectedRow < 0 || g_selectedRow >= static_cast<int>(g_contentHits.size())) return;
        const auto& h = g_contentHits[g_selectedRow];
        g_previewPath = h.fullPath;
        g_previewText = L"文档：" + h.name + L"\r\n位置：" + h.dirPath +
                        (h.lineNumber > 0 ? (L"\r\n命中行：第 " + std::to_wstring(h.lineNumber) + L" 行") : L"") +
                        L"\r\n\r\n命中片段：\r\n" + h.snippet;
        return;
    }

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
        if (g_previewText.empty()) g_previewText = L"(空文件或无法以 UTF-8 预览)";
        return;
    }

    g_previewText = L"名称：" + hit.name + L"\r\n大小：" + hit.sizeText +
                    L"\r\n修改时间：" + hit.timeText + L"\r\n路径：\r\n" + hit.dirPath;
}

// ==================== 搜索执行与排序 ====================

void ApplyManualSort() {
    if (!g_hasManualSort || g_hits.size() <= 1) return;
    if (g_sortCol == fqs::SortColumn::Size || g_sortCol == fqs::SortColumn::Modified) {
        size_t limit = std::min<size_t>(g_hits.size(), 600);
        for (size_t i = 0; i < limit; ++i) fqs::FileIndexEngine::EnsureHitMetadata(g_hits[i]);
    }
    std::stable_sort(g_hits.begin(), g_hits.end(), [](const fqs::SearchHit& a, const fqs::SearchHit& b) {
        int cmp = 0;
        switch (g_sortCol) {
        case fqs::SortColumn::Name: cmp = _wcsicmp(a.name.c_str(), b.name.c_str()); break;
        case fqs::SortColumn::Path: cmp = _wcsicmp(a.dirPath.c_str(), b.dirPath.c_str()); break;
        case fqs::SortColumn::Size: cmp = (a.fileSize < b.fileSize) ? -1 : (a.fileSize > b.fileSize ? 1 : 0); break;
        case fqs::SortColumn::Modified: cmp = CompareFileTime(&a.lastWriteTime, &b.lastWriteTime); break;
        }
        return g_sortAsc ? (cmp < 0) : (cmp > 0);
    });
}

void RunSearchNow() {
    if (g_mode == SearchMode::DocContent) {
        EnsureDefaultContentDir();
        g_contentEngine.StartSearch(g_contentRootDir, g_queryText, g_useRegex, []() {
            HWND h = g_hwnd;
            if (h && IsWindow(h)) PostMessageW(h, kMsgContentUpdated, 0, 0);
        });
        return;
    }

    uint64_t gen = g_searchGen.fetch_add(1) + 1;
    g_engine.Search(g_queryText, g_filterMode, g_useRegex, gen, g_searchGen, g_hits, g_lastSearchMs, 1500);
    if (g_hasManualSort) ApplyManualSort();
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

// ==================== Direct2D 资源与跨窗复用的 HICON 缓存 ====================

void ReleaseWindowD2DResources() {
    g_extIconCache.clear();
    g_previewImage.Reset();
    g_brush.Reset();
    g_rt.Reset();
}

void ReleaseWindowGdiResources() {
    if (g_editFont) { DeleteObject(g_editFont); g_editFont = nullptr; }
    if (g_editBgBrush) { DeleteObject(g_editBgBrush); g_editBgBrush = nullptr; }
}

void CloseSearchWindow() {
    HWND h = g_hwnd;
    // 先立即隐藏窗口提升关窗响应感，再安全停止后台内容搜索线程，随后销毁窗口（期间 g_origEditProc 仍有效）
    if (h && IsWindow(h)) ShowWindow(h, SW_HIDE);
    g_contentEngine.Stop();
    g_hwnd = nullptr;
    g_hwndAtomic.store(nullptr);
    g_editHwnd = nullptr;
    g_targetFileDialog = nullptr;
    g_hits.clear();
    g_hits.shrink_to_fit();
    g_contentHits.clear();
    g_previewOpen = false;
    g_draggingScroll = false;
    g_hoverScroll = false;
    g_rcScrollTrack = {};
    g_rcScrollThumb = {};
    g_previewText.clear();
    g_previewPath.clear();
    if (h && IsWindow(h)) DestroyWindow(h);
    g_origEditProc = nullptr;
    ReleaseWindowD2DResources();
    ReleaseWindowGdiResources();
    // 延迟 30 秒空闲再温和修剪工作集，确保连续开关窗口 <15ms 秒弹（规则第 13 条）
    if (g_idleHwnd && IsWindow(g_idleHwnd)) {
        SetTimer(g_idleHwnd, kTimerIdleTrim, 30000, nullptr);
    }
    if (g_host.SetPopupActive) g_host.SetPopupActive(FALSE);
}

bool EnsureD2D(HWND hwnd) {
    if (g_rt) return true;
    if (!g_d2dFactory) {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, g_d2dFactory.GetAddressOf()))) return false;
    }
    if (!g_dwriteFactory) {
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(g_dwriteFactory.GetAddressOf())))) return false;
    }
    if (!g_fmtTitle) {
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
        makeFmt(13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_WORD_WRAPPING_NO_WRAP, g_fmtTitle);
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

ID2D1Bitmap* GetExtSmallIcon(const std::wstring& name, bool isDir) {
    if (!g_rt || !EnsureWic()) return nullptr;
    std::wstring key = isDir ? L"<dir>" : (L"." + GetLowerExt(name));
    auto it = g_extIconCache.find(key);
    if (it != g_extIconCache.end()) return it->second.Get();

    HICON hIcon = nullptr;
    auto hiIt = g_extHIconCache.find(key);
    if (hiIt != g_extHIconCache.end()) {
        hIcon = hiIt->second;
    } else {
        SHFILEINFOW sfi = {};
        DWORD attrs = isDir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
        std::wstring probe = isDir ? L"folder" : (L"file" + key);
        if (SHGetFileInfoW(probe.c_str(), attrs, &sfi, sizeof(sfi),
                           SHGFI_ICON | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES) && sfi.hIcon) {
            hIcon = sfi.hIcon;
            if (g_extHIconCache.size() < 64) {
                g_extHIconCache[key] = hIcon;
            }
        }
    }
    if (!hIcon) {
        g_extIconCache[key] = nullptr;
        return nullptr;
    }

    ComPtr<IWICBitmap> wicBmp;
    ComPtr<IWICFormatConverter> conv;
    ComPtr<ID2D1Bitmap> d2dBmp;
    if (SUCCEEDED(g_wicFactory->CreateBitmapFromHICON(hIcon, &wicBmp)) &&
        SUCCEEDED(g_wicFactory->CreateFormatConverter(&conv)) &&
        SUCCEEDED(conv->Initialize(wicBmp.Get(), GUID_WICPixelFormat32bppPBGRA,
                                   WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeMedianCut))) {
        g_rt->CreateBitmapFromWicBitmap(conv.Get(), nullptr, &d2dBmp);
    }
    if (g_extHIconCache.find(key) == g_extHIconCache.end()) {
        DestroyIcon(hIcon);
    }
    if (d2dBmp) {
        ID2D1Bitmap* raw = d2dBmp.Get();
        g_extIconCache[key] = std::move(d2dBmp);
        return raw;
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
    if (!EnsureD2D(hwnd)) { EndPaint(hwnd, &ps); return; }

    RECT rc = {};
    GetClientRect(hwnd, &rc);
    float w = PxToDip(static_cast<float>(rc.right - rc.left));
    float h = PxToDip(static_cast<float>(rc.bottom - rc.top));
    float listRight = (g_previewOpen && w > 560.0f) ? (w - kPreviewW) : w;
    float listTop = ListTopDip();
    float listBottom = h - kStatusBarH;

    FqsPalette pal = GetFqsPalette();
    g_rt->BeginDraw();
    g_rt->Clear(Hex(pal.bg));

    // 1. 顶部标题栏 + 模式切换（文件名快搜 | 文档内容搜）
    g_brush->SetColor(Hex(pal.headerBg));
    g_rt->FillRectangle(D2D1::RectF(0, 0, w, kTitleH), g_brush.Get());
    g_brush->SetColor(Hex(pal.border));
    g_rt->DrawLine(D2D1::Point2F(0, kTitleH - 0.5f), D2D1::Point2F(w, kTitleH - 0.5f), g_brush.Get(), 1.0f);

    g_rcModeFile = D2D1::RectF(12, 6, 98, kTitleH - 6);
    g_rcModeDoc = D2D1::RectF(104, 6, 212, kTitleH - 6);
    bool isFileMode = (g_mode == SearchMode::FileName);
    g_brush->SetColor(Hex(isFileMode ? pal.tabActiveBg : pal.headerBg));
    g_rt->FillRoundedRectangle(D2D1::RoundedRect(g_rcModeFile, 6, 6), g_brush.Get());
    g_brush->SetColor(Hex(isFileMode ? pal.accent : pal.textMuted));
    g_rt->DrawTextW(L"文件名快搜", 5, g_fmtCenter.Get(), g_rcModeFile, g_brush.Get());

    g_brush->SetColor(Hex(!isFileMode ? pal.tabActiveBg : pal.headerBg));
    g_rt->FillRoundedRectangle(D2D1::RoundedRect(g_rcModeDoc, 6, 6), g_brush.Get());
    g_brush->SetColor(Hex(!isFileMode ? pal.accent : pal.textMuted));
    g_rt->DrawTextW(L"文档内容快搜", 6, g_fmtCenter.Get(), g_rcModeDoc, g_brush.Get());

    // 文件对话框快跳状态徽章
    if (g_targetFileDialog && IsWindow(g_targetFileDialog)) {
        D2D1_RECT_F badge = D2D1::RectF(220, 7, 372, kTitleH - 7);
        g_brush->SetColor(Hex(pal.tabActiveBg));
        g_rt->FillRoundedRectangle(D2D1::RoundedRect(badge, 5, 5), g_brush.Get());
        g_brush->SetColor(Hex(pal.accent));
        const wchar_t* jb = L"⚡ 对话框快跳已就绪";
        g_rt->DrawTextW(jb, static_cast<UINT32>(wcslen(jb)), g_fmtCenter.Get(), badge, g_brush.Get());
    }

    // 标题栏右侧按钮
    g_rcCloseBtn = D2D1::RectF(w - 34, 6, w - 8, kTitleH - 6);
    g_rcRebuildBtn = D2D1::RectF(w - 114, 6, w - 42, kTitleH - 6);
    g_rcPreviewToggle = D2D1::RectF(w - 188, 6, w - 122, kTitleH - 6);
    g_rcAdminChk = isFileMode ? D2D1::RectF(w - 294, 6, w - 196, kTitleH - 6) : D2D1::RectF(0, 0, 0, 0);

    if (isFileMode) {
        if (g_hoverAdminChk) {
            g_brush->SetColor(Hex(pal.btnHoverBg));
            g_rt->FillRoundedRectangle(D2D1::RoundedRect(g_rcAdminChk, 5, 5), g_brush.Get());
        }
        // 复选框方框
        float boxS = 12.0f;
        float boxX = g_rcAdminChk.left + 6.0f;
        float boxY = (g_rcAdminChk.top + g_rcAdminChk.bottom - boxS) * 0.5f;
        D2D1_RECT_F boxRc = D2D1::RectF(boxX, boxY, boxX + boxS, boxY + boxS);
        if (g_useAdminMft) {
            g_brush->SetColor(Hex(pal.accent));
            g_rt->FillRoundedRectangle(D2D1::RoundedRect(boxRc, 3, 3), g_brush.Get());
            g_brush->SetColor(Hex(0xFFFFFF));
            g_rt->DrawLine(D2D1::Point2F(boxX + 2.8f, boxY + 6.2f), D2D1::Point2F(boxX + 5.2f, boxY + 8.8f), g_brush.Get(), 1.5f);
            g_rt->DrawLine(D2D1::Point2F(boxX + 5.2f, boxY + 8.8f), D2D1::Point2F(boxX + 9.4f, boxY + 3.6f), g_brush.Get(), 1.5f);
        } else {
            g_brush->SetColor(Hex(pal.border));
            g_rt->DrawRoundedRectangle(D2D1::RoundedRect(boxRc, 3, 3), g_brush.Get(), 1.2f);
        }
        g_brush->SetColor(Hex(g_useAdminMft ? pal.accent : pal.textMuted));
        D2D1_RECT_F lblRc = D2D1::RectF(boxX + boxS + 5.0f, g_rcAdminChk.top, g_rcAdminChk.right - 2.0f, g_rcAdminChk.bottom);
        g_rt->DrawTextW(L"管理员运行", 5, g_fmtMeta.Get(), lblRc, g_brush.Get());
    }

    if (g_previewOpen || g_hoverPreviewBtn) {
        g_brush->SetColor(Hex(g_previewOpen ? pal.tabActiveBg : pal.btnHoverBg));
        g_rt->FillRoundedRectangle(D2D1::RoundedRect(g_rcPreviewToggle, 5, 5), g_brush.Get());
    }
    g_brush->SetColor(Hex(g_previewOpen ? pal.accent : pal.textMuted));
    const wchar_t* prevLbl = g_previewOpen ? L"预览:开" : L"预览";
    g_rt->DrawTextW(prevLbl, static_cast<UINT32>(wcslen(prevLbl)), g_fmtCenter.Get(), g_rcPreviewToggle, g_brush.Get());

    if (isFileMode) {
        if (g_hoverRebuild) {
            g_brush->SetColor(Hex(pal.btnHoverBg));
            g_rt->FillRoundedRectangle(D2D1::RoundedRect(g_rcRebuildBtn, 5, 5), g_brush.Get());
        }
        g_brush->SetColor(Hex(pal.accent));
        g_rt->DrawTextW(L"重建索引", 4, g_fmtCenter.Get(), g_rcRebuildBtn, g_brush.Get());
    }

    if (g_hoverClose) {
        g_brush->SetColor(Hex(pal.closeHoverBg));
        g_rt->FillRoundedRectangle(D2D1::RoundedRect(g_rcCloseBtn, 5, 5), g_brush.Get());
    }
    float cx = (g_rcCloseBtn.left + g_rcCloseBtn.right) * 0.5f;
    float cy = (g_rcCloseBtn.top + g_rcCloseBtn.bottom) * 0.5f;
    g_brush->SetColor(Hex(g_hoverClose ? pal.closeHoverFg : pal.textMuted));
    g_rt->DrawLine(D2D1::Point2F(cx - 4.5f, cy - 4.5f), D2D1::Point2F(cx + 4.5f, cy + 4.5f), g_brush.Get(), 1.4f);
    g_rt->DrawLine(D2D1::Point2F(cx + 4.5f, cy - 4.5f), D2D1::Point2F(cx - 4.5f, cy + 4.5f), g_brush.Get(), 1.4f);

    // 2. 搜索框圆角外壳 + .* 正则开关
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

    // 3. 第三栏：文件名模式=分类标签；文档内容模式=目标文件夹选择器 + 搜索按钮
    float tabY = kTitleH + kSearchBarH;
    if (isFileMode) {
        const wchar_t* tabs[8] = { L"全部", L"文件", L"文件夹", L"文档", L"图片", L"视频", L"压缩包", L"程序" };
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
        g_rcBrowseDirBtn = {};
        g_rcRunContentBtn = {};
    } else {
        EnsureDefaultContentDir();
        g_rcRunContentBtn = D2D1::RectF(w - 86, tabY + 3, w - 12, tabY + kTabBarH - 4);
        g_rcBrowseDirBtn = D2D1::RectF(w - 172, tabY + 3, w - 92, tabY + kTabBarH - 4);

        std::wstring dirLbl = L"搜索目录：" + g_contentRootDir;
        g_brush->SetColor(Hex(pal.textMuted));
        g_rt->DrawTextW(dirLbl.c_str(), static_cast<UINT32>(dirLbl.size()), g_fmtMeta.Get(),
                        D2D1::RectF(14, tabY, w - 180, tabY + kTabBarH), g_brush.Get());

        g_brush->SetColor(Hex(g_hoverBrowseDir ? pal.btnHoverBg : pal.tabHoverBg));
        g_rt->FillRoundedRectangle(D2D1::RoundedRect(g_rcBrowseDirBtn, 6, 6), g_brush.Get());
        g_brush->SetColor(Hex(pal.textPrimary));
        g_rt->DrawTextW(L"选择目录", 4, g_fmtCenter.Get(), g_rcBrowseDirBtn, g_brush.Get());

        g_brush->SetColor(Hex(pal.accent));
        g_rt->FillRoundedRectangle(D2D1::RoundedRect(g_rcRunContentBtn, 6, 6), g_brush.Get());
        g_brush->SetColor(Hex(0xFFFFFF));
        const wchar_t* runTxt = g_contentStats.isSearching ? L"搜索中..." : L"开始搜索";
        g_rt->DrawTextW(runTxt, static_cast<UINT32>(wcslen(runTxt)), g_fmtCenter.Get(), g_rcRunContentBtn, g_brush.Get());
    }

    // 4. 表头
    float hdrY = kTitleH + kSearchBarH + kTabBarH;
    g_brush->SetColor(Hex(pal.headerBg));
    g_rt->FillRectangle(D2D1::RectF(0, hdrY, listRight, hdrY + kColHeaderH), g_brush.Get());
    g_brush->SetColor(Hex(pal.border));
    g_rt->DrawLine(D2D1::Point2F(0, hdrY + 0.5f), D2D1::Point2F(w, hdrY + 0.5f), g_brush.Get(), 1.0f);
    g_rt->DrawLine(D2D1::Point2F(0, listTop - 0.5f), D2D1::Point2F(listRight, listTop - 0.5f), g_brush.Get(), 1.0f);

    if (isFileMode) {
        float sizeW = 76.0f, timeW = 114.0f;
        float nameW = std::max(140.0f, (listRight - sizeW - timeW) * 0.42f);
        float pathW = std::max(80.0f, listRight - nameW - sizeW - timeW);
        g_colRects[0] = D2D1::RectF(0, hdrY, nameW, listTop);
        g_colRects[1] = D2D1::RectF(nameW, hdrY, nameW + pathW, listTop);
        g_colRects[2] = D2D1::RectF(nameW + pathW, hdrY, nameW + pathW + sizeW, listTop);
        g_colRects[3] = D2D1::RectF(nameW + pathW + sizeW, hdrY, listRight, listTop);

        const wchar_t* colNames[4] = { L"名称", L"路径", L"大小", L"修改时间" };
        for (int c = 0; c < 4; ++c) {
            std::wstring lbl = colNames[c];
            if (g_hasManualSort && static_cast<int>(g_sortCol) == c) lbl += g_sortAsc ? L" ▲" : L" ▼";
            g_brush->SetColor(Hex(pal.textMuted));
            D2D1_RECT_F r = g_colRects[c];
            r.left += (c == 0 ? 14.0f : 6.0f);
            r.right -= 6.0f;
            g_rt->DrawTextW(lbl.c_str(), static_cast<UINT32>(lbl.size()), g_fmtMeta.Get(), r, g_brush.Get());
        }
    } else {
        float nameW = std::max(150.0f, listRight * 0.28f);
        float snipW = std::max(180.0f, listRight * 0.46f);
        g_colRects[0] = D2D1::RectF(0, hdrY, nameW, listTop);
        g_colRects[1] = D2D1::RectF(nameW, hdrY, nameW + snipW, listTop);
        g_colRects[2] = D2D1::RectF(nameW + snipW, hdrY, listRight, listTop);
        g_colRects[3] = {};
        const wchar_t* colNames[3] = { L"文档名", L"命中正文片段", L"所在目录" };
        for (int c = 0; c < 3; ++c) {
            g_brush->SetColor(Hex(pal.textMuted));
            D2D1_RECT_F r = g_colRects[c];
            r.left += (c == 0 ? 14.0f : 6.0f);
            r.right -= 6.0f;
            g_rt->DrawTextW(colNames[c], static_cast<UINT32>(wcslen(colNames[c])), g_fmtMeta.Get(), r, g_brush.Get());
        }
    }

    // 5. 虚拟滚动列表区
    g_rt->PushAxisAlignedClip(D2D1::RectF(0, listTop, listRight, listBottom), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    size_t rowTotal = CurrentResultCount();

    if (rowTotal == 0) {
        std::wstring tip;
        if (isFileMode) {
            fqs::IndexStatus st = g_engine.GetStatus();
            tip = st.totalEntries == 0
                ? L"正在后台建立文件索引，请稍候几秒..."
                : L"没有找到匹配的文件（支持多关键字、拼音首字母、* ? 通配符、目录 # 文件名）";
        } else {
            tip = g_contentStats.isSearching
                ? (L"正在检索文档正文... 已扫描 " + std::to_wstring(g_contentStats.scannedFiles) + L" 个文档")
                : L"输入要查找的正文关键词后按 Enter 或点「开始搜索」（支持 txt/md/代码/docx/xlsx/pptx/pdf）";
        }
        g_brush->SetColor(Hex(pal.textMuted));
        g_rt->DrawTextW(tip.c_str(), static_cast<UINT32>(tip.size()), g_fmtBody.Get(),
                        D2D1::RectF(18, listTop + 20, listRight - 18, listTop + 50), g_brush.Get());
    } else {
        int firstRow = std::max(0, static_cast<int>(g_scrollY / kRowH));
        int visCount = static_cast<int>((listBottom - listTop) / kRowH) + 2;
        int endRow = std::min(static_cast<int>(rowTotal), firstRow + visCount);

        for (int i = firstRow; i < endRow; ++i) {
            float y = listTop + static_cast<float>(i) * kRowH - g_scrollY;
            bool sel = (i == g_selectedRow);
            bool hov = (i == g_hoverRow);
            if (sel || hov) {
                g_brush->SetColor(Hex(sel ? pal.rowSelBg : pal.rowHoverBg));
                g_rt->FillRectangle(D2D1::RectF(0, y, listRight, y + kRowH), g_brush.Get());
            }

            if (isFileMode) {
                auto& hit = g_hits[i];
                fqs::FileIndexEngine::EnsureHitMetadata(hit);
                ID2D1Bitmap* icon = GetExtSmallIcon(hit.name, hit.isDir);
                if (icon) {
                    float iconY = y + (kRowH - 16.0f) * 0.5f;
                    g_rt->DrawBitmap(icon, D2D1::RectF(12.0f, iconY, 28.0f, iconY + 16.0f),
                                     1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                }
                g_brush->SetColor(Hex(pal.textPrimary));
                g_rt->DrawTextW(hit.name.c_str(), static_cast<UINT32>(hit.name.size()), g_fmtBody.Get(),
                                D2D1::RectF(34.0f, y, g_colRects[0].right - 6.0f, y + kRowH), g_brush.Get());
                g_brush->SetColor(Hex(pal.textMuted));
                g_rt->DrawTextW(hit.dirPath.c_str(), static_cast<UINT32>(hit.dirPath.size()), g_fmtMeta.Get(),
                                D2D1::RectF(g_colRects[1].left + 6.0f, y, g_colRects[1].right - 6.0f, y + kRowH), g_brush.Get());
                g_rt->DrawTextW(hit.sizeText.c_str(), static_cast<UINT32>(hit.sizeText.size()), g_fmtMeta.Get(),
                                D2D1::RectF(g_colRects[2].left + 6.0f, y, g_colRects[2].right - 6.0f, y + kRowH), g_brush.Get());
                g_rt->DrawTextW(hit.timeText.c_str(), static_cast<UINT32>(hit.timeText.size()), g_fmtMeta.Get(),
                                D2D1::RectF(g_colRects[3].left + 6.0f, y, g_colRects[3].right - 10.0f, y + kRowH), g_brush.Get());
            } else {
                const auto& ch = g_contentHits[i];
                ID2D1Bitmap* icon = GetExtSmallIcon(ch.name, false);
                if (icon) {
                    float iconY = y + (kRowH - 16.0f) * 0.5f;
                    g_rt->DrawBitmap(icon, D2D1::RectF(12.0f, iconY, 28.0f, iconY + 16.0f),
                                     1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                }
                g_brush->SetColor(Hex(pal.textPrimary));
                g_rt->DrawTextW(ch.name.c_str(), static_cast<UINT32>(ch.name.size()), g_fmtBody.Get(),
                                D2D1::RectF(34.0f, y, g_colRects[0].right - 6.0f, y + kRowH), g_brush.Get());
                g_brush->SetColor(Hex(pal.accent));
                std::wstring snipShow = (ch.lineNumber > 0 ? (L"L" + std::to_wstring(ch.lineNumber) + L": ") : L"") + ch.snippet;
                g_rt->DrawTextW(snipShow.c_str(), static_cast<UINT32>(snipShow.size()), g_fmtMeta.Get(),
                                D2D1::RectF(g_colRects[1].left + 6.0f, y, g_colRects[1].right - 6.0f, y + kRowH), g_brush.Get());
                g_brush->SetColor(Hex(pal.textMuted));
                g_rt->DrawTextW(ch.dirPath.c_str(), static_cast<UINT32>(ch.dirPath.size()), g_fmtMeta.Get(),
                                D2D1::RectF(g_colRects[2].left + 6.0f, y, g_colRects[2].right - 10.0f, y + kRowH), g_brush.Get());
            }

            g_brush->SetColor(Hex(pal.rowLine));
            g_rt->DrawLine(D2D1::Point2F(12, y + kRowH - 0.5f), D2D1::Point2F(listRight - 10, y + kRowH - 0.5f),
                           g_brush.Get(), 0.8f);
        }

        float contentH = static_cast<float>(rowTotal) * kRowH;
        float viewH = listBottom - listTop;
        if (contentH > viewH && viewH > 20.0f) {
            float thumbH = std::max(28.0f, viewH * (viewH / contentH));
            float maxScroll = contentH - viewH;
            if (g_scrollY > maxScroll) g_scrollY = maxScroll;
            float thumbY = listTop + (viewH - thumbH) * (g_scrollY / std::max(1.0f, maxScroll));
            // 留出最右侧 5 DIP 给窗口缩放热区，滚动条放在 [listRight - 14, listRight - 5]，彻底不与 HTRIGHT 冲突
            g_rcScrollTrack = D2D1::RectF(listRight - 15.0f, listTop, listRight - 5.0f, listBottom);
            g_rcScrollThumb = D2D1::RectF(listRight - 14.0f, thumbY, listRight - 6.0f, thumbY + thumbH);
            bool activeSb = g_draggingScroll || g_hoverScroll;
            g_brush->SetColor(Hex(activeSb ? pal.accent : pal.textMuted, activeSb ? 0.85f : 0.48f));
            float drawL = activeSb ? (listRight - 13.5f) : (listRight - 12.5f);
            float drawR = activeSb ? (listRight - 5.5f)  : (listRight - 6.5f);
            float r = (drawR - drawL) * 0.5f;
            g_rt->FillRoundedRectangle(D2D1::RoundedRect(
                D2D1::RectF(drawL, thumbY, drawR, thumbY + thumbH), r, r), g_brush.Get());
        } else {
            g_rcScrollTrack = {};
            g_rcScrollThumb = {};
        }
    }
    g_rt->PopAxisAlignedClip();

    // 6. 右侧快速预览面板
    if (g_previewOpen && w > 560.0f) {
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
            float scale = std::min(1.0f, std::min((kPreviewW - 24.0f) / std::max(1.0f, sz.width),
                                                  220.0f / std::max(1.0f, sz.height)));
            float dw = sz.width * scale, dh = sz.height * scale;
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

    std::wstring status;
    if (isFileMode) {
        fqs::IndexStatus st = g_engine.GetStatus();
        wchar_t msBuf[32] = {};
        swprintf_s(msBuf, L"%.1f ms", g_lastSearchMs);
        status = st.statusText + L"  |  匹配 " + std::to_wstring(g_hits.size()) + L" 条 (" + msBuf + L")";
        status += (g_targetFileDialog && IsWindow(g_targetFileDialog))
            ? L"  |  Enter 跳转文件对话框 · F3 预览"
            : L"  |  Enter 打开 · Ctrl+Enter 定位 · F3 预览";
    } else {
        wchar_t msBuf[32] = {};
        swprintf_s(msBuf, L"%.0f ms", g_contentStats.elapsedMs);
        status = std::wstring(g_contentStats.isSearching ? L"正在扫描文档... " : L"文档内容检索完成 · ") +
                 L"已扫 " + std::to_wstring(g_contentStats.scannedFiles) +
                 L" 个 · 命中 " + std::to_wstring(g_contentHits.size()) + L" 个 (" + msBuf + L")";
    }
    g_brush->SetColor(Hex(pal.textMuted));
    g_rt->DrawTextW(status.c_str(), static_cast<UINT32>(status.size()), g_fmtMeta.Get(),
                    D2D1::RectF(12, listBottom, w - 12, h), g_brush.Get());

    g_brush->SetColor(Hex(pal.border));
    g_rt->DrawRectangle(D2D1::RectF(0.5f, 0.5f, w - 0.5f, h - 0.5f), g_brush.Get(), 1.0f);

    if (g_rt->EndDraw() == D2DERR_RECREATE_TARGET) ReleaseWindowD2DResources();
    EndPaint(hwnd, &ps);
}

LRESULT CALLBACK SearchEditProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_KEYDOWN) {
        bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        if (wParam == VK_ESCAPE) { CloseSearchWindow(); return 0; }
        size_t cnt = CurrentResultCount();
        if (wParam == VK_DOWN && cnt > 0) {
            g_selectedRow = std::min(g_selectedRow + 1, static_cast<int>(cnt) - 1);
            EnsureRowVisible(g_selectedRow);
            if (g_previewOpen) UpdatePreviewForSelection();
            InvalidateRect(g_hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == VK_UP && cnt > 0) {
            g_selectedRow = std::max(0, g_selectedRow - 1);
            EnsureRowVisible(g_selectedRow);
            if (g_previewOpen) UpdatePreviewForSelection();
            InvalidateRect(g_hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == VK_RETURN) {
            if (g_mode == SearchMode::DocContent && g_contentHits.empty()) {
                RunSearchNow();
            } else {
                OpenSelectedItem(ctrl, false);
            }
            return 0;
        }
        if (wParam == VK_F3) {
            g_previewOpen = !g_previewOpen;
            UpdatePreviewForSelection();
            InvalidateRect(g_hwnd, nullptr, FALSE);
            return 0;
        }
        if (ctrl && shift && wParam == 'C') {
            std::wstring full, dir; bool isDir = false;
            if (GetSelectedItemPaths(full, dir, isDir)) CopyTextToClipboard(full);
            return 0;
        }
    }
    return g_origEditProc
               ? CallWindowProcW(g_origEditProc, hwnd, msg, wParam, lParam)
               : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK IdleWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_TIMER && wParam == kTimerIdleTrim) {
        KillTimer(hwnd, kTimerIdleTrim);
        if (!g_hwnd) {
            SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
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
        int b = static_cast<int>(std::round(DipToPx(4.0f)));
        bool left = pt.x < wr.left + b, right = pt.x >= wr.right - b;
        bool top = pt.y < wr.top + b, bottom = pt.y >= wr.bottom - b;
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
            !PtInRectF(xDip, yDip, g_rcModeFile) &&
            !PtInRectF(xDip, yDip, g_rcModeDoc) &&
            !PtInRectF(xDip, yDip, g_rcCloseBtn) &&
            !PtInRectF(xDip, yDip, g_rcRebuildBtn) &&
            !PtInRectF(xDip, yDip, g_rcAdminChk) &&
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
            if (g_mode == SearchMode::FileName) RunSearchNow();
            return 0;
        }
        break;
    case kMsgIndexUpdated:
        if (g_mode == SearchMode::FileName) RunSearchNow();
        return 0;
    case kMsgContentUpdated:
        g_contentEngine.GetSnapshot(g_contentHits, g_contentStats);
        if (g_selectedRow < 0 && !g_contentHits.empty()) g_selectedRow = 0;
        if (g_previewOpen) UpdatePreviewForSelection();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_APP + 219: {
        // 触发临时管理员权限 MFT 建索（仅写入 index_mft.bin，建完自动退出并瞬时载入快照）
        if (g_adminBuildRunning.exchange(true)) return 0;
        if (g_adminBuildThread.joinable()) g_adminBuildThread.join();
        std::wstring mftSnapPath = GetMftSnapshotPath();
        g_adminBuildThread = std::thread([mftSnapPath]() {
            auto isElevated = []() -> bool {
                HANDLE hTok = nullptr;
                if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hTok)) return false;
                TOKEN_ELEVATION elev = {};
                DWORD cb = 0;
                bool ok = GetTokenInformation(hTok, TokenElevation, &elev, sizeof(elev), &cb) && (elev.TokenIsElevated != 0);
                CloseHandle(hTok);
                return ok;
            };

            if (isElevated()) {
                g_engine.RebuildAsync();
                g_adminBuildRunning.store(false);
                return;
            }

            wchar_t dllPath[MAX_PATH] = {};
            wchar_t sysDir[MAX_PATH] = {};
            if (g_hInst && GetModuleFileNameW(g_hInst, dllPath, MAX_PATH) > 0 &&
                GetSystemDirectoryW(sysDir, MAX_PATH) > 0) {
                std::wstring rundll = std::wstring(sysDir) + L"\\rundll32.exe";
                // 注意：rundll32 必须传不带 W 的基名，系统才会匹配 RunMftIndexHelperW 并传入宽字符路径
                std::wstring params = std::wstring(L"\"") + dllPath + L"\",RunMftIndexHelper \"" + mftSnapPath + L"\"";
                SHELLEXECUTEINFOW sei = {};
                sei.cbSize = sizeof(sei);
                sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
                sei.lpVerb = L"runas";
                sei.lpFile = rundll.c_str();
                sei.lpParameters = params.c_str();
                sei.nShow = SW_HIDE;
                g_engine.SetExternalIndexingState(true);
                if (ShellExecuteExW(&sei)) {
                    if (sei.hProcess) {
                        if (g_adminCancelEvent) {
                            HANDLE waits[2] = { g_adminCancelEvent, sei.hProcess };
                            WaitForMultipleObjects(2, waits, FALSE, 60000);
                        } else {
                            WaitForSingleObject(sei.hProcess, 60000);
                        }
                        CloseHandle(sei.hProcess);
                    }
                    if (g_useAdminMft.load() &&
                        (!g_adminCancelEvent || WaitForSingleObject(g_adminCancelEvent, 0) != WAIT_OBJECT_0)) {
                        g_engine.ReloadFromSnapshot();
                    }
                }
                g_engine.SetExternalIndexingState(false);
            }
            g_adminBuildRunning.store(false);
        });
        return 0;
    }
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
            if (g_suppressEditChange) return 0;
            int len = GetWindowTextLengthW(g_editHwnd);
            std::wstring txt(len, L'\0');
            if (len > 0) GetWindowTextW(g_editHwnd, &txt[0], len + 1);
            g_queryText = std::move(txt);
            if (g_mode == SearchMode::FileName) {
                g_fileQueryText = g_queryText;
                SetTimer(hwnd, kTimerSearchDebounce, 35, nullptr);
            } else {
                g_docQueryText = g_queryText;
            }
            return 0;
        }
        break;
    case WM_LBUTTONDOWN: {
        float xDip = PxToDip(static_cast<float>(GET_X_LPARAM(lParam)));
        float yDip = PxToDip(static_cast<float>(GET_Y_LPARAM(lParam)));
        if (g_rcScrollTrack.bottom > g_rcScrollTrack.top && PtInRectF(xDip, yDip, g_rcScrollTrack)) {
            float viewH = g_rcScrollTrack.bottom - g_rcScrollTrack.top;
            float contentH = static_cast<float>(CurrentResultCount()) * kRowH;
            float maxScroll = std::max(0.0f, contentH - viewH);
            float thumbH = g_rcScrollThumb.bottom - g_rcScrollThumb.top;
            float usableH = std::max(1.0f, viewH - thumbH);
            if (!PtInRectF(xDip, yDip, g_rcScrollThumb)) {
                // 点击轨道空白处直接跳转到对应位置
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
            float contentH = static_cast<float>(CurrentResultCount()) * kRowH;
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
        float wDip = PxToDip(static_cast<float>(rc.right - rc.left));
        float hDip = PxToDip(static_cast<float>(rc.bottom - rc.top));
        float listRight = (g_previewOpen && wDip > 560.0f) ? (wDip - kPreviewW) : wDip;

        bool nc = PtInRectF(xDip, yDip, g_rcCloseBtn);
        bool nr = PtInRectF(xDip, yDip, g_rcRebuildBtn);
        bool na = (g_mode == SearchMode::FileName) && PtInRectF(xDip, yDip, g_rcAdminChk);
        bool np = PtInRectF(xDip, yDip, g_rcPreviewToggle);
        bool nx = PtInRectF(xDip, yDip, g_rcRegexBtn);
        bool nb = PtInRectF(xDip, yDip, g_rcBrowseDirBtn);
        bool nrc = PtInRectF(xDip, yDip, g_rcRunContentBtn);
        bool nsb = (g_rcScrollTrack.bottom > g_rcScrollTrack.top) && PtInRectF(xDip, yDip, g_rcScrollTrack);
        int nt = -1;
        if (g_mode == SearchMode::FileName) {
            for (int i = 0; i < 8; ++i) {
                if (PtInRectF(xDip, yDip, g_tabRects[i])) { nt = i; break; }
            }
        }
        int nh = -1;
        if (!nsb && xDip < listRight && yDip >= ListTopDip() && yDip < hDip - kStatusBarH) {
            int row = static_cast<int>((yDip - ListTopDip() + g_scrollY) / kRowH);
            if (row >= 0 && row < static_cast<int>(CurrentResultCount())) nh = row;
        }
        if (nc != g_hoverClose || nr != g_hoverRebuild || na != g_hoverAdminChk || np != g_hoverPreviewBtn ||
            nx != g_hoverRegex || nb != g_hoverBrowseDir || nrc != g_hoverRunContent || nsb != g_hoverScroll ||
            nt != g_hoverTab || nh != g_hoverRow) {
            g_hoverClose = nc; g_hoverRebuild = nr; g_hoverAdminChk = na; g_hoverPreviewBtn = np;
            g_hoverRegex = nx; g_hoverBrowseDir = nb; g_hoverRunContent = nrc; g_hoverScroll = nsb;
            g_hoverTab = nt; g_hoverRow = nh;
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
        float wDip = PxToDip(static_cast<float>(rc.right - rc.left));
        float hDip = PxToDip(static_cast<float>(rc.bottom - rc.top));
        float listRight = (g_previewOpen && wDip > 560.0f) ? (wDip - kPreviewW) : wDip;

        if (PtInRectF(xDip, yDip, g_rcCloseBtn)) { CloseSearchWindow(); return 0; }
        if (PtInRectF(xDip, yDip, g_rcModeFile) && g_mode != SearchMode::FileName) {
            g_contentEngine.Stop();
            g_docQueryText = g_queryText;
            g_mode = SearchMode::FileName;
            g_queryText = g_fileQueryText;
            if (g_editHwnd) {
                g_suppressEditChange = true;
                SetWindowTextW(g_editHwnd, g_queryText.c_str());
                g_suppressEditChange = false;
                SendMessageW(g_editHwnd, EM_SETSEL, g_queryText.size(), g_queryText.size());
                SendMessageW(g_editHwnd, EM_SETCUEBANNER, TRUE,
                             reinterpret_cast<LPARAM>(L"输入关键词搜索（空格多词 / 拼音首字母 / * ? 通配符 / 目录 # 文件名）..."));
            }
            RunSearchNow();
            return 0;
        }
        if (PtInRectF(xDip, yDip, g_rcModeDoc) && g_mode != SearchMode::DocContent) {
            g_fileQueryText = g_queryText;
            g_mode = SearchMode::DocContent;
            g_queryText = g_docQueryText;
            EnsureDefaultContentDir();
            g_scrollY = 0.0f;
            g_selectedRow = g_contentHits.empty() ? -1 : 0;
            if (g_editHwnd) {
                g_suppressEditChange = true;
                SetWindowTextW(g_editHwnd, g_queryText.c_str());
                g_suppressEditChange = false;
                SendMessageW(g_editHwnd, EM_SETSEL, g_queryText.size(), g_queryText.size());
                SendMessageW(g_editHwnd, EM_SETCUEBANNER, TRUE,
                             reinterpret_cast<LPARAM>(L"输入要搜索的文档正文内容，按 Enter 或点「开始搜索」..."));
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (g_mode == SearchMode::FileName && PtInRectF(xDip, yDip, g_rcAdminChk)) {
            bool nextAdmin = !g_useAdminMft.load();
            g_useAdminMft.store(nextAdmin);
            std::wstring prefPath = GetPrefsFilePath();
            if (!prefPath.empty()) {
                HANDLE hPref = CreateFileW(prefPath.c_str(),
                                           GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (hPref != INVALID_HANDLE_VALUE) {
                    const char* line = nextAdmin ? "admin_mft=1\n" : "admin_mft=0\n";
                    DWORD w = 0;
                    WriteFile(hPref, line, static_cast<DWORD>(strlen(line)), &w, nullptr);
                    CloseHandle(hPref);
                }
            }
            // 方案 1：后台异步秒切对应模式快照（0 阻塞 UI、不弹 UAC）；仅当管理员模式尚无缓存快照时才首次申请 UAC 建索
            if (nextAdmin) {
                g_engine.SwitchSnapshotAsync(GetMftSnapshotPath(), true, [](bool loaded) {
                    if (!loaded && g_useAdminMft.load()) {
                        HWND h = g_hwndAtomic.load();
                        if (h && IsWindow(h)) {
                            PostMessageW(h, WM_APP + 219, 0, 0);
                        }
                    }
                });
            } else {
                g_engine.SwitchSnapshotAsync(GetNormalSnapshotPath(), false, nullptr);
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (g_mode == SearchMode::FileName && PtInRectF(xDip, yDip, g_rcRebuildBtn)) {
            if (g_useAdminMft) {
                PostMessageW(hwnd, WM_APP + 219, 0, 0);
            } else {
                g_engine.RebuildAsync();
            }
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
            if (g_mode == SearchMode::FileName) RunSearchNow();
            else InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (g_mode == SearchMode::DocContent) {
            if (PtInRectF(xDip, yDip, g_rcBrowseDirBtn)) {
                std::wstring picked;
                if (BrowseFolderDialog(hwnd, picked)) {
                    g_contentRootDir = std::move(picked);
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            if (PtInRectF(xDip, yDip, g_rcRunContentBtn)) {
                RunSearchNow();
                return 0;
            }
        } else {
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
        }
        if (xDip < listRight && yDip >= ListTopDip() && yDip < hDip - kStatusBarH) {
            int row = static_cast<int>((yDip - ListTopDip() + g_scrollY) / kRowH);
            if (row >= 0 && row < static_cast<int>(CurrentResultCount())) {
                g_selectedRow = row;
                SetFocus(hwnd);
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
        float listRight = (g_previewOpen && wDip > 560.0f) ? (wDip - kPreviewW) : wDip;
        if (xDip < listRight && yDip >= ListTopDip() && yDip < hDip - kStatusBarH) {
            int row = static_cast<int>((yDip - ListTopDip() + g_scrollY) / kRowH);
            if (row >= 0 && row < static_cast<int>(CurrentResultCount())) {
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
        float listRight = (g_previewOpen && wDip > 560.0f) ? (wDip - kPreviewW) : wDip;
        if (xDip >= listRight || yDip < ListTopDip() || yDip >= hDip - kStatusBarH) return 0;

        int row = static_cast<int>((yDip - ListTopDip() + g_scrollY) / kRowH);
        if (row < 0 || row >= static_cast<int>(CurrentResultCount())) return 0;
        g_selectedRow = row;
        InvalidateRect(hwnd, nullptr, FALSE);

        std::wstring fullPath, dirPath;
        bool isDir = false;
        if (!GetSelectedItemPaths(fullPath, dirPath, isDir)) return 0;

        HMENU hMenu = CreatePopupMenu();
        if (g_targetFileDialog && IsWindow(g_targetFileDialog)) {
            AppendMenuW(hMenu, MF_STRING, 9, L"⚡ 跳转到文件对话框 (Enter)");
            AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
        }
        AppendMenuW(hMenu, MF_STRING, 1, L"打开");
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

        if (cmd == 9) JumpToTargetFileDialog(fullPath);
        else if (cmd == 1) {
            ShellExecuteW(nullptr, L"open", fullPath.c_str(), nullptr, isDir ? nullptr : dirPath.c_str(), SW_SHOWNORMAL);
        } else if (cmd == 3) OpenSelectedItem(true, false);
        else if (cmd == 4) { g_previewOpen = !g_previewOpen; UpdatePreviewForSelection(); InvalidateRect(hwnd, nullptr, FALSE); }
        else if (cmd == 5) CopyFileToClipboard(fullPath);
        else if (cmd == 6) CopyTextToClipboard(fullPath);
        else if (cmd == 7) { if (DeleteToRecycleBin(fullPath)) g_engine.RebuildAsync(); }
        else if (cmd == 8) ShowFileProperties(fullPath);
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
        size_t cnt = CurrentResultCount();
        if (wParam == VK_DOWN && cnt > 0) {
            g_selectedRow = std::min(g_selectedRow + 1, static_cast<int>(cnt) - 1);
            EnsureRowVisible(g_selectedRow);
            if (g_previewOpen) UpdatePreviewForSelection();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == VK_UP && cnt > 0) {
            g_selectedRow = std::max(0, g_selectedRow - 1);
            EnsureRowVisible(g_selectedRow);
            if (g_previewOpen) UpdatePreviewForSelection();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (ctrl && wParam == 'C') {
            std::wstring full, dir; bool isDir = false;
            if (GetSelectedItemPaths(full, dir, isDir)) {
                if (shift) CopyTextToClipboard(full);
                else CopyFileToClipboard(full);
            }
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
        float maxScroll = std::max(0.0f, static_cast<float>(CurrentResultCount()) * kRowH - viewH);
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
            g_hwndAtomic.store(nullptr);
            g_editHwnd = nullptr;
            ReleaseWindowD2DResources();
            ReleaseWindowGdiResources();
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

    if (g_idleHwnd) KillTimer(g_idleHwnd, kTimerIdleTrim);

    // 自动识别呼出前的前台窗口是否为系统“打开/另存为”文件对话框，开启快跳模式
    HWND fg = GetForegroundWindow();
    g_targetFileDialog = IsSystemFileDialog(fg) ? fg : nullptr;

    POINT pt = {};
    GetCursorPos(&pt);
    HMONITOR hMon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { sizeof(mi) };
    GetMonitorInfoW(hMon, &mi);

    g_dpi = QueryHwndDpi(hostHwnd, 96);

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
    g_hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED,
        kWndClass, L"文件快搜",
        WS_POPUP | WS_CLIPCHILDREN,
        x, y, wPx, hPx,
        nullptr, nullptr, g_hInst, nullptr);
    if (!g_hwnd) return;
    g_hwndAtomic.store(g_hwnd);
    // 建窗前先设 alpha=0，隐身完成 D2D 首帧绘制后再瞬间显现，100% 杜绝黑框闪烁
    SetLayeredWindowAttributes(g_hwnd, 0, 0, LWA_ALPHA);

    UINT realDpi = QueryHwndDpi(g_hwnd, g_dpi);
    if (realDpi != g_dpi) {
        g_dpi = realDpi;
        wPx = static_cast<int>(std::round(DipToPx(kDefaultW)));
        hPx = static_cast<int>(std::round(DipToPx(kDefaultH)));
        SetWindowPos(g_hwnd, nullptr, x, y, wPx, hPx, SWP_NOZORDER | SWP_NOACTIVATE);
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
                 reinterpret_cast<LPARAM>(g_mode == SearchMode::FileName
                     ? L"输入关键词搜索（空格多词 / 拼音首字母 / * ? 通配符 / 目录 # 文件名）..."
                     : L"输入要搜索的文档正文内容，按 Enter 或点「开始搜索」..."));
    LayoutSearchEdit(g_hwnd);

    if (g_host.SetPopupActive) g_host.SetPopupActive(TRUE);
    // 先在 alpha=0 隐身状态下完成数据准备与首帧 D2D 绘制，再瞬间以真实透明度呈现，彻底消除黑屏闪烁
    if (g_mode == SearchMode::FileName) {
        RunSearchNow();
    }
    EnsureD2D(g_hwnd);
    ShowWindow(g_hwnd, SW_SHOW);
    UpdateWindow(g_hwnd);
    SetLayeredWindowAttributes(g_hwnd, 0, g_alpha, LWA_ALPHA);
    SetForegroundWindow(g_hwnd);
    if (g_editHwnd) {
        SetFocus(g_editHwnd);
        SendMessageW(g_editHwnd, EM_SETSEL, 0, -1);
    }
    // 仅当勾选了“管理员运行”且当前尚无 MFT 快照数据时，才在本会话首次打开窗口时申请一次临时提权建索
    if (g_useAdminMft && !g_adminMftTriggeredThisSession) {
        auto st = g_engine.GetStatus();
        if (!st.usedMft || st.totalEntries == 0) {
            g_adminMftTriggeredThisSession = true;
            PostMessageW(g_hwnd, WM_APP + 219, 0, 0);
        }
    }
}

// ==================== 插件 ABI 入口 ====================

BOOL WINAPI PluginOnLoad(const SonicHostAPI* host) {
    if (!host || host->apiVersion != SONIC_PLUGIN_API_VERSION) return FALSE;
    g_host = *host;
    EnsureWic();
    // 预热 D2D / DWrite 工厂，避免首次打开窗口时才初始化 DirectWrite 字体造成延迟
    if (!g_d2dFactory) {
        D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, g_d2dFactory.GetAddressOf());
    }
    if (!g_dwriteFactory) {
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                            reinterpret_cast<IUnknown**>(g_dwriteFactory.GetAddressOf()));
    }

    WNDCLASSEXW iwc = {};
    iwc.cbSize = sizeof(iwc);
    iwc.lpfnWndProc = IdleWndProc;
    iwc.hInstance = g_hInst;
    iwc.lpszClassName = kIdleWndClass;
    RegisterClassExW(&iwc);
    g_idleHwnd = CreateWindowExW(0, kIdleWndClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, g_hInst, nullptr);

    MigrateLegacySnapshotIfNeeded();
    // 读取插件自身的“管理员运行”偏好（与主程序零耦合）
    std::wstring prefPath = GetPrefsFilePath();
    if (!prefPath.empty()) {
        HANDLE hPref = CreateFileW(prefPath.c_str(),
                                   GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hPref != INVALID_HANDLE_VALUE) {
            char buf[64] = {};
            DWORD rd = 0;
            if (ReadFile(hPref, buf, sizeof(buf) - 1, &rd, nullptr) && rd > 0) {
                g_useAdminMft = (strstr(buf, "admin_mft=1") != nullptr);
            }
            CloseHandle(hPref);
        }
    }
    g_adminCancelEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::wstring initSnap = g_useAdminMft.load() ? GetMftSnapshotPath() : GetNormalSnapshotPath();
    g_engine.Start(initSnap, g_useAdminMft.load(), []() {
        HWND h = g_hwndAtomic.load();
        if (h && IsWindow(h)) PostMessageW(h, kMsgIndexUpdated, 0, 0);
    });
    return TRUE;
}

void WINAPI PluginOnUnload() {
    if (g_adminCancelEvent) SetEvent(g_adminCancelEvent);
    CloseSearchWindow();
    if (g_adminBuildThread.joinable()) g_adminBuildThread.join();
    if (g_adminCancelEvent) {
        CloseHandle(g_adminCancelEvent);
        g_adminCancelEvent = nullptr;
    }
    g_contentEngine.Stop();
    g_engine.Stop();
    if (g_idleHwnd) {
        DestroyWindow(g_idleHwnd);
        g_idleHwnd = nullptr;
    }
    for (auto& kv : g_extHIconCache) {
        if (kv.second) DestroyIcon(kv.second);
    }
    g_extHIconCache.clear();
    g_fmtTitle.Reset();
    g_fmtBody.Reset();
    g_fmtMeta.Reset();
    g_fmtCenter.Reset();
    g_fmtCode.Reset();
    g_dwriteFactory.Reset();
    g_d2dFactory.Reset();
    g_wicFactory.Reset();
    UnregisterClassW(kWndClass, g_hInst);
    UnregisterClassW(kIdleWndClass, g_hInst);
}

void WINAPI PluginOnClick(HWND hostHwnd, RECT) { ShowOrToggleWindow(hostHwnd); }
void WINAPI PluginOnToggle(HWND hostHwnd) { ShowOrToggleWindow(hostHwnd); }

const SonicPluginAPI g_api = {
    SONIC_PLUGIN_API_VERSION,
    L"file_quick_search",
    L"文件快搜",
    L"全盘文件快搜 + 文档正文内容检索 + 文件对话框快跳 + 快速预览",
    L"1.2.0",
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

// 供 rundll32.exe 临时提权调用的 MFT 全盘建索入口（建完快照立即退出，强制校验文件名防任意文件覆盖）
extern "C" __declspec(dllexport) void CALLBACK RunMftIndexHelperW(
    HWND /*hwnd*/, HINSTANCE /*hinst*/, LPWSTR lpszCmdLine, int /*nCmdShow*/) {
    if (!lpszCmdLine || lpszCmdLine[0] == L'\0') return;
    std::wstring fullCmd = std::wstring(L"helper ") + lpszCmdLine;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(fullCmd.c_str(), &argc);
    if (!argv) return;
    if (argc >= 2 && argv[1][0] != L'\0') {
        std::wstring target(argv[1]);
        std::wstring low = target;
        std::transform(low.begin(), low.end(), low.begin(), [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
        const std::wstring suffix = L"\\index_mft.bin";
        if (low.size() > suffix.size() &&
            low.compare(low.size() - suffix.size(), suffix.size(), suffix) == 0 &&
            target.find(L"..") == std::wstring::npos) {
            fqs::FileIndexEngine::BuildAndSaveSnapshotSync(target);
        }
    }
    LocalFree(argv);
}
