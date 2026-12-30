# YG启动器 多语言插件开发指南 & 易语言模块示例

## 一、各语言支持情况总览

| 开发语言 | 原生热加载 `.dll` | 独立 `.exe` / `.py` 插件 | 说明 |
| :--- | :---: | :---: | :--- |
| **C / C++ (x64)** | ✅ 完美支持 | ✅ | 原生编译 64 位 DLL，导出 `SonicPlugin_GetAPI` |
| **Rust (x64)** | ✅ 完美支持 | ✅ | `crate-type = ["cdylib"]` + `#[no_mangle] pub extern "system"` |
| **C# (.NET 7/8/9 NativeAOT x64)** | ✅ 完美支持 | ✅ | `[UnmanagedCallersOnly(EntryPoint = "SonicPlugin_GetAPI")]` 编译原生 x64 DLL |
| **Python (`.py` / `.pyw`)** | ❌ | ✅ 原生支持 | 文件前 15 行写 `# @name:` / `# @desc:` 直接放入 `plugins/` |
| **64 位易语言超集 (EPL x64) / 火山PC x64** | ✅ 完美支持 | ✅ | 可直接编译 64 位 DLL 对接 C ABI，实现热加载 + 主题同步 |
| **经典 32 位易语言 (5.93 等)** | ❌（位数不兼容） | ✅ 完美支持 | 32 位 DLL 无法被 64 位宿主加载，**请直接编译为 `.exe` 放入 `plugins/`** |

---

## 二、x64 ABI 结构体精确内存布局（与 `include/LauncherPluginAPI.h` 严格对齐）

> ⚠️ 关键注意：YG启动器为 **64 位（x64）程序**，结构体按 **8 字节对齐**，所有字符串均为 **UTF-16LE（Unicode 宽字符，以双 0 字节结尾）**！

### 1. `SonicHostAPI`（宿主传入，共 48 字节）
| 字节偏移 | 字段名 | 类型（x64） | 说明 |
| :--- | :--- | :--- | :--- |
| `+0` | `apiVersion` | 整数型 (4B) + 4B 对齐填充 | 固定为 `1` |
| `+8` | `mainHwnd` | 长整数型 (8B) | 主窗口句柄（仅用于比较，**禁止设为子窗口 Owner**） |
| `+16` | `GetDataDir` | 长整数型 (8B 函数指针) | `uint32_t GetDataDir(wchar_t* buf, uint32_t chars)` |
| `+24` | `SetPopupActive` | 长整数型 (8B 函数指针) | `void SetPopupActive(BOOL active)` |
| `+32` | `RequestPluginBarRefresh` | 长整数型 (8B 函数指针) | `void RequestPluginBarRefresh()` |
| `+40` | `GetAppearance` | 长整数型 (8B 函数指针) | `void GetAppearance(BOOL* outIsDark, uint8_t* outAlpha)` |

### 2. `SonicPluginAPI`（插件返回，共 72 字节）
| 字节偏移 | 字段名 | 类型（x64） | 说明 |
| :--- | :--- | :--- | :--- |
| `+0` | `apiVersion` | 整数型 (4B) + 4B 对齐填充 | 必须填 `1` |
| `+8` | `id` | 长整数型 (8B 宽字符指针) | 唯一 ID（UTF-16LE），如 `"e_demo_plugin"` |
| `+16` | `name` | 长整数型 (8B 宽字符指针) | 底部插件栏显示名（UTF-16LE），如 `"易语言演示"` |
| `+24` | `description` | 长整数型 (8B 宽字符指针) | 悬停说明（UTF-16LE） |
| `+32` | `version` | 长整数型 (8B 宽字符指针) | 版本号（UTF-16LE），如 `"1.0.0"` |
| `+40` | `OnLoad` | 长整数型 (8B 子程序指针) | 加载回调，返回 `1`(真) 表示成功 |
| `+48` | `OnUnload` | 长整数型 (8B 子程序指针) | 卸载/热重载回调，必须销毁窗口与线程 |
| `+56` | `OnClick` | 长整数型 (8B 子程序指针) | 点击插件图标回调 |
| `+64` | `OnToggle` | 长整数型 (8B 子程序指针) | 全局快捷键触发回调（可填 `0` 回退到 `OnClick`） |

---

## 三、示例 1：64 位易语言超集 (EPL x64) 原生 DLL 插件模块代码

> 工程类型：**Windows 动态链接库 (x64)**，编译输出 `.dll` 放到 `YGLauncher\plugins\` 即可自动加载并支持热重载。

```epl
.版本 2

' ==================== 数据类型定义（严格按 x64 8 字节对齐） ====================
.数据类型 SonicHostAPI, 公开
    .成员 apiVersion, 整数型          ' +0  (4B)
    .成员 _pad0, 整数型               ' +4  (4B 对齐填充)
    .成员 mainHwnd, 长整数型          ' +8  (8B)
    .成员 fnGetDataDir, 长整数型      ' +16 (8B)
    .成员 fnSetPopupActive, 长整数型  ' +24 (8B)
    .成员 fnRefreshBar, 长整数型      ' +32 (8B)
    .成员 fnGetAppearance, 长整数型   ' +40 (8B)

.数据类型 SonicPluginAPI, 公开
    .成员 apiVersion, 整数型          ' +0  (4B)
    .成员 _pad0, 整数型               ' +4  (4B 对齐填充)
    .成员 pId, 长整数型               ' +8  (8B UTF-16LE 指针)
    .成员 pName, 长整数型             ' +16 (8B UTF-16LE 指针)
    .成员 pDesc, 长整数型             ' +24 (8B UTF-16LE 指针)
    .成员 pVersion, 长整数型          ' +32 (8B UTF-16LE 指针)
    .成员 fnOnLoad, 长整数型          ' +40 (8B)
    .成员 fnOnUnload, 长整数型        ' +48 (8B)
    .成员 fnOnClick, 长整数型         ' +56 (8B)
    .成员 fnOnToggle, 长整数型        ' +64 (8B)

.数据类型 RECT, 公开
    .成员 left, 整数型
    .成员 top, 整数型
    .成员 right, 整数型
    .成员 bottom, 整数型

' ==================== DLL 命令声明 ====================
.DLL命令 MessageBoxW, 整数型, "user32.dll", "MessageBoxW"
    .参数 hWnd, 长整数型
    .参数 lpText, 字节集
    .参数 lpCaption, 字节集
    .参数 uType, 整数型

.DLL命令 RtlMoveMemory, , "kernel32.dll", "RtlMoveMemory"
    .参数 Destination, 长整数型
    .参数 Source, 长整数型
    .参数 Length, 长整数型

' ==================== 程序集变量（持久保活，防止指针悬空！） ====================
.程序集 插件主模块
.程序集变量 g_api, SonicPluginAPI
.程序集变量 g_host, SonicHostAPI
.程序集变量 g_idW, 字节集
.程序集变量 g_nameW, 字节集
.程序集变量 g_descW, 字节集
.程序集变量 g_verW, 字节集

' 辅助：把易语言文本转为以双 0 结尾的 UTF-16LE 字节集
.子程序 到宽文本, 字节集
.参数 文本, 文本型
    返回 (编码_Ansi到Unicode (文本, 真))  ' 确保末尾带 {0, 0}

' ==================== 生命周期回调 ====================
.子程序 插件_加载, 整数型
.参数 pHostApi, 长整数型
    .如果真 (pHostApi ＝ 0)
        返回 (0)
    .如果真结束
    ' 拷贝宿主 API 结构体到全局
    RtlMoveMemory (取变量地址 (g_host), pHostApi, 48)
    .如果真 (g_host.apiVersion ≠ 1)
        返回 (0)
    .如果真结束
    ' 注意：OnLoad 必须 < 15ms 返回，不要在此做耗时 I/O
    返回 (1)  ' TRUE

.子程序 插件_卸载
    ' 如有自建窗口、定时器或后台线程，必须在此全部销毁并等待退出！

.子程序 插件_点击
.参数 hostHwnd, 长整数型
.参数 anchorLeft, 整数型
.参数 anchorTop, 整数型
.参数 anchorRight, 整数型
.参数 anchorBottom, 整数型
    ' 演示：弹出提示框（正式开发建议自建无 Owner 顶层窗口，并调用 g_host.fnGetAppearance 同步深浅主题与透明度）
    MessageBoxW (0, 到宽文本 ("你好老大！这是 64 位易语言原生热加载插件！"), 到宽文本 ("易语言插件演示"), 64)

.子程序 插件_快捷键切换
.参数 hostHwnd, 长整数型
    插件_点击 (hostHwnd, 0, 0, 0, 0)

' ==================== 唯一必须导出的公开接口 ====================
.子程序 SonicPlugin_GetAPI, 长整数型, 公开
    .如果真 (g_api.apiVersion ＝ 0)
        g_idW ＝ 到宽文本 ("e_demo_plugin")
        g_nameW ＝ 到宽文本 ("易语言演示")
        g_descW ＝ 到宽文本 ("使用 64 位易语言编写的 YG启动器热加载 DLL 插件")
        g_verW ＝ 到宽文本 ("1.0.0")

        g_api.apiVersion ＝ 1
        g_api.pId ＝ 取变量数据地址 (g_idW)
        g_api.pName ＝ 取变量数据地址 (g_nameW)
        g_api.pDesc ＝ 取变量数据地址 (g_descW)
        g_api.pVersion ＝ 取变量数据地址 (g_verW)
        g_api.fnOnLoad ＝ 到长整数 (&插件_加载)
        g_api.fnOnUnload ＝ 到长整数 (&插件_卸载)
        g_api.fnOnClick ＝ 到长整数 (&插件_点击)
        g_api.fnOnToggle ＝ 到长整数 (&插件_快捷键切换)
    .如果真结束
    返回 (取变量地址 (g_api))
```

---

## 四、示例 2：经典 32 位易语言 (5.93) 独立 `.exe` 插件模板（最省心、零崩溃风险）

如果你用的是经典的 **32 位易语言 5.93**，直接新建「Windows 窗口程序」编译成 `.exe`，放到 `plugins/` 目录（或拖进启动器底部插件栏），**支持全局热键、自带图标、天然进程隔离**：

```epl
.版本 2
.支持库 eAPI

.程序集 窗口程序集_启动窗口

.子程序 __启动窗口_创建完毕
    .局部变量 数据目录, 文本型
    ' 1. 可读取启动器数据目录或命令行参数
    数据目录 ＝ 读环境变量 ("YG_DATA_DIR")
    ' 2. 防止多开：如已运行则直接激活旧窗口并退出
    ' 3. 置顶 + 隐藏任务栏（类似启动器浮窗风格），Esc 关闭退出即可释放全部内存！

.子程序 _启动窗口_按下某键, 逻辑型
.参数 键代码, 整数型
.参数 功能键状态, 整数型
    .如果真 (键代码 ＝ #Esc键)
        销毁 ()
    .如果真结束
```

---

## 五、Rust 原生 DLL 插件极简入口参考（`Cargo.toml`: `crate-type = ["cdylib"]`）

```rust
#[repr(C)]
pub struct SonicPluginAPI {
    pub api_version: u32,
    pub id: *const u16,
    pub name: *const u16,
    pub description: *const u16,
    pub version: *const u16,
    pub on_load: Option<unsafe extern "system" fn(*const core::ffi::c_void) -> i32>,
    pub on_unload: Option<unsafe extern "system" fn()>,
    pub on_click: Option<unsafe extern "system" fn(isize, [i32; 4])>,
    pub on_toggle: Option<unsafe extern "system" fn(isize)>,
}

#[no_mangle]
pub extern "system" fn SonicPlugin_GetAPI() -> *const SonicPluginAPI {
    // 返回静态 'static SonicPluginAPI 结构体指针即可
    &API_INSTANCE
}
```
