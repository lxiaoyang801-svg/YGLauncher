#include "core/ConfigStore.h"
#include "core/ShellHelper.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <sstream>

namespace sonic {

namespace {

struct JsonVal {
    enum Type { Null, Bool, Number, String, Array, Object } type = Null;
    bool b = false;
    double n = 0.0;
    std::string s;
    std::vector<JsonVal> a;
    std::map<std::string, JsonVal> o;

    const JsonVal* get(const std::string& k) const {
        if (type != Object) return nullptr;
        auto it = o.find(k);
        return it == o.end() ? nullptr : &it->second;
    }
    std::wstring getWStr(const std::string& k, const std::wstring& def = L"") const {
        const auto* v = get(k);
        return (v && v->type == String) ? ShellHelper::Utf8ToWide(v->s) : def;
    }
    int getInt(const std::string& k, int def = 0) const {
        const auto* v = get(k);
        if (!v || v->type != Number) return def;
        if (v->n < static_cast<double>(INT_MIN)) return INT_MIN;
        if (v->n > static_cast<double>(INT_MAX)) return INT_MAX;
        if (!(v->n == v->n)) return def; // NaN 防护
        return static_cast<int>(v->n);
    }
    uint64_t getU64(const std::string& k, uint64_t def = 0) const {
        const auto* v = get(k);
        if (!v || v->type != Number) return def;
        if (!(v->n >= 0.0) || v->n > 9007199254740992.0) return def;
        return static_cast<uint64_t>(v->n);
    }
    bool getBool(const std::string& k, bool def = false) const {
        const auto* v = get(k);
        return (v && v->type == Bool) ? v->b : def;
    }
};

class JsonParser {
public:
    explicit JsonParser(const std::string& text) : m_text(text) {}

    bool parse(JsonVal& out) {
        skipWs();
        if (!parseValue(out)) return false;
        skipWs();
        return m_pos == m_text.size();
    }

private:
    const std::string& m_text;
    size_t m_pos = 0;
    int m_depth = 0;
    static constexpr int kMaxDepth = 64;

    struct DepthGuard {
        int& d;
        explicit DepthGuard(int& depth) : d(depth) { ++d; }
        ~DepthGuard() { --d; }
    };

    void skipWs() {
        while (m_pos < m_text.size()) {
            char c = m_text[m_pos];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++m_pos;
            else break;
        }
    }

    bool parseValue(JsonVal& out) {
        if (m_depth >= kMaxDepth) return false;
        DepthGuard guard(m_depth);
        skipWs();
        if (m_pos >= m_text.size()) return false;
        char c = m_text[m_pos];
        if (c == '{') return parseObject(out);
        if (c == '[') return parseArray(out);
        if (c == '"') {
            out.type = JsonVal::String;
            return parseString(out.s);
        }
        if (c == 't' && m_text.compare(m_pos, 4, "true") == 0) {
            m_pos += 4; out.type = JsonVal::Bool; out.b = true; return true;
        }
        if (c == 'f' && m_text.compare(m_pos, 5, "false") == 0) {
            m_pos += 5; out.type = JsonVal::Bool; out.b = false; return true;
        }
        if (c == 'n' && m_text.compare(m_pos, 4, "null") == 0) {
            m_pos += 4; out.type = JsonVal::Null; return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) return parseNumber(out);
        return false;
    }

    bool parseObject(JsonVal& out) {
        out.type = JsonVal::Object;
        ++m_pos;
        skipWs();
        if (m_pos < m_text.size() && m_text[m_pos] == '}') { ++m_pos; return true; }
        while (m_pos < m_text.size()) {
            skipWs();
            if (m_pos >= m_text.size() || m_text[m_pos] != '"') return false;
            std::string key;
            if (!parseString(key)) return false;
            skipWs();
            if (m_pos >= m_text.size() || m_text[m_pos] != ':') return false;
            ++m_pos;
            JsonVal val;
            if (!parseValue(val)) return false;
            out.o[std::move(key)] = std::move(val);
            skipWs();
            if (m_pos < m_text.size() && m_text[m_pos] == ',') { ++m_pos; continue; }
            if (m_pos < m_text.size() && m_text[m_pos] == '}') { ++m_pos; return true; }
            return false;
        }
        return false;
    }

    bool parseArray(JsonVal& out) {
        out.type = JsonVal::Array;
        ++m_pos;
        skipWs();
        if (m_pos < m_text.size() && m_text[m_pos] == ']') { ++m_pos; return true; }
        while (m_pos < m_text.size()) {
            JsonVal val;
            if (!parseValue(val)) return false;
            out.a.push_back(std::move(val));
            skipWs();
            if (m_pos < m_text.size() && m_text[m_pos] == ',') { ++m_pos; continue; }
            if (m_pos < m_text.size() && m_text[m_pos] == ']') { ++m_pos; return true; }
            return false;
        }
        return false;
    }

    bool parseString(std::string& out) {
        ++m_pos;
        out.clear();
        while (m_pos < m_text.size()) {
            char c = m_text[m_pos++];
            if (c == '"') return true;
            if (c == '\\') {
                if (m_pos >= m_text.size()) return false;
                char esc = m_text[m_pos++];
                switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    if (m_pos + 4 > m_text.size()) return false;
                    unsigned int cp = 0;
                    for (int i = 0; i < 4; ++i) {
                        char h = m_text[m_pos++];
                        cp <<= 4;
                        if (h >= '0' && h <= '9') cp |= (h - '0');
                        else if (h >= 'a' && h <= 'f') cp |= (h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') cp |= (h - 'A' + 10);
                        else return false;
                    }
                    if (cp < 0x80) out.push_back(static_cast<char>(cp));
                    else if (cp < 0x800) {
                        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                    } else {
                        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                    }
                    break;
                }
                default: return false;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool parseNumber(JsonVal& out) {
        size_t start = m_pos;
        if (m_text[m_pos] == '-') ++m_pos;
        while (m_pos < m_text.size() && (std::isdigit(static_cast<unsigned char>(m_text[m_pos])) ||
               m_text[m_pos] == '.' || m_text[m_pos] == 'e' || m_text[m_pos] == 'E' ||
               m_text[m_pos] == '+' || m_text[m_pos] == '-')) {
            ++m_pos;
        }
        out.type = JsonVal::Number;
        out.n = std::strtod(m_text.c_str() + start, nullptr);
        return true;
    }
};

std::string EscapeJson(const std::wstring& wide) {
    std::string utf8 = ShellHelper::WideToUtf8(wide);
    std::string out;
    out.reserve(utf8.size() + 8);
    out.push_back('"');
    for (unsigned char c : utf8) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                out += buf;
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    out.push_back('"');
    return out;
}

} // namespace

std::wstring ConfigStore::GetConfigPath() {
    return ShellHelper::GetDataDir() + L"\\config.json";
}

void ConfigStore::PopulateDefaultConfig(AppConfig& config) {
    config = AppConfig{};
    config.nextId = 1001;

    Group defaultGroup;
    defaultGroup.id = config.nextId++;
    defaultGroup.name = L"默认分组";

    // 首次运行自动导入用户桌面与公共桌面的图标
    auto desktopPaths = ShellHelper::CollectDesktopPaths();
    for (const auto& p : desktopPaths) {
        defaultGroup.items.push_back(ShellHelper::BuildItemFromPath(p, config.nextId++));
    }

    // 若桌面为空则回退预置 4 个系统常用工具
    if (defaultGroup.items.empty()) {
        wchar_t sysDir[MAX_PATH] = {};
        GetSystemDirectoryW(sysDir, MAX_PATH);
        std::wstring sysRoot(sysDir);
        const wchar_t* sysApps[] = { L"notepad.exe", L"calc.exe", L"cmd.exe", L"mspaint.exe" };
        const wchar_t* sysNames[] = { L"记事本", L"计算器", L"命令提示符", L"画图" };
        for (int i = 0; i < 4; ++i) {
            std::wstring full = sysRoot + L"\\" + sysApps[i];
            if (ShellHelper::PathExists(full)) {
                LaunchItem item = ShellHelper::BuildItemFromPath(full, config.nextId++);
                item.name = sysNames[i];
                defaultGroup.items.push_back(std::move(item));
            }
        }
    }

    config.groups.push_back(std::move(defaultGroup));
}

bool ConfigStore::LoadFromFile(const std::wstring& filePath, AppConfig& outConfig) {
    HANDLE hFile = CreateFileW(filePath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER size = {};
    GetFileSizeEx(hFile, &size);
    std::string content;
    if (size.QuadPart > 0 && size.QuadPart < 16 * 1024 * 1024) {
        content.resize(static_cast<size_t>(size.QuadPart));
        DWORD read = 0;
        ReadFile(hFile, &content[0], static_cast<DWORD>(content.size()), &read, nullptr);
        content.resize(read);
    }
    CloseHandle(hFile);

    if (content.empty()) return false;

    // 剥离可能存在的 UTF-8 BOM（避免记事本等编辑器保存后 JSON 解析失败）
    if (content.size() >= 3 &&
        static_cast<unsigned char>(content[0]) == 0xEF &&
        static_cast<unsigned char>(content[1]) == 0xBB &&
        static_cast<unsigned char>(content[2]) == 0xBF) {
        content.erase(0, 3);
    }

    JsonVal root;
    JsonParser parser(content);
    if (!parser.parse(root) || root.type != JsonVal::Object) return false;

    AppConfig cfg;
    cfg.toggleHotkey.modifiers = static_cast<uint32_t>(root.getInt("toggleHotkeyMods", MOD_ALT));
    cfg.toggleHotkey.vk = static_cast<uint32_t>(root.getInt("toggleHotkeyVk", VK_SPACE));
    cfg.alwaysOnTop = root.getBool("alwaysOnTop", true);
    cfg.hideOnFullscreen = root.getBool("hideOnFullscreen", true);
    cfg.autoDockHide = root.getBool("autoDockHide", true);
    cfg.snapToEdge = root.getBool("snapToEdge", true);

    cfg.appTitle = root.getWStr("appTitle", L"YG启动器");
    if (cfg.appTitle.empty()) cfg.appTitle = L"YG启动器";
    cfg.windowOpacity = std::clamp(root.getInt("windowOpacity", 100), 40, 100);
    cfg.themeMode = static_cast<ThemeMode>(std::clamp(root.getInt("themeMode", 0), 0, 2));
    cfg.groupPosition = root.getInt("groupPosition", 0) == 1 ? GroupPosition::Left : GroupPosition::Top;
    cfg.iconSize = static_cast<IconSizeLevel>(std::clamp(root.getInt("iconSize", 1), 0, 3));
    cfg.itemSpacingDip = std::clamp(root.getInt("itemSpacingDip", 10), 4, 28);
    cfg.viewMode = root.getInt("viewMode", 0) == 1 ? ViewMode::List : ViewMode::Tile;
    cfg.bgImagePath = root.getWStr("bgImagePath");
    cfg.bgBlurRadius = std::clamp(root.getInt("bgBlurRadius", 0), 0, 20);
    cfg.bgOpacity = std::clamp(root.getInt("bgOpacity", 35), 0, 100);
    cfg.sortMode = static_cast<SortMode>(std::clamp(root.getInt("sortMode", 0), 0, 2));

    cfg.launchMode = root.getInt("launchMode", 0) == 1 ? LaunchMode::DoubleClick : LaunchMode::SingleClick;
    cfg.hideAfterLaunch = root.getBool("hideAfterLaunch", true);
    cfg.hoverSwitchGroup = root.getBool("hoverSwitchGroup", false);
    cfg.pluginDisplayMode = static_cast<PluginDisplayMode>(std::clamp(root.getInt("pluginDisplayMode", 0), 0, 2));

    cfg.activeGroupIndex = root.getInt("activeGroupIndex", 0);
    cfg.windowX = root.getInt("windowX", CW_USEDEFAULT);
    cfg.windowY = root.getInt("windowY", CW_USEDEFAULT);
    cfg.windowWidthDip = root.getInt("windowWidthDip", 430);
    cfg.windowHeightDip = root.getInt("windowHeightDip", 590);
    cfg.nextId = root.getU64("nextId", 1001);

    if (const auto* groups = root.get("groups"); groups && groups->type == JsonVal::Array) {
        for (const auto& gVal : groups->a) {
            if (gVal.type != JsonVal::Object) continue;
            Group g;
            g.id = gVal.get("id") ? gVal.getU64("id", 0) : cfg.nextId++;
            if (g.id == 0) g.id = cfg.nextId++;
            g.name = gVal.getWStr("name", L"未命名");
            if (const auto* items = gVal.get("items"); items && items->type == JsonVal::Array) {
                for (const auto& itVal : items->a) {
                    if (itVal.type != JsonVal::Object) continue;
                    LaunchItem it;
                    it.id = itVal.get("id") ? itVal.getU64("id", 0) : cfg.nextId++;
                    if (it.id == 0) it.id = cfg.nextId++;
                    it.name = itVal.getWStr("name");
                    it.rawPath = itVal.getWStr("rawPath");
                    it.targetPath = itVal.getWStr("targetPath");
                    it.arguments = itVal.getWStr("arguments");
                    it.workingDir = itVal.getWStr("workingDir");
                    it.note = itVal.getWStr("note");
                    it.hotkey.modifiers = static_cast<uint32_t>(itVal.getInt("hotkeyMods", 0));
                    it.hotkey.vk = static_cast<uint32_t>(itVal.getInt("hotkeyVk", 0));
                    it.runAsAdmin = itVal.getBool("runAsAdmin", false);
                    it.launchCount = static_cast<uint32_t>(itVal.getInt("launchCount", 0));
                    if (it.id >= cfg.nextId) cfg.nextId = it.id + 1;
                    g.items.push_back(std::move(it));
                }
            }
            if (g.id >= cfg.nextId) cfg.nextId = g.id + 1;
            cfg.groups.push_back(std::move(g));
        }
    }

    if (const auto* plugs = root.get("customPluginPaths"); plugs && plugs->type == JsonVal::Array) {
        for (const auto& pVal : plugs->a) {
            if (pVal.type == JsonVal::String) {
                cfg.customPluginPaths.push_back(ShellHelper::Utf8ToWide(pVal.s));
            }
        }
    }

    if (const auto* disPlugs = root.get("disabledPluginPaths"); disPlugs && disPlugs->type == JsonVal::Array) {
        for (const auto& pVal : disPlugs->a) {
            if (pVal.type == JsonVal::String) {
                cfg.disabledPluginPaths.push_back(ShellHelper::Utf8ToWide(pVal.s));
            }
        }
    }

    if (const auto* pausedPlugs = root.get("pausedPluginPaths"); pausedPlugs && pausedPlugs->type == JsonVal::Array) {
        for (const auto& pVal : pausedPlugs->a) {
            if (pVal.type == JsonVal::String) {
                cfg.pausedPluginPaths.push_back(ShellHelper::Utf8ToWide(pVal.s));
            }
        }
    }

    if (const auto* pHks = root.get("pluginHotkeys"); pHks && pHks->type == JsonVal::Object) {
        for (const auto& kv : pHks->o) {
            if (kv.second.type == JsonVal::Object) {
                HotkeyBinding hk;
                hk.modifiers = static_cast<uint32_t>(kv.second.getInt("mods", 0));
                hk.vk = static_cast<uint32_t>(kv.second.getInt("vk", 0));
                if (hk.IsValid()) {
                    cfg.pluginHotkeys[ShellHelper::Utf8ToWide(kv.first)] = hk;
                }
            }
        }
    }

    if (const auto* pMeta = root.get("pluginCustomMeta"); pMeta && pMeta->type == JsonVal::Object) {
        for (const auto& kv : pMeta->o) {
            if (kv.second.type == JsonVal::Object) {
                PluginCustomMeta m;
                m.customName = kv.second.getWStr("customName");
                m.customIconPath = kv.second.getWStr("customIconPath");
                m.hiddenInBar = kv.second.getBool("hiddenInBar", false);
                cfg.pluginCustomMeta[ShellHelper::Utf8ToWide(kv.first)] = std::move(m);
            }
        }
    }

    if (const auto* pOrd = root.get("pluginOrder"); pOrd && pOrd->type == JsonVal::Array) {
        for (const auto& v : pOrd->a) {
            if (v.type == JsonVal::String && !v.s.empty()) {
                cfg.pluginOrder.push_back(ShellHelper::Utf8ToWide(v.s));
            }
        }
    }

    if (cfg.groups.empty()) {
        // 仅补充一个空默认分组，绝不清空刚解析出的外观/快捷键/插件配置
        Group defGrp;
        defGrp.id = cfg.nextId++;
        defGrp.name = L"默认分组";
        cfg.groups.push_back(std::move(defGrp));
    }
    if (cfg.activeGroupIndex < 0 || cfg.activeGroupIndex >= static_cast<int>(cfg.groups.size())) {
        cfg.activeGroupIndex = 0;
    }

    outConfig = std::move(cfg);
    return true;
}

bool ConfigStore::Load(AppConfig& outConfig) {
    std::wstring path = GetConfigPath();
    if (LoadFromFile(path, outConfig)) {
        return true;
    }
    // 异常自愈：若主配置文件被截断/损坏，先保留损坏副本再回退读取 .bak，且用 keepBackup=false 绝不覆盖唯一备份
    std::wstring bakPath = path + L".bak";
    if (LoadFromFile(bakPath, outConfig)) {
        if (ShellHelper::PathExists(path)) {
            MoveFileExW(path.c_str(), (path + L".corrupt").c_str(), MOVEFILE_REPLACE_EXISTING);
        }
        SaveToFileAtomic(path, outConfig, false);
        return true;
    }
    PopulateDefaultConfig(outConfig);
    SaveToFileAtomic(path, outConfig, false);
    return false;
}

bool ConfigStore::SaveToFileAtomic(const std::wstring& filePath, const AppConfig& config, bool keepBackup) {
    std::ostringstream oss;
    oss << "{\n";
    oss << "  \"toggleHotkeyMods\": " << config.toggleHotkey.modifiers << ",\n";
    oss << "  \"toggleHotkeyVk\": " << config.toggleHotkey.vk << ",\n";
    oss << "  \"alwaysOnTop\": " << (config.alwaysOnTop ? "true" : "false") << ",\n";
    oss << "  \"hideOnFullscreen\": " << (config.hideOnFullscreen ? "true" : "false") << ",\n";
    oss << "  \"autoDockHide\": " << (config.autoDockHide ? "true" : "false") << ",\n";
    oss << "  \"snapToEdge\": " << (config.snapToEdge ? "true" : "false") << ",\n";

    oss << "  \"appTitle\": " << EscapeJson(config.appTitle) << ",\n";
    oss << "  \"windowOpacity\": " << config.windowOpacity << ",\n";
    oss << "  \"themeMode\": " << static_cast<int>(config.themeMode) << ",\n";
    oss << "  \"groupPosition\": " << static_cast<int>(config.groupPosition) << ",\n";
    oss << "  \"iconSize\": " << static_cast<int>(config.iconSize) << ",\n";
    oss << "  \"itemSpacingDip\": " << config.itemSpacingDip << ",\n";
    oss << "  \"viewMode\": " << static_cast<int>(config.viewMode) << ",\n";
    oss << "  \"bgImagePath\": " << EscapeJson(config.bgImagePath) << ",\n";
    oss << "  \"bgBlurRadius\": " << config.bgBlurRadius << ",\n";
    oss << "  \"bgOpacity\": " << config.bgOpacity << ",\n";
    oss << "  \"sortMode\": " << static_cast<int>(config.sortMode) << ",\n";

    oss << "  \"launchMode\": " << static_cast<int>(config.launchMode) << ",\n";
    oss << "  \"hideAfterLaunch\": " << (config.hideAfterLaunch ? "true" : "false") << ",\n";
    oss << "  \"hoverSwitchGroup\": " << (config.hoverSwitchGroup ? "true" : "false") << ",\n";
    oss << "  \"pluginDisplayMode\": " << static_cast<int>(config.pluginDisplayMode) << ",\n";

    oss << "  \"activeGroupIndex\": " << config.activeGroupIndex << ",\n";
    oss << "  \"windowX\": " << config.windowX << ",\n";
    oss << "  \"windowY\": " << config.windowY << ",\n";
    oss << "  \"windowWidthDip\": " << config.windowWidthDip << ",\n";
    oss << "  \"windowHeightDip\": " << config.windowHeightDip << ",\n";
    oss << "  \"nextId\": " << config.nextId << ",\n";

    oss << "  \"customPluginPaths\": [";
    for (size_t i = 0; i < config.customPluginPaths.size(); ++i) {
        if (i > 0) oss << ", ";
        oss << EscapeJson(config.customPluginPaths[i]);
    }
    oss << "],\n";

    oss << "  \"disabledPluginPaths\": [";
    for (size_t i = 0; i < config.disabledPluginPaths.size(); ++i) {
        if (i > 0) oss << ", ";
        oss << EscapeJson(config.disabledPluginPaths[i]);
    }
    oss << "],\n";

    oss << "  \"pausedPluginPaths\": [";
    for (size_t i = 0; i < config.pausedPluginPaths.size(); ++i) {
        if (i > 0) oss << ", ";
        oss << EscapeJson(config.pausedPluginPaths[i]);
    }
    oss << "],\n";

    oss << "  \"pluginHotkeys\": {\n";
    size_t hkIdx = 0;
    for (const auto& kv : config.pluginHotkeys) {
        oss << "    " << EscapeJson(kv.first) << ": {\"mods\": " << kv.second.modifiers
            << ", \"vk\": " << kv.second.vk << "}"
            << (++hkIdx < config.pluginHotkeys.size() ? "," : "") << "\n";
    }
    oss << "  },\n";

    oss << "  \"pluginCustomMeta\": {\n";
    size_t pmIdx = 0;
    for (const auto& kv : config.pluginCustomMeta) {
        oss << "    " << EscapeJson(kv.first) << ": {\"customName\": " << EscapeJson(kv.second.customName)
            << ", \"customIconPath\": " << EscapeJson(kv.second.customIconPath)
            << ", \"hiddenInBar\": " << (kv.second.hiddenInBar ? "true" : "false") << "}"
            << (++pmIdx < config.pluginCustomMeta.size() ? "," : "") << "\n";
    }
    oss << "  },\n";

    oss << "  \"pluginOrder\": [";
    for (size_t i = 0; i < config.pluginOrder.size(); ++i) {
        oss << EscapeJson(config.pluginOrder[i]) << (i + 1 < config.pluginOrder.size() ? ", " : "");
    }
    oss << "],\n";

    oss << "  \"groups\": [\n";
    for (size_t gi = 0; gi < config.groups.size(); ++gi) {
        const auto& g = config.groups[gi];
        oss << "    {\n";
        oss << "      \"id\": " << g.id << ",\n";
        oss << "      \"name\": " << EscapeJson(g.name) << ",\n";
        oss << "      \"items\": [\n";
        for (size_t ii = 0; ii < g.items.size(); ++ii) {
            const auto& it = g.items[ii];
            oss << "        {\n";
            oss << "          \"id\": " << it.id << ",\n";
            oss << "          \"name\": " << EscapeJson(it.name) << ",\n";
            oss << "          \"rawPath\": " << EscapeJson(it.rawPath) << ",\n";
            oss << "          \"targetPath\": " << EscapeJson(it.targetPath) << ",\n";
            oss << "          \"arguments\": " << EscapeJson(it.arguments) << ",\n";
            oss << "          \"workingDir\": " << EscapeJson(it.workingDir) << ",\n";
            oss << "          \"note\": " << EscapeJson(it.note) << ",\n";
            oss << "          \"hotkeyMods\": " << it.hotkey.modifiers << ",\n";
            oss << "          \"hotkeyVk\": " << it.hotkey.vk << ",\n";
            oss << "          \"runAsAdmin\": " << (it.runAsAdmin ? "true" : "false") << ",\n";
            oss << "          \"launchCount\": " << it.launchCount << "\n";
            oss << "        }" << (ii + 1 < g.items.size() ? "," : "") << "\n";
        }
        oss << "      ]\n";
        oss << "    }" << (gi + 1 < config.groups.size() ? "," : "") << "\n";
    }
    oss << "  ]\n";
    oss << "}\n";

    std::string data = oss.str();
    std::wstring tmpPath = filePath + L".tmp";

    HANDLE hFile = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    DWORD written = 0;
    BOOL ok = WriteFile(hFile, data.data(), static_cast<DWORD>(data.size()), &written, nullptr);
    if (ok && written == data.size()) {
        ok = FlushFileBuffers(hFile); // 强制刷入物理磁盘并校验落盘成功
    }
    CloseHandle(hFile);

    if (!ok || written != data.size()) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }

    if (keepBackup && ShellHelper::PathExists(filePath)) {
        CopyFileW(filePath.c_str(), (filePath + L".bak").c_str(), FALSE);
    }

    return MoveFileExW(tmpPath.c_str(), filePath.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == TRUE;
}

bool ConfigStore::Save(const AppConfig& config) {
    return SaveToFileAtomic(GetConfigPath(), config, true);
}

} // namespace sonic
