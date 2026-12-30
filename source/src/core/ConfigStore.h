#pragma once

#include "core/Models.h"
#include <string>

namespace sonic {

// 轻量零依赖 JSON 配置读写：严格原子写盘（.tmp + Flush + .bak + WRITE_THROUGH）与导入导出
class ConfigStore {
public:
    static std::wstring GetConfigPath();
    static bool Load(AppConfig& outConfig);
    static bool Save(const AppConfig& config);

    // 导入/导出配置到用户指定文件
    static bool LoadFromFile(const std::wstring& filePath, AppConfig& outConfig);
    static bool SaveToFileAtomic(const std::wstring& filePath, const AppConfig& config, bool keepBackup);

    static void PopulateDefaultConfig(AppConfig& config);
};

} // namespace sonic
