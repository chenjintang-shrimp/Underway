# GNOME HIG 与 GNOME Shell 启动器设计调研

> 调研日期：2026-11-28  
> 范围：GNOME HIG、Libadwaita 与 GNOME Shell 的应用概览/搜索；用于 Underway 的 Direct2D/DirectWrite 实现。

---

## 1. 阅读方式与核心结论

本笔记区分三类证据：**HIG** 是面向应用设计的指导；**Shell 实现**是 GNOME Shell `main` 分支当前实现细节，并非稳定 HIG 规范；**Underway 选型**是将上述材料移植到 Windows 的决定，不应冒称 GNOME 强制要求。HIG 本身面向近期 GTK 4 和 Libadwaita，而 Shell 的应用网格不是普通 GTK 应用窗口。以下 `main` / `doc/main` 链接会随上游演进，应在实际实现时固定 GNOME 版本或提交并重新核对。（[HIG 范围](https://developer.gnome.org/hig/)；[Shell 应用网格源码](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/js/ui/appDisplay.js)）

- GNOME 的 `Super` 先进入 **Activities 窗口概览**，并不直接等同于应用网格；输入立即搜索，九点按钮或 `Super+A` 进入应用列表。Underway 若只有启动器，可以将入口映射到启动器，但这是产品适配，不是对完整 Shell 的逐项复刻。（[概览](https://help.gnome.org/gnome-help/shell-introduction.html)、[快捷键](https://help.gnome.org/gnome-help/shell-keyboard-shortcuts.html)）
- 先支持完整键盘、即时搜索、分页与清晰反馈，再处理动效；搜索不得是找到应用的唯一方式。（[搜索 HIG](https://developer.gnome.org/hig/patterns/nav/search.html)、[键盘 HIG](https://developer.gnome.org/hig/guidelines/keyboard.html)）
- 不要把 HIG 的插画/应用图标调色板当成界面背景 token；不要把 Shell 特定样式或单个动画的常量当作全局 HIG 规则。（[调色板](https://developer.gnome.org/hig/reference/palette.html)、[Libadwaita CSS 变量](https://gnome.pages.gitlab.gnome.org/libadwaita/doc/main/css-variables.html)）

## 2. 色彩

### 2.1 完整 GNOME HIG 命名调色板

这些颜色官方用途是**应用图标和插画**，不是自动适配亮/暗/高对比界面的语义背景。各行按 1 → 5 排列，均为 sRGB 十六进制。（[HIG Palette](https://developer.gnome.org/hig/reference/palette.html)）

| 名称 | 1 | 2 | 3 | 4 | 5 |
|---|---|---|---|---|---|
| Blue | `#99c1f1` | `#62a0ea` | `#3584e4` | `#1c71d8` | `#1a5fb4` |
| Green | `#8ff0a4` | `#57e389` | `#33d17a` | `#2ec27e` | `#26a269` |
| Yellow | `#f9f06b` | `#f8e45c` | `#f6d32d` | `#f5c211` | `#e5a50a` |
| Orange | `#ffbe6f` | `#ffa348` | `#ff7800` | `#e66100` | `#c64600` |
| Red | `#f66151` | `#ed333b` | `#e01b24` | `#c01c28` | `#a51d2d` |
| Purple | `#dc8add` | `#c061cb` | `#9141ac` | `#813d9c` | `#613583` |
| Brown | `#cdab8f` | `#b5835a` | `#986a44` | `#865e3c` | `#63452c` |
| Light | `#ffffff` | `#f6f5f4` | `#deddda` | `#c0bfbc` | `#9a9996` |
| Dark | `#77767b` | `#5e5c64` | `#3d3846` | `#241f31` | `#000000` |

### 2.2 Libadwaita 语义色：亮/暗

以下是文档当前默认值；前景和背景应作为一对使用。`rgb(0 0 6 / 80%)` 保留 alpha，**不是** `#000006` 的不透明替代色。自定义前景时仍需考虑背景合成和对比度。（[Libadwaita CSS Variables](https://gnome.pages.gitlab.gnome.org/libadwaita/doc/main/css-variables.html)）

| Token | 亮色 | 暗色 |
|---|---|---|
| `window-bg` | `#fafafb` | `#222226` |
| `window-fg` | `rgb(0 0 6 / 80%)` | `#ffffff` |
| `view-bg` | `#ffffff` | `#1d1d20` |
| `view-fg` | `rgb(0 0 6 / 80%)` | `#ffffff` |
| `headerbar-bg` | `#ffffff` | `#2e2e32` |
| `headerbar-fg` | `rgb(0 0 6 / 80%)` | `#ffffff` |
| `sidebar-bg` | `#ebebed` | `#2e2e32` |
| `sidebar-fg` | `rgb(0 0 6 / 80%)` | `#ffffff` |
| `destructive-bg` / `fg` | `#e01b24` / `#ffffff` | `#c01c28` / `#ffffff` |
| `success-bg` / `fg` | `#2ec27e` / `#ffffff` | `#26a269` / `#ffffff` |
| `warning-bg` / `fg` | `#e5a50a` / `rgb(0 0 0 / 80%)` | `#cd9309` / `rgb(0 0 0 / 80%)` |
| `error-bg` / `fg` | `#e01b24` / `#ffffff` | `#c01c28` / `#ffffff` |

强调色取决于系统偏好，不应假定总是蓝色；蓝色背景 `#3584e4`、前景 `#ffffff`，与中性背景上作为文字使用的蓝色 `#0461be`（亮）/ `#81d0ff`（暗）是不同 token。强调色不宜铺满大面积或滥用。页面还列出 teal、green、yellow、orange、red、pink、purple、slate 的系统强调色。（[Libadwaita CSS Variables](https://gnome.pages.gitlab.gnome.org/libadwaita/doc/main/css-variables.html#accent-colors)）

### 2.3 暗色偏好

HIG 对**普通应用**推荐默认亮色；图像/视频等富视觉内容应用可默认暗色，建议响应系统偏好；提供应用内选项时通常应有亮、暗、跟随系统。高对比度必须单独考虑，不能把暗色视作高对比度。Shell 使用单独的系统样式，不能据此推论「GNOME 所有应用都默认暗色」。（[UI Styling](https://developer.gnome.org/hig/guidelines/ui-styling.html)、[Shell 暗色样式入口](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/data/theme/gnome-shell-dark.scss)）

## 3. 字体与文字

HIG 当前将 **Adwaita Sans**（Inter 的定制版本）列为 GNOME 默认，同时建议尽可能使用运行平台默认系统字体；不要把旧版 Cantarell 写成当前 HIG 的默认值。HIG 建议少用字号/字重、避免斜体与全大写，并使用相对字号或标准样式而非硬编码，以支持无障碍。（[Typography](https://developer.gnome.org/hig/guidelines/typography.html)）

| 标准样式 | 用途 | 具体字号/字重 |
|---|---|---|
| `body` | 控件标签和描述文字 | HIG 未给固定数值；沿用系统基准 |
| `heading` | 窗口标题、控件组标题 | HIG 未给固定数值 |
| `caption` / `caption-heading` | 伴随 body 的次要小字 | HIG 未给固定数值 |
| `title-1`–`title-4` | 不同层级的展示标题 | HIG 未给固定数值 |
| `large-title` | 少量、大留白的欢迎/助手标题 | HIG 未给固定数值 |

以上类名及用途见 [Typography](https://developer.gnome.org/hig/guidelines/typography.html) 和 [Libadwaita Style Classes](https://gnome.pages.gitlab.gnome.org/libadwaita/doc/main/style-classes.html)。**未找到可引用的当前字号/字重数值**，不将某个主题的任意数值伪装为 HIG 规定；也不假定 Shell 网格标签一定使用 GTK 的 `body` 类。文本避免直接压在影响对比度的图像或纹理上。（[Typography](https://developer.gnome.org/hig/guidelines/typography.html)）

## 4. 网格、尺寸、边距和图标

### 4.1 HIG 约束

网格应在不同可用尺寸下工作，必要时限制最大宽度以避免过长的行；每项尽可能使用可区分的图像、按用户有用性排序，避免过多视觉干扰。GNOME 应用最小推荐桌面显示尺寸为 1024×600；这是应用适配参考，不是 Shell 网格固定尺寸。（[Grid Views](https://developer.gnome.org/hig/patterns/containers/grid-views.html)、[Scaling & Adaptiveness](https://developer.gnome.org/hig/guidelines/adaptive.html)）

UI 控件采用单色 symbolic，原始尺寸 16×16，官方列出的使用尺寸是 16、32、64、128；这是 **symbolic 控件图标**的建议，不是应用网格彩色图标限制。尽可能复用现有图标；应用图标可为全彩。自行画 symbolic 时主要笔画 2 px、对齐像素网格。（[UI Icons](https://developer.gnome.org/hig/guidelines/ui-icons.html)）

### 4.2 Shell `main` 的实现取值（非 HIG 通用尺寸）

| 项 | 源码值 | 解释 |
|---|---|---|
| 网格默认大图标 | 96 | 布局会依据可用空间选取其他离散尺寸，包括 64、48、32、24；不是所有屏幕永远 96。（[iconGrid.js](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/js/ui/iconGrid.js)） |
| 初始布局参数 | 6 列 × 4 行 | 源码另有 grid mode 按可用宽高比调整，不能当作固定容量。（[iconGrid.js](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/js/ui/iconGrid.js)） |
| 文件夹内部网格 | 3 列 × 3 行 | 文件夹自身也可分页。（[appDisplay.js](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/js/ui/appDisplay.js)） |
| 主网格行/列间距 | `2 × $base_padding`，上限 `6 × $base_padding` | 精确基数未在本次可访问的来源中确认，不能擅自换算。（[网格 SCSS](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/data/theme/gnome-shell-sass/widgets/_app-grid.scss)） |
| 页内上下/左右 padding | 分别 `4 × $base_padding` / `3 × $base_padding` | 同上；注意和单项 padding 分开。（[网格 SCSS](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/data/theme/gnome-shell-sass/widgets/_app-grid.scss)） |
| 应用 tile | padding `2 × $base_padding`；圆角 `3 × $base_border_radius` | 字面值可溯源，变量的像素值本次未确认。（[网格 SCSS](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/data/theme/gnome-shell-sass/widgets/_app-grid.scss)） |
| 搜索框 | 宽 `24em`，上下 margin 分别 `2 × $base_padding` / `$base_padding`，强制圆形半径形成胶囊 | 是 Shell 样式，不是 HIG 通用输入框尺寸。（[搜索框 SCSS](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/data/theme/gnome-shell-sass/widgets/_search-entry.scss)） |
| 分页点 | 10×10；圆形 | 使用水平页指示器。（[网格 SCSS](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/data/theme/gnome-shell-sass/widgets/_app-grid.scss)、[appDisplay.js](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/js/ui/appDisplay.js)） |
| 运行中标记 | 5×5，垂直偏移 6 | 这是网格/热区里的运行状态小点。（[网格 SCSS](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/data/theme/gnome-shell-sass/widgets/_app-grid.scss)） |
| 文件夹弹层 | 720×720，圆角 `4 × $modal_radius` | 小屏仍需自适应；不要推断为所有弹层统一尺寸。（[网格 SCSS](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/data/theme/gnome-shell-sass/widgets/_app-grid.scss)） |

**未证实** HIG 存在通用「所有间距必须是 6 的倍数」规则；也未证实控件最小高度、基础圆角的具体通用值。Shell 样式中的变量表达式不是其解析后的数值。标签有截断/换行并可在 hover 时展开的实现；不要强行把所有长名称裁成无法阅读的单行。（[appDisplay.js](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/js/ui/appDisplay.js)、[Typography](https://developer.gnome.org/hig/guidelines/typography.html)）

## 5. 搜索交互与状态

1. **进入与输入**：概览中即使搜索框没有焦点也支持 type-to-search；搜索输入框可常驻，提示文字说明用途，必要时提供清除按钮。IME 组合输入和编辑键应交给真正的文本输入控件处理；此句为 Underway 实现要求，而非已找到的 GNOME 特定实现细节。（[HIG 搜索](https://developer.gnome.org/hig/patterns/nav/search.html)、[文本框](https://developer.gnome.org/hig/patterns/controls/text-fields.html)）
2. **实时结果**：随输入更新，结果尽快返回并可逐步出现；范围覆盖各视图，支持相关词、容错和相关度排序。无结果显示明确状态，而不是空白；浏览入口始终存在。HIG 建议容错但没有规定某一种 fuzzy 算法或最低分数。（[搜索 HIG](https://developer.gnome.org/hig/patterns/nav/search.html)、[启动应用](https://help.gnome.org/gnome-help/shell-apps-open.html)）
3. **异步与默认项**：Shell 源码使用 150 ms 搜索调度、取消过期请求，分别向应用和其他 provider 查询，逐组更新；有默认结果且可激活。应用 provider 使用网格，带应用信息的其他 provider 使用列表。150 ms 是当前实现而非 HIG 响应时间门槛。（[Shell search.js](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/js/ui/search.js)）
4. **高亮细节**：HIG 区分过滤的 search 和移动至并高亮原内容的 find，**并未要求每个搜索结果标题高亮匹配子串**。Shell 当前对列表结果的描述首行调用 `highlightTerms`；不能据此推广为应用图标名称必然高亮。Underway 不应凭空统一给所有标题加匹配高亮。（[搜索 HIG](https://developer.gnome.org/hig/patterns/nav/search.html)、[Shell search.js](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/js/ui/search.js)）
5. **激活/返回**：鼠标单击或聚焦项的 Return 激活；Shell 的搜索结果激活后切换退出 overview。Esc 首先退出当前临时弹层/菜单；空搜索、非空搜索和整个 overview 的 Esc 精确逐级顺序本次未证实，不能误称 HIG 对其规定了统一状态机。（[启动应用](https://help.gnome.org/gnome-help/shell-apps-open.html)、[键盘 HIG](https://developer.gnome.org/hig/guidelines/keyboard.html)、[Shell search.js](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/js/ui/search.js)）

## 6. 应用网格与键盘

- 点击 dash 的九点按钮显示已安装应用；点击页点切换页面，点击应用启动。图标可拖入 dash 成为收藏；GNOME 的完整 overview 另有工作区和窗口缩略图，不应与纯启动器混为一谈。（[概览](https://help.gnome.org/gnome-help/shell-introduction.html)、[启动应用](https://help.gnome.org/gnome-help/shell-apps-open.html)）
- Shell 网格实现支持分页、滚动/触摸滑动、页边箭头、拖动排序和文件夹；持久化页面布局，文件夹可命名。源码支持按键 Page Up / Page Down、Home / End 分页；文件夹内图标可移动，最后一个移走时删除文件夹。拖拽不能成为唯一操作方式：HIG 要求所有操作可用键盘完成。（[appDisplay.js](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/js/ui/appDisplay.js)、[键盘 HIG](https://developer.gnome.org/hig/guidelines/keyboard.html)）
- `Super` 切换概览，`Super+A` 显示应用列表；`Tab` / `Shift+Tab` 依次移动焦点，方向键在列表或网格中移动，Return 激活，Space 激活聚焦按钮，`Shift+F10` 打开上下文菜单，Esc 关闭临时容器；焦点必须清晰可见且顺序合理。系统级 Super 由 Shell 使用，不应由普通应用任意占用；Windows 按键与 OS 冲突属于平台适配，不能声称 Windows 必然允许拦截。（[Shell 快捷键](https://help.gnome.org/gnome-help/shell-keyboard-shortcuts.html)、[键盘导航](https://help.gnome.org/gnome-help/keyboard-nav.html)、[键盘 HIG](https://developer.gnome.org/hig/guidelines/keyboard.html)）
- 文本框应有 placeholder 或标签，内嵌图标使用 symbolic；按钮一般使用图标**或**标签，动作无效时禁用。焦点、hover、pressed、disabled 及搜索反馈要有可区分状态，不得仅依赖色彩。（[文本框 HIG](https://developer.gnome.org/hig/patterns/controls/text-fields.html)、[按钮 HIG](https://developer.gnome.org/hig/patterns/controls/buttons.html)、[UI Styling](https://developer.gnome.org/hig/guidelines/ui-styling.html)）

## 7. 动效与背景

| 对象 | 来源中的数值和曲线 | 边界 |
|---|---|---|
| overview 进入 | 250 ms，`EASE_OUT_SINE` | Shell 当前实现；退出使用 250 ms `EASE_OUT_QUAD`。（[overview.js](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/js/ui/overview.js)、[overviewControls.js](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/js/ui/overviewControls.js)） |
| 搜索/网格/工作区可见性淡入淡出 | 250 ms，`EASE_OUT_QUAD` | 各内容的 opacity 动画，不是文本匹配动画。（[overviewControls.js](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/js/ui/overviewControls.js)） |
| 网格翻页 | 300 ms，`EASE_OUT_CUBIC` | 可关闭动画。（[iconGrid.js](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/js/ui/iconGrid.js)） |
| 文件夹弹层 | 200 ms；阴影使用 `EASE_OUT_QUAD` | Shell 同时对文件夹容器做位置/透明度变化，其他属性可能有各自曲线。（[appDisplay.js](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/js/ui/appDisplay.js)） |
| `AdwTimedAnimation` 默认属性 | duration `0 ms`；easing `ADW_EASE_OUT_CUBIC` | 这是 API 属性默认值，不是所有 GNOME 动画都 0 ms 或都使用此曲线。（[duration](https://gnome.pages.gitlab.gnome.org/libadwaita/doc/main/property.TimedAnimation.duration.html)、[easing](https://gnome.pages.gitlab.gnome.org/libadwaita/doc/main/property.TimedAnimation.easing.html)） |

Libadwaita 默认在全局禁用动画时跳过动画；Underway 应映射系统减少动画偏好，直接到最终状态并完成状态转换。不要加入闪烁效果；HIG 没有在上述材料里规定「搜索每次按键都要逐字动画」。（[Adw.Animation](https://gnome.pages.gitlab.gnome.org/libadwaita/doc/main/class.Animation.html)、[UI Styling](https://developer.gnome.org/hig/guidelines/ui-styling.html)）

Shell overview 组有 `system_base_color` 背景；文件夹对话框的正常遮罩是黑色 alpha 204/255（80%），该值只属于文件夹遮罩。**尚未取得可核对的 overview 背景亮度、模糊半径及其版本依赖，不得将任意 blur 或 80% 遮罩称为 GNOME 概览标准。** 文字须避免直接压在降低可读性的图像上。（[overview SCSS](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/data/theme/gnome-shell-sass/widgets/_overview.scss)、[appDisplay.js](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/js/ui/appDisplay.js)、[Typography](https://developer.gnome.org/hig/guidelines/typography.html)）

## 8. Underway 的 D2D/DirectWrite 实施表

下表是**项目选型**，引用说明其依据；不把尚无依据的值写成 GNOME 规范。

| 方面 | 实施约定 |
|---|---|
| 入口 | 提供启动器切换、单独的应用网格入口和输入即搜索；Windows 上快捷键注册失败时仍可通过可见按钮进入。GNOME 原生是 `Super` / `Super+A`，需考虑平台保留键。（[GNOME 快捷键](https://help.gnome.org/gnome-help/shell-keyboard-shortcuts.html)、[HIG 搜索](https://developer.gnome.org/hig/patterns/nav/search.html)） |
| 主题 | 启动器以暗色为项目视觉选择，使用可切换的语义色对；另实现亮色及高对比配置。普通应用默认亮色仍是 HIG 原文。（[UI Styling](https://developer.gnome.org/hig/guidelines/ui-styling.html)、[颜色变量](https://gnome.pages.gitlab.gnome.org/libadwaita/doc/main/css-variables.html)） |
| 字体 | DirectWrite 优先使用可用的 Adwaita Sans；未安装时回退 Windows 默认 UI 字体，再用系统字体回退覆盖缺失字形。需要精确视觉一致时随程序分发经许可证核验的 Adwaita Sans；HIG 原则是使用运行系统默认字体，项目优先 Adwaita Sans 是复刻选型。字号、字重使用可配置相对样式，不虚构 HIG 数值。（[Typography](https://developer.gnome.org/hig/guidelines/typography.html)） |
| 尺寸 | 以逻辑单位布局并响应 DPI/文字缩放；图标以 Shell 当前 96 为大尺寸目标，根据可用空间缩小，网格自适应分页；搜索框以 24em 为 Shell 参考，不固定物理像素宽度。具体 base padding / radius 等仍待锁定上游版本核验。（[iconGrid.js](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/js/ui/iconGrid.js)、[search entry SCSS](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/data/theme/gnome-shell-sass/widgets/_search-entry.scss)、[Adaptive](https://developer.gnome.org/hig/guidelines/adaptive.html)） |
| 搜索 | 键入后即时更新结果；150 ms 是可采用的 Shell 实现参考，不得让过期查询覆盖新查询；无结果有文字，空查询回到可浏览网格，Return 激活明确的默认/焦点项。Esc 设计为先关闭弹层、再清除搜索、最后退出启动器：**这是 Underway 选型，并非已证实的 Shell 原样行为**。（[搜索 HIG](https://developer.gnome.org/hig/patterns/nav/search.html)、[Shell search.js](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/js/ui/search.js)） |
| 交互 | 应用项显示图标与名称，长名称可读；单击/Return 启动，方向键移动，Tab 在控件之间切换，Shift+F10 打开上下文菜单，提供分页及文件夹的键盘路径。（[键盘导航](https://help.gnome.org/gnome-help/keyboard-nav.html)、[键盘 HIG](https://developer.gnome.org/hig/guidelines/keyboard.html)、[appDisplay.js](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/js/ui/appDisplay.js)） |
| 动效 | 有动画时采用 Shell 对应的 250 ms 概览/搜索过渡、300 ms 翻页、200 ms 文件夹弹层及对应曲线；减少动画时跳至终态，不等待动画时钟。（[overviewControls.js](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/js/ui/overviewControls.js)、[iconGrid.js](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/js/ui/iconGrid.js)、[Adw.Animation](https://gnome.pages.gitlab.gnome.org/libadwaita/doc/main/class.Animation.html)） |
| 背景 | 先使用可读的深色实底/语义背景，而非假定有某个 GNOME 标准 blur 数值；有壁纸时维持文本对比度。（[Typography](https://developer.gnome.org/hig/guidelines/typography.html)、[Shell overview SCSS](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/data/theme/gnome-shell-sass/widgets/_overview.scss)） |

### 版本化数据（已锁定 GNOME Shell 51.1，2026-11-28 核验）

以下数值直接读自上游 `51.1` 标签源码（`data/theme/gnome-shell-sass/` 与 `js/ui/`）。计算时 Sass `mix($a, $b, $w)` 表示 `$a` 占 `$w`、`$b` 占 `1-$w`。

**基础 token（`_common.scss`）**：

| 变量 | 值 | 说明 |
|---|---|---|
| `$base_font_size` | 11pt | Shell stage 基础字号 |
| `$base_padding` | 6px | 元素内边距基数 |
| `$base_margin` | 4px | 元素外边距基数 |
| `$base_border_radius` | 8px | 通用圆角基数 |
| `$modal_radius` | 16px（= base_border_radius × 2） | 浮层圆角 |
| `$forced_circular_radius` | 999px | 胶囊半径 |
| `$base_icon_size` / medium / large | 16 / 24 / 32px | symbolic 图标尺寸 |
| `$panel_height` | 2.2em（11pt 基准下 ≈ 29.3px） | `_panel.scss` |

**颜色（`_colors.scss` / `_default-colors.scss`）**：

| 变量 | 推导值 | 说明 |
|---|---|---|
| `$system_base_color` | `#222226` | overview 系统基色（恒暗） |
| `$system_fg_color` | `#fafafb` | overview 系统前景 |
| `$system_overlay_bg_color` | `mix(#222226, #fafafb, 90%)` ≈ `#38383B` | dash、文件夹弹层等不透明系统面 |
| `$system_borders_color` | `rgba(#fafafb, 0.1)` | 系统元素描边 |
| `$background_mix_factor` | 暗色 9% / 亮色 12% | 按钮/输入框混入比例 |
| focus ring | accent 色 alpha 80%，2px inset | `focus_ring($width: 2px)`，焦点不透明度 0.2 |
| tile 按钮 hover / active | 混合背景 lighten 7% / 9%（flat 恒暗） | `tile_button` 非 raised 走 flat；`overview-tile` rest 透明 |

**应用网格（`widgets/_app-grid.scss` + `js/ui/iconGrid.js` @ 51.1）**：

| 项 | 值 |
|---|---|
| `.overview-tile` | border-radius 24px（base_border_radius × 3）、padding 12px（base_padding × 2） |
| 网格行/列间距 | 12px（base_padding × 2），上限 36px |
| 页内上下 / 左右 padding | 24px（×4）/ 18px（×3） |
| 大图标尺寸 | 96px；自适应档位集合 {96, 64, 48, 32, 24, 16} |
| 默认 grid modes | 3列×8行、4列×6行、6列×4行、8列×3行（按可用宽高比选取） |
| 分页点 | 10×10px 圆形，间距 padding 6px / 12px |
| 运行中标记 | 5×5px，offset-y 6px |
| 翻页动画 | 300ms `EASE_OUT_CUBIC`（`PAGE_SWITCH_TIME`） |
| 图标启动放大 | 放大 3 倍，250ms `EASE_OUT_QUAD` |
| 文件夹弹层 | 720×720px，圆角 64px（modal_radius × 4），背景 `#38383B` |
| 文件夹内部网格 | 3列×3行（`appDisplay.js` 文件夹视图） |

**dash 专属差异（`_dash.scss` + `js/ui/dash.js` @ 51.1，2026-11-28 补充核验）**：

| 项 | 值 |
|---|---|
| dash 视觉瓦片 | `.overview-tile` 本体被 `%reset` 清零；状态填充画在**嵌套的 `.overview-icon`** 上，即「图标 + `%tile` padding 6px」的紧致小瓦片，圆角 `$base_border_radius × 2` = **16px**（并非网格 tile 的 24px） |
| hover/active 填充 | flat button mixin：`lighten(dash背景, 7% / 9%)` 实色（dash 不透明），dash 背景 `$system_overlay_bg_color` ≈ `#38383B` |
| dash 图标档位 | `iconSize` 默认 **64**；`_adjustIconSize` 按可用高宽在 `{16, 22, 24, 32, 48, 64}` 降档，多数桌面高度落在 64 或 48 |
| dash 无 hover 位移/放大 | 上游反馈仅为色调变化；运行中应用另有 5×5px 圆点 |
| `.dash-separator` | 宽 1px、左右 margin `$base_margin`（4px）、颜色 `$system_borders_color` = fg 10% alpha |
| dash 容器 | `.dash-background` 圆角 `$modal_radius + $dash_padding` = 28px，上下 padding `$dash_padding` = 12px |

**搜索框（`widgets/_search-entry.scss`）**：宽度 24em；上下 margin 12px / 6px；胶囊半径 999px；图标 16px（symbolic），左右 margin 4px。`%system_entry` 占位符在 51.1 源码中未找到定义，`51.1` 的 `.search-entry` 仅引用它而未单独定义，其确切高度/内边距在此版本未能核验，实施时按视觉近似并标注为选型而非规范。

**概览动效（`js/ui/overview.js` @ 51.1）**：`ANIMATION_TIME = 250ms`；进入/退出中多次使用 `EASE_OUT_QUAD`，部分背景/遮罩过渡使用 `EASE_OUT_SINE`；工作区切换等处有 `EASE_OUT_CUBIC`。搜索可见性过渡参考 250ms。

**面板**：`.panel-button` rest 透明；hover/pressed 为白色低透明度叠层（shell 约 14% / 22%，数值因版本略有差异，Underway 当前 0.14 / 0.22 与量级一致）。
