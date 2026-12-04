“怎么会有人不想在 Windows 上摆脱那一套难用的 Explorer 壳子呢？”  
“但是，你看，这类项目不是很多吗？”  
“难用啊，你看：Hook 来 Hook 去，扬掉 Explorer 鸠占鹊巢，还动辄浏览器套皮，吃个几百兆内存。”  
“那……难道有更好的方案吗？”  
“……自己做一个？”

---

<div align="center">

![Underway Icon](assets/underway.svg)

# Underway // 暗渡

![Windows 10 / 11](https://img.shields.io/badge/Windows-10%20%2F%2011-0078D4?style=flat-square)
&#10;![Direct2D](https://img.shields.io/badge/Direct2D-1.1%20%2F%201.0-6B4FBB?style=flat-square)

</div>

上面的对话……是这样的。在 Windows NT 中，我们有“会话”，往下是“窗口站”，再往下才是“桌面”。这里的“桌面”，是内核意义上的所谓“桌面对象”（`HDESK`），所以，它有完全隔离的窗口体系，没有各种 Windows 自己的和第三方程序的乱七八糟的 Hook，掌控权完全属于我们自己。

但是，这么做的后果是，一切都得自己干。xwx
新创建出来的桌面往往是黑乎乎一片，什么都没有：没有 `Alt + Tab` 界面，没有输入法，没有任务栏，没有壁纸……什么都没有。所以这是一个艰巨的任务。那做这类布局肯定很多魔怔人要用 Tauri + Rust，但是我拒绝。跟系统打交道的东西，尤其这里还要跟 COM 打交道，Rust 只会把你弄疯；而套一层 Tauri 虽然软件体积上好看，但是既然目的是为了摆脱臃肿的 Explorer，再套一层浏览器岂不是又回到原点了？所以，我选择了 Xmake + C++23 + Direct2D 的组合。简单易用，极简占用，岂不美哉？

---

## 项目架构

主要由三个部分组成：桌面本身（`UnderwayShell`）、文件管理器（`UnderwayFiles`），以及启动器（`Underway`）。同时，也有公用的 Direct2D 组件库 / 布局库，主要目的是让我高兴。

- **`Underway`（启动器）**：调 `CreateDesktopW` 建出 `IsolatedDesktop` 并 `SwitchDesktop` 切过去，派生进程统一塞进 `KillOnClose` Job Object，退出时一次收干净。顺便兜两个系统坑：`SPI_SETWORKAREA` 是会话级共享的，改之前会先备份到 `%LOCALAPPDATA%\Underway\workarea.backup` 防崩溃漏回原桌面；输入法通过 `WeaselHost` 托管小狼毫（设置 `UNDERWAY_NO_IME=1` 可跳过）。
- **`UnderwayShell`（桌面外壳）**：DXGI Flip-Model + `DirectComposition` 合成（带 `--d2d10` 纯 Direct2D 1.0 回退）。目前包括顶栏 `#panel`（SVG 壁纸切换、时钟、搜索、IME 与 Quick Settings）、`Win` / `Alt + Space` 呼出的 Spotlight、`Alt + Tab` DWM 实时缩略图切换、带 90ms Intellihide 的混合动态 `#dash`，以及 `Win` 组合键窗口平铺。
- **`UnderwayFiles`（文件管理器）**：GNOME 48 风格的独立自绘文件管理器进程，崩了也不影响桌面。支持标签页、双栏、缩略图网格、Quick Look 预览、拖拽传输，以及带目录大小扫描和 NTFS ACL 管理的属性页。
- **公用 Direct2D 组件 / 布局库**：在 `src/shell/*.ixx` 里拆出布局、颜色、动画、阴影、控件、弹窗和 IME 模块，由 `xmake.lua` 的 `shared_ui_modules` 约束依赖边界，给 `UnderwayShell` 和 `UnderwayFiles` 共用。

---

## 快捷键

| 操作 | 作用 |
| --- | --- |
| `Win`（轻按） / `Alt + Space` | 打开或收起 Spotlight |
| `Alt + Tab` | 切窗 / 展开 DWM 实时缩略图 |
| `Win + 方向键` / `D` / `M` | 左右分屏、最大化、最小化、显示桌面 |
| `Win + 1~9`（加 `Shift` 新开） | 切换或新建 `#dash` 对应槽位应用 |
| `F2` / 点击顶栏左上角圆点 | 切换 SVG 壁纸 |
| `Shift + 点击` `#dash` 图标 | 强制新开实例 |
| `Ctrl + Shift + Alt + D` | 暂离回原桌面，再按一次（或点原桌面托盘）瞬间返回 |
| `Ctrl + Shift + Alt + Q` | 退出隔离桌面并清理会话 |

---

## 编译与运行

需要 Windows 10 / 11、[Xmake](https://xmake.io) 和 LLVM（`clang-cl`）；预部署便携版小狼毫另需 `gh` 和 `7z`。

```powershell
xmake build                                      # 编译 Underway / UnderwayShell / UnderwayFiles
xmake bundle-weasel                              # （可选）拉取便携版小狼毫到 vendor/weasel/
xmake build UnderwayTests && xmake run UnderwayTests
xmake run Underway                               # 进入隔离桌面
```

常用参数与环境变量：`Underway.exe --timeout <秒>`（定时退出）、`Underway.exe --quit`（结束会话）、`UnderwayShell.exe --d2d10`（强制 D2D 1.0）、`UnderwayShell.exe --selftest` / `UnderwayFiles.exe --selftest`（离线出图自检）、`UNDERWAY_NO_IME=1`（跳过输入法托管）。

---

## 自定义应用

首次运行会在 `%LOCALAPPDATA%\Underway\apps.cfg` 生成模板，每行七段用 `|` 分隔，最后一段为 `1` 时钉在 `#dash` 左侧固定区：

```text
title | exePath | args | workingDir | keywords | iconPath | pin(0 or 1)
Calculator | C:\Windows\System32\calc.exe | | | calc 计算器 | | 0
```

---

## 目录结构

```text
assets/        图标、manifest 与嵌入式 SVG 壁纸
scripts/       bundle-weasel.ps1 等脚本
src/common/    资源 ID 与跨桌面会话 IPC
src/launcher/  Underway 启动器
src/shell/     UnderwayShell 与公用 Direct2D UI / 布局模块
src/files/     UnderwayFiles 文件管理器
tests/         UnderwayTests 单元测试
```

---

## License

GPL-3.0，见 [LICENSE](LICENSE)。
