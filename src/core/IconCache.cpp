#include "core/IconCache.h"
#include "core/ShellHelper.h"

#include <commctrl.h>
#include <commoncontrols.h>
#include <shellapi.h>
#include <shlobj.h>
#include <winhttp.h>
#include <algorithm>
#include <vector>

namespace sonic {

using Microsoft::WRL::ComPtr;

IconCache::IconCache() = default;
IconCache::~IconCache() = default;

bool IconCache::Initialize() {
    if (m_wicFactory) return true;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&m_wicFactory));
    return SUCCEEDED(hr);
}

std::wstring IconCache::GetIconPngPath(uint64_t itemId) {
    return ShellHelper::GetIconsDir() + L"\\" + std::to_wstring(itemId) + L".png";
}

HBITMAP IconCache::ExtractShellHighResBitmap(const std::wstring& path, int targetPx) {
    if (path.empty() || path.find(L',') != std::wstring::npos) return nullptr;
    ComPtr<IShellItemImageFactory> factory;
    if (FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&factory))) || !factory) {
        return nullptr;
    }
    SIZE sz = { targetPx, targetPx };
    HBITMAP hBmp = nullptr;
    // 优先请求高清图标位图（自动满幅居中，保留 32bpp Alpha 透明通道，无 SHIL_JUMBO 缩角问题）
    if (SUCCEEDED(factory->GetImage(sz, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &hBmp)) && hBmp) {
        return hBmp;
    }
    if (SUCCEEDED(factory->GetImage(sz, SIIGBF_ICONONLY, &hBmp)) && hBmp) {
        return hBmp;
    }
    return nullptr;
}

HICON IconCache::ExtractHighResHIcon(const std::wstring& path) {
    if (path.empty()) return nullptr;

    // 支持 "dll路径,图标索引" 格式（用于系统功能图标，如 imageres.dll,-109 / shell32.dll,27）
    size_t comma = path.rfind(L',');
    if (comma != std::wstring::npos && comma + 1 < path.size()) {
        std::wstring filePart = path.substr(0, comma);
        std::wstring idxPart = path.substr(comma + 1);
        wchar_t* endPtr = nullptr;
        long iconIdx = wcstol(idxPart.c_str(), &endPtr, 10);
        if (endPtr && *endPtr == L'\0' && ShellHelper::PathExists(filePart)) {
            HICON hHiRes = nullptr;
            if (PrivateExtractIconsW(filePart.c_str(), static_cast<int>(iconIdx), 128, 128,
                                     &hHiRes, nullptr, 1, 0) > 0 && hHiRes) {
                return hHiRes;
            }
            HICON hLarge = nullptr;
            if (ExtractIconExW(filePart.c_str(), static_cast<int>(iconIdx), &hLarge, nullptr, 1) > 0 && hLarge) {
                return hLarge;
            }
        }
    }

    SHFILEINFOW sfi = {};
    DWORD_PTR res = SHGetFileInfoW(path.c_str(), 0, &sfi, sizeof(sfi), SHGFI_SYSICONINDEX);
    if (res != 0) {
        // 优先尝试 SHIL_EXTRALARGE (48x48)，作为高清位图提取失败时的回退
        IImageList* pImgList = nullptr;
        if (SUCCEEDED(SHGetImageList(SHIL_EXTRALARGE, IID_IImageList, reinterpret_cast<void**>(&pImgList))) && pImgList) {
            HICON hIcon = nullptr;
            if (SUCCEEDED(pImgList->GetIcon(sfi.iIcon, ILD_TRANSPARENT, &hIcon)) && hIcon) {
                pImgList->Release();
                return hIcon;
            }
            pImgList->Release();
        }
    }

    // 回退标准大图标 (32x32)
    SHFILEINFOW fallback = {};
    if (SHGetFileInfoW(path.c_str(), 0, &fallback, sizeof(fallback), SHGFI_ICON | SHGFI_LARGEICON)) {
        return fallback.hIcon;
    }
    return nullptr;
}

bool IconCache::SaveHBitmapAsPng(HBITMAP hBmp, const std::wstring& pngPath) {
    if (!hBmp || !m_wicFactory) return false;

    ComPtr<IWICBitmap> wicBitmap;
    if (FAILED(m_wicFactory->CreateBitmapFromHBITMAP(hBmp, nullptr, WICBitmapUseAlpha, &wicBitmap))) {
        return false;
    }

    ComPtr<IWICStream> stream;
    if (FAILED(m_wicFactory->CreateStream(&stream))) return false;
    if (FAILED(stream->InitializeFromFilename(pngPath.c_str(), GENERIC_WRITE))) return false;

    ComPtr<IWICBitmapEncoder> encoder;
    if (FAILED(m_wicFactory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder))) return false;
    if (FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache))) return false;

    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(encoder->CreateNewFrame(&frame, nullptr))) return false;
    if (FAILED(frame->Initialize(nullptr))) return false;

    UINT w = 0, h = 0;
    wicBitmap->GetSize(&w, &h);
    frame->SetSize(w, h);
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    frame->SetPixelFormat(&format);

    if (FAILED(frame->WriteSource(wicBitmap.Get(), nullptr))) return false;
    if (FAILED(frame->Commit())) return false;
    if (FAILED(encoder->Commit())) return false;
    return true;
}

bool IconCache::SaveHIconAsPng(HICON hIcon, const std::wstring& pngPath) {
    if (!hIcon || !m_wicFactory) return false;

    ComPtr<IWICBitmap> wicBitmap;
    if (FAILED(m_wicFactory->CreateBitmapFromHICON(hIcon, &wicBitmap))) {
        return false;
    }

    ComPtr<IWICStream> stream;
    if (FAILED(m_wicFactory->CreateStream(&stream))) return false;
    if (FAILED(stream->InitializeFromFilename(pngPath.c_str(), GENERIC_WRITE))) return false;

    ComPtr<IWICBitmapEncoder> encoder;
    if (FAILED(m_wicFactory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder))) return false;
    if (FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache))) return false;

    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(encoder->CreateNewFrame(&frame, nullptr))) return false;
    if (FAILED(frame->Initialize(nullptr))) return false;

    UINT w = 0, h = 0;
    wicBitmap->GetSize(&w, &h);
    frame->SetSize(w, h);
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    frame->SetPixelFormat(&format);

    if (FAILED(frame->WriteSource(wicBitmap.Get(), nullptr))) return false;
    if (FAILED(frame->Commit())) return false;
    if (FAILED(encoder->Commit())) return false;
    return true;
}

bool IconCache::ExtractAndSaveIcon(uint64_t itemId, const std::wstring& sourcePath, bool overwrite) {
    if (!Initialize()) return false;
    std::wstring pngPath = GetIconPngPath(itemId);
    if (!overwrite && ShellHelper::PathExists(pngPath)) {
        return true;
    }
    bool ok = false;
    // 优先提取 128x128 真高清 Shell 图标，确保 125%/150%/200% DPI 与大/超大图标模式都清晰锐利
    HBITMAP hHiBmp = ExtractShellHighResBitmap(sourcePath, 128);
    if (hHiBmp) {
        ok = SaveHBitmapAsPng(hHiBmp, pngPath);
        DeleteObject(hHiBmp);
    }
    if (!ok) {
        HICON hIcon = ExtractHighResHIcon(sourcePath);
        if (!hIcon) return false;
        ok = SaveHIconAsPng(hIcon, pngPath);
        DestroyIcon(hIcon);
    }
    if (ok) {
        m_itemBitmaps.erase(itemId);
        m_itemFailed.erase(itemId);
    }
    return ok;
}

ComPtr<ID2D1Bitmap> IconCache::LoadBitmapFromPng(ID2D1RenderTarget* rt, const std::wstring& pngPath) {
    if (!rt || !m_wicFactory || !ShellHelper::PathExists(pngPath)) return nullptr;

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(m_wicFactory->CreateDecoderFromFilename(
            pngPath.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder))) {
        return nullptr;
    }

    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) return nullptr;

    ComPtr<IWICFormatConverter> converter;
    if (FAILED(m_wicFactory->CreateFormatConverter(&converter))) return nullptr;

    if (FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA,
                                     WICBitmapDitherTypeNone, nullptr, 0.0,
                                     WICBitmapPaletteTypeMedianCut))) {
        return nullptr;
    }

    ComPtr<ID2D1Bitmap> bitmap;
    if (FAILED(rt->CreateBitmapFromWicBitmap(converter.Get(), nullptr, &bitmap))) {
        return nullptr;
    }
    return bitmap;
}

ComPtr<ID2D1Bitmap> IconCache::CreateBitmapFromHIcon(ID2D1RenderTarget* rt, HICON hIcon) {
    if (!rt || !m_wicFactory || !hIcon) return nullptr;

    ComPtr<IWICBitmap> wicBitmap;
    if (FAILED(m_wicFactory->CreateBitmapFromHICON(hIcon, &wicBitmap))) return nullptr;

    ComPtr<IWICFormatConverter> converter;
    if (FAILED(m_wicFactory->CreateFormatConverter(&converter))) return nullptr;

    if (FAILED(converter->Initialize(wicBitmap.Get(), GUID_WICPixelFormat32bppPBGRA,
                                     WICBitmapDitherTypeNone, nullptr, 0.0,
                                     WICBitmapPaletteTypeMedianCut))) {
        return nullptr;
    }

    ComPtr<ID2D1Bitmap> bitmap;
    if (FAILED(rt->CreateBitmapFromWicBitmap(converter.Get(), nullptr, &bitmap))) {
        return nullptr;
    }
    return bitmap;
}

ID2D1Bitmap* IconCache::GetItemBitmap(ID2D1RenderTarget* rt, uint64_t itemId, const std::wstring& sourcePath) {
    if (!rt || itemId == 0) return nullptr;
    auto it = m_itemBitmaps.find(itemId);
    if (it != m_itemBitmaps.end()) {
        return it->second.Get();
    }
    if (m_itemFailed.count(itemId)) {
        return nullptr;
    }

    Initialize();
    std::wstring pngPath = GetIconPngPath(itemId);
    if (!ShellHelper::PathExists(pngPath) && !sourcePath.empty() && ShellHelper::PathExists(sourcePath)) {
        ExtractAndSaveIcon(itemId, sourcePath, false);
    }

    ComPtr<ID2D1Bitmap> bmp = LoadBitmapFromPng(rt, pngPath);
    // 自动把历史遗留的低分辨率缓存（<64px）无缝升级为 128x128 高清图标
    if (bmp && bmp->GetPixelSize().width < 64 && !m_itemUpgraded.count(itemId) &&
        !sourcePath.empty() && !ShellHelper::IsUrlPath(sourcePath) && ShellHelper::PathExists(sourcePath)) {
        m_itemUpgraded[itemId] = true;
        if (ExtractAndSaveIcon(itemId, sourcePath, true)) {
            ComPtr<ID2D1Bitmap> hiBmp = LoadBitmapFromPng(rt, pngPath);
            if (hiBmp) bmp = std::move(hiBmp);
        }
    }
    if (bmp) {
        ID2D1Bitmap* raw = bmp.Get();
        m_itemBitmaps[itemId] = std::move(bmp);
        return raw;
    }

    m_itemFailed[itemId] = true;
    return nullptr;
}

ID2D1Bitmap* IconCache::GetFileBitmap(ID2D1RenderTarget* rt, const std::wstring& filePath) {
    if (!rt || filePath.empty()) return nullptr;
    auto it = m_fileBitmaps.find(filePath);
    if (it != m_fileBitmaps.end()) {
        return it->second.Get();
    }

    Initialize();
    HICON hIcon = ExtractHighResHIcon(filePath);
    if (!hIcon) return nullptr;
    ComPtr<ID2D1Bitmap> bmp = CreateBitmapFromHIcon(rt, hIcon);
    DestroyIcon(hIcon);
    if (!bmp) return nullptr;

    ID2D1Bitmap* raw = bmp.Get();
    m_fileBitmaps[filePath] = std::move(bmp);
    return raw;
}

ID2D1Bitmap* IconCache::GetCustomIconBitmap(ID2D1RenderTarget* rt, const std::wstring& iconPath) {
    if (!rt || iconPath.empty() || !ShellHelper::PathExists(iconPath)) return nullptr;
    auto it = m_fileBitmaps.find(iconPath);
    if (it != m_fileBitmaps.end()) return it->second.Get();

    std::wstring ext = ShellHelper::GetExtensionLower(iconPath);
    if (ext == L".png" || ext == L".jpg" || ext == L".jpeg" || ext == L".bmp" || ext == L".ico") {
        Initialize();
        ComPtr<ID2D1Bitmap> bmp = LoadBitmapFromPng(rt, iconPath);
        if (bmp) {
            ID2D1Bitmap* raw = bmp.Get();
            m_fileBitmaps[iconPath] = std::move(bmp);
            return raw;
        }
    }
    return GetFileBitmap(rt, iconPath);
}

void IconCache::RemoveItem(uint64_t itemId) {
    m_itemBitmaps.erase(itemId);
    m_itemFailed.erase(itemId);
    DeleteFileW(GetIconPngPath(itemId).c_str());
}

void IconCache::InvalidateItem(uint64_t itemId) {
    m_itemBitmaps.erase(itemId);
    m_itemFailed.erase(itemId);
}

bool IconCache::DownloadAndSaveFavicon(uint64_t itemId, const std::wstring& rawUrl) {
    if (itemId == 0 || rawUrl.empty()) return false;

    std::wstring url = rawUrl;
    if (url.rfind(L"www.", 0) == 0 || url.rfind(L"WWW.", 0) == 0) {
        url = L"https://" + url;
    }

    URL_COMPONENTS uc = {};
    uc.dwStructSize = sizeof(uc);
    wchar_t hostBuf[256] = {};
    uc.lpszHostName = hostBuf;
    uc.dwHostNameLength = _countof(hostBuf);
    if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &uc) || hostBuf[0] == L'\0') {
        return false;
    }

    auto tryFetch = [&](bool useHttps, INTERNET_PORT port, const wchar_t* path, std::vector<BYTE>& outBytes) -> bool {
        outBytes.clear();
        HINTERNET hSession = WinHttpOpen(L"YGLauncher/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                         WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!hSession) return false;
        // 严格 500ms 超时：500ms 内未抓到直接放弃，使用默认网址图标
        WinHttpSetTimeouts(hSession, 500, 500, 500, 500);

        HINTERNET hConnect = WinHttpConnect(hSession, hostBuf, port, 0);
        if (!hConnect) { WinHttpCloseHandle(hSession); return false; }

        DWORD flags = useHttps ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"GET", path, nullptr,
                                                WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if (!hRequest) {
            WinHttpCloseHandle(hConnect);
            WinHttpCloseHandle(hSession);
            return false;
        }

        // 允许自动跟随 301/302 重定向
        DWORD redirPolicy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
        WinHttpSetOption(hRequest, WINHTTP_OPTION_REDIRECT_POLICY, &redirPolicy, sizeof(redirPolicy));

        bool ok = false;
        if (WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(hRequest, nullptr)) {
            DWORD statusCode = 0;
            DWORD statusSize = sizeof(statusCode);
            WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX);
            if (statusCode == 200) {
                DWORD avail = 0;
                while (WinHttpQueryDataAvailable(hRequest, &avail) && avail > 0) {
                    if (outBytes.size() + avail > 512 * 1024) break; // 上限 512KB
                    size_t oldSz = outBytes.size();
                    outBytes.resize(oldSz + avail);
                    DWORD read = 0;
                    if (!WinHttpReadData(hRequest, outBytes.data() + oldSz, avail, &read)) break;
                    outBytes.resize(oldSz + read);
                }
                ok = (outBytes.size() >= 32);
            }
        }

        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return ok;
    };

    std::vector<BYTE> data;
    bool isHttps = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    INTERNET_PORT port = uc.nPort ? uc.nPort : (isHttps ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT);
    if (!tryFetch(isHttps, port, L"/favicon.ico", data)) {
        return false;
    }

    // 后台线程独立初始化 COM 与 WIC，将下载的 ico/png 转码保存为 data/icons/<id>.png
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool saved = false;
    {
        ComPtr<IWICImagingFactory> wic;
        if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
            ComPtr<IWICStream> memStream;
            if (SUCCEEDED(wic->CreateStream(&memStream)) &&
                SUCCEEDED(memStream->InitializeFromMemory(data.data(), static_cast<DWORD>(data.size())))) {
                ComPtr<IWICBitmapDecoder> decoder;
                if (SUCCEEDED(wic->CreateDecoderFromStream(memStream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder))) {
                    // 优先挑选最大尺寸的图标帧
                    UINT frameCount = 0;
                    decoder->GetFrameCount(&frameCount);
                    UINT bestIdx = 0;
                    UINT bestArea = 0;
                    for (UINT i = 0; i < frameCount; ++i) {
                        ComPtr<IWICBitmapFrameDecode> f;
                        UINT w = 0, h = 0;
                        if (SUCCEEDED(decoder->GetFrame(i, &f)) && SUCCEEDED(f->GetSize(&w, &h))) {
                            if (w * h >= bestArea) { bestArea = w * h; bestIdx = i; }
                        }
                    }

                    ComPtr<IWICBitmapFrameDecode> bestFrame;
                    if (SUCCEEDED(decoder->GetFrame(bestIdx, &bestFrame))) {
                        ComPtr<IWICFormatConverter> conv;
                        if (SUCCEEDED(wic->CreateFormatConverter(&conv)) &&
                            SUCCEEDED(conv->Initialize(bestFrame.Get(), GUID_WICPixelFormat32bppBGRA,
                                                       WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeMedianCut))) {
                            UINT w = 0, h = 0;
                            conv->GetSize(&w, &h);
                            std::wstring pngPath = GetIconPngPath(itemId);
                            ComPtr<IWICStream> outStream;
                            ComPtr<IWICBitmapEncoder> enc;
                            ComPtr<IWICBitmapFrameEncode> outFrame;
                            if (SUCCEEDED(wic->CreateStream(&outStream)) &&
                                SUCCEEDED(outStream->InitializeFromFilename(pngPath.c_str(), GENERIC_WRITE)) &&
                                SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
                                SUCCEEDED(enc->Initialize(outStream.Get(), WICBitmapEncoderNoCache)) &&
                                SUCCEEDED(enc->CreateNewFrame(&outFrame, nullptr)) &&
                                SUCCEEDED(outFrame->Initialize(nullptr))) {
                                outFrame->SetSize(w, h);
                                WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
                                outFrame->SetPixelFormat(&fmt);
                                if (SUCCEEDED(outFrame->WriteSource(conv.Get(), nullptr)) &&
                                    SUCCEEDED(outFrame->Commit()) &&
                                    SUCCEEDED(enc->Commit())) {
                                    saved = true;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    CoUninitialize();
    return saved;
}

void IconCache::ReleaseDeviceResources() {
    m_itemBitmaps.clear();
    m_fileBitmaps.clear();
    m_bgBitmap.Reset();
    m_cachedBgBlur = -1;
}

ID2D1Bitmap* IconCache::GetBackgroundBitmap(ID2D1RenderTarget* rt, const std::wstring& imagePath, int blurRadius) {
    if (!rt || imagePath.empty() || !ShellHelper::PathExists(imagePath)) {
        m_bgBitmap.Reset();
        m_cachedBgPath.clear();
        m_cachedBgBlur = -1;
        return nullptr;
    }

    blurRadius = std::clamp(blurRadius, 0, 20);
    if (m_bgBitmap && m_cachedBgPath == imagePath && m_cachedBgBlur == blurRadius) {
        return m_bgBitmap.Get();
    }

    if (!Initialize()) return nullptr;

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(m_wicFactory->CreateDecoderFromFilename(
            imagePath.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder))) {
        return nullptr;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) return nullptr;

    UINT origW = 0, origH = 0;
    frame->GetSize(&origW, &origH);
    if (origW == 0 || origH == 0) return nullptr;

    // 限制最大边为 720px，既足够高清又能让模糊耗时 < 8ms 且显存极低
    UINT targetW = origW;
    UINT targetH = origH;
    const UINT maxSide = 720;
    if (origW > maxSide || origH > maxSide) {
        double scale = static_cast<double>(maxSide) / static_cast<double>(std::max(origW, origH));
        targetW = std::max<UINT>(1, static_cast<UINT>(origW * scale));
        targetH = std::max<UINT>(1, static_cast<UINT>(origH * scale));
    }

    ComPtr<IWICBitmapSource> src = frame;
    if (targetW != origW || targetH != origH) {
        ComPtr<IWICBitmapScaler> scaler;
        if (SUCCEEDED(m_wicFactory->CreateBitmapScaler(&scaler)) &&
            SUCCEEDED(scaler->Initialize(frame.Get(), targetW, targetH, WICBitmapInterpolationModeFant))) {
            src = scaler;
        }
    }

    ComPtr<IWICFormatConverter> conv;
    if (FAILED(m_wicFactory->CreateFormatConverter(&conv))) return nullptr;
    if (FAILED(conv->Initialize(src.Get(), GUID_WICPixelFormat32bppPBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeMedianCut))) {
        return nullptr;
    }

    if (blurRadius == 0) {
        ComPtr<ID2D1Bitmap> bmp;
        if (FAILED(rt->CreateBitmapFromWicBitmap(conv.Get(), nullptr, &bmp))) return nullptr;
        m_bgBitmap = std::move(bmp);
        m_cachedBgPath = imagePath;
        m_cachedBgBlur = 0;
        return m_bgBitmap.Get();
    }

    // 快速 2-pass 分离式 Box Blur（O(W*H) 与半径无关）
    UINT stride = targetW * 4;
    std::vector<BYTE> bufA(stride * targetH);
    std::vector<BYTE> bufB(stride * targetH);
    if (FAILED(conv->CopyPixels(nullptr, stride, static_cast<UINT>(bufA.size()), bufA.data()))) {
        return nullptr;
    }

    int w = static_cast<int>(targetW);
    int h = static_cast<int>(targetH);
    int r = blurRadius;

    auto boxBlurH = [&](const std::vector<BYTE>& in, std::vector<BYTE>& out) {
        int div = r * 2 + 1;
        for (int y = 0; y < h; ++y) {
            const BYTE* rowIn = in.data() + y * stride;
            BYTE* rowOut = out.data() + y * stride;
            int sum[4] = { 0, 0, 0, 0 };
            for (int dx = -r; dx <= r; ++dx) {
                int sx = std::clamp(dx, 0, w - 1) * 4;
                for (int c = 0; c < 4; ++c) sum[c] += rowIn[sx + c];
            }
            for (int x = 0; x < w; ++x) {
                for (int c = 0; c < 4; ++c) rowOut[x * 4 + c] = static_cast<BYTE>(sum[c] / div);
                int addX = std::clamp(x + r + 1, 0, w - 1) * 4;
                int subX = std::clamp(x - r, 0, w - 1) * 4;
                for (int c = 0; c < 4; ++c) sum[c] += rowIn[addX + c] - rowIn[subX + c];
            }
        }
    };

    auto boxBlurV = [&](const std::vector<BYTE>& in, std::vector<BYTE>& out) {
        int div = r * 2 + 1;
        for (int x = 0; x < w; ++x) {
            int sum[4] = { 0, 0, 0, 0 };
            for (int dy = -r; dy <= r; ++dy) {
                int sy = std::clamp(dy, 0, h - 1) * static_cast<int>(stride) + x * 4;
                for (int c = 0; c < 4; ++c) sum[c] += in[sy + c];
            }
            for (int y = 0; y < h; ++y) {
                int dstIdx = y * static_cast<int>(stride) + x * 4;
                for (int c = 0; c < 4; ++c) out[dstIdx + c] = static_cast<BYTE>(sum[c] / div);
                int addY = std::clamp(y + r + 1, 0, h - 1) * static_cast<int>(stride) + x * 4;
                int subY = std::clamp(y - r, 0, h - 1) * static_cast<int>(stride) + x * 4;
                for (int c = 0; c < 4; ++c) sum[c] += in[addY + c] - in[subY + c];
            }
        }
    };

    for (int pass = 0; pass < 2; ++pass) {
        boxBlurH(bufA, bufB);
        boxBlurV(bufB, bufA);
    }

    D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    ComPtr<ID2D1Bitmap> bmp;
    if (FAILED(rt->CreateBitmap(D2D1::SizeU(targetW, targetH), bufA.data(), stride, props, &bmp))) {
        return nullptr;
    }

    m_bgBitmap = std::move(bmp);
    m_cachedBgPath = imagePath;
    m_cachedBgBlur = blurRadius;
    return m_bgBitmap.Get();
}

} // namespace sonic
