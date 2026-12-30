# YG启动器 插件架构与开发编写规范（PLUGIN_SPEC）

> 适用范围：原生 C++ 热加载插件（`.dll`）、Python 脚本插件（`.py` / `.pyw`）、独立可执行插件（`.exe`）  
> 目标场景：剪贴板历史、Everything 级极速文件搜索、AI / MCP（Model Context Protocol）工具桥接、快捷效率小工具

---

## 1. 插件形态与选型规范

宿主在 `<程序目录>/plugins/` 目录及用户导入列表中支持三类插件，开发前应按场景选择最合适的形态：

| 形态 | 适用场景 | 典型案例 | 优点 | 约束 |
| :--- | :--- | :--- | :--- | :--- |
| **原生 `.dll` 插件** | 极致性能、常驻系统钩子/监听、低延迟搜索、自绘浮窗 | 剪贴板历史、NTFS/USN 极速文件搜索（类 Everything）、窗口管理 | 进程内零 IPC 延迟、**< 1ms 响应**、支持 **Shadow Copy 热加载** | 必须严格遵守 C ABI 与 `OnUnload` 资源清理铁律 |
| **`.py` / `.pyw` 脚本** | 快速开发、调用 AI SDK / MCP Client / HTTP API、文本处理 | AI 对话助手、MCP 工具调度器、翻译/OCR 脚本 | 生态丰富、无需编译、故障隔离（崩溃不影响主程序） | 依赖本地 Python 环境；适合异步执行 |
| **`.exe` 独立插件** | 重型独立工具、Rust/Go/C# 编写的服务、独立守护进程 | 本地 MCP Server、独立 Everything 索引引擎、截图工具 | 语言无关、内存完全隔离、无 DLL 卸载风险 | 通过命令行参数或 stdio JSON-RPC 与宿主交互 |

---

## 2. 原生 DLL 插件 C ABI 规范（`include/LauncherPluginAPI.h`）

### 2.1 二进制兼容性原则（硬性规定）
1. **纯 C ABI 边界**：所有导出函数必须使用 `extern "C"` 和 `WINAPI` (`__stdcall`) 调用约定。
2. **禁止跨模块传递 C++ STL 对象**：严禁在宿主与 DLL 接口中传递 `std::string`、`std::wstring`、`std::vector`、`std::function` 或由一方 `new` 另一方 `delete` 的指针（不同 MSVC/CRT 版本会导致堆损坏崩溃）。统一使用 `const wchar_t*`、固定 POD 结构体、调用方提供的缓冲区或回调函数。
3. **版本与结构体扩展**：通过 `apiVersion`（当前 v1，未来扩展至 v2）及结构体大小 `structSize` 向前兼容，新增可选回调指针允许插件填 `nullptr`。

### 2.2 核心导出入口
每个原生 DLL 插件只需导出一个符号：
```cpp
extern "C" __declspec(dllexport) const SonicPluginAPI* WINAPI SonicPlugin_GetAPI();
```

### 2.3 生命周期与交互回调（v1 基础 + v2 扩展蓝图）

#### A. 基础能力（当前 v1 已落地）
- `OnLoad(const SonicHostAPI* host)`：插件初始化入口。**要求耗时 `< 15 ms`**；若需加载大索引（如 Everything 磁盘扫描）或建立网络连接（如 MCP 握手），**必须放到后台线程异步执行，严禁阻塞 `OnLoad` 与主 UI 线程**。
- `OnUnload()`：热重载或卸载前必调。必须同步完成所有清理工作后才返回。
- `OnClick(HWND hostHwnd, RECT anchorRect)`：用户点击底部插件栏按钮时触发（`anchorRect` 为按钮屏幕坐标）。
- `OnToggle(HWND hostHwnd)`：用户按下宿主为该插件绑定的全局快捷键时触发。

#### B. 宿主提供给插件的标准服务（`SonicHostAPI`）
- `GetDataDir(buf, chars)`：获取统一数据目录，插件私有数据统一存放在 `<data>/plugins/<plugin_id>/` 下，禁止污染主程序目录。
- `SetPopupActive(BOOL)`：通知宿主插件浮窗状态，防止主程序贴边误收起。
- `RequestPluginBarRefresh()`：通知宿主刷新插件栏状态（如角标计数、在线状态）。
- `GetAppearance(BOOL* outIsDark, uint8_t* outAlpha)`：**已落地（必接）**。获取主程序当前浅色/深色主题（`outIsDark`）与透明度（`outAlpha`，范围 `102..255`）。当用户在设置中心实时切换主题或拖动透明度时，宿主会通过管道向所有运行中的插件广播 `SONIC_PLUGIN_MSG_APPEARANCE_CHANGED`（`WM_APP + 250`，`wParam = isDark`，`lParam = alpha`）。

#### B.1 插件适配全局主题与透明度编写规范（硬性要求）
所有带界面的原生 DLL 插件必须严格遵守以下 4 条，确保与主程序视觉浑然一体：
1. **建窗前拉取初始外观**：调用 `g_host.GetAppearance(&isDark, &alpha)` 初始化色板与透明度。
2. **开启分层透明度**：创建顶层窗口时添加 `WS_EX_LAYERED` 扩展样式，并调用 `SetLayeredWindowAttributes(hwnd, 0, alpha, LWA_ALPHA)`。
3. **响应实时外观变更消息**：在窗口过程处理 `SONIC_PLUGIN_MSG_APPEARANCE_CHANGED`，立即更新 `g_isDark` / `g_alpha`、刷新 `SetLayeredWindowAttributes`、重建子控件画刷并触发重绘。
4. **深色模式子控件配色**：凡内嵌 Win32 `EDIT` / `LISTBOX` / `STATIC` 控件，必须处理 `WM_CTLCOLOREDIT` / `WM_CTLCOLORSTATIC` 返回深色背景画刷与浅色文字，严禁在深色模式下出现刺眼白底输入框。
   ```cpp
   // 推荐深色/浅色基准色板（与主程序 Theme.h 对齐）
   // 深色：背景 #1E2025 / 标题栏 #252830 / 边框 #3A3F4B / 主文 #F3F4F6 / 次文 #9CA3AF / 强调 #60A5FA / 输入框 #272B34
   // 浅色：背景 #FFFFFF / 标题栏 #F7F8FA / 边框 #E5E7EB / 主文 #111827 / 次文 #64748B / 强调 #2563EB / 输入框 #FFFFFF
   case SONIC_PLUGIN_MSG_APPEARANCE_CHANGED:
       g_isDark = (wParam != 0);
       g_alpha = static_cast<uint8_t>(lParam);
       SetLayeredWindowAttributes(hwnd, 0, g_alpha, LWA_ALPHA);
       InvalidateRect(hwnd, nullptr, TRUE);
       return 0;
   ```
- *(v2 规划)* `PostToMainThread(void (WINAPI* fn)(void*), void* userData)`：供后台线程（搜索结果、AI 流式回复）安全切回 UI 线程刷新界面。
- *(v2 规划)* `AtomicWriteFile(const wchar_t* path, const void* data, uint32_t bytes)`：复用宿主原子写盘能力（`.tmp` + `FlushFileBuffers` + `MoveFileExW`），防止插件配置截断。

#### C. 搜索提供者能力（v2 规划：面向 Everything 文件搜索 / AI 问答）
未来支持插件向主搜索框注册为 **Search Provider**：
- **触发方式**：
  - 前缀触发（如输入 `f 关键字` 触发文件搜索，`ai 提问` 触发 AI/MCP 助手）；
  - 或全局融合搜索（在无前缀时异步补充结果）。
- **接口约定**：
  ```cpp
  // 结果条目（纯 C POD，由插件在回调栈上构造，宿主立即拷贝）
  typedef struct SonicSearchResult {
      const wchar_t* resultId;    // 插件内部唯一结果 ID
      const wchar_t* title;       // 主标题（如文件名 / AI 回答摘要）
      const wchar_t* subtitle;    // 副标题（如完整路径 / MCP 工具来源）
      const wchar_t* iconPath;    // 可选：图标提取路径（如文件路径）
      int32_t score;              // 相关性评分（用于宿主融合排序）
  } SonicSearchResult;

  typedef void (WINAPI* SonicSearchResultCallback)(const SonicSearchResult* item, void* hostCtx);

  // 插件可选实现的搜索回调（在工作线程调用，支持取消令牌 cancelFlag）
  // void (WINAPI* OnSearch)(const wchar_t* query, uint32_t maxResults,
  //                         volatile LONG* cancelFlag,
  //                         SonicSearchResultCallback cb, void* hostCtx);
  // void (WINAPI* OnExecuteResult)(const wchar_t* resultId, BOOL isAltAction);
  ```
- **Everything 类搜索插件编写要点**：
  1. 索引构建放到后台低优先级线程（`THREAD_PRIORITY_BELOW_NORMAL`），使用 NTFS USN Journal 或增量目录缓存，支持将索引快照原子持久化到 `<data>/plugins/file_search/index.dat`；
  2. 搜索过程响应 `cancelFlag`：用户继续打字时立即中止上一次查询，确保每次按键检索 `< 5 ms`；
  3. 仅返回前 `maxResults`（默认 20~50 条）结果，绝不一次性把百万条结果抛给 UI。

#### D. AI / MCP（Model Context Protocol）插件接入规范
针对对接大模型与本地/远程 MCP Server 的插件，推荐以下分层架构：
1. **宿主侧（轻薄 UI / 调度）**：
   - 使用 `.dll` 或主程序内置命令面板展示流式输出、工具调用确认卡片（涉及高风险工具调用如删除文件、执行命令前必须二次确认）。
2. **协议与传输层（隔离网络与依赖）**：
   - **方式一（推荐，零依赖隔离）**：通过 `.exe` 或 `.py` 作为 MCP Client 桥接进程，宿主与桥接进程采用 **标准输入输出（stdio）行分隔 JSON-RPC 2.0** 通信（完全对齐 MCP 官方 stdio 传输规范），避免把 OpenSSL / libcurl / Python 运行时塞进主启动器进程，保证主程序永远 `< 10 MB` 内存！
   - **方式二（纯原生 `.dll`）**：使用 Windows 原生 `WinHTTP` 异步接口发起 HTTPS / SSE 流式请求，零第三方网络库依赖，并在 `OnUnload` 中关闭所有 `HINTERNET` 句柄。
3. **安全与隐私红线**：
   - API Key、Token **严禁明文硬编码在代码或普通日志中**，建议使用 Windows DPAPI（`CryptProtectData`）加密后存入插件私有配置。

---

## 3. 脚本与可执行插件元数据规范（`.py` / `.exe`）

### 3.1 Python 插件头部元数据约定
在 `.py` / `.pyw` 文件前 15 行内使用注释声明元数据，宿主扫描时自动解析：
```python
# @name: AI 快捷助手
# @desc: 调用本地 MCP 工具与大模型问答
# @prefix: ai
# @version: 1.0.0
```
- **运行方式**：`.pyw` 默认由 `pythonw.exe` 无黑框异步运行，`.py` 默认 `CREATE_NO_WINDOW` 静默运行（如需终端交互可另行启动控制台）。
- **工作目录**：宿主自动将工作目录设为脚本所在目录，并通过环境变量传递上下文：
  - `YG_DATA_DIR`：启动器数据目录路径
  - `YG_PLUGIN_DIR`：插件目录路径

### 3.2 EXE 插件规范
- 直接放入 `plugins/` 目录或通过设置页「导入插件」加入；
- 自动提取 `.exe` 高清图标展示在底部插件横条；
- 启动时与主程序启动项一致，使用 `ShellExecuteExW` 并将工作目录设为 `.exe` 所在目录；
- 支持在设置页「插件」分区为其绑定全局快捷键。

---

## 4. 插件故障与资源隔离架构（防崩溃、防内存泄漏、防异常牵连主程序）

主程序的核心底线是：**任何插件发生崩溃、死锁、句柄泄漏或内存泄漏，绝不能拖垮主程序或导致主程序内存膨胀。** 为此采用 **双层隔离体系**：

### 4.1 操作系统级进程隔离（默认推荐：Out-of-Process 沙箱宿主）
- **独立宿主子进程 (`SonicPluginHost.exe`)**：
  - 主程序不直接将不可信或重型 `.dll`（如 Everything 索引引擎、AI / MCP 客户端、第三方插件）加载进主进程地址空间，而是拉起轻量级代理进程 `SonicPluginHost.exe --plugin "<shadow_dll>" --pipe "<pipe_name>"`。
  - 主程序与 `SonicPluginHost.exe` 之间通过 **命名管道（Named Pipe）** 传递轻量命令（`OnClick`、`OnToggle`、`OnSearch`、`OnThemeChanged`、`OnUnload`），所有 `.py` / `.exe` 插件同样天然运行在独立子进程中。
- **Windows Job Object 硬约束（防内存泄漏与孤儿进程）**：
  - 主程序为每个插件子进程绑定独立 `Job Object`：
    - `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`：主程序退出或被强杀时，OS 内核自动回收全部插件子进程，绝不留孤儿进程；
    - `JOB_OBJECT_LIMIT_PROCESS_MEMORY`：设置单插件物理/提交内存硬上限（默认如 `256 MB`，搜索类插件可按需放宽），一旦插件内存泄漏触顶，自动触发隔离回收而非拖死整机；
    - **卸载即 100% 彻底回收**：卸载或热重载插件时，通知子进程优雅退出（超时 `1500 ms` 后强制 `TerminateProcess`），操作系统瞬间 100% 回收该插件泄露的所有堆内存、GDI/USER 句柄与野线程。
- **崩溃监控与熔断机制（Circuit Breaker）**：
  - 主程序异步监听子进程句柄；若插件意外崩溃退出，主程序不受任何影响，记录错误码并可在底部插件栏显示异常状态点；
  - **熔断保护**：若同一插件在 60 秒内连续崩溃达到 **3 次**，自动熔断暂停加载并在设置页提示“插件异常已自动隔离”，防止无限重启风暴。

### 4.2 进程内 DLL 异常护盾（针对受信任超轻量内置 DLL）
- 对于明确声明为进程内极速模式（如极简内置 DLL）的调用边界，宿主对每一次跨模块调用（`SonicPlugin_GetAPI`、`OnLoad`、`OnClick`、`OnToggle`、`OnUnload`）强制包裹 **Win32 SEH (`__try / __except`)** 保护壳（独立 C 包装函数避免与 C++ 对象析构冲突）：
  - 捕获 `ACCESS_VIOLATION`、除零、非法指令等结构化异常；
  - 捕获 C++ `catch (...)` 未处理异常；
  - 触发异常时立即标记该插件为 **Faulted（已隔离）** 并停止后续调用，保护主程序消息循环继续稳定运行。

---

## 5. DLL 热加载（Shadow Copy）编写铁律

主程序通过 **Shadow Copy（将 `plugins/Foo.dll` 复制到 `plugins/.runtime/Foo_<tick>.dll` 再 `LoadLibraryW`）** 实现原文件无锁热重载。为保证热重载 100% 稳定不崩溃，所有 DLL 插件必须遵守以下 **6 条铁律**：

1. **线程必须完全退出**：`OnUnload()` 返回前，插件创建的所有后台线程必须收到退出信号并完成 `join()` / `WaitForSingleObject`，严禁留存“野线程”在 `FreeLibrary` 后继续执行已卸载代码段。
2. **窗口与窗口类必须注销**：`OnUnload()` 中必须先 `DestroyWindow` 所有插件窗口，再调用 `UnregisterClassW` 注销注册的窗口类，否则重载新版 DLL 时 `RegisterClassExW` 会因类名冲突失败或回调到旧地址崩溃。
3. **系统钩子与监听必须摘除**：`RemoveClipboardFormatListener`、`UnhookWindowsHookEx`、Timer、`ReadDirectoryChangesW` 句柄必须在 `OnUnload()` 中成对释放。
4. **COM / D2D 资源必须在卸载前释放**：所有 `ComPtr<ID2D1*>` / `ComPtr<IWIC*>` 全局对象必须在 `OnUnload()` 中显式 `.Reset()`，不要依赖 DLL 卸载阶段的静态析构（`DllMain` 持有 Loader Lock，极易死锁）。
5. **状态原子持久化**：热重载会重置内存变量，重要状态（如剪贴板历史、搜索缓存、MCP 会话）应在变更时以原子写盘方式保存在 `<data>/plugins/<id>/` 下，`OnLoad()` 时无缝恢复。
6. **低占用自觉**：插件弹窗隐藏后，主动释放图片缩略图、D2D RenderTarget 等大块显存/内存对象，做到“不用时接近 0 占用”。

---

## 6. 插件快捷键托管规范

- 插件自身**不要直接调用 `RegisterHotKey` 抢占全局热键**（避免多插件冲突及热重载残留）。
- 统一由主程序在「设置 → 插件」页面为每个插件（包括 `.dll` / `.py` / `.exe`）提供独立的快捷键录制框：
  - 主程序统一分配热键 ID 并调用 `RegisterHotKey`；
  - 触发时：对 DLL 插件调用 `OnToggle(mainHwnd)`（若未实现则回退 `OnClick`）；对 `.py` / `.exe` 插件直接执行；
  - 卸载插件时主程序自动反注册对应快捷键。

---

## 7. 最小 DLL 插件模板（C++17）

```cpp
#include "LauncherPluginAPI.h"

namespace {
SonicHostAPI g_host = {};

BOOL WINAPI MyOnLoad(const SonicHostAPI* host) {
    if (!host || host->apiVersion != SONIC_PLUGIN_API_VERSION) return FALSE;
    g_host = *host;
    return TRUE;
}

void WINAPI MyOnUnload() {
    // 清理线程、窗口、监听、ComPtr 资源
}

void WINAPI MyOnClick(HWND hostHwnd, RECT anchorRect) {
    MessageBoxW(hostHwnd, L"Hello from Hot-Reloadable Plugin!", L"示例插件", MB_OK);
}

const SonicPluginAPI g_api = {
    SONIC_PLUGIN_API_VERSION,
    L"my_sample_plugin",
    L"示例插件",
    L"这是一个支持热加载的最小 DLL 插件",
    L"1.0.0",
    &MyOnLoad,
    &MyOnUnload,
    &MyOnClick,
    nullptr
};
} // namespace

extern "C" __declspec(dllexport) const SonicPluginAPI* WINAPI SonicPlugin_GetAPI() {
    return &g_api;
}
```
