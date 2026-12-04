# Underway Files 视觉与交互宪法（M0–M6 共享设计基准）

> **用途**：本文件是 `UnderwayFiles.exe` 整个系列（M0–M6）的**最高设计约束**。每一期 Milestone 施工与 `--selftest` 像素验收都必须严格对照本文件，防止上下文拉长后出现视觉漂移或「AI 味」冗余堆砌。

---

## 1. 产品定位

- **独立原生 EXE（`UnderwayFiles.exe`）**：零 Electron、零 WebView2、纯 C++23 Modules + Direct2D/DirectWrite/WIC，复用 `UnderwayShell` 抽离出的无状态 UI 基座。
- **核心特质**：崩溃与 `UnderwayShell` 彻底隔离、既在 `IsolatedDesktop` 替代 `explorer.exe` 成为默认文件夹打开器，也能在普通 Windows 桌面直接作为极速轻量文件管理器独立运行。
- **设计哲学**：**纯正 GNOME 48 / Libadwaita Dark 克制美学 + 集各家之长的高效交互**（Nautilus 导航与非阻塞进度环 + FastCopy 并发快拷 + Dolphin `F3` 双栏 + Finder 空格 Quick Look + 右键即开终端）。

---

## 2. Explicit Anti-Patterns（反 AI 味禁令清单 — 严格红线）

> [!CAUTION]
> 以下任何一项均视为**验收不通过**，实施各期 Milestone 时严禁自行添加：
> 1. **禁止侧栏全大写分组标题**：绝不在左侧导航栏写 `PLACES`、`BOOKMARKS`、`DRIVES` 等文字标题——仅用图标语义 + `1px` 极淡水平分割线（`#FFFFFF @ 7%`）区分三段。
> 2. **禁止 `Type` 列**：列表视图严格限定为 **3 列（`Name` · `Size` · `Modified`）**，绝不增加冗余的 `Type` 列去把 `.cpp` / 文件夹翻译成 `C++ Source` / `Folder`。
> 3. **禁止在 HeaderBar 放「打开终端」按钮**：`Open in Terminal` 是上下文动作，必须安安静静放在统一左对齐的暗色右键菜单中（并支持 `Ctrl+Shift+T` 快捷键），绝不在顶栏放醒目的 `>_` 按钮抢占导航空间。
> 4. **禁止在界面上贴快捷键小抄**：不在地址栏里贴 `Ctrl+L`、不在列表行里贴 `Space Preview` / `Ctrl+Shift+T`、不在过滤胶囊里贴 `Esc`、不在底部铺一整排快捷键提示栏——符合通用直觉的快捷键直接支持即可，不向用户念经。
> 5. **禁止多余数字与推销文案**：
>    - 侧栏盘符只保留极克制的 `3 DIP` 细容量条，**不写** `72%` / `38%` 百分比文字；
>    - 标签页标题只写末级目录名（如 `src`），**不重复拼接**父路径（除非同名标签消歧）；
>    - 传输队列 Popover 只写真实有用的信息（`Copying 1,248 items` / 目标路径 / 实时速度 `642 MB/s` / 进度条 / 暂停取消），**禁止写** `Fast Copy`、`4 threads`、`Non-blocking` 等推销文案；
>    - 单选一行时不在右下角复读底角计数（仅多选汇总总大小时按需轻现）。
> 6. **禁止右键菜单孤立图标破坏对齐**：右键菜单采用纯正 GNOME 48 统一样式，所有文本项严格左对齐，不给单个菜单项单独硬塞图标导致缩进参差不齐。

---

## 3. GNOME 48 / Libadwaita Dark 视觉 Token 与几何规范

| Token / 区域 | 数值 / 色值 | 说明 |
| --- | --- | --- |
| 主内容区背景 | `#1D1D20` (`Gnome::kViewBg`) | 文件列表 / 网格主画布 |
| 侧边栏背景 | `#252529` | Libadwaita NavigationSplitView sidebar surface |
| 侧栏 HeaderBar | `#28282D` | 顶部 `46 DIP` 左侧区域 |
| 主区 HeaderBar | `#222226` (`Gnome::kOverviewBg`) | 顶部 `46 DIP` 主导航区域 |
| 标签栏背景 | `#1F1F23` | 紧凑 `32 DIP`（单标签时可自动收起，仅 `>1` 标签显现） |
| 控件胶囊底色 | `#303036` / hover `#3A3A3F` | 后退前进组、面包屑栏、视图/双栏按钮 |
| 浮层 / 菜单表面 | `#26262C` + `#FFFFFF @ 12%` 描边 | 传输 Popover、路径补全、右键菜单、Quick Look |
| 强调蓝 | `#3584E4` (`Gnome::kAccent`) | 选中行、聚焦路径框、进度条、容量条 |
| 警示色 | `#E5A50A`（琥珀） / `#F66151`（红） | 磁盘接近满载 / 删除危险项 |
| 细分割线 | `#FFFFFF @ 7%`（1px） | 侧栏分界、HeaderBar 下缘、列头下缘 |
| 侧边栏宽度 | `216 DIP` | 可折叠；折叠后主区延展占满全宽 |
| HeaderBar 高度 | `46 DIP` | CSD 一体化暗色标题栏 |
| CSD 窗控按钮 | 3 枚直径 `22 DIP` 圆形按钮（间距 `8 DIP`） | 最小化 / 最大化(还原) / 关闭 |
| 列表行高 | `38 DIP`，圆角 `10 DIP` | 虚拟滚动，仅绘制视口可见行 |

---

## 4. 按需浮层设计原则（平时隐身，触发才现）

1. **传输进度环 + 队列 Popover**：无传输任务时顶栏完全不显示进度环；有复制/移动任务时亮起迷你进度环，点击才展开队列 Popover。
2. **即打即滤胶囊**：列表获焦直接键入字符时于右下角浮现纯净胶囊（放大镜 + 输入文本 + 清除 `×`），清空或按 `Esc` 立即收回。
3. **Quick Look 预览浮窗**：选中图片/SVG/代码/文本按 `Space` 原地浮出（文件名 + 尺寸/大小 + 外开/关闭圆钮 + 预览内容 + 左右切换箭头），再按 `Space`/`Esc` 关闭。
4. **路径编辑与补全**：点击面包屑空白或按 `Ctrl+L` 原地切换为蓝色聚焦输入框，下方自然垂落目录补全列表，`Tab` 补全、`Enter` 直达、`Esc` 退回面包屑。

- **动效语法**：结构变化使用 `0.20 s`、`ease::GnomeStandard`（`cubic-bezier(0.2,0,0,1)`）；进出场使用 `0.12–0.16 s`、`ease::OutCubic`；微型切换使用 `0.12 s`、`ease::OutCubic`。滚动使用保留速度的弹簧 `kScrollSpring`（刚度/阻尼/质量 `260/30/1`，静止位置/速度阈值 `0.5/2`），不使用 tween。禁止交错入场；除弹簧允许一次轻微回弹外不做弹跳；任何动效不得超过 `0.25 s`。

---

## 5. 分期施工总路线图（M0–M6）

| 期数 | 名称 | 核心交付 | 验收门禁 |
| --- | --- | --- | --- |
| **M0** | 共享底座抽离 & `UnderwayFiles.exe` CSD 空壳 | `shell.ui_core` 解耦、`xmake.lua` 跨 EXE 共享模块、GNOME 48 CSD 无边框可缩放窗口与骨架渲染 | `UnderwayTests` 全绿 + `selftest_files_m0.png` 视觉核对 + 真窗口缩放/最大化/分屏测试 |
| **M1** | 核心导航与列表 MVP（替代 `explorer.exe`） | 异步目录读取、虚拟滚动 3 列列表、无标题侧栏（常用/书签/盘符热插拔）、面包屑+`Ctrl+L` 补全、多标签、暗色右键菜单（含 `Open in Terminal`）、接入 `LaunchFileOrFolderOnDesktop` | 隔离桌面完全替代 `explorer.exe` + `selftest_files_m1.png` 核对无冗余文案 |
| **M2** | 快速复制引擎 + 剪贴板互通 + 传输 Popover | 后台队列（同盘 `MoveFileExW` + 大文件大缓冲 + 小文件并发池 + 暂停/取消/冲突处理）、`CF_HDROP` 剪贴板、回收站删除、`F2` 行内重命名、进度环与 Popover | 队列/冲突纯逻辑单测 + 大量小文件实测 + `selftest_files_m2.png` |
| **M3** | 效率浮层（过滤 + 搜索 + Quick Look + `F3` 双栏） | 即打即滤胶囊、`Ctrl+F` 复用 `shell.file_search` 目录递归搜索、`Space` Quick Look 预览窗、`F3` 一键左右双栏 | 预览/双栏纯逻辑单测 + `selftest_files_m3.png` |
| **M4** | 网格缩略图 + 框选多选 + OLE 跨应用拖放 | 异步缩略图 LRU 缓存池（网格视图）、橡皮筋框选（多选才轻现底角汇总）、标准 OLE 拖放进侧栏/双栏/外部程序 | 缩略图 LRU 单测 + 跨应用拖放实测 |
| **M5** | `Alt+Enter` 属性窗口（GNOME 48 双页） | 448×512 DIP 独立 CSD 窗（General/Access 双页切换）、文件夹大小双引擎扫描（提权走 `$MFT` 顺序扫、普通走 8 线程大缓存并发热扫）、单文件按需 SHA-256（bcrypt）、只读/隐藏属性直写、ACL 三态权限编辑器（`✕|○|✓` 段钮、deny/allow 聚合下行级联、作用域 ACE 标志位映射、按 SID 合并行）、所有者夺取/更换、继承保护开关、自锁死守卫 + 应用前确认条、undo 栈（精确 SD blob 前像恢复）、UAC `--acl-helper` 静默提权回退、变更经 `WM_APP_FILES_MUTATED` 回流主窗口刷新 | 掩码编解码/级联/守卫/序列化纯逻辑单测 + 真实临时树 ACL 写入撤销回环实测 + 三页 `selftest_props_*.png` WIC 像素取证 + 修复 M2 传输钮点击无响应回归 |
| **M6** | 动效统一与平滑滚动 | 属性页切换与权限控件、Quick Look、弹出菜单、侧栏与标签 hover；结构 `0.20 s`、进出 `0.12–0.16 s`、微切换 `0.12 s`，滚动使用保速弹簧 | 动效纯逻辑单测 + 既有 selftest 像素基线不变 + 交互与动画关闭设置实测 |
