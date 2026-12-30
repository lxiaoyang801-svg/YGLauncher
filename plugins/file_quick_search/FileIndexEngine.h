#pragma once

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fqs {

enum class FileCategory : uint8_t {
    Other = 0,
    Document = 1,
    Image = 2,
    Video = 3,
    Archive = 4,
    Program = 5
};

enum class FilterMode : int {
    All = 0,
    FileOnly = 1,
    FolderOnly = 2,
    Document = 3,
    Image = 4,
    Video = 5,
    Archive = 6,
    Program = 7
};

enum class SortColumn : int {
    Name = 0,
    Path = 1,
    Size = 2,
    Modified = 3
};

struct SearchHit {
    uint32_t entryIdx = 0;
    std::wstring name;
    std::wstring dirPath;
    std::wstring fullPath;
    bool isDir = false;
    FileCategory category = FileCategory::Other;
    int score = 0;

    // 懒加载元数据（仅对当前可见行或排序时按需读取）
    bool metaLoaded = false;
    uint64_t fileSize = 0;
    FILETIME lastWriteTime = {};
    std::wstring sizeText;
    std::wstring timeText;
};

struct IndexStatus {
    bool isIndexing = false;
    bool usedMft = false;
    size_t totalEntries = 0;
    size_t indexedVolumes = 0;
    std::wstring statusText;
};

class FileIndexEngine {
public:
    FileIndexEngine();
    ~FileIndexEngine();

    // 启动索引引擎（立即返回，后台加载对应模式快照；adminMode=true 时不自动用普通遍历覆盖 MFT 快照）
    void Start(const std::wstring& snapshotPath, bool adminMode, std::function<void()> onIndexUpdated);

    // 异步切换索引模式与对应快照文件（0 阻塞 UI 线程）：
    // 若目标快照已存在则后台秒切载入并回调 onSwitchDone(true)；若尚无快照则回调 onSwitchDone(false)
    void SwitchSnapshotAsync(const std::wstring& snapshotPath,
                             bool adminMode,
                             std::function<void(bool loaded)> onSwitchDone = nullptr);

    // 停止所有后台线程（OnUnload 时必须同步完成，防止热重载野线程崩溃）
    void Stop();

    // 手动触发全量重建索引
    void RebuildAsync();

    // 从磁盘快照重新载入（用于临时提权 MFT 进程建完快照后瞬时切换内存索引）
    bool ReloadFromSnapshot();

    // 设置外部建索状态提示（如临时提权 MFT 建索期间）
    void SetExternalIndexingState(bool busy);

    // 同步执行全盘建索并保存快照（供 rundll32 临时提权进程调用）
    static bool BuildAndSaveSnapshotSync(const std::wstring& snapshotPath);

    // 记录文件/文件夹被打开的次数（对齐 Everything Run Count 优先排序）
    void RecordOpen(const std::wstring& fullPath);

    // 毫秒级检索（线程安全，支持并发取消令牌）
    void Search(const std::wstring& rawQuery,
                FilterMode filter,
                bool useRegex,
                uint64_t generation,
                const std::atomic<uint64_t>& latestGen,
                std::vector<SearchHit>& outHits,
                double& outElapsedMs,
                size_t maxResults = 1500) const;

    // 按需填充可见行的文件大小与修改时间
    static void EnsureHitMetadata(SearchHit& hit);

    // 格式化文件大小与时间
    static std::wstring FormatFileSize(uint64_t bytes);
    static std::wstring FormatFileTime(const FILETIME& ft);

    IndexStatus GetStatus() const;

private:
    struct Entry {
        uint32_t dirIdx = 0;
        uint32_t nameOffset = 0;
        uint16_t nameLen = 0;
        uint8_t flags = 0; // bit0: isDir, bit1..3: FileCategory, bit7: deleted
        uint8_t driveIdx = 0;

        bool IsDir() const { return (flags & 1u) != 0; }
        bool IsDeleted() const { return (flags & 0x80u) != 0; }
        FileCategory Category() const { return static_cast<FileCategory>((flags >> 1) & 0x07u); }
    };

    struct UsnVolumeState {
        wchar_t driveLetter = L'C';
        DWORDLONG journalId = 0;
        USN nextUsn = 0;
    };

    struct IndexData {
        std::vector<std::wstring> dirs;
        std::vector<wchar_t> namePool;
        std::vector<Entry> entries;
        std::vector<UsnVolumeState> usnVolumes;
        bool usedMft = false;
        size_t volumeCount = 0;
    };

    void WorkerMain(bool loadSnapshotFirst);
    void RealtimeWatchMain();
    void ApplyIncrementalAdd(const std::wstring& fullPath);
    void ApplyIncrementalRemove(const std::wstring& fullPath);
    bool PollUsnChanges();
    bool BuildAllVolumes(IndexData& outData);
    bool TryIndexVolumeMft(wchar_t driveLetter, IndexData& outData);
    void IndexVolumeWalk(wchar_t driveLetter, IndexData& outData);
    bool SaveSnapshot(const IndexData& data, const std::wstring& path) const;
    bool LoadSnapshot(IndexData& outData, const std::wstring& path) const;
    void SaveRunCountsLocked() const;
    void LoadRunCounts();

    struct RunStat {
        std::wstring origPath;
        uint32_t count = 0;
        uint64_t lastTime = 0;
    };

    static FileCategory ClassifyExtension(const wchar_t* name, size_t len);
    static bool ShouldSkipDirName(const wchar_t* name);
    static bool IsSystemNoiseDir(const std::wstring& dirPath);
    static bool WildcardMatch(const wchar_t* pat, size_t patLen, const wchar_t* str, size_t strLen);
    static std::wstring ToLowerFast(const std::wstring& s);
    static bool IsPureAsciiAlphaNum(const std::wstring& s);
    static bool HasNonAscii(const wchar_t* s, size_t len);

    mutable std::mutex m_pathMutex;
    std::wstring m_snapshotPath;
    std::function<void(bool)> m_onSwitchDone;
    std::atomic<bool> m_adminMode{ false };
    std::atomic<bool> m_switchRequested{ false };
    std::wstring m_runCountPath;
    std::vector<std::wstring> m_userPriorityDirs; // 桌面/下载/文档路径前缀
    std::function<void()> m_onUpdated;

    mutable std::mutex m_dataMutex;
    IndexData m_data;
    mutable std::mutex m_runMutex;
    std::unordered_map<std::wstring, RunStat> m_runCounts;

    std::atomic<bool> m_stopFlag{ false };
    std::atomic<bool> m_isIndexing{ false };
    std::atomic<bool> m_rebuildRequested{ false };
    HANDLE m_wakeEvent = nullptr;
    HANDLE m_watchStopEvent = nullptr;
    std::thread m_worker;
    std::thread m_watchThread;
};

} // namespace fqs
