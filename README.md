<div align="center">

![Underway Icon](C:/Users/jimmy/.gemini/antigravity-cli/brain/a956ade8-54db-4d0f-b738-7de146fad5e7/underway.svg)

# Underway · 暗渡

**在当前 Windows 会话里，给自己切一张干净的桌面**

![Windows 10 / 11](https://img.shields.io/badge/Windows-10%20%2F%2011-0078D4?style=flat-square)
![C++23 Modules](https://img.shields.io/badge/C%2B%2B-23%20Modules-00599C?style=flat-square)
![xmake + clang-cl](https://img.shields.io/badge/xmake-clang--cl-2E8B57?style=flat-square)
![Direct2D](https://img.shields.io/badge/Direct2D-1.1%20%2F%201.0-6B4FBB?style=flat-square)

</div>

有时候就是想要一台「什么都不多」的电脑。开机进桌面，一张壁纸、一个钟、一条 Dock，没有回收站，没有右下角那堆图标，任务栏也别来烦我。

不是虚拟机，不是远程，也不用注销重登。就在当前这个 Windows 会话里另开一张桌面，把外壳和你要用的程序全塞进去。退出来时，原桌面一点没动，连进程树都给你收干净。

这就是 Underway。两个原生 exe，一套自己画的壳。没碰 Electron，也没塞 WebView2。

---

## 它到底是怎么做到的

项目拆成两个互相配合的二进制，都用 C++23 Modules 编（`xmake` + `clang-cl`）。拆开是有原因的——桌面切换、全局工作区这种事需要在进程退出的最后一口气里可靠收尾，而画界面那部分随时可能崩，不能让它把善后一起带走。

### `Underway`：切桌面，以及收拾残局

启动器调 `CreateDesktopW` 建一张叫 `IsolatedDesktop` 的桌面，`SwitchDesktop` 切过去，然后把外壳和后续拉起的程序全塞进一个 `KillOnClose` Job Object。退出时先给外壳一点时间走完 `WM_DESTROY`，再一次性把 Job 里的进程 draining 干净，最后把桌面切回去。

这里踩过一个挺阴的坑。`SPI_SETWORKAREA` 是**会话级**的，不是每张桌面各存一份。为了给顶栏留位子改了工作区，一旦清理没跑到，原桌面的工作区就直接漏过去了——表现是最大化窗口下面凭空多出一条墙纸。所以启动器把原矩形先写进 `%LOCALAPPDATA%\Underway\workarea.backup`，下次启动发现备份还在就先把工作区还原，再干别的。进程被 Job 杀掉也无所谓，备份还在。

还有个小细节：从正常桌面继承来的工作区里带着给任务栏留的底部留白，可隔离桌面上根本没有任务栏，照搬的话每个最大化窗口底下都会空一条死墙纸。所以这里直接按「物理屏幕减去咱自己那条 32 DIP 顶栏」重算，用户原来的矩形退出时原样还回去。

中文输入法在独立桌面上经常起不来，启动器因此内建了 `WeaselHost`：探测本机装的小狼毫，或者用随附的便携版，在隔离桌面上把服务拉起来，退出时把注册状态还原。要是嫌这套 TSF 注册烦（坏状态下它能卡十几秒，把 `SwitchDesktop` 都饿死），`UNDERWAY_NO_IME=1` 可以直接跳过。

### `UnderwayShell`：桌上你能看到的一切

外壳走 DXGI Flip-Model 交换链加 `DirectComposition` 预乘透明合成。同时留了一条纯 Direct2D 1.0 的后路（`ID2D1HwndRenderTarget`，以及 `ID2D1DCRenderTarget` + `UpdateLayeredWindow`），`--d2d10` 可以强制切过去，方便在没有新 API 的环境下跑。

上面没有任何第三方控件库。布局、颜色插值、九宫格高斯柔阴影、物理弹簧动画和 4 套嵌入式 SVG 矢量壁纸，全写在几个 `.ixx` 模块里。想改一个像素不用去翻什么框架文档，直接改就是了。

---

## 桌面上有什么

**顶栏 `#panel`**　32 DIP 高的黑条。左边四格是壁纸指示器，点一下或按 `F2` 换下一张；中间是时钟；右边是搜索和退出。就这些，不多放一个按钮。

**Spotlight**　轻按 `Win` 或 `Alt + Space` 呼出来。翻已开的窗口、搜开始菜单和自定义应用都在这里。原生 IME 的预编辑和 `IMR_QUERYCHARPOSITION` 候选窗定位也处理过了，所以中文输入不会把候选框甩到屏幕角落。

**混合动态 `#dash`**　一条独立 HWND 的悬浮 Dock，带 `WS_EX_NOACTIVATE` 和 `WM_MOUSEACTIVATE`，点它不会抢走你正在写的东西的焦点和输入法状态。左边钉着常用工具，右边跟着运行中的窗口动态增减，同一个应用多开时会聚合成一格，点一下轮换；`Shift + 点击` 则强开一个新实例。被窗口挡住时它会沉到屏幕底边，鼠标贴底停 `90ms` 再滑出来——Intellihide。

---

## 快捷键

| 操作 | 作用 |
| --- | --- |
| `Win`（轻按） / `Alt + Space` | 打开或收起 Spotlight |
| `F2` / 点击顶栏左上角圆点 | 切换下一张 SVG 壁纸 |
| `Shift + 点击` `#dash` 图标 | 强制启动新实例 |
| `Ctrl + Shift + Alt + D` / 顶栏切换按钮 | 暂离回原桌面，再按一次（或点原桌面托盘图标）瞬间返回，窗口和进程全部原样保活 |
| `Ctrl + Shift + Alt + Q` / 顶栏电源按钮 | 立刻退出隔离桌面，切回原桌面 |

---

## 编译与运行

需要 Windows 10 / 11、[xmake](https://xmake.io) 和 LLVM（`clang-cl`）。如果想预部署便携版小狼毫，还得有 `gh` 和 `7z`。

```powershell
# 编 Underway 和 UnderwayShell
xmake build

# （可选）拉一份便携版小狼毫到 vendor/weasel/
xmake bundle-weasel

# 跑纯逻辑测试：布局、颜色、动画、阴影、动态 Dock 模型
xmake build UnderwayTests && xmake run UnderwayTests

# 进隔离桌面
xmake run Underway
```

外壳要等启动器用 `--wallpaper` 拉起来才会以桌面宿主模式跑；直接 `xmake run UnderwayShell` 看到的是普通窗口，调试时反而方便。

### 开关与环境变量

| 开关 / 变量 | 说明 |
| --- | --- |
| `Underway.exe --timeout <秒>` | 到点自动结束会话，切回原桌面 |
| `Underway.exe --quit` | 结束正在运行（包括暂离中）的隔离会话并清理现场 |
| `UnderwayShell.exe --d2d10` | 强制走纯 Direct2D 1.0 + `UpdateLayeredWindow` |
| `UnderwayShell.exe --wallpaper` | 桌面宿主模式（由 `Underway` 自动传入） |
| `UnderwayShell.exe --selftest` | 离线渲染桌面，输出 `selftest_shell.png` |
| `UnderwayShell.exe --selftest-hover-dash` | 离线渲染 `#dash` 悬停态，输出 `selftest_hover.png` |
| `UnderwayShell.exe --selftest-spotlight` | 离线渲染 Spotlight，输出 `selftest_spotlight.png` |
| `UNDERWAY_NO_IME=1` | 跳过小狼毫 / `ctfmon`，用于不碰输入法的调试 |

三个 `selftest` 不需要真的切桌面，命令行直接跑就行，出图在进程的工作目录里。

---

## 加点自己的应用

第一次运行会在 `%LOCALAPPDATA%\Underway\apps.cfg` 生成一份 UTF-8 模板。每行七段，用 `|` 分开：

```text
title | exePath | args | workingDir | keywords | iconPath | pin(0 or 1)
```

比如：

```text
Calculator | C:\Windows\System32\calc.exe | | | calc 计算器 | | 0
```

最后一段写成 `1`，这个应用就钉在 `#dash` 左边固定区。`iconPath` 留空时从 `exePath` 取图标。

---

## 目录结构

```text
assets/        应用图标、manifest 和嵌入式 SVG 壁纸
scripts/       bundle-weasel.ps1 之类的辅助脚本
src/common/    资源 ID 等公共定义
src/launcher/  Underway 启动器：桌面隔离、Job 管理、工作区保护、Weasel 托管
src/shell/     UnderwayShell 外壳：D2D/DComp、动画、Spotlight、#dash
tests/         UnderwayTests 纯逻辑单元测试
```

---

## License

GPL-3.0，完整条款见 [LICENSE](LICENSE)。
