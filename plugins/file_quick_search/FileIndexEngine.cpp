#include "FileIndexEngine.h"
#include "core/PinyinHelper.h"

#include <shlobj.h>
#include <winioctl.h>
#include <algorithm>
#include <chrono>
#include <cwctype>
#include <deque>
#include <regex>
#include <sstream>
#include <unordered_map>

namespace fqs {

namespace {

constexpr uint32_t kSnapshotMagic = 0x53514659; // "YFQS"
constexpr uint32_t kSnapshotVersion = 1;
constexpr size_t kMaxWalkEntriesPerDrive = 600000;

inline wchar_t FastLowerW(wchar_t c) {
    if (c >= L'A' && c <= L'Z') return static_cast<wchar_t>(c + (L'a' - L'A'));
    return c;
}

bool ContainsLowerICase(const wchar_t* hayRaw, size_t hayLen, const wchar_t* needleLow, size_t needleLen) {
    if (needleLen == 0) return true;
    if (needleLen > hayLen) return false;
    wchar_t first = needleLow[0];
    size_t limit = hayLen - needleLen;
    for (size_t i = 0; i <= limit; ++i) {
        if (FastLowerW(hayRaw[i]) == first) {
            bool match = true;
            for (size_t j = 1; j < needleLen; ++j) {
                if (FastLowerW(hayRaw[i + j]) != needleLow[j]) { match = false; break; }
            }
            if (match) return true;
        }
    }
    return false;
}

bool StartsWithICase(const wchar_t* hayRaw, size_t hayLen, const wchar_t* prefixLow, size_t prefixLen) {
    if (prefixLen > hayLen) return false;
    for (size_t i = 0; i < prefixLen; ++i) {
        if (FastLowerW(hayRaw[i]) != prefixLow[i]) return false;
    }
    return true;
}

bool EqualsICase(const wchar_t* a, size_t aLen, const wchar_t* bLow, size_t bLen) {
    if (aLen != bLen) return false;
    for (size_t i = 0; i < aLen; ++i) {
        if (FastLowerW(a[i]) != bLow[i]) return false;
    }
    return true;
}

inline bool MatchesFilter(FilterMode filter, bool isDir, FileCategory cat) {
    switch (filter) {
    case FilterMode::All:        return true;
    case FilterMode::FileOnly:   return !isDir;
    case FilterMode::FolderOnly: return isDir;
    case FilterMode::Document:   return !isDir && cat == FileCategory::Document;
    case FilterMode::Image:      return !isDir && cat == FileCategory::Image;
    case FilterMode::Video:      return !isDir && cat == FileCategory::Video;
    case FilterMode::Archive:    return !isDir && cat == FileCategory::Archive;
    case FilterMode::Program:    return !isDir && cat == FileCategory::Program;
    default:                     return true;
    }
}

} // namespace

FileIndexEngine::FileIndexEngine() {
    m_wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    m_watchStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
}

FileIndexEngine::~FileIndexEngine() {
    Stop();
    if (m_wakeEvent) {
        CloseHandle(m_wakeEvent);
        m_wakeEvent = nullptr;
    }
    if (m_watchStopEvent) {
        CloseHandle(m_watchStopEvent);
        m_watchStopEvent = nullptr;
    }
}

void FileIndexEngine::Start(const std::wstring& snapshotPath, bool adminMode, std::function<void()> onIndexUpdated) {
    Stop();
    {
        std::lock_guard<std::mutex> lk(m_pathMutex);
        m_snapshotPath = snapshotPath;
    }
    m_adminMode.store(adminMode);
    size_t sl = snapshotPath.rfind(L'\\');
    m_runCountPath = (sl != std::wstring::npos)
        ? (snapshotPath.substr(0, sl + 1) + L"run_counts.bin")
        : L"";

    m_userPriorityDirs.clear();
    auto addPrio = [&](REFKNOWNFOLDERID fid) {
        PWSTR p = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(fid, 0, nullptr, &p)) && p) {
            m_userPriorityDirs.push_back(ToLowerFast(p));
            CoTaskMemFree(p);
        }
    };
    addPrio(FOLDERID_Desktop);
    addPrio(FOLDERID_Downloads);
    addPrio(FOLDERID_Documents);
    LoadRunCounts();

    m_onUpdated = std::move(onIndexUpdated);
    m_stopFlag.store(false);
    m_rebuildRequested.store(false);
    if (m_wakeEvent) ResetEvent(m_wakeEvent);
    if (m_watchStopEvent) ResetEvent(m_watchStopEvent);
    m_worker = std::thread(&FileIndexEngine::WorkerMain, this, true);
    m_watchThread = std::thread(&FileIndexEngine::RealtimeWatchMain, this);
}

void FileIndexEngine::RecordOpen(const std::wstring& fullPath) {
    if (fullPath.empty()) return;
    std::wstring key = ToLowerFast(fullPath);
    FILETIME ft = {};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER li = {};
    li.LowPart = ft.dwLowDateTime;
    li.HighPart = ft.dwHighDateTime;

    std::lock_guard<std::mutex> lk(m_runMutex);
    auto& st = m_runCounts[key];
    st.origPath = fullPath;
    st.count += 1;
    st.lastTime = li.QuadPart;
    SaveRunCountsLocked();
}

void FileIndexEngine::SaveRunCountsLocked() const {
    if (m_runCountPath.empty()) return;
    std::wstring tmp = m_runCountPath + L".tmp";
    HANDLE hFile = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return;
    bool ok = true;
    auto writeRaw = [&](const void* p, DWORD bytes) {
        if (!ok || bytes == 0) return;
        DWORD w = 0;
        if (!WriteFile(hFile, p, bytes, &w, nullptr) || w != bytes) ok = false;
    };
    uint32_t magic = 0x54435259; // "YRCT"
    uint32_t ver = 1;
    uint32_t cnt = static_cast<uint32_t>(m_runCounts.size());
    writeRaw(&magic, sizeof(magic));
    writeRaw(&ver, sizeof(ver));
    writeRaw(&cnt, sizeof(cnt));
    for (const auto& kv : m_runCounts) {
        const std::wstring& pathToSave = kv.second.origPath.empty() ? kv.first : kv.second.origPath;
        uint32_t len = static_cast<uint32_t>(pathToSave.size());
        writeRaw(&len, sizeof(len));
        if (len > 0) writeRaw(pathToSave.data(), len * sizeof(wchar_t));
        writeRaw(&kv.second.count, sizeof(kv.second.count));
        writeRaw(&kv.second.lastTime, sizeof(kv.second.lastTime));
    }
    BOOL flushed = ok ? FlushFileBuffers(hFile) : FALSE;
    CloseHandle(hFile);
    if (ok && flushed) {
        MoveFileExW(tmp.c_str(), m_runCountPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    } else {
        DeleteFileW(tmp.c_str());
    }
}

void FileIndexEngine::LoadRunCounts() {
    std::lock_guard<std::mutex> lk(m_runMutex);
    m_runCounts.clear();
    if (m_runCountPath.empty()) return;
    HANDLE hFile = CreateFileW(m_runCountPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return;
    auto readRaw = [&](void* p, DWORD bytes) -> bool {
        if (bytes == 0) return true;
        DWORD r = 0;
        return ReadFile(hFile, p, bytes, &r, nullptr) && r == bytes;
    };
    uint32_t magic = 0, ver = 0, cnt = 0;
    if (readRaw(&magic, sizeof(magic)) && magic == 0x54435259 &&
        readRaw(&ver, sizeof(ver)) && ver == 1 &&
        readRaw(&cnt, sizeof(cnt)) && cnt <= 50000) {
        for (uint32_t i = 0; i < cnt; ++i) {
            uint32_t len = 0;
            if (!readRaw(&len, sizeof(len)) || len == 0 || len > 4096) break;
            std::wstring orig(len, L'\0');
            RunStat st;
            if (!readRaw(&orig[0], len * sizeof(wchar_t)) ||
                !readRaw(&st.count, sizeof(st.count)) ||
                !readRaw(&st.lastTime, sizeof(st.lastTime))) break;
            std::wstring key = ToLowerFast(orig);
            st.origPath = std::move(orig);
            m_runCounts[std::move(key)] = std::move(st);
        }
    }
    CloseHandle(hFile);
}

bool FileIndexEngine::IsSystemNoiseDir(const std::wstring& dirPath) {
    const size_t n = dirPath.size();
    if (n < 3) return false;
    const wchar_t* p = dirPath.c_str();
    // 零堆分配前缀与子串检查（避免 10 万目录产生 10 万次临时 std::wstring 分配）
    if (n >= 10 && _wcsnicmp(p, L"C:\\Windows", 10) == 0) return true;
    if (n >= 14 && _wcsnicmp(p, L"C:\\ProgramData", 14) == 0) return true;
    if (n >= 16 && _wcsnicmp(p, L"C:\\Program Files", 16) == 0) return true;
    if (ContainsLowerICase(p, n, L"\\appdata\\", 9)) return true;
    if (ContainsLowerICase(p, n, L"\\$recycle.bin", 13)) return true;
    return false;
}

void FileIndexEngine::Stop() {
    m_stopFlag.store(true);
    if (m_wakeEvent) SetEvent(m_wakeEvent);
    if (m_watchStopEvent) SetEvent(m_watchStopEvent);
    if (m_watchThread.joinable()) {
        m_watchThread.join();
    }
    if (m_worker.joinable()) {
        m_worker.join();
    }
    m_isIndexing.store(false);
}

void FileIndexEngine::SwitchSnapshotAsync(const std::wstring& snapshotPath,
                                          bool adminMode,
                                          std::function<void(bool loaded)> onSwitchDone) {
    {
        std::lock_guard<std::mutex> lk(m_pathMutex);
        m_snapshotPath = snapshotPath;
        m_onSwitchDone = std::move(onSwitchDone);
    }
    m_adminMode.store(adminMode);
    m_switchRequested.store(true);
    if (m_wakeEvent) SetEvent(m_wakeEvent);
}

void FileIndexEngine::RebuildAsync() {
    m_rebuildRequested.store(true);
    if (m_wakeEvent) SetEvent(m_wakeEvent);
}

bool FileIndexEngine::ReloadFromSnapshot() {
    std::wstring snapPath;
    {
        std::lock_guard<std::mutex> lk(m_pathMutex);
        snapPath = m_snapshotPath;
    }
    if (snapPath.empty()) return false;
    IndexData snap;
    if (!LoadSnapshot(snap, snapPath) || snap.entries.empty()) return false;
    {
        std::lock_guard<std::mutex> lk(m_dataMutex);
        m_data = std::move(snap);
    }
    if (!m_stopFlag.load() && m_onUpdated) m_onUpdated();
    return true;
}

void FileIndexEngine::SetExternalIndexingState(bool busy) {
    m_isIndexing.store(busy);
    if (!m_stopFlag.load() && m_onUpdated) m_onUpdated();
}

bool FileIndexEngine::BuildAndSaveSnapshotSync(const std::wstring& snapshotPath) {
    if (snapshotPath.empty()) return false;
    FileIndexEngine temp;
    IndexData fresh;
    if (!temp.BuildAllVolumes(fresh) || fresh.entries.empty()) return false;
    return temp.SaveSnapshot(fresh, snapshotPath);
}

IndexStatus FileIndexEngine::GetStatus() const {
    IndexStatus st;
    st.isIndexing = m_isIndexing.load();
    std::lock_guard<std::mutex> lk(m_dataMutex);
    st.usedMft = m_data.usedMft;
    st.totalEntries = m_data.entries.size();
    st.indexedVolumes = m_data.volumeCount;
    if (st.isIndexing) {
        st.statusText = st.totalEntries > 0
            ? (L"后台刷新索引中...（已就绪 " + std::to_wstring(st.totalEntries) + L" 项）")
            : L"正在加载/建立文件索引...";
    } else {
        st.statusText = std::wstring(st.usedMft ? L"NTFS MFT 全盘索引 + 实时监听 · " : L"目录快照 + 实时监听 · ") +
                        std::to_wstring(st.totalEntries) + L" 项";
    }
    return st;
}

bool FileIndexEngine::IsPureAsciiAlphaNum(const std::wstring& s) {
    if (s.empty()) return false;
    for (wchar_t c : s) {
        if (!((c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9'))) return false;
    }
    return true;
}

bool FileIndexEngine::HasNonAscii(const wchar_t* s, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        if (s[i] >= 128) return true;
    }
    return false;
}

std::wstring FileIndexEngine::ToLowerFast(const std::wstring& s) {
    std::wstring out;
    out.resize(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        out[i] = FastLowerW(s[i]);
    }
    return out;
}

FileCategory FileIndexEngine::ClassifyExtension(const wchar_t* name, size_t len) {
    size_t dot = len;
    for (size_t i = len; i > 0; --i) {
        if (name[i - 1] == L'.') { dot = i - 1; break; }
    }
    if (dot >= len || len - dot > 10) return FileCategory::Other;

    wchar_t ext[12] = {};
    size_t extLen = len - dot - 1;
    for (size_t i = 0; i < extLen; ++i) {
        ext[i] = FastLowerW(name[dot + 1 + i]);
    }
    ext[extLen] = L'\0';

    auto eq = [&](const wchar_t* s) { return wcscmp(ext, s) == 0; };

    if (eq(L"exe") || eq(L"msi") || eq(L"bat") || eq(L"cmd") || eq(L"lnk") || eq(L"com") || eq(L"ps1")) {
        return FileCategory::Program;
    }
    if (eq(L"doc") || eq(L"docx") || eq(L"xls") || eq(L"xlsx") || eq(L"ppt") || eq(L"pptx") ||
        eq(L"pdf") || eq(L"txt") || eq(L"md") || eq(L"wps") || eq(L"et") || eq(L"dps") ||
        eq(L"csv") || eq(L"json") || eq(L"xml") || eq(L"ini") || eq(L"log") || eq(L"rtf") ||
        eq(L"cpp") || eq(L"h") || eq(L"hpp") || eq(L"c") || eq(L"py") || eq(L"js") || eq(L"ts")) {
        return FileCategory::Document;
    }
    if (eq(L"png") || eq(L"jpg") || eq(L"jpeg") || eq(L"bmp") || eq(L"gif") || eq(L"webp") ||
        eq(L"ico") || eq(L"svg") || eq(L"tif") || eq(L"tiff") || eq(L"psd") || eq(L"heic")) {
        return FileCategory::Image;
    }
    if (eq(L"mp4") || eq(L"mkv") || eq(L"avi") || eq(L"mov") || eq(L"wmv") || eq(L"flv") ||
        eq(L"webm") || eq(L"m4v") || eq(L"ts") || eq(L"mp3") || eq(L"wav") || eq(L"flac")) {
        return FileCategory::Video;
    }
    if (eq(L"zip") || eq(L"rar") || eq(L"7z") || eq(L"tar") || eq(L"gz") || eq(L"bz2") ||
        eq(L"xz") || eq(L"iso") || eq(L"cab")) {
        return FileCategory::Archive;
    }
    return FileCategory::Other;
}

bool FileIndexEngine::ShouldSkipDirName(const wchar_t* name) {
    if (!name || !name[0]) return true;
    if (name[0] == L'$') return true; // $Recycle.Bin, $Windows.~BT, etc.
    if (_wcsicmp(name, L"System Volume Information") == 0) return true;
    if (_wcsicmp(name, L"WinSxS") == 0) return true;
    if (_wcsicmp(name, L"Installer") == 0) return true;
    if (_wcsicmp(name, L"node_modules") == 0) return true;
    if (_wcsicmp(name, L".git") == 0) return true;
    if (_wcsicmp(name, L"__pycache__") == 0) return true;
    if (_wcsicmp(name, L"Temp") == 0) return true;
    if (_wcsicmp(name, L"Cache") == 0) return true;
    if (_wcsicmp(name, L"Code Cache") == 0) return true;
    return false;
}

bool FileIndexEngine::WildcardMatch(const wchar_t* pat, size_t patLen, const wchar_t* str, size_t strLen) {
    size_t p = 0, s = 0;
    size_t starIdx = std::wstring::npos;
    size_t matchIdx = 0;
    while (s < strLen) {
        if (p < patLen && (pat[p] == L'?' || pat[p] == FastLowerW(str[s]))) {
            ++p;
            ++s;
        } else if (p < patLen && pat[p] == L'*') {
            starIdx = p++;
            matchIdx = s;
        } else if (starIdx != std::wstring::npos) {
            p = starIdx + 1;
            s = ++matchIdx;
        } else {
            return false;
        }
    }
    while (p < patLen && pat[p] == L'*') ++p;
    return p == patLen;
}

void FileIndexEngine::WorkerMain(bool loadSnapshotFirst) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

    auto getSnapPath = [&]() -> std::wstring {
        std::lock_guard<std::mutex> lk(m_pathMutex);
        return m_snapshotPath;
    };

    bool hadSnapshot = false;
    std::wstring initPath = getSnapPath();
    if (loadSnapshotFirst && !initPath.empty()) {
        IndexData snap;
        if (LoadSnapshot(snap, initPath) && !snap.entries.empty()) {
            {
                std::lock_guard<std::mutex> lk(m_dataMutex);
                m_data = std::move(snap);
            }
            hadSnapshot = true;
            if (m_onUpdated) m_onUpdated();
        }
    }

    auto isElevatedNow = []() -> bool {
        HANDLE hTok = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hTok)) return false;
        TOKEN_ELEVATION elev = {};
        DWORD cb = 0;
        bool ok = GetTokenInformation(hTok, TokenElevation, &elev, sizeof(elev), &cb) && (elev.TokenIsElevated != 0);
        CloseHandle(hTok);
        return ok;
    };

    auto runBuild = [&]() {
        if (m_stopFlag.load()) return;
        bool targetAdmin = m_adminMode.load();
        // 处于管理员模式但当前进程非提权时，绝不用普通目录遍历覆写 index_mft.bin
        if (targetAdmin && !isElevatedNow()) return;
        std::wstring targetPath = getSnapPath();
        m_isIndexing.store(true);
        if (m_onUpdated) m_onUpdated();

        IndexData fresh;
        if (BuildAllVolumes(fresh) && !m_stopFlag.load()) {
            SaveSnapshot(fresh, targetPath);
            // 若建索期间用户已切换到另一模式，只落盘不覆盖当前已切换的视图
            if (m_adminMode.load() == targetAdmin) {
                std::lock_guard<std::mutex> lk(m_dataMutex);
                m_data = std::move(fresh);
            }
        }
        m_isIndexing.store(false);
        if (!m_stopFlag.load() && m_onUpdated) m_onUpdated();
    };

    auto runSwitch = [&]() {
        if (m_stopFlag.load()) return;
        std::wstring targetPath;
        std::function<void(bool)> doneCb;
        {
            std::lock_guard<std::mutex> lk(m_pathMutex);
            targetPath = m_snapshotPath;
            doneCb = std::move(m_onSwitchDone);
        }
        bool targetAdmin = m_adminMode.load();
        m_isIndexing.store(true);
        if (m_onUpdated) m_onUpdated();

        IndexData snap;
        bool loaded = (!targetPath.empty() && LoadSnapshot(snap, targetPath) && !snap.entries.empty());
        // 若加载期间用户又切换了模式，丢弃过期结果等下一次循环处理
        if (m_adminMode.load() == targetAdmin && !m_stopFlag.load()) {
            {
                std::lock_guard<std::mutex> lk(m_dataMutex);
                m_data = loaded ? std::move(snap) : IndexData{};
            }
            m_isIndexing.store(false);
            if (m_onUpdated) m_onUpdated();
            if (doneCb) doneCb(loaded);
            if (!loaded && !targetAdmin) {
                // 普通模式尚无快照，后台自动建一次
                runBuild();
            }
        } else {
            m_isIndexing.store(false);
        }
    };

    // 普通模式且无快照时立即建索；管理员模式若无快照由用户打开窗口或勾选时按需提权建索（开机绝不擅自弹 UAC）
    if (!hadSnapshot && !m_adminMode.load()) {
        runBuild();
    } else if (!m_adminMode.load() && m_wakeEvent) {
        DWORD waitRes = WaitForSingleObject(m_wakeEvent, 3000);
        if (!m_stopFlag.load()) {
            if (m_switchRequested.exchange(false)) {
                runSwitch();
            } else if (waitRes == WAIT_TIMEOUT || m_rebuildRequested.exchange(false)) {
                runBuild();
            }
        }
    }

    // 常驻等待切换/重建指令；普通模式每 10 分钟静默刷新，管理员 MFT 快照模式仅靠实时目录监听维护（不降级覆盖）
    int idleTicks = 0;
    while (!m_stopFlag.load()) {
        if (!m_wakeEvent) break;
        if (m_switchRequested.exchange(false)) {
            runSwitch();
            idleTicks = 0;
            continue;
        }
        bool hasUsn = false;
        {
            std::lock_guard<std::mutex> lk(m_dataMutex);
            hasUsn = m_data.usedMft && !m_data.usnVolumes.empty() && isElevatedNow();
        }
        DWORD waitMs = hasUsn ? 2000 : (10 * 60 * 1000);
        DWORD wr = WaitForSingleObject(m_wakeEvent, waitMs);
        if (m_stopFlag.load()) break;
        if (m_switchRequested.exchange(false)) {
            runSwitch();
            idleTicks = 0;
        } else if (wr == WAIT_OBJECT_0 && m_rebuildRequested.exchange(false)) {
            runBuild();
            idleTicks = 0;
        } else if (wr == WAIT_TIMEOUT) {
            if (hasUsn) {
                if (PollUsnChanges()) {
                    runBuild();
                    idleTicks = 0;
                } else if (++idleTicks >= 300) {
                    runBuild();
                    idleTicks = 0;
                }
            } else if (!m_adminMode.load()) {
                runBuild();
            }
        }
    }
}

void FileIndexEngine::ApplyIncrementalAdd(const std::wstring& fullPath) {
    if (fullPath.empty()) return;
    size_t slash = fullPath.rfind(L'\\');
    if (slash == std::wstring::npos || slash + 1 >= fullPath.size()) return;
    std::wstring dirPath = (slash == 2 && fullPath[1] == L':') ? fullPath.substr(0, 3) : fullPath.substr(0, slash);
    std::wstring name = fullPath.substr(slash + 1);
    if (name.empty() || name.size() > 65535 || name[0] == L'$') return;

    DWORD attrs = GetFileAttributesW(fullPath.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) return;
    bool isDir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (isDir && ShouldSkipDirName(name.c_str())) return;

    std::wstring nameLow = ToLowerFast(name);
    uint8_t driveIdx = (fullPath.size() >= 2 && fullPath[1] == L':')
        ? static_cast<uint8_t>(towupper(fullPath[0]) - L'A') : 0;

    std::lock_guard<std::mutex> lk(m_dataMutex);
    uint32_t dirIdx = UINT32_MAX;
    for (size_t i = m_data.dirs.size(); i > 0; --i) {
        if (_wcsicmp(m_data.dirs[i - 1].c_str(), dirPath.c_str()) == 0) {
            dirIdx = static_cast<uint32_t>(i - 1);
            break;
        }
    }
    if (dirIdx == UINT32_MAX) {
        dirIdx = static_cast<uint32_t>(m_data.dirs.size());
        m_data.dirs.push_back(dirPath);
    }

    // 若已存在同名条目则取消删除标记即可，避免重复
    for (auto& e : m_data.entries) {
        if (e.dirIdx == dirIdx && EqualsICase(m_data.namePool.data() + e.nameOffset, e.nameLen, nameLow.data(), nameLow.size())) {
            e.flags &= ~0x80u;
            return;
        }
    }

    Entry e;
    e.dirIdx = dirIdx;
    e.nameOffset = static_cast<uint32_t>(m_data.namePool.size());
    e.nameLen = static_cast<uint16_t>(name.size());
    FileCategory cat = isDir ? FileCategory::Other : ClassifyExtension(name.c_str(), name.size());
    e.flags = static_cast<uint8_t>((isDir ? 1u : 0u) | (static_cast<uint8_t>(cat) << 1));
    e.driveIdx = driveIdx;
    m_data.namePool.insert(m_data.namePool.end(), name.begin(), name.end());
    m_data.entries.push_back(e);
}

void FileIndexEngine::ApplyIncrementalRemove(const std::wstring& fullPath) {
    if (fullPath.empty()) return;
    size_t slash = fullPath.rfind(L'\\');
    if (slash == std::wstring::npos || slash + 1 >= fullPath.size()) return;
    std::wstring dirPath = (slash == 2 && fullPath[1] == L':') ? fullPath.substr(0, 3) : fullPath.substr(0, slash);
    std::wstring nameLow = ToLowerFast(fullPath.substr(slash + 1));

    std::lock_guard<std::mutex> lk(m_dataMutex);
    uint32_t dirIdx = UINT32_MAX;
    for (size_t i = m_data.dirs.size(); i > 0; --i) {
        if (_wcsicmp(m_data.dirs[i - 1].c_str(), dirPath.c_str()) == 0) {
            dirIdx = static_cast<uint32_t>(i - 1);
            break;
        }
    }
    if (dirIdx == UINT32_MAX) return;
    for (auto& e : m_data.entries) {
        if (!e.IsDeleted() && e.dirIdx == dirIdx &&
            EqualsICase(m_data.namePool.data() + e.nameOffset, e.nameLen, nameLow.data(), nameLow.size())) {
            e.flags |= 0x80u;
        }
    }
}

bool FileIndexEngine::PollUsnChanges() {
    std::vector<UsnVolumeState> vols;
    {
        std::lock_guard<std::mutex> lk(m_dataMutex);
        vols = m_data.usnVolumes;
    }
    bool anyChanged = false;
    for (auto& vs : vols) {
        wchar_t volPath[16] = {};
        swprintf_s(volPath, L"\\\\.\\%c:", vs.driveLetter);
        HANDLE hVol = CreateFileW(volPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  nullptr, OPEN_EXISTING, 0, nullptr);
        if (hVol == INVALID_HANDLE_VALUE) continue;

        USN_JOURNAL_DATA_V0 jd = {};
        DWORD ret = 0;
        if (DeviceIoControl(hVol, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &jd, sizeof(jd), &ret, nullptr)) {
            if (jd.UsnJournalID == vs.journalId && jd.NextUsn > vs.nextUsn) {
                READ_USN_JOURNAL_DATA_V0 rjd = {};
                rjd.StartUsn = vs.nextUsn;
                rjd.ReasonMask = USN_REASON_FILE_CREATE | USN_REASON_FILE_DELETE |
                                 USN_REASON_RENAME_OLD_NAME | USN_REASON_RENAME_NEW_NAME;
                rjd.UsnJournalID = vs.journalId;
                BYTE buf[16384] = {};
                DWORD rBytes = 0;
                if (DeviceIoControl(hVol, FSCTL_READ_USN_JOURNAL, &rjd, sizeof(rjd),
                                    buf, sizeof(buf), &rBytes, nullptr) && rBytes > sizeof(USN)) {
                    anyChanged = true;
                }
                vs.nextUsn = jd.NextUsn;
            }
        }
        CloseHandle(hVol);
    }
    if (!anyChanged) {
        std::lock_guard<std::mutex> lk(m_dataMutex);
        m_data.usnVolumes = vols;
    }
    return anyChanged;
}

void FileIndexEngine::RealtimeWatchMain() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

    // 收集高频目录（桌面、下载、文档 + 非系统固定盘符根目录）进行低开销实时监控
    std::vector<std::wstring> watchDirs;
    auto addKnown = [&](REFKNOWNFOLDERID fid) {
        PWSTR p = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(fid, 0, nullptr, &p)) && p) {
            watchDirs.emplace_back(p);
            CoTaskMemFree(p);
        }
    };
    addKnown(FOLDERID_Desktop);
    addKnown(FOLDERID_Downloads);
    addKnown(FOLDERID_Documents);

    DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26 && watchDirs.size() < 12; ++i) {
        if ((mask & (1u << i)) == 0) continue;
        wchar_t letter = static_cast<wchar_t>(L'A' + i);
        if (letter == L'C') continue; // C 盘通过上面高频用户目录监控，避免系统日志狂刷
        wchar_t root[4] = { letter, L':', L'\\', L'\0' };
        if (GetDriveTypeW(root) == DRIVE_FIXED) {
            watchDirs.emplace_back(root);
        }
    }

    struct WatchSlot {
        std::wstring baseDir;
        HANDLE hDir = INVALID_HANDLE_VALUE;
        HANDLE hEvent = nullptr;
        OVERLAPPED ov = {};
        std::vector<BYTE> buf;
    };

    std::vector<WatchSlot> slots;
    slots.reserve(watchDirs.size());
    std::vector<HANDLE> waitHandles;
    waitHandles.push_back(m_watchStopEvent);

    for (const auto& dir : watchDirs) {
        HANDLE hDir = CreateFileW(dir.c_str(), FILE_LIST_DIRECTORY,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING,
                                  FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
        if (hDir == INVALID_HANDLE_VALUE) continue;
        HANDLE hEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!hEvt) { CloseHandle(hDir); continue; }

        WatchSlot ws;
        ws.baseDir = dir;
        ws.hDir = hDir;
        ws.hEvent = hEvt;
        ws.ov.hEvent = hEvt;
        ws.buf.resize(16384);
        slots.push_back(std::move(ws));
    }

    auto armSlot = [](WatchSlot& s) -> bool {
        ResetEvent(s.hEvent);
        s.ov = {};
        s.ov.hEvent = s.hEvent;
        return ReadDirectoryChangesW(
            s.hDir, s.buf.data(), static_cast<DWORD>(s.buf.size()), TRUE,
            FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME,
            nullptr, &s.ov, nullptr) != FALSE;
    };

    for (auto& s : slots) {
        if (armSlot(s)) {
            waitHandles.push_back(s.hEvent);
        }
    }

    while (!m_stopFlag.load() && waitHandles.size() > 1) {
        DWORD wr = WaitForMultipleObjects(static_cast<DWORD>(waitHandles.size()), waitHandles.data(), FALSE, INFINITE);
        if (m_stopFlag.load() || wr == WAIT_OBJECT_0 || wr == WAIT_FAILED) break;

        size_t handleIdx = static_cast<size_t>(wr - WAIT_OBJECT_0);
        if (handleIdx == 0 || handleIdx >= waitHandles.size()) continue;

        HANDLE firedEvt = waitHandles[handleIdx];
        for (auto& s : slots) {
            if (s.hEvent != firedEvt) continue;
            DWORD bytes = 0;
            if (GetOverlappedResult(s.hDir, &s.ov, &bytes, FALSE) && bytes > 0) {
                bool touched = false;
                size_t off = 0;
                while (off < bytes) {
                    if (bytes - off < offsetof(FILE_NOTIFY_INFORMATION, FileName)) break;
                    auto* info = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(s.buf.data() + off);
                    size_t availNameBytes = (bytes - off) - offsetof(FILE_NOTIFY_INFORMATION, FileName);
                    if (info->FileNameLength > availNameBytes) break;
                    std::wstring rel(info->FileName, info->FileNameLength / sizeof(wchar_t));
                    std::wstring full = s.baseDir;
                    if (!full.empty() && full.back() != L'\\') full.push_back(L'\\');
                    full += rel;

                    if (info->Action == FILE_ACTION_ADDED || info->Action == FILE_ACTION_RENAMED_NEW_NAME) {
                        ApplyIncrementalAdd(full);
                        touched = true;
                    } else if (info->Action == FILE_ACTION_REMOVED || info->Action == FILE_ACTION_RENAMED_OLD_NAME) {
                        ApplyIncrementalRemove(full);
                        touched = true;
                    }
                    if (info->NextEntryOffset == 0 || info->NextEntryOffset > bytes - off) break;
                    off += info->NextEntryOffset;
                }
                if (touched && !m_stopFlag.load() && m_onUpdated) {
                    m_onUpdated();
                }
            }
            armSlot(s);
            break;
        }
    }

    for (auto& s : slots) {
        CancelIo(s.hDir);
        CloseHandle(s.hDir);
        CloseHandle(s.hEvent);
    }
}

bool FileIndexEngine::BuildAllVolumes(IndexData& outData) {
    DWORD driveMask = GetLogicalDrives();
    if (driveMask == 0) return false;

    outData.dirs.reserve(16384);
    outData.entries.reserve(131072);
    outData.namePool.reserve(2 * 1024 * 1024);

    bool anyMft = false;
    size_t volCount = 0;

    for (int i = 0; i < 26 && !m_stopFlag.load(); ++i) {
        if ((driveMask & (1u << i)) == 0) continue;
        wchar_t letter = static_cast<wchar_t>(L'A' + i);
        wchar_t root[4] = { letter, L':', L'\\', L'\0' };
        UINT dtype = GetDriveTypeW(root);
        if (dtype != DRIVE_FIXED) continue;

        ++volCount;
        wchar_t fsName[32] = {};
        bool isNtfs = GetVolumeInformationW(root, nullptr, 0, nullptr, nullptr, nullptr, fsName, _countof(fsName)) &&
                      _wcsicmp(fsName, L"NTFS") == 0;

        if (isNtfs && TryIndexVolumeMft(letter, outData)) {
            anyMft = true;
        } else {
            IndexVolumeWalk(letter, outData);
        }
    }

    outData.usedMft = anyMft;
    outData.volumeCount = volCount;
    return !outData.entries.empty();
}

bool FileIndexEngine::TryIndexVolumeMft(wchar_t driveLetter, IndexData& outData) {
    wchar_t volPath[16] = {};
    swprintf_s(volPath, L"\\\\.\\%c:", driveLetter);

    HANDLE hVol = CreateFileW(volPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_EXISTING, 0, nullptr);
    if (hVol == INVALID_HANDLE_VALUE) {
        return false; // 非管理员权限返回 ERROR_ACCESS_DENIED，外层自动回退目录扫描
    }

    USN_JOURNAL_DATA_V0 journalData = {};
    DWORD bytesRet = 0;
    if (!DeviceIoControl(hVol, FSCTL_QUERY_USN_JOURNAL, nullptr, 0,
                         &journalData, sizeof(journalData), &bytesRet, nullptr)) {
        CloseHandle(hVol);
        return false;
    }

    // 紧凑 POD 临时结构（零 std::wstring 堆分配），把百万级 MFT 建索峰值内存压低 70%+，杜绝触碰 Job 内存上限
    struct RawDirRec {
        uint64_t parentFrn = 0;
        uint32_t nameOff = 0;
        uint16_t nameLen = 0;
    };
    struct RawFileRec {
        uint64_t parentFrn = 0;
        uint32_t nameOff = 0;
        uint16_t nameLen = 0;
    };

    std::vector<wchar_t> tmpPool;
    tmpPool.reserve(4 * 1024 * 1024);
    std::unordered_map<uint64_t, RawDirRec> dirMap;
    dirMap.reserve(32768);
    std::vector<RawFileRec> files;
    files.reserve(131072);

    MFT_ENUM_DATA_V0 med = {};
    med.StartFileReferenceNumber = 0;
    med.LowUsn = 0;
    med.HighUsn = journalData.NextUsn;

    constexpr size_t kMaxMftEntriesPerDrive = 800000;
    std::vector<BYTE> buf(64 * 1024);
    while (!m_stopFlag.load() && files.size() < kMaxMftEntriesPerDrive) {
        DWORD retBytes = 0;
        if (!DeviceIoControl(hVol, FSCTL_ENUM_USN_DATA, &med, sizeof(med),
                             buf.data(), static_cast<DWORD>(buf.size()), &retBytes, nullptr)) {
            break;
        }
        if (retBytes <= sizeof(USN)) break;

        med.StartFileReferenceNumber = *reinterpret_cast<DWORDLONG*>(buf.data());
        DWORD offset = sizeof(USN);
        while (offset + sizeof(USN_RECORD_V2) <= retBytes) {
            auto* rec = reinterpret_cast<const USN_RECORD_V2*>(buf.data() + offset);
            if (rec->RecordLength < sizeof(USN_RECORD_V2) || rec->RecordLength > retBytes - offset) break;

            if (rec->FileNameLength > 0 && rec->FileNameLength < 512 &&
                rec->FileNameOffset >= offsetof(USN_RECORD_V2, FileName) &&
                static_cast<size_t>(rec->FileNameOffset) + rec->FileNameLength <= rec->RecordLength) {
                const wchar_t* namePtr = reinterpret_cast<const wchar_t*>(
                    reinterpret_cast<const BYTE*>(rec) + rec->FileNameOffset);
                uint16_t nameLen = static_cast<uint16_t>(rec->FileNameLength / sizeof(wchar_t));
                if (nameLen > 0 && namePtr[0] != L'$') {
                    bool isDir = (rec->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                    uint64_t frn = rec->FileReferenceNumber & 0x0000FFFFFFFFFFFFULL;
                    uint64_t parent = rec->ParentFileReferenceNumber & 0x0000FFFFFFFFFFFFULL;
                    uint32_t poolOff = static_cast<uint32_t>(tmpPool.size());
                    tmpPool.insert(tmpPool.end(), namePtr, namePtr + nameLen);
                    if (isDir) {
                        dirMap[frn] = { parent, poolOff, nameLen };
                    } else {
                        files.push_back({ parent, poolOff, nameLen });
                    }
                }
            }
            offset += rec->RecordLength;
        }
    }
    CloseHandle(hVol);

    if (m_stopFlag.load()) return false;

    std::wstring driveRoot;
    driveRoot.push_back(driveLetter);
    driveRoot += L":\\";

    std::unordered_map<uint64_t, uint32_t> frnToDirIdx;
    frnToDirIdx.reserve(dirMap.size() + 16);

    uint32_t rootDirIdx = static_cast<uint32_t>(outData.dirs.size());
    outData.dirs.push_back(driveRoot);

    std::function<uint32_t(uint64_t, int)> resolveDir = [&](uint64_t frn, int depth) -> uint32_t {
        if (depth > 48) return rootDirIdx;
        auto itIdx = frnToDirIdx.find(frn);
        if (itIdx != frnToDirIdx.end()) return itIdx->second;

        auto itRaw = dirMap.find(frn);
        if (itRaw == dirMap.end()) {
            frnToDirIdx[frn] = rootDirIdx;
            return rootDirIdx;
        }
        uint32_t parentIdx = (itRaw->second.parentFrn == frn)
            ? rootDirIdx
            : resolveDir(itRaw->second.parentFrn, depth + 1);

        std::wstring full = outData.dirs[parentIdx];
        if (!full.empty() && full.back() != L'\\') full.push_back(L'\\');
        full.append(tmpPool.data() + itRaw->second.nameOff, itRaw->second.nameLen);

        uint32_t myIdx = static_cast<uint32_t>(outData.dirs.size());
        outData.dirs.push_back(std::move(full));
        frnToDirIdx[frn] = myIdx;
        return myIdx;
    };

    uint8_t driveIdx = static_cast<uint8_t>(driveLetter - L'A');
    auto appendEntry = [&](uint32_t dirIdx, const wchar_t* namePtr, uint16_t nameLen, bool isDir) {
        if (nameLen == 0) return;
        Entry e;
        e.dirIdx = dirIdx;
        e.nameOffset = static_cast<uint32_t>(outData.namePool.size());
        e.nameLen = nameLen;
        FileCategory cat = isDir ? FileCategory::Other : ClassifyExtension(namePtr, nameLen);
        e.flags = static_cast<uint8_t>((isDir ? 1u : 0u) | (static_cast<uint8_t>(cat) << 1));
        e.driveIdx = driveIdx;
        outData.namePool.insert(outData.namePool.end(), namePtr, namePtr + nameLen);
        outData.entries.push_back(e);
    };

    for (const auto& kv : dirMap) {
        if (m_stopFlag.load()) return false;
        uint32_t parentIdx = resolveDir(kv.second.parentFrn, 0);
        if (outData.dirs[parentIdx].find(L"\\WinSxS") != std::wstring::npos) continue;
        appendEntry(parentIdx, tmpPool.data() + kv.second.nameOff, kv.second.nameLen, true);
    }

    for (const auto& f : files) {
        if (m_stopFlag.load()) return false;
        uint32_t parentIdx = resolveDir(f.parentFrn, 0);
        if (outData.dirs[parentIdx].find(L"\\WinSxS") != std::wstring::npos) continue;
        appendEntry(parentIdx, tmpPool.data() + f.nameOff, f.nameLen, false);
    }
    outData.usnVolumes.push_back({ driveLetter, journalData.UsnJournalID, journalData.NextUsn });
    return true;
}

void FileIndexEngine::IndexVolumeWalk(wchar_t driveLetter, IndexData& outData) {
    uint8_t driveIdx = static_cast<uint8_t>(driveLetter - L'A');
    std::wstring root;
    root.push_back(driveLetter);
    root += L":\\";

    // 双队列广度优先：常规/用户目录优先，Windows/ProgramData/AppData 延后扫描，防止系统目录吃光单盘配额漏扫个人目录
    std::deque<std::wstring> normalQ;
    std::deque<std::wstring> lowPrioQ;
    normalQ.push_back(root);

    size_t addedForDrive = 0;

    while ((!normalQ.empty() || !lowPrioQ.empty()) && !m_stopFlag.load() && addedForDrive < kMaxWalkEntriesPerDrive) {
        std::wstring curDir;
        if (!normalQ.empty()) {
            curDir = std::move(normalQ.front());
            normalQ.pop_front();
        } else {
            curDir = std::move(lowPrioQ.front());
            lowPrioQ.pop_front();
        }

        std::wstring pattern = curDir;
        if (!pattern.empty() && pattern.back() != L'\\') pattern.push_back(L'\\');
        pattern.push_back(L'*');

        WIN32_FIND_DATAW fd = {};
        HANDLE hFind = FindFirstFileExW(
            pattern.c_str(), FindExInfoBasic, &fd,
            FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (hFind == INVALID_HANDLE_VALUE) continue;

        uint32_t dirIdx = static_cast<uint32_t>(outData.dirs.size());
        outData.dirs.push_back(curDir);

        do {
            if (m_stopFlag.load()) break;
            const wchar_t* name = fd.cFileName;
            if (name[0] == L'.' && (name[1] == L'\0' || (name[1] == L'.' && name[2] == L'\0'))) {
                continue;
            }
            bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            bool isReparse = (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;

            if (isDir && ShouldSkipDirName(name)) {
                continue;
            }

            size_t len = wcslen(name);
            if (len > 0 && len <= 65535) {
                Entry e;
                e.dirIdx = dirIdx;
                e.nameOffset = static_cast<uint32_t>(outData.namePool.size());
                e.nameLen = static_cast<uint16_t>(len);
                FileCategory cat = isDir ? FileCategory::Other : ClassifyExtension(name, len);
                e.flags = static_cast<uint8_t>((isDir ? 1u : 0u) | (static_cast<uint8_t>(cat) << 1));
                e.driveIdx = driveIdx;

                outData.namePool.insert(outData.namePool.end(), name, name + len);
                outData.entries.push_back(e);
                ++addedForDrive;
            }

            if (isDir && !isReparse && (normalQ.size() + lowPrioQ.size()) < 98304) {
                std::wstring sub = curDir;
                if (!sub.empty() && sub.back() != L'\\') sub.push_back(L'\\');
                sub += name;
                if (IsSystemNoiseDir(sub)) {
                    lowPrioQ.push_back(std::move(sub));
                } else {
                    normalQ.push_back(std::move(sub));
                }
            }
        } while (FindNextFileW(hFind, &fd) && addedForDrive < kMaxWalkEntriesPerDrive);

        FindClose(hFind);
    }
}

bool FileIndexEngine::SaveSnapshot(const IndexData& data, const std::wstring& path) const {
    if (path.empty()) return false;
    std::wstring tmpPath = path + L".tmp";

    HANDLE hFile = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    bool ok = true;
    auto writeRaw = [&](const void* ptr, DWORD bytes) {
        if (!ok || bytes == 0) return;
        DWORD w = 0;
        if (!WriteFile(hFile, ptr, bytes, &w, nullptr) || w != bytes) ok = false;
    };
    auto writeU32 = [&](uint32_t v) { writeRaw(&v, sizeof(v)); };

    writeU32(kSnapshotMagic);
    writeU32(kSnapshotVersion);
    writeU32(data.usedMft ? 1u : 0u);
    writeU32(static_cast<uint32_t>(data.volumeCount));
    writeU32(static_cast<uint32_t>(data.dirs.size()));
    writeU32(static_cast<uint32_t>(data.namePool.size()));
    writeU32(static_cast<uint32_t>(data.entries.size()));

    for (const auto& d : data.dirs) {
        uint32_t len = static_cast<uint32_t>(d.size());
        writeU32(len);
        if (len > 0) writeRaw(d.data(), len * sizeof(wchar_t));
    }
    if (!data.namePool.empty()) {
        // 分块写避免单次 WriteFile 超过 DWORD 限制
        const BYTE* p = reinterpret_cast<const BYTE*>(data.namePool.data());
        size_t totalBytes = data.namePool.size() * sizeof(wchar_t);
        size_t off = 0;
        while (off < totalBytes && ok) {
            DWORD chunk = static_cast<DWORD>(std::min<size_t>(4 * 1024 * 1024, totalBytes - off));
            writeRaw(p + off, chunk);
            off += chunk;
        }
    }
    if (!data.entries.empty()) {
        const BYTE* p = reinterpret_cast<const BYTE*>(data.entries.data());
        size_t totalBytes = data.entries.size() * sizeof(Entry);
        size_t off = 0;
        while (off < totalBytes && ok) {
            DWORD chunk = static_cast<DWORD>(std::min<size_t>(4 * 1024 * 1024, totalBytes - off));
            writeRaw(p + off, chunk);
            off += chunk;
        }
    }

    BOOL flushed = ok ? FlushFileBuffers(hFile) : FALSE;
    CloseHandle(hFile);
    if (!ok || !flushed) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    return MoveFileExW(tmpPath.c_str(), path.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
}

bool FileIndexEngine::LoadSnapshot(IndexData& outData, const std::wstring& path) const {
    if (path.empty()) return false;
    HANDLE hFile = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    auto readRaw = [&](void* ptr, DWORD bytes) -> bool {
        if (bytes == 0) return true;
        DWORD r = 0;
        return ReadFile(hFile, ptr, bytes, &r, nullptr) && r == bytes;
    };
    auto readU32 = [&](uint32_t& v) -> bool { return readRaw(&v, sizeof(v)); };

    uint32_t magic = 0, ver = 0, usedMft = 0, volCnt = 0, dirCnt = 0, poolLen = 0, entryCnt = 0;
    bool ok = readU32(magic) && magic == kSnapshotMagic &&
              readU32(ver) && ver == kSnapshotVersion &&
              readU32(usedMft) && readU32(volCnt) &&
              readU32(dirCnt) && readU32(poolLen) && readU32(entryCnt);
    if (!ok || dirCnt > 2000000 || poolLen > 64 * 1024 * 1024 || entryCnt > 5000000) {
        CloseHandle(hFile);
        return false;
    }

    try {
        outData.usedMft = (usedMft != 0);
        outData.volumeCount = volCnt;
        outData.dirs.resize(dirCnt);
        for (uint32_t i = 0; i < dirCnt; ++i) {
            uint32_t len = 0;
            if (!readU32(len) || len > 32768) { CloseHandle(hFile); outData = {}; return false; }
            outData.dirs[i].resize(len);
            if (len > 0 && !readRaw(&outData.dirs[i][0], len * sizeof(wchar_t))) {
                CloseHandle(hFile);
                outData = {};
                return false;
            }
        }

        outData.namePool.resize(poolLen);
        {
            BYTE* p = reinterpret_cast<BYTE*>(outData.namePool.data());
            size_t totalBytes = static_cast<size_t>(poolLen) * sizeof(wchar_t);
            size_t off = 0;
            while (off < totalBytes) {
                DWORD chunk = static_cast<DWORD>(std::min<size_t>(4 * 1024 * 1024, totalBytes - off));
                if (!readRaw(p + off, chunk)) { CloseHandle(hFile); outData = {}; return false; }
                off += chunk;
            }
        }

        outData.entries.resize(entryCnt);
        {
            BYTE* p = reinterpret_cast<BYTE*>(outData.entries.data());
            size_t totalBytes = static_cast<size_t>(entryCnt) * sizeof(Entry);
            size_t off = 0;
            while (off < totalBytes) {
                DWORD chunk = static_cast<DWORD>(std::min<size_t>(4 * 1024 * 1024, totalBytes - off));
                if (!readRaw(p + off, chunk)) { CloseHandle(hFile); outData = {}; return false; }
                off += chunk;
            }
        }
    } catch (const std::bad_alloc&) {
        CloseHandle(hFile);
        outData = {};
        return false;
    }

    CloseHandle(hFile);
    // 内存安全完整性校验：确保每条 Entry 的目录下标与字符串偏移均在合法范围内，杜绝损坏快照越界读
    for (const auto& e : outData.entries) {
        if (e.dirIdx >= dirCnt ||
            static_cast<size_t>(e.nameOffset) + static_cast<size_t>(e.nameLen) > static_cast<size_t>(poolLen)) {
            outData = {};
            return false;
        }
    }
    return true;
}

void FileIndexEngine::Search(const std::wstring& rawQuery,
                             FilterMode filter,
                             bool useRegex,
                             uint64_t generation,
                             const std::atomic<uint64_t>& latestGen,
                             std::vector<SearchHit>& outHits,
                             double& outElapsedMs,
                             size_t maxResults) const {
    auto t0 = std::chrono::steady_clock::now();
    outHits.clear();
    outElapsedMs = 0.0;

    // 去除首尾空白
    std::wstring q = rawQuery;
    while (!q.empty() && iswspace(q.front())) q.erase(q.begin());
    while (!q.empty() && iswspace(q.back())) q.pop_back();

    // 解析 "目录 # 文件名" 路径过滤语法
    std::wstring dirPart;
    std::wstring namePart = q;
    if (!useRegex) {
        size_t hashPos = q.find(L'#');
        if (hashPos != std::wstring::npos) {
            dirPart = q.substr(0, hashPos);
            namePart = q.substr(hashPos + 1);
        }
    }

    auto splitTokens = [](const std::wstring& s) {
        std::vector<std::wstring> toks;
        std::wistringstream iss(s);
        std::wstring tok;
        while (iss >> tok) {
            toks.push_back(ToLowerFast(tok));
        }
        return toks;
    };

    std::vector<std::wstring> dirTokens = splitTokens(dirPart);
    std::vector<std::wstring> nameTokens = useRegex ? std::vector<std::wstring>{} : splitTokens(namePart);

    // 对齐 Everything 习惯：非正则模式下，含 ':' 或 '\' 的词（如 d:、c:\users）自动识别为路径过滤词，无需记 '#' 语法
    if (!useRegex && !nameTokens.empty()) {
        std::vector<std::wstring> filteredName;
        filteredName.reserve(nameTokens.size());
        for (auto& tk : nameTokens) {
            if (tk.find(L':') != std::wstring::npos || tk.find(L'\\') != std::wstring::npos) {
                dirTokens.push_back(std::move(tk));
            } else {
                filteredName.push_back(std::move(tk));
            }
        }
        nameTokens = std::move(filteredName);
    }

    std::wregex regexObj;
    bool regexValid = false;
    if (useRegex && !q.empty()) {
        try {
            regexObj = std::wregex(q, std::regex_constants::icase | std::regex_constants::optimize);
            regexValid = true;
        } catch (const std::regex_error&) {
            return;
        }
    }

    std::lock_guard<std::mutex> lk(m_dataMutex);
    const size_t total = m_data.entries.size();
    if (total == 0) return;

    // 预计算每个目录是否匹配 dirTokens（只需 O(dirs) 一次，大幅加速）
    std::vector<uint8_t> dirMatchMask;
    if (!dirTokens.empty()) {
        dirMatchMask.resize(m_data.dirs.size(), 0);
        for (size_t di = 0; di < m_data.dirs.size(); ++di) {
            const auto& dRaw = m_data.dirs[di];
            bool allOk = true;
            for (const auto& dt : dirTokens) {
                bool hasWild = (dt.find(L'*') != std::wstring::npos || dt.find(L'?') != std::wstring::npos);
                bool m = hasWild ? WildcardMatch(dt.c_str(), dt.size(), dRaw.c_str(), dRaw.size())
                                 : ContainsLowerICase(dRaw.c_str(), dRaw.size(), dt.c_str(), dt.size());
                if (!m) { allOk = false; break; }
            }
            dirMatchMask[di] = allOk ? 1 : 0;
        }
    }

    size_t effectiveMax = q.empty() ? std::min<size_t>(maxResults, 300) : maxResults;
    outHits.reserve(std::min<size_t>(effectiveMax, 512));

    // 拷贝一份高频打开次数表（表很小，微秒级）
    std::unordered_map<std::wstring, RunStat> runSnap;
    {
        std::lock_guard<std::mutex> rlk(m_runMutex);
        runSnap = m_runCounts;
    }

    // 空查询：对齐 Everything 体验 —— 第 1 梯队放打开过的常用文件（按 RunCount/最近使用降序），
    // 第 2 梯队优先展示桌面/下载/文档及非系统盘文件，自动过滤 Windows/ProgramData/AppData 噪声
    if (q.empty()) {
        std::vector<std::pair<std::wstring, RunStat>> sortedRuns(runSnap.begin(), runSnap.end());
        std::sort(sortedRuns.begin(), sortedRuns.end(), [](const auto& a, const auto& b) {
            if (a.second.count != b.second.count) return a.second.count > b.second.count;
            return a.second.lastTime > b.second.lastTime;
        });

        std::unordered_map<std::wstring, bool> addedKeys;
        for (const auto& kv : sortedRuns) {
            if (outHits.size() >= effectiveMax) break;
            const std::wstring& origFull = kv.second.origPath.empty() ? kv.first : kv.second.origPath;
            DWORD attrs = GetFileAttributesW(origFull.c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES) continue;
            bool isDir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
            size_t sl = origFull.rfind(L'\\');
            if (sl == std::wstring::npos || sl + 1 >= origFull.size()) continue;
            std::wstring dir = (sl == 2 && origFull[1] == L':') ? origFull.substr(0, 3) : origFull.substr(0, sl);
            std::wstring name = origFull.substr(sl + 1);
            FileCategory cat = isDir ? FileCategory::Other : ClassifyExtension(name.c_str(), name.size());
            if (!MatchesFilter(filter, isDir, cat)) continue;

            SearchHit hit;
            hit.name = std::move(name);
            hit.dirPath = std::move(dir);
            hit.fullPath = origFull;
            hit.isDir = isDir;
            hit.category = cat;
            hit.score = 10000 + static_cast<int>(std::min<uint32_t>(kv.second.count, 5000));
            addedKeys[kv.first] = true;
            outHits.push_back(std::move(hit));
        }

        // 预计算每个目录是否为个人高频目录或非系统噪声目录
        std::vector<uint8_t> dirPrio(m_data.dirs.size(), 0); // 2=桌面/下载/文档, 1=普通非系统目录, 0=系统噪声
        for (size_t di = 0; di < m_data.dirs.size(); ++di) {
            const auto& d = m_data.dirs[di];
            if (IsSystemNoiseDir(d)) continue;
            std::wstring low = ToLowerFast(d);
            bool isUserDir = false;
            for (const auto& up : m_userPriorityDirs) {
                if (low.rfind(up, 0) == 0) { isUserDir = true; break; }
            }
            dirPrio[di] = isUserDir ? 2 : 1;
        }

        // 先收桌面/下载/文档（prio==2），再收非系统盘普通目录（prio==1）
        for (uint8_t pass = 2; pass >= 1 && outHits.size() < effectiveMax; --pass) {
            for (size_t i = 0; i < total && outHits.size() < effectiveMax; ++i) {
                const Entry& e = m_data.entries[i];
                if (e.IsDeleted() || e.dirIdx >= dirPrio.size() || dirPrio[e.dirIdx] != pass) continue;
                bool isDir = e.IsDir();
                FileCategory cat = e.Category();
                if (!MatchesFilter(filter, isDir, cat)) continue;

                const wchar_t* nameRaw = m_data.namePool.data() + e.nameOffset;
                SearchHit hit;
                hit.entryIdx = static_cast<uint32_t>(i);
                hit.name.assign(nameRaw, e.nameLen);
                hit.dirPath = m_data.dirs[e.dirIdx];
                hit.fullPath = hit.dirPath;
                if (!hit.fullPath.empty() && hit.fullPath.back() != L'\\') hit.fullPath.push_back(L'\\');
                hit.fullPath += hit.name;
                if (!addedKeys.empty() && addedKeys.count(ToLowerFast(hit.fullPath))) continue;
                hit.isDir = isDir;
                hit.category = cat;
                outHits.push_back(std::move(hit));
            }
        }

        auto t1 = std::chrono::steady_clock::now();
        outElapsedMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
        return;
    }

    // 预计算目录是否为系统噪声目录（O(dirs) 一次，搜索循环 O(1) 查表，确保 D/E 盘与个人目录不被 C:\Windows 淹没）
    std::vector<uint8_t> dirIsNoise(m_data.dirs.size(), 0);
    for (size_t di = 0; di < m_data.dirs.size(); ++di) {
        if (IsSystemNoiseDir(m_data.dirs[di])) dirIsNoise[di] = 1;
    }

    // 全盘扫描收集轻量候选（仅 8 字节 POD，0 字符串堆分配），绝不因 C 盘先满 1500 条而提前截断漏掉 D/E 盘
    struct ScoredCand {
        uint32_t idx;
        int score;
    };
    std::vector<ScoredCand> cands;
    cands.reserve(2048);

    for (size_t i = 0; i < total; ++i) {
        if ((i & 4095u) == 0 && latestGen.load(std::memory_order_relaxed) != generation) {
            return; // 已被更新的按键输入取消
        }

        const Entry& e = m_data.entries[i];
        if (e.IsDeleted()) continue;
        bool isDir = e.IsDir();
        FileCategory cat = e.Category();

        // 分类筛选
        if (!MatchesFilter(filter, isDir, cat)) continue;

        if (!dirMatchMask.empty() && (e.dirIdx >= dirMatchMask.size() || !dirMatchMask[e.dirIdx])) {
            continue;
        }

        const wchar_t* nameRaw = m_data.namePool.data() + e.nameOffset;
        size_t nameLen = e.nameLen;
        int score = 0;

        if (useRegex) {
            if (regexValid) {
                if (!std::regex_search(nameRaw, nameRaw + nameLen, regexObj)) continue;
                score = 50;
            }
        } else if (!nameTokens.empty()) {
            bool matchedAll = true;
            for (const auto& tk : nameTokens) {
                bool hasWild = (tk.find(L'*') != std::wstring::npos || tk.find(L'?') != std::wstring::npos);
                if (hasWild) {
                    if (!WildcardMatch(tk.c_str(), tk.size(), nameRaw, nameLen)) {
                        matchedAll = false;
                        break;
                    }
                    score += 40;
                } else {
                    if (ContainsLowerICase(nameRaw, nameLen, tk.c_str(), tk.size())) {
                        if (nameLen == tk.size()) score += 120;
                        else if (StartsWithICase(nameRaw, nameLen, tk.c_str(), tk.size())) score += 80;
                        else score += 30;
                    } else if (IsPureAsciiAlphaNum(tk) && HasNonAscii(nameRaw, nameLen)) {
                        // 中文文件名拼音首字母匹配（如 wx -> 微信.exe, jtb -> 剪贴板）
                        std::wstring origName(nameRaw, nameLen);
                        std::wstring py = sonic::PinyinHelper::GetInitialsLower(origName);
                        if (ContainsLowerICase(py.c_str(), py.size(), tk.c_str(), tk.size())) {
                            score += (py.rfind(tk, 0) == 0) ? 55 : 22;
                        } else {
                            matchedAll = false;
                            break;
                        }
                    } else {
                        matchedAll = false;
                        break;
                    }
                }
            }
            if (!matchedAll) continue;
        }

        bool noise = (e.dirIdx < dirIsNoise.size() && dirIsNoise[e.dirIdx] != 0);
        int finalScore = score + (isDir ? 5 : 0) + (noise ? -25 : 35);
        cands.push_back({ static_cast<uint32_t>(i), finalScore });
    }

    // 仅对 Top effectiveMax 构造 SearchHit（叠加高频打开加分后再精排）
    size_t keepN = std::min<size_t>(cands.size(), effectiveMax);
    if (cands.size() > keepN) {
        std::nth_element(cands.begin(), cands.begin() + keepN, cands.end(),
                         [&](const ScoredCand& a, const ScoredCand& b) {
                             if (a.score != b.score) return a.score > b.score;
                             return m_data.entries[a.idx].nameLen < m_data.entries[b.idx].nameLen;
                         });
        cands.resize(keepN);
    }

    outHits.reserve(cands.size());
    for (const auto& c : cands) {
        const Entry& e = m_data.entries[c.idx];
        const wchar_t* nameRaw = m_data.namePool.data() + e.nameOffset;
        SearchHit hit;
        hit.entryIdx = c.idx;
        hit.name.assign(nameRaw, e.nameLen);
        hit.dirPath = (e.dirIdx < m_data.dirs.size()) ? m_data.dirs[e.dirIdx] : L"";
        hit.fullPath = hit.dirPath;
        if (!hit.fullPath.empty() && hit.fullPath.back() != L'\\') hit.fullPath.push_back(L'\\');
        hit.fullPath += hit.name;
        hit.isDir = e.IsDir();
        hit.category = e.Category();
        int runBonus = 0;
        if (!runSnap.empty()) {
            auto rit = runSnap.find(ToLowerFast(hit.fullPath));
            if (rit != runSnap.end()) {
                runBonus = static_cast<int>(std::min<uint32_t>(rit->second.count * 25u, 250u));
            }
        }
        hit.score = c.score + runBonus;
        outHits.push_back(std::move(hit));
    }

    if (!q.empty() && outHits.size() > 1) {
        std::stable_sort(outHits.begin(), outHits.end(), [](const SearchHit& a, const SearchHit& b) {
            if (a.score != b.score) return a.score > b.score;
            return a.name.size() < b.name.size();
        });
    }

    auto t1 = std::chrono::steady_clock::now();
    outElapsedMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
}

void FileIndexEngine::EnsureHitMetadata(SearchHit& hit) {
    if (hit.metaLoaded) return;
    hit.metaLoaded = true;
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (GetFileAttributesExW(hit.fullPath.c_str(), GetFileExInfoStandard, &fad)) {
        hit.lastWriteTime = fad.ftLastWriteTime;
        hit.timeText = FormatFileTime(fad.ftLastWriteTime);
        if (hit.isDir) {
            hit.fileSize = 0;
            hit.sizeText = L"文件夹";
        } else {
            ULARGE_INTEGER li = {};
            li.LowPart = fad.nFileSizeLow;
            li.HighPart = fad.nFileSizeHigh;
            hit.fileSize = li.QuadPart;
            hit.sizeText = FormatFileSize(hit.fileSize);
        }
    } else {
        hit.sizeText = hit.isDir ? L"文件夹" : L"--";
        hit.timeText = L"--";
    }
}

std::wstring FileIndexEngine::FormatFileSize(uint64_t bytes) {
    wchar_t buf[32] = {};
    if (bytes < 1024ULL) {
        swprintf_s(buf, L"%llu B", static_cast<unsigned long long>(bytes));
    } else if (bytes < 1024ULL * 1024ULL) {
        swprintf_s(buf, L"%.1f KB", static_cast<double>(bytes) / 1024.0);
    } else if (bytes < 1024ULL * 1024ULL * 1024ULL) {
        swprintf_s(buf, L"%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    } else {
        swprintf_s(buf, L"%.2f GB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
    }
    return buf;
}

std::wstring FileIndexEngine::FormatFileTime(const FILETIME& ft) {
    FILETIME localFt = {};
    SYSTEMTIME st = {};
    if (!FileTimeToLocalFileTime(&ft, &localFt) || !FileTimeToSystemTime(&localFt, &st)) {
        return L"--";
    }
    wchar_t buf[32] = {};
    swprintf_s(buf, L"%04u-%02u-%02u %02u:%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
    return buf;
}

} // namespace fqs
