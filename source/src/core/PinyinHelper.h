#pragma once

#include <windows.h>
#include <cwctype>
#include <string>

namespace sonic {

// 轻量零依赖拼音首字母提取（基于 Windows 原生 GB2312 一级汉字编码分区表）
class PinyinHelper {
public:
    static std::wstring GetInitialsLower(const std::wstring& text) {
        std::wstring out;
        out.reserve(text.size());

        for (wchar_t ch : text) {
            if (ch < 128) {
                if (std::iswalnum(ch)) {
                    out.push_back(static_cast<wchar_t>(std::towlower(ch)));
                }
                continue;
            }
            char initial = GetChineseInitial(ch);
            if (initial != '\0') {
                out.push_back(static_cast<wchar_t>(initial));
            }
        }
        return out;
    }

private:
    static char GetChineseInitial(wchar_t ch) {
        // 转换单个汉字为 CP936 (GBK/GB2312) 双字节编码
        char gbk[4] = {};
        int len = WideCharToMultiByte(936, 0, &ch, 1, gbk, sizeof(gbk), nullptr, nullptr);
        if (len != 2) return '\0';

        unsigned char hi = static_cast<unsigned char>(gbk[0]);
        unsigned char lo = static_cast<unsigned char>(gbk[1]);
        if (hi < 0xB0 || hi > 0xF7 || lo < 0xA1 || lo > 0xFE) {
            return '\0';
        }

        // GB2312 一级汉字（3755 常用字）严格按拼音顺序排列，直接查 23 个区位边界即可
        unsigned short code = static_cast<unsigned short>((hi << 8) | lo);
        static constexpr unsigned short kBounds[23] = {
            0xB0A1, // a
            0xB0C5, // b
            0xB2C1, // c
            0xB4EE, // d
            0xB6EA, // e
            0xB7A2, // f
            0xB8C1, // g
            0xB9FE, // h
            0xBBF7, // j
            0xBFA6, // k
            0xC0AC, // l
            0xC2E8, // m
            0xC4C3, // n
            0xC5B6, // o
            0xC5BE, // p
            0xC6DA, // q
            0xC8BB, // r
            0xC8F6, // s
            0xCBFA, // t
            0xCDDA, // w
            0xCEF4, // x
            0xD1B9, // y
            0xD4D1  // z
        };
        static constexpr char kLetters[23] = {
            'a','b','c','d','e','f','g','h','j','k','l','m','n','o','p','q','r','s','t','w','x','y','z'
        };

        for (int i = 22; i >= 0; --i) {
            if (code >= kBounds[i]) {
                return kLetters[i];
            }
        }
        return '\0';
    }
};

} // namespace sonic
