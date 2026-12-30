#include "ContentSearchEngine.h"

#include <filter.h>
#include <filterr.h>
#include <ntquery.h>
#include <objbase.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <cwctype>
#include <deque>
#include <regex>

namespace fqs {

namespace {

constexpr size_t kMaxPlainTextBytes = 16 * 1024 * 1024;
constexpr size_t kMaxOfficeZipBytes = 24 * 1024 * 1024;
constexpr size_t kMaxExtractedChars = 2 * 1024 * 1024;
constexpr size_t kMaxContentHits = 500;

inline wchar_t FastLowW(wchar_t c) {
    return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + (L'a' - L'A')) : c;
}

inline uint8_t FastLowByte(uint8_t b) {
    return (b >= 'A' && b <= 'Z') ? static_cast<uint8_t>(b + ('a' - 'A')) : b;
}

std::wstring GetLowerExtW(const wchar_t* name) {
    const wchar_t* dot = wcsrchr(name, L'.');
    if (!dot || !dot[1]) return L"";
    std::wstring ext(dot + 1);
    for (auto& c : ext) c = FastLowW(c);
    return ext;
}

std::string WideToCodePage(const std::wstring& w, UINT cp) {
    if (w.empty()) return {};
    int sz = WideCharToMultiByte(cp, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (sz <= 0) return {};
    std::string out(sz, '\0');
    WideCharToMultiByte(cp, 0, w.data(), static_cast<int>(w.size()), &out[0], sz, nullptr, nullptr);
    return out;
}

std::wstring BytesToWideSmart(const char* data, size_t len, UINT preferredCp = CP_UTF8) {
    if (!data || len == 0) return L"";
    if (preferredCp == CP_UTF8) {
        int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, data, static_cast<int>(len), nullptr, 0);
        if (wlen > 0) {
            std::wstring out(wlen, L'\0');
            MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, data, static_cast<int>(len), &out[0], wlen);
            return out;
        }
    }
    int wlen = MultiByteToWideChar(CP_ACP, 0, data, static_cast<int>(len), nullptr, 0);
    if (wlen <= 0) return L"";
    std::wstring out(wlen, L'\0');
    MultiByteToWideChar(CP_ACP, 0, data, static_cast<int>(len), &out[0], wlen);
    return out;
}

// ==================== 工业级 Boyer-Moore-Horspool (BMH) 忽略 ASCII 大小写字节跳步搜索器 ====================
// 借鉴 ripgrep 核心思路：直接在原始字节流上跳步扫描，99% 未命中文件零转码、零堆拷贝
struct BmhByteMatcher {
    std::vector<uint8_t> patLower;
    size_t skip[256] = {};
    bool valid = false;

    void Init(const std::string& rawPat) {
        valid = false;
        if (rawPat.empty()) return;
        patLower.resize(rawPat.size());
        for (size_t i = 0; i < rawPat.size(); ++i) {
            patLower[i] = FastLowByte(static_cast<uint8_t>(rawPat[i]));
        }
        size_t m = patLower.size();
        for (size_t i = 0; i < 256; ++i) skip[i] = m;
        for (size_t i = 0; i + 1 < m; ++i) {
            uint8_t b = patLower[i];
            skip[b] = m - 1 - i;
            if (b >= 'a' && b <= 'z') {
                skip[b - ('a' - 'A')] = m - 1 - i;
            }
        }
        valid = true;
    }

    size_t FindIn(const uint8_t* hay, size_t hayLen) const {
        if (!valid) return std::string::npos;
        size_t m = patLower.size();
        if (m == 0 || m > hayLen) return std::string::npos;
        const uint8_t* p = patLower.data();
        uint8_t last = p[m - 1];
        size_t i = 0;
        size_t limit = hayLen - m;
        while (i <= limit) {
            uint8_t tail = hay[i + m - 1];
            if (FastLowByte(tail) == last) {
                size_t j = m - 1;
                while (j > 0 && FastLowByte(hay[i + j - 1]) == p[j - 1]) {
                    --j;
                }
                if (j == 0) return i;
            }
            i += skip[tail];
        }
        return std::string::npos;
    }
};

// 从原始字节流命中位置局部提取行号与可读摘要（避免整文件转码）
void ExtractSnippetFromRawBytes(const char* raw, size_t rawLen, size_t matchBytePos, size_t matchByteLen,
                                UINT cp, int& outLineNo, std::wstring& outSnippet) {
    int line = 1;
    for (size_t i = 0; i < matchBytePos && i < rawLen; ++i) {
        if (raw[i] == '\n') ++line;
    }
    outLineNo = line;

    size_t start = (matchBytePos > 64) ? (matchBytePos - 64) : 0;
    // 若是 UTF-8，回退到合法字符起始字节（跳过 10xxxxxx 续字节）
    if (cp == CP_UTF8) {
        while (start < matchBytePos && (static_cast<uint8_t>(raw[start]) & 0xC0) == 0x80) ++start;
    }
    size_t end = std::min(rawLen, matchBytePos + matchByteLen + 96);
    if (cp == CP_UTF8) {
        while (end < rawLen && (static_cast<uint8_t>(raw[end]) & 0xC0) == 0x80) ++end;
    }
    outSnippet = BytesToWideSmart(raw + start, end - start, cp);
    for (auto& ch : outSnippet) {
        if (ch == L'\r' || ch == L'\n' || ch == L'\t') ch = L' ';
    }
    if (outSnippet.size() > 96) outSnippet.resize(96);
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
        for (int i = 1; i < kMaxBits; ++i) offs[i + 1] = offs[i] + count[i];
        for (int i = 0; i < numSyms; ++i) {
            if (lengths[i] != 0) symbols[offs[lengths[i]]++] = i;
        }
        return true;
    }

    int Decode(BitReader& br) const {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len <= kMaxBits; ++len) {
            if (!br.Need(1)) return -1;
            code |= static_cast<int>(br.Read(1));
            int c = count[len];
            if (code - c < first) return symbols[index + (code - first)];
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
            if (br.bytePos + len > br.size || out.size() + len > maxOutBytes) return false;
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
                int idx = 0, total = hlit + hdist;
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

uint16_t ReadU16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
uint32_t ReadU32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

// 快速流式检查 Office OpenXML（先在解压后的 XML 原始字节上做 BMH 预检，未命中直接跳过 XML 剥离与转码！）
bool SearchOfficeFast(const std::wstring& filePath, const std::wstring& extLower,
                      const BmhByteMatcher* utf8Matcher, const std::wstring& qLower,
                      bool useRegex, const std::wregex* reObj,
                      std::wstring& outSnippet) {
    HANDLE hFile = CreateFileW(filePath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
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

    size_t eocd = std::string::npos;
    size_t minSearch = (zip.size() > 65557) ? (zip.size() - 65557) : 0;
    for (size_t i = zip.size() - 22; i >= minSearch; --i) {
        if (ReadU32(zip.data() + i) == 0x06054B50u) { eocd = i; break; }
        if (i == 0) break;
    }
    if (eocd == std::string::npos) return false;

    uint16_t entryCount = ReadU16(zip.data() + eocd + 10);
    uint32_t cdOffset = ReadU32(zip.data() + eocd + 16);
    if (cdOffset >= zip.size()) return false;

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
        if (xml.empty()) continue;

        // 剥离标签为 UTF-8 纯文本（纯字节操作，无 UTF-16 分配）
        std::string plainUtf8;
        plainUtf8.reserve(xml.size() / 2);
        bool inTag = false;
        for (size_t k = 0; k < xml.size(); ++k) {
            char c = xml[k];
            if (c == '<') {
                inTag = true;
                if (k + 3 < xml.size() && xml[k + 1] == '/' &&
                    (xml[k + 2] == 'w' || xml[k + 2] == 'a' || xml[k + 2] == 't' || xml[k + 2] == 'p')) {
                    if (!plainUtf8.empty() && plainUtf8.back() != '\n') plainUtf8.push_back('\n');
                }
            } else if (c == '>') {
                inTag = false;
            } else if (!inTag) {
                if (c == '&') {
                    if (xml.compare(k, 5, "&amp;") == 0) { plainUtf8.push_back('&'); k += 4; }
                    else if (xml.compare(k, 4, "&lt;") == 0) { plainUtf8.push_back('<'); k += 3; }
                    else if (xml.compare(k, 4, "&gt;") == 0) { plainUtf8.push_back('>'); k += 3; }
                    else if (xml.compare(k, 6, "&quot;") == 0) { plainUtf8.push_back('"'); k += 5; }
                    else if (xml.compare(k, 6, "&apos;") == 0) { plainUtf8.push_back('\''); k += 5; }
                    else plainUtf8.push_back(c);
                } else {
                    plainUtf8.push_back(c);
                }
            }
        }
        if (plainUtf8.empty()) continue;

        if (!useRegex && utf8Matcher && utf8Matcher->valid) {
            size_t hitPos = utf8Matcher->FindIn(
                reinterpret_cast<const uint8_t*>(plainUtf8.data()), plainUtf8.size());
            if (hitPos != std::string::npos) {
                int dummyLine = 0;
                ExtractSnippetFromRawBytes(plainUtf8.data(), plainUtf8.size(), hitPos,
                                           utf8Matcher->patLower.size(), CP_UTF8, dummyLine, outSnippet);
                return true;
            }
        } else {
            std::wstring wtxt = BytesToWideSmart(plainUtf8.data(), plainUtf8.size(), CP_UTF8);
            if (useRegex && reObj) {
                std::wsmatch m;
                if (std::regex_search(wtxt, m, *reObj)) {
                    size_t mp = static_cast<size_t>(m.position());
                    size_t ss = (mp > 28) ? (mp - 28) : 0;
                    size_t se = std::min(wtxt.size(), mp + static_cast<size_t>(m.length()) + 48);
                    outSnippet = wtxt.substr(ss, se - ss);
                    for (auto& ch : outSnippet) if (ch == L'\r' || ch == L'\n' || ch == L'\t') ch = L' ';
                    return true;
                }
            } else {
                std::wstring low = wtxt;
                for (auto& c : low) c = FastLowW(c);
                size_t mp = low.find(qLower);
                if (mp != std::wstring::npos) {
                    size_t ss = (mp > 28) ? (mp - 28) : 0;
                    size_t se = std::min(wtxt.size(), mp + qLower.size() + 48);
                    outSnippet = wtxt.substr(ss, se - ss);
                    for (auto& ch : outSnippet) if (ch == L'\r' || ch == L'\n' || ch == L'\t') ch = L' ';
                    return true;
                }
            }
        }
    }
    return false;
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
    return BytesToWideSmart(xmlUtf8.data(), xmlUtf8.size(), CP_UTF8);
}

bool ContentSearchEngine::ExtractOfficeOpenXmlText(const std::wstring&, const std::wstring&, std::wstring&) {
    return false;
}

bool ContentSearchEngine::ReadPlainTextFile(const std::wstring& filePath, std::wstring& outText) {
    HANDLE hFile = CreateFileW(filePath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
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
    if (readBytes >= 2 && static_cast<uint8_t>(raw[0]) == 0xFF && static_cast<uint8_t>(raw[1]) == 0xFE) {
        size_t chars = (readBytes - 2) / 2;
        outText.resize(chars);
        std::memcpy(&outText[0], raw.data() + 2, chars * 2);
        return true;
    }
    size_t startOff = (readBytes >= 3 && static_cast<uint8_t>(raw[0]) == 0xEF &&
                       static_cast<uint8_t>(raw[1]) == 0xBB && static_cast<uint8_t>(raw[2]) == 0xBF) ? 3 : 0;
    outText = BytesToWideSmart(raw.data() + startOff, readBytes - startOff, CP_UTF8);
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
        auto t0 = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_stats.isSearching = true;
        }
        if (onBatchUpdate) onBatchUpdate();

        // 预构建 UTF-8 与 GBK(CP_ACP) 双编码 BMH 跳步匹配器（纯英文时两者相同，仅跑一次！）
        std::wstring qLower = query;
        for (auto& c : qLower) c = FastLowW(c);
        std::string qUtf8 = WideToCodePage(query, CP_UTF8);
        std::string qAcp = WideToCodePage(query, CP_ACP);
        BmhByteMatcher bmhUtf8, bmhAcp;
        if (!useRegex) {
            bmhUtf8.Init(qUtf8);
            if (qAcp != qUtf8) bmhAcp.Init(qAcp);
        }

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
                return;
            }
        }

        struct WorkItem {
            std::wstring name;
            std::wstring dir;
            std::wstring full;
            std::wstring ext;
        };

        std::mutex qMutex;
        std::condition_variable qCv;
        std::deque<WorkItem> workQueue;
        bool enumDone = false;

        std::atomic<size_t> scannedCount{ 0 };
        std::atomic<size_t> matchedCount{ 0 };
        std::atomic<ULONGLONG> lastNotifyTick{ GetTickCount64() };

        unsigned hw = std::thread::hardware_concurrency();
        unsigned workerCount = std::max(2u, std::min(6u, hw ? hw : 4u));
        std::vector<std::thread> workers;
        workers.reserve(workerCount);

        auto workerFn = [&]() {
            CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            std::vector<uint8_t> readBuf;

            while (!m_cancel.load() && m_gen.load() == myGen && matchedCount.load() < kMaxContentHits) {
                WorkItem item;
                {
                    std::unique_lock<std::mutex> lk(qMutex);
                    qCv.wait(lk, [&]() {
                        return !workQueue.empty() || enumDone || m_cancel.load() || m_gen.load() != myGen;
                    });
                    if (m_cancel.load() || m_gen.load() != myGen || matchedCount.load() >= kMaxContentHits) break;
                    if (workQueue.empty()) {
                        if (enumDone) break;
                        continue;
                    }
                    item = std::move(workQueue.front());
                    workQueue.pop_front();
                }

                size_t curScanned = scannedCount.fetch_add(1) + 1;
                bool matched = false;
                int lineNo = 0;
                std::wstring snippet;

                if (item.ext == L"docx" || item.ext == L"xlsx" || item.ext == L"pptx") {
                    matched = SearchOfficeFast(item.full, item.ext,
                                               !useRegex ? &bmhUtf8 : nullptr, qLower,
                                               useRegex, reValid ? &re : nullptr, snippet);
                } else if (item.ext == L"pdf" || item.ext == L"doc" || item.ext == L"xls" ||
                           item.ext == L"ppt" || item.ext == L"wps" || item.ext == L"rtf") {
                    std::wstring text;
                    if (ExtractViaIFilter(item.full, text) && !text.empty()) {
                        size_t mp = std::wstring::npos;
                        size_t ml = qLower.size();
                        if (useRegex && reValid) {
                            std::wsmatch m;
                            if (std::regex_search(text, m, re)) {
                                mp = static_cast<size_t>(m.position());
                                ml = static_cast<size_t>(m.length());
                            }
                        } else {
                            std::wstring low = text;
                            for (auto& c : low) c = FastLowW(c);
                            mp = low.find(qLower);
                        }
                        if (mp != std::wstring::npos) {
                            matched = true;
                            size_t ss = (mp > 28) ? (mp - 28) : 0;
                            size_t se = std::min(text.size(), mp + ml + 48);
                            snippet = text.substr(ss, se - ss);
                            for (auto& ch : snippet) if (ch == L'\r' || ch == L'\n' || ch == L'\t') ch = L' ';
                        }
                    }
                } else {
                    // 纯文本 / 代码高速路径：原始字节流直接 BMH 跳步匹配（99% 未命中文件 0 转码、0 堆拷贝！）
                    HANDLE hFile = CreateFileW(item.full.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                               nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
                    if (hFile != INVALID_HANDLE_VALUE) {
                        LARGE_INTEGER sz = {};
                        if (GetFileSizeEx(hFile, &sz) && sz.QuadPart > 0 &&
                            static_cast<size_t>(sz.QuadPart) <= kMaxPlainTextBytes) {
                            size_t bytes = static_cast<size_t>(sz.QuadPart);
                            readBuf.resize(bytes);
                            DWORD rd = 0;
                            if (ReadFile(hFile, readBuf.data(), static_cast<DWORD>(bytes), &rd, nullptr) && rd > 0) {
                                // 快速检测 UTF-16 LE BOM
                                bool isUtf16Le = (rd >= 2 && readBuf[0] == 0xFF && readBuf[1] == 0xFE);
                                if (!useRegex && !isUtf16Le) {
                                    // 跳过明显二进制文件（前 512 字节含 NUL）
                                    size_t probe = std::min<size_t>(rd, 512);
                                    bool isBinary = (std::memchr(readBuf.data(), 0, probe) != nullptr);
                                    if (!isBinary) {
                                        size_t pos = bmhUtf8.FindIn(readBuf.data(), rd);
                                        if (pos != std::string::npos) {
                                            matched = true;
                                            ExtractSnippetFromRawBytes(reinterpret_cast<const char*>(readBuf.data()),
                                                                       rd, pos, bmhUtf8.patLower.size(), CP_UTF8, lineNo, snippet);
                                        } else if (bmhAcp.valid) {
                                            pos = bmhAcp.FindIn(readBuf.data(), rd);
                                            if (pos != std::string::npos) {
                                                matched = true;
                                                ExtractSnippetFromRawBytes(reinterpret_cast<const char*>(readBuf.data()),
                                                                           rd, pos, bmhAcp.patLower.size(), CP_ACP, lineNo, snippet);
                                            }
                                        }
                                    }
                                } else {
                                    std::wstring text;
                                    if (isUtf16Le) {
                                        size_t chars = (rd - 2) / 2;
                                        text.resize(chars);
                                        std::memcpy(&text[0], readBuf.data() + 2, chars * 2);
                                    } else {
                                        size_t off = (rd >= 3 && readBuf[0] == 0xEF && readBuf[1] == 0xBB && readBuf[2] == 0xBF) ? 3 : 0;
                                        text = BytesToWideSmart(reinterpret_cast<const char*>(readBuf.data() + off), rd - off, CP_UTF8);
                                    }
                                    if (!text.empty()) {
                                        size_t mp = std::wstring::npos;
                                        size_t ml = qLower.size();
                                        if (useRegex && reValid) {
                                            std::wsmatch m;
                                            if (std::regex_search(text, m, re)) {
                                                mp = static_cast<size_t>(m.position());
                                                ml = static_cast<size_t>(m.length());
                                            }
                                        } else {
                                            std::wstring low = text;
                                            for (auto& c : low) c = FastLowW(c);
                                            mp = low.find(qLower);
                                        }
                                        if (mp != std::wstring::npos) {
                                            matched = true;
                                            lineNo = 1;
                                            for (size_t k = 0; k < mp; ++k) if (text[k] == L'\n') ++lineNo;
                                            size_t ss = (mp > 28) ? (mp - 28) : 0;
                                            size_t se = std::min(text.size(), mp + ml + 48);
                                            snippet = text.substr(ss, se - ss);
                                            for (auto& ch : snippet) if (ch == L'\r' || ch == L'\n' || ch == L'\t') ch = L' ';
                                        }
                                    }
                                }
                            }
                        }
                        CloseHandle(hFile);
                    }
                }

                if (matched) {
                    size_t mIdx = matchedCount.fetch_add(1) + 1;
                    if (mIdx <= kMaxContentHits) {
                        ContentHit hit;
                        hit.name = std::move(item.name);
                        hit.dirPath = std::move(item.dir);
                        hit.fullPath = std::move(item.full);
                        hit.snippet = std::move(snippet);
                        hit.lineNumber = lineNo;
                        hit.matchCount = 1;
                        std::lock_guard<std::mutex> lk(m_mutex);
                        m_hits.push_back(std::move(hit));
                        m_stats.scannedFiles = curScanned;
                        m_stats.matchedFiles = m_hits.size();
                        m_stats.elapsedMs = std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - t0).count();
                    }
                }

                ULONGLONG nowTick = GetTickCount64();
                ULONGLONG prevTick = lastNotifyTick.load(std::memory_order_relaxed);
                if (nowTick - prevTick >= 120 && lastNotifyTick.compare_exchange_strong(prevTick, nowTick)) {
                    {
                        std::lock_guard<std::mutex> lk(m_mutex);
                        m_stats.scannedFiles = scannedCount.load();
                        m_stats.matchedFiles = m_hits.size();
                        m_stats.elapsedMs = std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - t0).count();
                    }
                    if (onBatchUpdate && !m_cancel.load()) onBatchUpdate();
                }
            }
            CoUninitialize();
        };

        for (unsigned w = 0; w < workerCount; ++w) {
            workers.emplace_back(workerFn);
        }

        // 生产者：极速遍历目录树投递文件任务
        std::vector<std::wstring> stack;
        stack.push_back(rootDir);
        while (!stack.empty() && !m_cancel.load() && m_gen.load() == myGen && matchedCount.load() < kMaxContentHits) {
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
                if (m_cancel.load() || m_gen.load() != myGen || matchedCount.load() >= kMaxContentHits) break;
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

                WorkItem wi;
                wi.name = name;
                wi.dir = cur;
                wi.full = cur;
                if (!wi.full.empty() && wi.full.back() != L'\\') wi.full.push_back(L'\\');
                wi.full += name;
                wi.ext = std::move(ext);

                {
                    std::lock_guard<std::mutex> lk(qMutex);
                    workQueue.push_back(std::move(wi));
                }
                qCv.notify_one();
            } while (FindNextFileW(hFind, &fd));

            FindClose(hFind);
        }

        {
            std::lock_guard<std::mutex> lk(qMutex);
            enumDone = true;
        }
        qCv.notify_all();
        for (auto& t : workers) {
            if (t.joinable()) t.join();
        }

        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_stats.isSearching = false;
            m_stats.scannedFiles = scannedCount.load();
            m_stats.matchedFiles = m_hits.size();
            m_stats.elapsedMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - t0).count();
        }
        if (onBatchUpdate && !m_cancel.load()) onBatchUpdate();
    });
}

} // namespace fqs
