# 音速启动器（SonicLauncher）技术与开发规范文档

> 版本：v1.0.0  
> 技术栈：C++17 · Win32 API · Direct2D 1.1 · DirectWrite · WIC · CMake (MSVC v141+)  
> 设计目标：**极致启动速度、超低内存占用、现代极简全自绘界面、支持热加载插件生态**

---

## 1. 核心设计目标与性能指标

| 指标项 | 目标值 | 实现手段 |
| :--- | :--- | :--- |
| **冷启动到首帧渲染** | `< 50 ms` | 纯原生 Win32 + D2D，零框架初始化开销；仅懒加载当前可见分组的图标 |
| **前台运行内存占用** | `< 15 MB` | 紧凑 `struct`/`std::vector` 内存模型，图标按需解码与 LRU 缓存 |
| **后台托盘驻留内存** | `< 6 MB` | 窗口隐藏后延迟释放非必要缓存并执行工作集裁剪 (`EmptyWorkingSet`) |
| **主程序体积** | `< 1 MB` | 零第三方重型库（无 Qt/Electron/CEF），仅链接系统原生 DLL |
| **高 DPI 适配** | 100%~300% 锐利 | `PerMonitorV2` 感知 + 完整响应 `WM_DPICHANGED` + 矢量图标/文字渲染 |
| **托盘稳定性** | Explorer 重启永不丢失 | 监听 `RegisterWindowMessageW(L"TaskbarCreated")` 自动重建托盘 |

---

## 2. 界面与交互规范（对齐参考图）

### 2.1 整体视觉风格
- **无边框自绘窗口**：采用 Win32 `WS_POPUP | WS_THICKFRAME` + DWM 阴影（`DwmExtendFrameIntoClientArea`）+ Windows 11 原生圆角（`DWMWA_WINDOW_CORNER_PREFERENCE = DWMWCP_ROUND`）。
- **配色体系（极简浅色风）**：
  - 标题栏 & 底部插件栏底色：`#F7F7F7`
  - 主体图标区背景：`#FFFFFF`
  - 分割线：`#EAEAEA`
  - 主文字：`#1F1F1F`；次要文字：`#787878`；主题强调色：`#2B6CB0`（悬停底色 `#F0F4F8`）
  - 字体：优先 `Microsoft YaHei UI`，按 DPI 动态缩放，DirectWrite ClearType 抗锯齿渲染。

### 2.2 区域布局结构
1. **顶部标题栏（高度 40 DIP）**：
   - 左侧：自绘矢量 Logo + 软件名称（默认「音速启动器」）+ 圆角版本胶囊（`v1.0.0`）。
   - 右侧：3 个极简矢量图标按钮：
     - **搜索（放大镜）**：点击展开/收起内联搜索框，支持按名称、路径实时过滤（`Esc` 关闭搜索）。
   - **实时设置中心（点击标题栏 `☰` 或托盘右键「设置」）**：
     - **单页可滚动全自绘窗口**，顶部固定 `基础 | 界面 | 操作 | 插件 | 配置` 5 个锚点导航，点击平滑定位到对应分区；**所有修改实时生效，无需“保存”按钮**，后台自动防抖 + 原子写盘。
     - **基础**：呼出快捷键（默认 `Alt+Space`，可自定义录制）、软件自启动、置顶启动器（默认开启）、全屏模式保持隐藏（默认开启，检测到游戏/视频全屏自动隐藏）、程序自动收缩（默认开启）、吸附边界（默认开启）。
     - **界面**：自定义标题（默认 `YG启动器`）、界面透明度调节（40%~100%）、界面风格（浅色 / 深色 / 跟随系统）、分组栏位置（上方 / 左侧）、界面恢复（一键恢复默认大小与居中位置）、项目图标大小（小 / 标准 / 大 / 超大）、项目间距（滑块拖动调节）、展示方式（平铺 / 列表）、皮肤背景（支持 `.jpg/.png/.bmp`，可调模糊度与透明度）、项目排序（项目拖动排序[默认] / 项目名称排序 / 启动次数排序）。
     - **操作**：双击运行项目（默认关闭，默认单击打开）、运行项目后隐藏（默认开启）、鼠标悬停切换分组（默认关闭）。
     - **插件**：导入插件（`.dll/.py/.exe`）、已安装插件列表、为每个插件绑定独立全局快捷键（主程序统一托管防冲突）、DLL 热重载与安全卸载。
     - **配置**：导出配置（`config.json`）、导入配置（校验合法性并立即热生效）。
   - **托盘右键菜单**：极简设计，仅保留 **「设置」** 与 **「退出」** 两项。
     - **关闭（×）**：隐藏窗口至系统托盘（不退出进程）。
   - 交互：标题栏空白处拖拽移动窗口；窗口边缘 6 DIP 区域支持八向缩放。

2. **分组栏（支持上方 / 左侧动态切换）**：
   - **上方模式**：位于标题栏下方（高度 36 DIP），水平排列分组标签；当前选中项深色加粗 + 底部 2 DIP 强调色指示条；未选中项浅灰。
   - **左侧模式**：位于主内容区左侧（宽度 104 DIP），右侧 1 DIP 竖向分割线；竖排分组标签，当前选中项深色加粗 + 左侧 3 DIP 强调色指示条。
   - 分组管理：支持右键分组标签进行「新建分组」「重命名」「删除分组」（至少保留 1 个默认分组）。

3. **主体图标网格区**：
   - 响应式网格：根据可用宽度与单元格尺寸（默认 88 × 88 DIP，图标 44 × 44 DIP）自动计算列数并均匀居中排布。
   - 文本显示：图标下方单行居中，超长自动尾部省略号（`DWRITE_TRIMMING_GRANULARITY_CHARACTER`），悬停显示完整名称与目标路径 Tooltip。
   - 自绘极简细滚动条：位于最右侧（宽 6 DIP），支持滚轮平滑滚动与鼠标拖拽。
   - 拖拽添加：支持从桌面/资源管理器直接拖入任意 `.exe`、`.lnk`、文件夹或文档到当前分组。
   - 右键菜单：
     - 项上右键：运行、以管理员身份运行、打开文件所在位置、重命名、编辑属性、移动到其他分组、重新定位目标（失效项高亮）、删除。
     - 空白处右键：添加程序、新建分组、切换分组位置（上方/左侧）。

4. **底部插件横条（高度 40 DIP）**：
   - 位于窗口最底部，顶部分割线 `#EAEAEA`，底色 `#F7F7F7`。
   - 横向展示所有已加载插件的紧凑按钮（图标 + 名称，支持悬停高亮与运行状态点）。
   - 右侧提供「重载插件」与「打开插件目录」快捷图标按钮。
   - 支持直接将 `.dll`、`.py`、`.exe` 文件拖放到插件横条中自动安装/注册。
   - 右键单个插件：执行/打开、热重载（DLL 专属）、卸载/启用、打开所在位置、从插件栏移除。

---

## 3. 程序启动机制规范（100% 复刻资源管理器双击）

许多启动器会出现“直接双击能开，但在启动器里打不开/闪退/找不到配置”的问题，核心原因通常是：**未正确设置工作目录（Working Directory）**、**强行拆解 `.lnk` 丢失参数或 Shell 元数据**、或 **未走 Shell 默认动词执行**。

### 3.1 启动规则
1. **单击 / 双击可配置（默认单击）**：
   - `launchMode = SingleClick`（默认）：左键单击图标立即启动。
   - `launchMode = DoubleClick`：左键单击仅选中，左键双击启动。
2. **与资源管理器双击等价的执行策略**：
   - **优先保留原始路径**：拖入 `.lnk` 快捷方式时，同时保存 `rawPath`（原 `.lnk` 路径，如果用户没删）和解析出的 `targetPath`、`arguments`、`workingDir`。
   - **工作目录修正**：
     - 若显式配置了 `workingDir` 且目录存在，使用该目录；
     - 否则自动取 `targetPath` 所在父目录作为 `lpDirectory`，**绝不沿用启动器自身的工作目录**。
   - **标准调用方式**：
     - 使用 `ShellExecuteExW`，关键字段配置：
       - `fMask = SEE_MASK_FLAG_NO_UI | SEE_MASK_UNICODE | SEE_MASK_ASYNCOK`
       - `lpVerb = nullptr`（普通启动，使用系统注册的默认双击动词；管理员启动时设为 `L"runas"`）
       - `lpFile = effectivePath`（若 `.lnk` 仍存在且无自定义覆盖，优先执行 `.lnk` 或按解析后的目标+参数执行）
       - `lpParameters = arguments`
       - `lpDirectory = resolvedWorkingDir`
       - `nShow = SW_SHOWNORMAL`
   - **文件夹与非可执行文档**：同样由 `ShellExecuteExW` 交由 Windows Shell 默认关联程序打开，完全等同于在资源管理器双击。
   - **失败反馈**：若 `ShellExecuteExW` 返回失败，检测文件是否存在；若不存在则自动将该项标记为失效状态并弹窗提示用户可重新定位。

---

## 4. 图标持久化与失效项处理规范

### 4.1 图标保存位置与格式
- **缓存目录**：`<程序目录>/data/icons/`
- **文件命名**：`<item_id>.png`（每个启动项拥有唯一 64 位 ID / UUID，例如 `item_1001.png`）。
- **提取策略**：
  1. 添加项目时，通过 `SHGetFileInfoW(SHGFI_SYSICONINDEX)` + `SHGetImageList(SHIL_EXTRALARGE)`（优先 48×48，高清屏可尝试 `SHIL_JUMBO` 256×256 后高质量缩放到 64×64）提取带完整 Alpha 通道的高清图标。
  2. 通过 **WIC (`IWICImagingFactory`)** 将 `HICON` 直接编码为无损 PNG 写入 `data/icons/<id>.png`。
  3. 仅在渲染需要时将 PNG 懒加载解码为 `ID2D1Bitmap` 驻留内存，避免启动时全量 I/O。
- **删除项目时**：同步清理对应的 `data/icons/<id>.png`，避免残留垃圾文件。

### 4.2 源文件被删除 / 移动后的显示与处理
- **存在性检测**：不阻塞 UI 线程，在切换分组或启动后轻量检查 `GetFileAttributesW(targetPath)`，记录内存态 `bool isMissing`。
- **视觉表现**：
  - **仍保留原图标识别度**：优先从 `data/icons/<id>.png` 读取已缓存的图标，以 **半透明（Opacity = 0.45）+ 灰化处理** 绘制。
  - **失效角标**：在图标右下角自绘一个 **红色圆形感叹号角标（`!`）**，一眼区分失效项。
  - **缓存也丢失时**：绘制内置矢量“断链/未知文件”占位图标。
- **交互兜底**：
  - 悬停提示：`[目标已失效] <原路径>`。
  - 点击失效项时：弹出提示询问「重新定位目标路径」或「删除此项」。
  - 右键提供「重新定位目标」功能，重新选择文件后自动更新路径并刷新图标缓存。

---

## 5. 数据存储选型与性能/低占用策略

### 5.1 为什么主配置采用“手写极简 JSON + 原子写入”而非重型数据库？
对于本地启动器，常规数据规模为 **2~20 个分组、20~500 个启动项**，配置文件体积通常仅 **10 KB ~ 80 KB**：

| 方案 | 500 项读取耗时 | 额外二进制体积 | 内存开销 | 人类可读/易备份 | 结论 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **手写极简 JSON** (`data/config.json`) | `< 0.5 ms` | `~15 KB` | 极低（解析完即释放） | 极佳（纯文本可编辑） | **主配置首选** |
| 自定义二进制 (`store.bin`) | `< 0.05 ms` | `~10 KB` | 极低 | 不可读，版本迁移麻烦 | 仅用于高频追加日志 |
| SQLite WAL | `~1-3 ms` | `+800 KB` | `+1.5~3 MB` | 需专用工具 | 略重，非必需 |

**最终存储架构**：
1. **主配置 `data/config.json`（防截断原子写盘 + 备份回退）**：
   - 运行时全内存原生结构体（`std::vector<Group>`），查询与渲染为 **O(1)/O(N) 连续内存访问**，无任何 JSON DOM 常驻内存。
   - **防抖合并写盘**：设置界面滑块拖动（透明度、间距、模糊度）采用 **250ms 防抖** 合并落盘，避免高频 I/O。
   - **严格原子写盘（防断电/强杀截断）**：
     1. 完整序列化并写入临时文件 `data/config.json.tmp`；
     2. 校验写入字节数 == 缓冲区总长度后，调用 `FlushFileBuffers(hFile)` 强制刷入物理磁盘并关闭句柄；
     3. 若原 `data/config.json` 存在且非空，先将其复制/备份为 `data/config.json.bak`；
     4. 调用 `MoveFileExW(tmp, config, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)` 原子替换。
   - **异常自愈读取**：启动加载 `data/config.json` 时若发生解析失败或 0 字节截断，自动回退加载 `data/config.json.bak`，确保用户配置永不丢失。
2. **剪贴板历史数据 `data/clipboard_history.dat`（插件独立管理）**：
   - 由 `ClipboardHistory.dll` 独立读写，采用轻量二进制格式持久化最近 100 条历史，与主程序完全解耦，零影响主程序冷启动速度。

### 5.2 超低内存占用策略
- **按需图标加载**：只解码当前显示分组的图标 PNG；切换分组时按需加载。
- **隐藏窗口瘦身**：当主窗口最小化/隐藏到托盘超过 15 秒，自动调用 `SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1)` 释放物理工作集，后台驻留内存可稳定压至 **3~6 MB**。
- **按需重绘（On-Demand Paint）**：无动画时零帧率、0% CPU 占用；仅在鼠标交互、滚动、DPI 变化或数据变更时触发 `InvalidateRect`。

---

## 6. 自适应 DPI 与系统托盘自动重建规范

### 6.1 Per-Monitor DPI Aware V2
- **Manifest 声明**：在 `resources/app.manifest` 中声明 `<dpiAwareness>PerMonitorV2</dpiAwareness>`。
- **代码兜底**：`wWinMain` 首行动态获取并调用 `SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)`。
- **坐标体系**：所有布局常量（标题栏 40、分组栏 36/104、插件栏 40、单元格 88）均以 **DIP（逻辑像素）** 定义；Direct2D RenderTarget 通过 `SetDpi(dpi, dpi)` 自动完成缩放，命中测试与 Win32 物理坐标统一通过 `DipToPx / PxToDip` 转换。
- **`WM_DPICHANGED` 处理**：按系统建议的 `RECT*` 调用 `SetWindowPos` 调整窗口物理尺寸，更新当前 `m_dpi`，同步刷新 D2D DPI 与重排布局。

### 6.2 托盘图标与 Explorer 重启自动重建
- 创建主窗口时调用：`m_msgTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");`
- 托盘图标使用 `NOTIFYICONDATAW`（`NIF_MESSAGE | NIF_ICON | NIF_TIP`），主程序隐藏时常驻托盘。
- 在主窗口 `WndProc` 的 `default` 分支拦截：`if (msg == m_msgTaskbarCreated && m_msgTaskbarCreated != 0) { m_tray.Recreate(); }`
- 当任务管理器重启 `explorer.exe` 后，Windows 广播 `TaskbarCreated`，主程序立即自动重新注册托盘图标。

### 6.3 贴边自动隐藏收缩（可配置开关）
- **配置开关**：`autoDockHide`（布尔值，持久化至 `data/config.json`，菜单中可随时开启/关闭）。
- **多显示器边缘吸附检测**：
  - 每次拖拽移动窗口结束（`WM_EXITSIZEMOVE`）时，通过 `MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)` 获取所在显示器的工作区 `rcWork`。
  - 若窗口距离工作区 **上边缘 / 左边缘 / 右边缘** 小于吸附阈值（例如 `12 DIP`），自动进入贴边停靠态（`DockEdge::Top / Left / Right`），并将窗口贴齐边缘。
  - 若将窗口拖离边缘，自动解除停靠态（`DockEdge::None`）。
- **自动收缩与滑出展开**：
  - 开启开关且处于贴边停靠态时，窗口自动置顶（`HWND_TOPMOST`）。
  - **收缩条件**：鼠标离开窗口区域超过 `300 ms`、且当前无弹出菜单/搜索输入/模态弹窗/剪贴板浮窗激活时，窗口平滑收缩至屏幕边缘外，仅保留 `3~4 DIP` 触发边条。
  - **展开条件**：鼠标触碰该触发边条（`WM_MOUSEMOVE` 或轻量轮询定时检测）或按下全局快捷键时，窗口平滑展开至完整尺寸。
  - 关闭开关时，若当前已收缩则立即恢复展开并取消强制置顶。

---

## 7. 底部插件横条与 DLL 热加载规范

### 7.1 支持的插件类型
默认扫描目录：`<程序目录>/plugins/`（同时支持用户拖拽外部 `.dll` / `.py` / `.exe` 注册到配置中）。

| 类型 | 识别方式 | 执行方式 | 热加载支持 |
| :--- | :--- | :--- | :--- |
| **`.dll`** | 导出 `SonicPlugin_GetAPI` | 影子拷贝后 `LoadLibraryW` 进程内运行 | **完整支持热加载 / 卸载 / 重载** |
| **`.py`** | 解析头部 `# @name: 名称` | 异步 `CreateProcessW` 调用 `pythonw.exe` / `python.exe` | 每次运行即最新脚本 |
| **`.exe`** | 提取文件描述与图标 | `ShellExecuteExW` 独立进程启动（正确工作目录） | 独立进程无锁定 |

### 7.2 插件架构、进程隔离与编写规范
完整的插件架构、v1/v2 演进 C ABI 规范（含未来 **Everything 极速文件搜索提供者** 与 **AI / MCP 协议桥接插件** 规范）、**双层故障/内存隔离体系（`SonicPluginHost.exe` 进程外沙箱 + Windows Job Object 内存上限/防孤儿/崩溃熔断 + 进程内 SEH 异常护盾）**、热加载安全铁律及模板代码，详见独立文档：[PLUGIN_SPEC.md](PLUGIN_SPEC.md)。

### 7.3 DLL 热加载机制（Shadow Copy 影子拷贝）
Windows 下直接 `LoadLibraryW("plugins/ClipboardHistory.dll")` 会锁定原文件，导致无法重新编译覆盖。本方案采用标准 **Shadow Copy**：
1. 加载时将 `plugins/Foo.dll` 复制到 `plugins/.runtime/Foo_<tick>.dll`（启动时自动清理残留 `.runtime` 目录）。
2. 对副本调用 `LoadLibraryW`，原 `plugins/Foo.dll` 完全无锁，可随时覆盖替换。
3. 后台轻量线程通过 `ReadDirectoryChangesW` 监听 `plugins/` 目录文件写入完成事件（带 300ms 防抖）：
   - 自动向主线程投递 `WM_APP_PLUGIN_RELOAD` 消息；
   - 主线程按序执行：`oldPlugin->OnUnload()` → `FreeLibrary(oldModule)` → 拷贝新版 DLL → `LoadLibraryW` → `newPlugin->OnLoad()` → 刷新插件栏 UI。
4. 同时支持在插件栏右键手动点击「热重载」或「卸载」。

### 7.4 内置示例插件：`ClipboardHistory.dll`（剪贴板历史，参考 Tools3000）
- **多类型监听与原子持久化**：
  - `OnLoad` 时创建隐藏消息窗口并调用 `AddClipboardFormatListener` 实时捕获：**纯文本 (`CF_UNICODETEXT`)**、**图片 (`CF_DIB`/`CF_BITMAP`，WIC 压缩保存至 `data/clipboard_imgs/<id>.png`)**、**文件列表 (`CF_HDROP`)**，同时记录来源进程名与时间戳。
  - 历史记录通过 `.tmp` 原子写入 `data/clipboard_history.dat`，重启或热重载 DLL 零丢失。
- **分类标签 & 回收站（后悔药）**：
  - 顶部提供紧凑分类标签：**全部 / 文本 / 图片 / 文件 / 置顶 / 回收站**。
  - 删除或清空记录时先移入**回收站**，支持单条恢复或彻底清空回收站（同步清理图片缓存）。
- **高效交互（参考 Tools3000）**：
  - **自动回贴**：唤出前记录原前台窗口，点击条目后自动写回剪贴板（含真实图片 `CF_DIB` 与文件 `CF_HDROP`）、隐藏浮窗并恢复焦点自动发送 `Ctrl+V`。
  - **数字键瞬贴**：前 9 条显示 `1~9` 徽标，支持 `Alt + 1..9` 瞬间粘贴。
  - **多选按序合并粘贴**：支持 `Ctrl` 单点多选 / `Shift` 范围连选多条文本，底部弹出「合并粘贴」操作条，按选中顺序拼接贴出。
  - **低占用与热加载**：浮窗关闭时释放缩略图 D2D 显存；卸载/覆盖新编译 DLL 时自动清理监听与窗口，无缝热重载。

---

## 8. 目录结构与工程规范

```text
音速启动器开发/
├── CMakeLists.txt                       # 顶层构建配置（C++17, Win32/x64, 主程序 + 插件）
├── docs/
│   └── SPEC.md                          # 本文档：技术与开发规范
├── resources/
│   └── app.manifest                     # PerMonitorV2 DPI + CommonControls v6
├── include/
│   └── LauncherPluginAPI.h              # 宿主与 DLL 插件共享 C ABI 头文件
├── src/
│   ├── main.cpp                         # 入口、DPI 初始化、单实例互斥、消息循环
│   ├── core/
│   │   ├── Models.h                     # 分组、启动项、插件项、全局配置数据结构
│   │   ├── ConfigStore.h / .cpp         # 极简手写 JSON 读写 + 原子替换持久化
│   │   ├── IconCache.h / .cpp           # 高清图标提取 + data/icons/<id>.png 持久化 + 按需 D2D 加载
│   │   ├── ShellHelper.h / .cpp         # 等价双击启动、.lnk 解析、工作目录修正、文件存在检测
│   │   └── TrayIcon.h / .cpp            # 托盘图标管理 + TaskbarCreated 自动重建
│   ├── plugin/
│   │   └── PluginManager.h / .cpp       # 插件扫描、DLL 影子拷贝热加载、目录监听、py/exe 运行
│   └── ui/
│       ├── D2DRenderer.h / .cpp         # Direct2D / DirectWrite / WIC 渲染封装
│       ├── MainWindow.h / .cpp          # 主窗体自绘（标题栏、上/左分组、网格、失效角标、底部插件栏、搜索）
│       └── Dialogs.h / .cpp             # 轻量输入/编辑弹窗（分组管理、重命名、属性编辑）
└── plugins/
    └── clipboard_history/
        ├── CMakeLists.txt               # 独立构建 plugins/ClipboardHistory.dll
        └── ClipboardHistoryPlugin.cpp   # 剪贴板监听 + 自绘历史浮窗 + 热加载支持
```

### 编码规范
- 字符集：全项目统一使用 **Unicode (`UNICODE` / `_UNICODE`, `std::wstring`)**，JSON 磁盘存储使用 **UTF-8**，避免中文路径乱码。
- 内存管理：COM 对象统一使用 `Microsoft::WRL::ComPtr` 或轻量 RAII 封装，严禁裸指针泄漏；Win32 句柄（`HANDLE`/`HICON`/`HMODULE`）严格配对释放。
- 注释与命名：中文注释，类名 `PascalCase`，成员变量 `m_camelCase`，函数 `PascalCase`，常量 `kPascalCase`。
