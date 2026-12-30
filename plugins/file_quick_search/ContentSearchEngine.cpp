#include "ContentSearchEngine.h"

#include <filter.h>
#include <filterr.h>
#include <ntquery.h>
#include <objbase.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <cwctype>
#include <regex>

namespace fqs {

namespace {

constexpr size_t kMaxPlainTextBytes = 12 * 1024 * 1024;
constexpr size_t kMaxOfficeZipBytes = 24 * 1024 * 1024;
constexpr size_t kMaxExtractedChars = 2 * 1024 * 1024;
constexpr size_t kMaxContentHits = 500;

inline wchar_t FastLow(wchar_t c) {
    return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + (L'a' - L'A')) : c;
}

std::wstring GetLowerExtW(const wchar_t* name) {
    const wchar_t* dot = wcsrchr(name, L'.');
    if (!dot || !dot[1]) return L"";
    std::wstring ext(dot + 1);
    for (auto& c : ext) c = FastLow(c);
    return ext;
}

std::wstring Utf8ToWide(const char* data, size_t len) {
    if (!data || len == 0) return L"";
    int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, data, static_cast<int>(len), nullptr, 0);
    if (wlen > 0) {
        std::wstring out(wlen, L'\0');
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, data, static_cast<int>(len), &out[0], wlen);
        return out;
    }
    // 非法 UTF-8 自动回退系统默认 ANSI/GBK (CP_ACP)
    wlen = MultiByteToWideChar(CP_ACP, 0, data, static_cast<int>(len), nullptr, 0);
    if (wlen <= 0) return L"";
    std::wstring out(wlen, L'\0');
    MultiByteToWideChar(CP_ACP, 0, data, static_cast<int>(len), &out[0], wlen);
    return out;
}

// ==================== 轻量 RFC 1951 Deflate 解压器（用于 .docx/.xlsx/.pptx 离线正文提取） ====================

struct BitReader {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t bytePos = 0;
    uint32_t bitBuf = 0;
    int bitCnt = 0;

    bool Need(int n) {
        while (bitCnt < n) {
            if (bytePos >= size) return false;
            bitBuf |= static_cast<uint32_t>(data[bytePos++]) << bitCnt;
            bitCnt += 8;
        }
        return true;
    }
    uint32_t Read(int n) {
        if (!Need(n)) return 0;
        uint32_t v = bitBuf & ((1u << n) - 1u);
        bitBuf >>= n;
        bitCnt -= n;
        return v;
    }
    void AlignByte() {
        int drop = bitCnt & 7;
        bitBuf >>= drop;
        bitCnt -= drop;
    }
};

struct HuffTable {
    static constexpr int kMaxBits = 15;
    int count[kMaxBits + 1] = {};
    int symbols[320] = {};

    bool Build(const int* lengths, int numSyms) {
        std::memset(count, 0, sizeof(count));
        for (int i = 0; i < numSyms; ++i) {
            if (lengths[i] < 0 || lengths[i] > kMaxBits) return false;
            count[lengths[i]]++;
        }
        count[0] = 0;
        int offs[kMaxBits + 1] = {};
        for (int i = 1; i < kMaxBits; ++i) {
            offs[i + 1] = offs[i] + count[i];
        }
        for (int i = 0; i < numSyms; ++i) {
            if (lengths[i] != 0) {
                symbols[offs[lengths[i]]++] = i;
            }
        }
        return true;
    }

    int Decode(BitReader& br) const {
        int code = 0;
        int first = 0;
        int index = 0;
        for (int len = 1; len <= kMaxBits; ++len) {
            if (!br.Need(1)) return -1;
            code |= static_cast<int>(br.Read(1));
            int c = count[len];
            if (code - c < first) {
                return symbols[index + (code - first)];
            }
            index += c;
            first = (first + c) << 1;
            code <<= 1;
        }
        return -1;
    }
};

bool InflateRaw(const uint8_t* src, size_t srcLen, std::string& out, size_t maxOutBytes) {
    out.clear();
    BitReader br{ src, srcLen, 0, 0, 0 };

    static const int kLenBase[29] = {
        3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258
    };
    static const int kLenExtra[29] = {
        0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0
    };
    static const int kDistBase[30] = {
        1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,
        1025,1537,2049,3073,4097,6145,8193,12289,16385,24577
    };
    static const int kDistExtra[30] = {
        0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13
    };
    static const int kCodeOrder[19] = {
        16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15
    };

    bool bfinal = false;
    while (!bfinal) {
        if (!br.Need(3)) return false;
        bfinal = (br.Read(1) != 0);
        uint32_t btype = br.Read(2);
        if (btype == 0) {
            br.AlignByte();
            if (br.bytePos + 4 > br.size) return false;
            uint16_t len = static_cast<uint16_t>(br.data[br.bytePos] | (br.data[br.bytePos + 1] << 8));
            br.bytePos += 4;
            if (br.bytePos + len > br.size) return false;
            if (out.size() + len > maxOutBytes) return false;
            out.append(reinterpret_cast<const char*>(br.data + br.bytePos), len);
            br.bytePos += len;
        } else if (btype == 1 || btype == 2) {
            HuffTable litTable, distTable;
            if (btype == 1) {
                int litLen[288], distLen[32];
                for (int i = 0; i <= 143; ++i) litLen[i] = 8;
                for (int i = 144; i <= 255; ++i) litLen[i] = 9;
                for (int i = 256; i <= 279; ++i) litLen[i] = 7;
                for (int i = 280; i <= 287; ++i) litLen[i] = 8;
                for (int i = 0; i < 32; ++i) distLen[i] = 5;
                litTable.Build(litLen, 288);
                distTable.Build(distLen, 32);
            } else {
                int hlit = static_cast<int>(br.Read(5)) + 257;
                int hdist = static_cast<int>(br.Read(5)) + 1;
                int hclen = static_cast<int>(br.Read(4)) + 4;
                if (hlit > 286 || hdist > 30) return false;

                int clLengths[19] = {};
                for (int i = 0; i < hclen; ++i) clLengths[kCodeOrder[i]] = static_cast<int>(br.Read(3));
                HuffTable clTable;
                if (!clTable.Build(clLengths, 19)) return false;

                int lengths[320] = {};
                int idx = 0;
                int total = hlit + hdist;
                while (idx < total) {
                    int sym = clTable.Decode(br);
                    if (sym < 0) return false;
                    if (sym < 16) {
                        lengths[idx++] = sym;
                    } else if (sym == 16) {
                        if (idx == 0) return false;
                        int rep = 3 + static_cast<int>(br.Read(2));
                        int prev = lengths[idx - 1];
                        while (rep-- > 0 && idx < total) lengths[idx++] = prev;
                    } else if (sym == 17) {
                        int rep = 3 + static_cast<int>(br.Read(3));
                        while (rep-- > 0 && idx < total) lengths[idx++] = 0;
                    } else if (sym == 18) {
                        int rep = 11 + static_cast<int>(br.Read(7));
                        while (rep-- > 0 && idx < total) lengths[idx++] = 0;
                    } else {
                        return false;
                    }
                }
                if (!litTable.Build(lengths, hlit)) return false;
                if (!distTable.Build(lengths + hlit, hdist)) return false;
            }

            while (true) {
                int sym = litTable.Decode(br);
                if (sym < 0) return false;
                if (sym < 256) {
                    if (out.size() >= maxOutBytes) return true;
                    out.push_back(static_cast<char>(sym));
                } else if (sym == 256) {
                    break;
                } else {
                    int li = sym - 257;
                    if (li < 0 || li >= 29) return false;
                    int matchLen = kLenBase[li] + static_cast<int>(br.Read(kLenExtra[li]));
                    int di = distTable.Decode(br);
                    if (di < 0 || di >= 30) return false;
                    int dist = kDistBase[di] + static_cast<int>(br.Read(kDistExtra[di]));
                    if (dist <= 0 || static_cast<size_t>(dist) > out.size()) return false;
                    for (int k = 0; k < matchLen; ++k) {
                        if (out.size() >= maxOutBytes) return true;
                        out.push_back(out[out.size() - static_cast<size_t>(dist)]);
                    }
                }
            }
        } else {
            return false;
        }
    }
    return true;
}

uint16_t ReadU16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}
uint32_t ReadU32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

} // namespace

ContentSearchEngine::ContentSearchEngine() = default;
ContentSearchEngine::~ContentSearchEngine() { Stop(); }

void ContentSearchEngine::Stop() {
    m_cancel.store(true);
    m_gen.fetch_add(1);
    if (m_worker.joinable()) {
        m_worker.join();
    }
    std::lock_guard<std::mutex> lk(m_mutex);
    m_stats.isSearching = false;
}

void ContentSearchEngine::GetSnapshot(std::vector<ContentHit>& outHits, ContentSearchStats& outStats) const {
    std::lock_guard<std::mutex> lk(m_mutex);
    outHits = m_hits;
    outStats = m_stats;
}

bool ContentSearchEngine::IsSupportedExtension(const std::wstring& ext) {
    if (ext.empty()) return false;
    static const wchar_t* kExts[] = {
        L"txt", L"md", L"log", L"csv", L"json", L"xml", L"ini", L"cfg", L"conf", L"yaml", L"yml", L"toml",
        L"c", L"cpp", L"h", L"hpp", L"cc", L"cs", L"java", L"py", L"js", L"ts", L"jsx", L"tsx", L"vue",
        L"html", L"htm", L"css", L"scss", L"sql", L"bat", L"cmd", L"ps1", L"sh", L"go", L"rs", L"php", L"lua",
        L"docx", L"xlsx", L"pptx", L"doc", L"xls", L"ppt", L"wps", L"pdf", L"rtf"
    };
    for (const auto* e : kExts) {
        if (ext == e) return true;
    }
    return false;
}

std::wstring ContentSearchEngine::StripXmlTagsToText(const std::string& xmlUtf8) {
    std::string plain;
    plain.reserve(xmlUtf8.size() / 2);
    bool inTag = false;
    for (size_t i = 0; i < xmlUtf8.size(); ++i) {
        char c = xmlUtf8[i];
        if (c == '<') {
            inTag = true;
            // 段落结束标签补换行，保持上下文可读性
            if (i + 3 < xmlUtf8.size() && xmlUtf8[i + 1] == '/' &&
                (xmlUtf8[i + 2] == 'w' || xmlUtf8[i + 2] == 'a' || xmlUtf8[i + 2] == 't' || xmlUtf8[i + 2] == 'p')) {
                if (!plain.empty() && plain.back() != '\n') plain.push_back('\n');
            }
        } else if (c == '>') {
            inTag = false;
        } else if (!inTag) {
            if (c == '&') {
                if (xmlUtf8.compare(i, 5, "&amp;") == 0) { plain.push_back('&'); i += 4; }
                else if (xmlUtf8.compare(i, 4, "&lt;") == 0) { plain.push_back('<'); i += 3; }
                else if (xmlUtf8.compare(i, 4, "&gt;") == 0) { plain.push_back('>'); i += 3; }
                else if (xmlUtf8.compare(i, 6, "&quot;") == 0) { plain.push_back('"'); i += 5; }
                else if (xmlUtf8.compare(i, 6, "&apos;") == 0) { plain.push_back('\''); i += 5; }
                else plain.push_back(c);
            } else {
                plain.push_back(c);
            }
        }
    }
    return Utf8ToWide(plain.data(), plain.size());
}

bool ContentSearchEngine::ExtractOfficeOpenXmlText(const std::wstring& filePath, const std::wstring& extLower, std::wstring& outText) {
    HANDLE hFile = CreateFileW(filePath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz = {};
    if (!GetFileSizeEx(hFile, &sz) || sz.QuadPart <= 22 || static_cast<size_t>(sz.QuadPart) > kMaxOfficeZipBytes) {
        CloseHandle(hFile);
        return false;
    }
    std::vector<uint8_t> zip(static_cast<size_t>(sz.QuadPart));
    DWORD readBytes = 0;
    BOOL ok = ReadFile(hFile, zip.data(), static_cast<DWORD>(zip.size()), &readBytes, nullptr);
    CloseHandle(hFile);
    if (!ok || readBytes != zip.size()) return false;

    // 定位 End of Central Directory (EOCD: 0x06054b50)
    size_t eocd = std::string::npos;
    size_t minSearch = (zip.size() > 65557) ? (zip.size() - 65557) : 0;
    for (size_t i = zip.size() - 22; i >= minSearch; --i) {
        if (ReadU32(zip.data() + i) == 0x06054B50u) {
            eocd = i;
            break;
        }
        if (i == 0) break;
    }
    if (eocd == std::string::npos) return false;

    uint16_t entryCount = ReadU16(zip.data() + eocd + 10);
    uint32_t cdOffset = ReadU32(zip.data() + eocd + 16);
    if (cdOffset >= zip.size()) return false;

    outText.clear();
    size_t pos = cdOffset;
    for (uint16_t idx = 0; idx < entryCount && pos + 46 <= zip.size(); ++idx) {
        if (ReadU32(zip.data() + pos) != 0x02014B50u) break;
        uint16_t method = ReadU16(zip.data() + pos + 10);
        uint32_t compSize = ReadU32(zip.data() + pos + 20);
        uint16_t nameLen = ReadU16(zip.data() + pos + 28);
        uint16_t extraLen = ReadU16(zip.data() + pos + 30);
        uint16_t commLen = ReadU16(zip.data() + pos + 32);
        uint32_t localOff = ReadU32(zip.data() + pos + 42);
        if (pos + 46 + nameLen > zip.size()) break;

        std::string entryName(reinterpret_cast<const char*>(zip.data() + pos + 46), nameLen);
        pos += 46 + nameLen + extraLen + commLen;

        bool want = false;
        if (extLower == L"docx") {
            want = (entryName == "word/document.xml" ||
                    entryName.rfind("word/header", 0) == 0 ||
                    entryName.rfind("word/footer", 0) == 0);
        } else if (extLower == L"xlsx") {
            want = (entryName == "xl/sharedStrings.xml" || entryName.rfind("xl/worksheets/sheet", 0) == 0);
        } else if (extLower == L"pptx") {
            want = (entryName.rfind("ppt/slides/slide", 0) == 0);
        }
        if (!want || localOff + 30 > zip.size()) continue;
        if (ReadU32(zip.data() + localOff) != 0x04034B50u) continue;
        uint16_t lNameLen = ReadU16(zip.data() + localOff + 26);
        uint16_t lExtraLen = ReadU16(zip.data() + localOff + 28);
        size_t dataOff = static_cast<size_t>(localOff) + 30 + lNameLen + lExtraLen;
        if (dataOff + compSize > zip.size()) continue;

        std::string xml;
        if (method == 0) {
            xml.assign(reinterpret_cast<const char*>(zip.data() + dataOff), compSize);
        } else if (method == 8) {
            if (!InflateRaw(zip.data() + dataOff, compSize, xml, 8 * 1024 * 1024)) continue;
        } else {
            continue;
        }
        if (!xml.empty()) {
            outText += StripXmlTagsToText(xml);
            outText.push_back(L'\n');
            if (outText.size() >= kMaxExtractedChars) break;
        }
    }
    return !outText.empty();
}

bool ContentSearchEngine::ReadPlainTextFile(const std::wstring& filePath, std::wstring& outText) {
    HANDLE hFile = CreateFileW(filePath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz = {};
    if (!GetFileSizeEx(hFile, &sz) || sz.QuadPart <= 0 || static_cast<size_t>(sz.QuadPart) > kMaxPlainTextBytes) {
        CloseHandle(hFile);
        return false;
    }
    std::vector<char> raw(static_cast<size_t>(sz.QuadPart));
    DWORD readBytes = 0;
    BOOL ok = ReadFile(hFile, raw.data(), static_cast<DWORD>(raw.size()), &readBytes, nullptr);
    CloseHandle(hFile);
    if (!ok || readBytes == 0) return false;

    // 检测 UTF-16 LE BOM
    if (readBytes >= 2 && static_cast<unsigned char>(raw[0]) == 0xFF && static_cast<unsigned char>(raw[1]) == 0xFE) {
        size_t chars = (readBytes - 2) / 2;
        outText.resize(chars);
        std::memcpy(&outText[0], raw.data() + 2, chars * 2);
        return true;
    }
    size_t startOff = (readBytes >= 3 && static_cast<unsigned char>(raw[0]) == 0xEF &&
                       static_cast<unsigned char>(raw[1]) == 0xBB &&
                       static_cast<unsigned char>(raw[2]) == 0xBF) ? 3 : 0;
    outText = Utf8ToWide(raw.data() + startOff, readBytes - startOff);
    return !outText.empty();
}

bool ContentSearchEngine::ExtractViaIFilter(const std::wstring& filePath, std::wstring& outText) {
    static HMODULE hQuery = LoadLibraryW(L"query.dll");
    using LoadIFilterFn = HRESULT(WINAPI*)(PCWSTR, IUnknown*, void**);
    static auto fnLoad = hQuery ? reinterpret_cast<LoadIFilterFn>(GetProcAddress(hQuery, "LoadIFilter")) : nullptr;
    if (!fnLoad) return false;

    IFilter* pFilter = nullptr;
    if (FAILED(fnLoad(filePath.c_str(), nullptr, reinterpret_cast<void**>(&pFilter))) || !pFilter) {
        return false;
    }
    DWORD flags = 0;
    HRESULT hr = pFilter->Init(IFILTER_INIT_CANON_PARAGRAPHS | IFILTER_INIT_APPLY_INDEX_ATTRIBUTES, 0, nullptr, &flags);
    if (FAILED(hr)) {
        pFilter->Release();
        return false;
    }
    outText.clear();
    STAT_CHUNK chunk = {};
    while (SUCCEEDED(pFilter->GetChunk(&chunk))) {
        if ((chunk.flags & CHUNK_TEXT) == 0) continue;
        wchar_t buf[4096];
        while (true) {
            ULONG len = _countof(buf) - 1;
            HRESULT hrTxt = pFilter->GetText(&len, buf);
            if (hrTxt == FILTER_E_NO_MORE_TEXT) break;
            if (SUCCEEDED(hrTxt) && len > 0) {
                outText.append(buf, len);
                if (outText.size() >= kMaxExtractedChars) break;
            }
            if (hrTxt == FILTER_S_LAST_TEXT || FAILED(hrTxt)) break;
        }
        outText.push_back(L'\n');
        if (outText.size() >= kMaxExtractedChars) break;
    }
    pFilter->Release();
    return !outText.empty();
}

bool ContentSearchEngine::ExtractDocumentText(const std::wstring& filePath, const std::wstring& extLower, std::wstring& outText) {
    if (extLower == L"docx" || extLower == L"xlsx" || extLower == L"pptx") {
        if (ExtractOfficeOpenXmlText(filePath, extLower, outText)) return true;
        return ExtractViaIFilter(filePath, outText);
    }
    if (extLower == L"pdf" || extLower == L"doc" || extLower == L"xls" || extLower == L"ppt" ||
        extLower == L"wps" || extLower == L"rtf") {
        return ExtractViaIFilter(filePath, outText);
    }
    return ReadPlainTextFile(filePath, outText);
}

void ContentSearchEngine::StartSearch(const std::wstring& rootDir,
                                      const std::wstring& query,
                                      bool useRegex,
                                      std::function<void()> onBatchUpdate) {
    Stop();
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_hits.clear();
        m_stats = {};
    }
    if (rootDir.empty() || query.empty()) {
        if (onBatchUpdate) onBatchUpdate();
        return;
    }

    m_cancel.store(false);
    uint64_t myGen = m_gen.fetch_add(1) + 1;

    m_worker = std::thread([this, rootDir, query, useRegex, myGen, onBatchUpdate]() {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        auto t0 = std::chrono::steady_clock::now();

        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_stats.isSearching = true;
        }
        if (onBatchUpdate) onBatchUpdate();

        std::wstring qLower = query;
        for (auto& c : qLower) c = FastLow(c);

        std::wregex re;
        bool reValid = false;
        if (useRegex) {
            try {
                re = std::wregex(query, std::regex_constants::icase | std::regex_constants::optimize);
                reValid = true;
            } catch (const std::regex_error&) {
                std::lock_guard<std::mutex> lk(m_mutex);
                m_stats.isSearching = false;
                if (onBatchUpdate) onBatchUpdate();
                CoUninitialize();
                return;
            }
        }

        std::vector<std::wstring> stack;
        stack.push_back(rootDir);
        size_t scanned = 0;
        size_t matched = 0;
        auto lastNotify = t0;

        while (!stack.empty() && !m_cancel.load() && m_gen.load() == myGen && matched < kMaxContentHits) {
            std::wstring cur = std::move(stack.back());
            stack.pop_back();

            std::wstring pat = cur;
            if (!pat.empty() && pat.back() != L'\\') pat.push_back(L'\\');
            pat.push_back(L'*');

            WIN32_FIND_DATAW fd = {};
            HANDLE hFind = FindFirstFileExW(pat.c_str(), FindExInfoBasic, &fd,
                                            FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
            if (hFind == INVALID_HANDLE_VALUE) continue;

            do {
                if (m_cancel.load() || m_gen.load() != myGen) break;
                const wchar_t* name = fd.cFileName;
                if (name[0] == L'.' && (name[1] == L'\0' || (name[1] == L'.' && name[2] == L'\0'))) continue;

                bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                bool isReparse = (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
                if (isDir) {
                    if (!isReparse && name[0] != L'$' && _wcsicmp(name, L".git") != 0 &&
                        _wcsicmp(name, L"node_modules") != 0 && _wcsicmp(name, L"WinSxS") != 0) {
                        std::wstring sub = cur;
                        if (!sub.empty() && sub.back() != L'\\') sub.push_back(L'\\');
                        sub += name;
                        stack.push_back(std::move(sub));
                    }
                    continue;
                }

                std::wstring ext = GetLowerExtW(name);
                if (!IsSupportedExtension(ext)) continue;

                ++scanned;
                std::wstring full = cur;
                if (!full.empty() && full.back() != L'\\') full.push_back(L'\\');
                full += name;

                std::wstring text;
                if (ExtractDocumentText(full, ext, text) && !text.empty()) {
                    size_t matchPos = std::wstring::npos;
                    size_t matchLen = qLower.size();

                    if (useRegex && reValid) {
                        std::wsmatch m;
                        if (std::regex_search(text, m, re)) {
                            matchPos = static_cast<size_t>(m.position());
                            matchLen = static_cast<size_t>(m.length());
                        }
                    } else {
                        std::wstring lowerText = text;
                        for (auto& c : lowerText) c = FastLow(c);
                        matchPos = lowerText.find(qLower);
                    }

                    if (matchPos != std::wstring::npos) {
                        int lineNo = 1;
                        for (size_t k = 0; k < matchPos; ++k) {
                            if (text[k] == L'\n') ++lineNo;
                        }
                        size_t sStart = (matchPos > 28) ? (matchPos - 28) : 0;
                        size_t sEnd = std::min(text.size(), matchPos + matchLen + 48);
                        std::wstring snip = text.substr(sStart, sEnd - sStart);
                        for (auto& ch : snip) {
                            if (ch == L'\r' || ch == L'\n' || ch == L'\t') ch = L' ';
                        }

                        ContentHit hit;
                        hit.name = name;
                        hit.dirPath = cur;
                        hit.fullPath = full;
                        hit.snippet = std::move(snip);
                        hit.lineNumber = lineNo;
                        hit.matchCount = 1;

                        {
                            std::lock_guard<std::mutex> lk(m_mutex);
                            m_hits.push_back(std::move(hit));
                            ++matched;
                            m_stats.scannedFiles = scanned;
                            m_stats.matchedFiles = matched;
                            m_stats.elapsedMs = std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - t0).count();
                        }
                    }
                }

                auto now = std::chrono::steady_clock::now();
                if (std::chrono::duration_cast<std::chrono::milliseconds>(now - lastNotify).count() >= 150) {
                    lastNotify = now;
                    {
                        std::lock_guard<std::mutex> lk(m_mutex);
                        m_stats.scannedFiles = scanned;
                        m_stats.matchedFiles = matched;
                        m_stats.elapsedMs = std::chrono::duration<double, std::milli>(now - t0).count();
                    }
                    if (onBatchUpdate && !m_cancel.load()) onBatchUpdate();
                }
            } while (FindNextFileW(hFind, &fd) && matched < kMaxContentHits);

            FindClose(hFind);
        }

        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_stats.isSearching = false;
            m_stats.scannedFiles = scanned;
            m_stats.matchedFiles = matched;
            m_stats.elapsedMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - t0).count();
        }
        if (onBatchUpdate && !m_cancel.load()) onBatchUpdate();
        CoUninitialize();
    });
}

} // namespace fqs
