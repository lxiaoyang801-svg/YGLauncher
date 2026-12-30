#pragma once

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fqs {

struct ContentHit {
    std::wstring name;
    std::wstring dirPath;
    std::wstring fullPath;
    std::wstring snippet;   // 命中的正文片段
    int lineNumber = 0;     // 命中行号（纯文本有效，Office/IFilter 为 0）
    int matchCount = 1;     // 该文件内命中次数
};

struct ContentSearchStats {
    bool isSearching = false;
    size_t scannedFiles = 0;
    size_t matchedFiles = 0;
    double elapsedMs = 0.0;
};

class ContentSearchEngine {
public:
    ContentSearchEngine();
    ~ContentSearchEngine();

    // 启动后台文档正文搜索（自动取消上一次未完成搜索）
    void StartSearch(const std::wstring& rootDir,
                     const std::wstring& query,
                     bool useRegex,
                     std::function<void()> onBatchUpdate);

    // 取消当前搜索并等待后台线程安全退出（OnUnload 必调）
    void Stop();

    // 线程安全拷贝当前已命中的结果与进度统计
    void GetSnapshot(std::vector<ContentHit>& outHits, ContentSearchStats& outStats) const;

private:
    static bool ExtractDocumentText(const std::wstring& filePath, const std::wstring& extLower, std::wstring& outText);
    static bool ReadPlainTextFile(const std::wstring& filePath, std::wstring& outText);
    static bool ExtractOfficeOpenXmlText(const std::wstring& filePath, const std::wstring& extLower, std::wstring& outText);
    static bool ExtractViaIFilter(const std::wstring& filePath, std::wstring& outText);
    static std::wstring StripXmlTagsToText(const std::string& xmlUtf8);
    static bool IsSupportedExtension(const std::wstring& extLower);

    mutable std::mutex m_mutex;
    std::vector<ContentHit> m_hits;
    ContentSearchStats m_stats;

    std::atomic<uint64_t> m_gen{ 0 };
    std::atomic<bool> m_cancel{ false };
    std::thread m_worker;
};

} // namespace fqs
