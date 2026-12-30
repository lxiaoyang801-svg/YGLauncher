#pragma once

#include "core/Models.h"
#include <windows.h>
#include <cstdint>

namespace sonic {

struct ThemePalette {
    bool isDark = false;
    uint32_t windowBg = 0xFFFFFF;
    uint32_t barBg = 0xF7F7F7;
    uint32_t cardBg = 0xFFFFFF;
    uint32_t hoverBg = 0xF2F4F8;
    uint32_t selectedBg = 0xEBF3FF;
    uint32_t divider = 0xEAEAEA;
    uint32_t border = 0xDCDCDC;
    uint32_t textPrimary = 0x1F1F1F;
    uint32_t textSecondary = 0x787878;
    uint32_t textMuted = 0x9A9A9A;
    uint32_t accent = 0x2563EB;
    uint32_t accentHover = 0x1D4ED8;
    uint32_t badgeBg = 0xEFEFEF;
    uint32_t badgeBorder = 0xE0E0E0;
    uint32_t scrollThumb = 0x999999;
    uint32_t scrollThumbHover = 0x707070;
    uint32_t toggleOff = 0xD2D6DC;
};

class Theme {
public:
    static bool IsSystemDarkMode() {
        HKEY hKey = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER,
                          L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                          0, KEY_READ, &hKey) != ERROR_SUCCESS) {
            return false;
        }
        DWORD val = 1;
        DWORD size = sizeof(val);
        RegQueryValueExW(hKey, L"AppsUseLightTheme", nullptr, nullptr,
                         reinterpret_cast<LPBYTE>(&val), &size);
        RegCloseKey(hKey);
        return val == 0;
    }

    static ThemePalette Resolve(ThemeMode mode) {
        bool dark = (mode == ThemeMode::Dark) ||
                    (mode == ThemeMode::FollowSystem && IsSystemDarkMode());
        ThemePalette p;
        p.isDark = dark;
        if (!dark) {
            return p; // 默认即浅色极简风
        }

        // 深色现代 Fluent 配色
        p.windowBg = 0x1E1F22;
        p.barBg = 0x26282C;
        p.cardBg = 0x2B2D31;
        p.hoverBg = 0x32353B;
        p.selectedBg = 0x263B59;
        p.divider = 0x34363C;
        p.border = 0x3D4047;
        p.textPrimary = 0xF0F2F5;
        p.textSecondary = 0xA6ACB8;
        p.textMuted = 0x7C828E;
        p.accent = 0x3B82F6;
        p.accentHover = 0x60A5FA;
        p.badgeBg = 0x32343A;
        p.badgeBorder = 0x454850;
        p.scrollThumb = 0x585C65;
        p.scrollThumbHover = 0x777C87;
        p.toggleOff = 0x4B4F58;
        return p;
    }
};

} // namespace sonic
