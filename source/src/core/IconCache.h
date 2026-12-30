#pragma once

#include <d2d1.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <cstdint>
#include <string>
#include <unordered_map>

namespace sonic {

// 图标持久化缓存：提取高清系统图标保存为 data/icons/<id>.png，按需懒加载为 D2D Bitmap
class IconCache {
public:
    IconCache();
    ~IconCache();

    bool Initialize();

    // 提取并持久化保存到 data/icons/<id>.png
    bool ExtractAndSaveIcon(uint64_t itemId, const std::wstring& sourcePath, bool overwrite = false);

    // 下载网站 favicon.ico 并通过 WIC 保存为 data/icons/<id>.png（可在后台线程调用）
    static bool DownloadAndSaveFavicon(uint64_t itemId, const std::wstring& url);

    // 通知缓存某项磁盘 PNG 已更新（清除内存旧图与失败标记）
    void InvalidateItem(uint64_t itemId);

    // 获取启动项对应的 D2D Bitmap（优先读内存缓存 -> 读本地 PNG -> 若缺失且源文件存在则提取）
    ID2D1Bitmap* GetItemBitmap(ID2D1RenderTarget* rt, uint64_t itemId, const std::wstring& sourcePath);

    // 获取任意文件（如插件 .exe）的 D2D Bitmap（仅内存缓存）
    ID2D1Bitmap* GetFileBitmap(ID2D1RenderTarget* rt, const std::wstring& filePath);

    // 获取自定义图标图片（支持 .png/.jpg/.bmp/.ico/.exe）
    ID2D1Bitmap* GetCustomIconBitmap(ID2D1RenderTarget* rt, const std::wstring& iconPath);

    // 获取皮肤背景图（支持 jpg/png/bmp 与快速模糊缓存）
    ID2D1Bitmap* GetBackgroundBitmap(ID2D1RenderTarget* rt, const std::wstring& imagePath, int blurRadius);

    // 删除某启动项的缓存（内存 + 磁盘 PNG）
    void RemoveItem(uint64_t itemId);

    // 释放所有 D2D 显存资源（设备重建或隐藏瘦身时调用）
    void ReleaseDeviceResources();

    static std::wstring GetIconPngPath(uint64_t itemId);

private:
    HICON ExtractHighResHIcon(const std::wstring& path);
    HBITMAP ExtractShellHighResBitmap(const std::wstring& path, int targetPx);
    bool SaveWicBitmapAsPng(IWICBitmap* wicBitmap, const std::wstring& pngPath);
    bool SaveHIconAsPng(HICON hIcon, const std::wstring& pngPath);
    bool SaveHBitmapAsPng(HBITMAP hBmp, const std::wstring& pngPath);
    Microsoft::WRL::ComPtr<ID2D1Bitmap> LoadBitmapFromPng(ID2D1RenderTarget* rt, const std::wstring& pngPath);
    Microsoft::WRL::ComPtr<ID2D1Bitmap> CreateBitmapFromHIcon(ID2D1RenderTarget* rt, HICON hIcon);

    Microsoft::WRL::ComPtr<IWICImagingFactory> m_wicFactory;
    std::unordered_map<uint64_t, Microsoft::WRL::ComPtr<ID2D1Bitmap>> m_itemBitmaps;
    std::unordered_map<uint64_t, bool> m_itemFailed;
    std::unordered_map<std::wstring, Microsoft::WRL::ComPtr<ID2D1Bitmap>> m_fileBitmaps;

    // 皮肤背景图缓存
    std::wstring m_cachedBgPath;
    int m_cachedBgBlur = -1;
    Microsoft::WRL::ComPtr<ID2D1Bitmap> m_bgBitmap;
};

} // namespace sonic
