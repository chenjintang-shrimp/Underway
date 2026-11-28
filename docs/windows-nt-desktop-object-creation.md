# 新建 Windows NT 内核桌面对象（Desktop Object）调研笔记

> 调研日期：2026-11-27  
> 适用范围：Windows 用户态 Win32 API、Win32u / Win32k 系统调用边界与内核对象模型

---

## 1. 核心结论

在 Windows NT 架构中，**桌面对象（Desktop Object）不是由核心内核 `ntoskrnl.exe` 通过 `ntdll.dll`（`Nt*` / `Zw*`）直接提供的对象，而是由 Win32 子系统内核驱动 `win32k.sys`（现代 Windows 拆分为 `win32kbase.sys` / `win32kfull.sys` 等）在会话空间（Session Space）中管理的 GUI 内核对象**，其内核对象类型描述符为 `ExDesktopObjectType`。

因此：

1. **不存在公开的 `NtCreateDesktop` 或 `ZwCreateDesktop`**：`ntdll.dll` 中没有创建桌面对象的 Native API；真正的内核入口是 Shadow SSDT 中的 **`NtUserCreateDesktop` / `NtUserCreateDesktopEx`**（用户态存根位于 `win32u.dll`，由 `user32.dll` 封装）。
2. **标准且受支持的创建方式是调用 Win32 API `CreateDesktopW` 或 `CreateDesktopExW`**（声明于 `<winuser.h>`，由 `User32.dll` 导出）。系统会经由 `win32u.dll` 陷入内核态的 `win32k`，在当前进程关联的 **窗口站（Window Station）** 下实例化桌面对象、分配桌面堆（Desktop Heap）并应用安全描述符。
3. **内核驱动层没有公开的「直接新建桌面」API**：WDK 中自 Windows 10 起导出了 `ExDesktopObjectType`，但它是供安全软件/驱动配合 `ObRegisterCallbacks` 拦截 `OB_OPERATION_HANDLE_CREATE` 与 `OB_OPERATION_HANDLE_DUPLICATE` 使用的，并非用于让内核驱动直接创建桌面对象。若驱动需要隔离桌面或 UI，通常应由用户态配套进程/服务调用 `CreateDesktop` / `CreateDesktopEx` 与 `CreateProcess` 完成。

**来源：**
- *Window Stations and Desktops*（Microsoft Learn）：<https://learn.microsoft.com/windows/win32/winstation/window-stations-and-desktops>
- *Desktops*（Microsoft Learn）：<https://learn.microsoft.com/en-us/windows/win32/winstation/desktops>
- *ObRegisterCallbacks routine (wdm.h)*（Microsoft Learn）：`ExDesktopObjectType` 自 Windows 10 起支持用于桌面句柄回调。
- *Wine `win32u` / Windows 系统调用边界分析*：Shadow SSDT（`0x1000–0x1FFF` 范围）由 `win32k.sys` 服务，`NtUserCreateDesktopEx` 存根位于 `win32u.dll`。

---

## 2. Windows NT 对象层级与所属关系

在 Windows NT 中，桌面对象不能脱离窗口站独立存在，对象层级如下：

```text
Session (如 Session 0 服务会话 / Session 1+ 用户交互会话)
 └── Window Station (HWINSTA，可安全保护对象)
      ├── WinSta0 (当前会话中唯一允许交互、接收键鼠输入与显示 UI 的窗口站)
      │    ├── Default   (默认应用桌面)
      │    ├── Winlogon  (登录 / Ctrl+Alt+Del 安全桌面)
      │    ├── ScreenSaver
      │    └── <自定义 Desktop 对象> (HDESK，拥有独立桌面堆、窗口、菜单、钩子)
      └── Service-0x0-... (非交互式窗口站，无显示输出与用户输入)
```

关键约束：
- 进程在调用 `CreateDesktopW` / `CreateDesktopExW` 时，**必须已经关联了一个窗口站**（由系统在进程创建时分配，或通过 `SetProcessWindowStation` 显式指定）。
- 调用进程在目标窗口站句柄上必须拥有 **`WINSTA_CREATEDESKTOP` (`0x0008L`)** 访问权限，否则创建桌面会失败。
- 每个会话中只有名为 **`WinSta0`** 的窗口站是交互式的（Interactive Window Station）。若要创建用户可见、可切换的桌面，必须确保当前进程关联到目标会话的 `WinSta0`；若仅用于后台离屏/沙箱隔离渲染，则可创建于非交互式窗口站（注意非交互式窗口站无法通过 `SwitchDesktop` 切到前台显示）。

**来源：**
- *Window Stations and Desktops*（Microsoft Learn）：<https://learn.microsoft.com/windows/win32/winstation/window-stations-and-desktops>
- *Window Station Security and Access Rights*（Microsoft Learn）：`WINSTA_CREATEDESKTOP (0x0008L)`。
- *OpenWindowStationW* / *SetProcessWindowStation*（Microsoft Learn）。

---

## 3. 用户态标准创建接口（Win32 API）

### 3.1 `CreateDesktopW` 与 `CreateDesktopExW`

头文件为 `<windows.h>`（`<winuser.h>`），链接库为 `User32.lib`。

```cpp
HDESK CreateDesktopW(
  [in]           LPCWSTR               lpszDesktop,
                 LPCWSTR               lpszDevice,
                 DEVMODEW              *pDevmode,
  [in]           DWORD                 dwFlags,
  [in]           ACCESS_MASK           dwDesiredAccess,
  [in, optional] LPSECURITY_ATTRIBUTES lpsa
);

HDESK CreateDesktopExW(
  [in]           LPCWSTR               lpszDesktop,
                 LPCWSTR               lpszDevice,
                 DEVMODEW              *pDevmode,
  [in]           DWORD                 dwFlags,
  [in]           ACCESS_MASK           dwDesiredAccess,
  [in, optional] LPSECURITY_ATTRIBUTES lpsa,
  [in]           ULONG                 ulHeapSize,
                 PVOID                 pvoid
);
```

关键参数说明（来自 Microsoft Learn 官方文档）：

| 参数 | 说明 |
| :--- | :--- |
| `lpszDesktop` | 桌面名称，**大小写不敏感**，且**不能包含反斜杠 `\`**。若同名桌面已存在，函数成功并返回该已有桌面的句柄。 |
| `lpszDevice` / `pDevmode` | 保留参数，必须传 `NULL`。 |
| `dwFlags` | `0` 或 `DF_ALLOWOTHERACCOUNTHOOK` (`0x0001`)（允许同一桌面上其他账户的进程对当前进程设置 Hook）。 |
| `dwDesiredAccess` | 请求的访问掩码。**必须包含 `DESKTOP_CREATEWINDOW`**，因为 `CreateDesktop` / `CreateDesktopEx` 内部会使用返回的句柄创建窗口。若还包含 `READ_CONTROL`、`WRITE_DAC` 或 `WRITE_OWNER` 标准权限，则必须同时请求 `DESKTOP_READOBJECTS` 和 `DESKTOP_WRITEOBJECTS`。 |
| `lpsa` | 指向 `SECURITY_ATTRIBUTES`。若为 `NULL`，句柄不可被子进程继承，且新桌面从**父窗口站**继承安全描述符（ACL）。 |
| `ulHeapSize`（仅 `Ex`） | 指定桌面堆大小，单位为 **KB**。 |
| `pvoid`（仅 `Ex`） | 保留参数，必须传 `NULL`。 |

**来源：**
- *CreateDesktopExW function (winuser.h)*（Microsoft Learn）：<https://learn.microsoft.com/windows/win32/api/winuser/nf-winuser-createdesktopexw>
- *CreateDesktopW function (winuser.h)*（Microsoft Learn）

### 3.2 桌面对象访问权限（Desktop Security and Access Rights）

| 权限常量 | 数值 | 用途 |
| :--- | :--- | :--- |
| `DESKTOP_READOBJECTS` | `0x0001L` | 读取桌面上的对象（如枚举顶层窗口） |
| `DESKTOP_CREATEWINDOW` | `0x0002L` | 在桌面上创建窗口（`CreateDesktop` 必选） |
| `DESKTOP_CREATEMENU` | `0x0004L` | 在桌面上创建菜单 |
| `DESKTOP_HOOKCONTROL` | `0x0008L` | 在桌面上建立窗口钩子 |
| `DESKTOP_JOURNALRECORD` | `0x0010L` | 在桌面上执行日志记录 |
| `DESKTOP_JOURNALPLAYBACK` | `0x0020L` | 在桌面上执行日志回放 |
| `DESKTOP_ENUMERATE` | `0x0040L` | 枚举桌面（如 `EnumDesktops`） |
| `DESKTOP_WRITEOBJECTS` | `0x0080L` | 向桌面写入对象 |
| `DESKTOP_SWITCHDESKTOP` | `0x0100L` | 调用 `SwitchDesktop` 激活并切换到该桌面 |

通用权限映射：
- `GENERIC_READ` → `DESKTOP_ENUMERATE | DESKTOP_READOBJECTS | STANDARD_RIGHTS_READ`
- `GENERIC_WRITE` → `DESKTOP_CREATEMENU | DESKTOP_CREATEWINDOW | DESKTOP_HOOKCONTROL | DESKTOP_JOURNALPLAYBACK | DESKTOP_JOURNALRECORD | DESKTOP_WRITEOBJECTS | STANDARD_RIGHTS_WRITE`
- `GENERIC_EXECUTE` → `DESKTOP_SWITCHDESKTOP | STANDARD_RIGHTS_EXECUTE`
- `GENERIC_ALL` → 上述全部 `DESKTOP_*` 权限 + `STANDARD_RIGHTS_REQUIRED`

**来源：**
- *Desktop Security and Access Rights*（Microsoft Learn）

---

## 4. 完整使用流程与常见陷阱

### 4.1 在新桌面上启动进程（推荐模式）

如果只是想让另一个进程运行在新建的桌面上，**最安全的方式是通过 `CreateProcessW` 的 `STARTUPINFO.lpDesktop` 指定桌面名**，而不是在主线程上强行调用 `SetThreadDesktop`：

```cpp
#include <windows.h>

int CreateIsolatedDesktopAndLaunch() {
    // 1. 在当前进程关联的窗口站（交互进程通常为 WinSta0）下创建新桌面
    HDESK hNewDesk = CreateDesktopW(
        L"MyIsolatedDesktop",
        nullptr,
        nullptr,
        0,
        DESKTOP_CREATEWINDOW | DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS |
        DESKTOP_SWITCHDESKTOP | DESKTOP_ENUMERATE | DESKTOP_CREATEMENU |
        DESKTOP_HOOKCONTROL, // 或直接使用 GENERIC_ALL
        nullptr
    );
    if (!hNewDesk) {
        return -1; // 通过 GetLastError() 排查权限或桌面堆耗尽问题
    }

    // 2. 通过 STARTUPINFOW.lpDesktop 将子进程直接绑定到新桌面
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    // 可写为 L"WinSta0\\MyIsolatedDesktop" 或 L"MyIsolatedDesktop"（同一窗口站下）
    si.lpDesktop = const_cast<LPWSTR>(L"WinSta0\\MyIsolatedDesktop");

    PROCESS_INFORMATION pi{};
    wchar_t cmdLine[] = L"notepad.exe";
    if (!CreateProcessW(nullptr, cmdLine, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        CloseDesktop(hNewDesk);
        return -2;
    }

    // 3. 如需让用户看到并交互（要求目标桌面位于 WinSta0 且拥有 DESKTOP_SWITCHDESKTOP）
    // HDESK hOldDesk = GetThreadDesktop(GetCurrentThreadId());
    // SwitchDesktop(hNewDesk);
    // ... 等待条件后切回：SwitchDesktop(hOldDesk);

    WaitForSingleObject(pi.hProcess, INFINITE);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseDesktop(hNewDesk);
    return 0;
}
```

### 4.2 若需新建窗口站（非交互隔离容器 / Sandbox 场景）

如果连窗口站也要隔离（例如服务或沙箱进程希望与 `WinSta0` 彻底隔离剪贴板、全局 Atom 表和桌面）：

1. 调用 `CreateWindowStationW(lpwinsta, CWF_CREATE_ONLY, WINSTA_ALL_ACCESS, lpsa)` 创建窗口站（注：若显式指定非空 `lpwinsta` 名称，Microsoft Learn 文档指出仅 Administrators 组成员可指定名称；传 `NULL` 或空字符串时系统会基于调用进程的登录会话 ID 自动生成名称）。
2. 保存原窗口站句柄（`GetProcessWindowStation()`），再调用 `SetProcessWindowStation(hNewWinSta)` 切换当前进程的窗口站上下文。
3. 调用 `CreateDesktopW` / `CreateDesktopExW` 在该新窗口站下新建桌面。
4. 通过 `STARTUPINFO.lpDesktop`（格式为 `"<WinStaName>\\<DesktopName>"`）启动子进程，或恢复原窗口站句柄后释放不需要的句柄。

### 4.3 常见陷阱与限制

1. **`SetThreadDesktop` 失败条件**：Microsoft Learn 明确指出，如果调用线程在**当前桌面上已经拥有任何窗口或 Windows Hook（`SetWindowsHookEx`）**，`SetThreadDesktop` 一定会失败（除非传入的正是当前桌面句柄）。因此应在**全新的工作线程**（尚未创建窗口/消息队列/Hook）中调用 `SetThreadDesktop`，或优先使用 `CreateProcessW` + `STARTUPINFO.lpDesktop`。
2. **`CloseDesktop` 限制**：不能关闭线程当前正在使用的桌面句柄，也不能关闭进程的初始桌面句柄；应先切回或待相关线程退出后再 `CloseDesktop`。
3. **桌面堆配额上限**：每个桌面对象都会消耗系统桌面堆（Microsoft Learn 指出系统桌面堆总量通常为 48 MB，具体分配由注册表 `HKLM\SYSTEM\CurrentControlSet\Control\Session Manager\SubSystems\Windows` 中的 `SharedSection` 控制）。频繁创建大量桌面或设置过大 `ulHeapSize` 而不关闭会导致 `CreateDesktop` 失败。
4. **Session 隔离与非交互会话**：处于 Session 0 的 Windows 服务默认运行在非交互式窗口站中，若直接调用 `CreateDesktop` 只会在服务的非交互式窗口站内创建桌面，用户桌面看不见，也无法 `SwitchDesktop`。

**来源：**
- *SetThreadDesktop function (winuser.h)*（Microsoft Learn）
- *CloseDesktop function (winuser.h)*（Microsoft Learn）：<https://learn.microsoft.com/ja-jp/windows/win32/api/winuser/nf-winuser-closedesktop>
- *SwitchDesktop function (winuser.h)*（Microsoft Learn）：<https://learn.microsoft.com/ja-jp/windows/win32/api/winuser/nf-winuser-switchdesktop>
- *CreateWindowStationW function (winuser.h)*（Microsoft Learn）
- *CreateDesktopW function (winuser.h)* Remarks 关于 `SharedSection` 与桌面堆限制（Microsoft Learn）

---

## 5. 底层系统调用与内核视角（Native / Win32k 层）

如果从 Windows NT 内核逆向与底层系统调用视角来看「新建桌面对象」：

1. **调用路径**：
   - 现代 Windows（Windows 10+）：`User32!CreateDesktopW` / `CreateDesktopExW` → `win32u!NtUserCreateDesktopEx` → `syscall`（Shadow SSDT）→ `win32k!NtUserCreateDesktopEx`（具体在 `win32kfull.sys` / `win32kbase.sys`）。
2. **`NtUserCreateDesktopEx` 系统调用原型（基于 `win32u.dll` / Wine 对应定义）**：
   ```c
   HDESK WINAPI NtUserCreateDesktopEx(
       POBJECT_ATTRIBUTES attr,
       PUNICODE_STRING    device,
       LPDEVMODEW         devmode,
       DWORD              flags,
       ACCESS_MASK        access,
       ULONG              heap_size
   );
   ```
   - `attr`（`OBJECT_ATTRIBUTES`）中携带桌面对象名 `ObjectName`、父窗口站/目录句柄 `RootDirectory` 及可选 `SecurityDescriptor`。
   - 内核 `win32k` 会依据 `ExDesktopObjectType` 创建受 Object Manager 管理的桌面对象、初始化会话空间桌面堆与安全上下文，并返回桌面句柄 `HDESK`。
3. **内核驱动侧的正确定位**：
   - `ExDesktopObjectType` 是内核导出变量（`POBJECT_TYPE *`，Windows 10 起可用），官方支持用法是传入 `ObRegisterCallbacks` 来监控或裁剪桌面句柄权限。
   - 由于桌面对象强绑定 Win32k 会话空间、GUI 线程转换（`PsConvertToGuiThread`）以及窗口站/桌面堆状态，Microsoft 并未向内核驱动提供公开的 `ZwCreateDesktop` / `IoCreateDesktop` 类创建接口。驱动场景若确实需要新建桌面，标准架构仍是由关联会话内的用户态辅助进程调用 `CreateDesktopW` / `CreateDesktopExW`。

**来源：**
- *ObRegisterCallbacks routine (wdm.h)*（Microsoft Learn）：`ExDesktopObjectType` 用途与版本要求。
- *Wine `win32u` `NtUserCreateDesktopEx` 定义*（WineHQ）：6 参数签名与 `win32u.dll` 对应关系。
- *Windows NT / Win32k 子系统架构参考*：`win32u.dll` 承载 `NtUser*` 存根并路由至 `win32k.sys` Shadow SSDT（而非 `ntdll.dll` / `ntoskrnl.exe`）。

---

## 6. 在新建桌面上启动 `explorer.exe` 与切换桌面

### 6.1 能否在新桌面上起一个 `explorer.exe`？

**可以，但与主桌面体验不同，且在 Windows 10 / 11 上有明显限制。**

微软官方工具 **Sysinternals Desktops** 即采用这一架构：用 `CreateDesktop` 创建最多 3 个额外桌面对象，并通过 `CreateProcess`（设置 `STARTUPINFO.lpDesktop` 为 `winsta0\<DesktopName>`）在每个桌面对象中各自启动一个独立的 `explorer.exe` 实例，从而提供各自的桌面环境、任务栏与开始菜单。

实际落地时的主要限制与常见问题：

1. **可能只打开普通文件夹窗口而非完整 Shell**：`explorer.exe` 同时承担桌面 Shell（`Shell_TrayWnd`）与文件管理器两种角色。在已有主 Shell 运行的会话中直接拉起 `explorer.exe`，若上下文不匹配或检测到现有 Shell，它可能仅打开一个文件夹窗口或向主 Shell 转发后退出；常见绕过尝试包括显式设置 `STARTUPINFO.lpDesktop = L"WinSta0\\<Name>"` 或通过 `explorer.exe /separate,...` 等方式处理。
2. **Windows 10 / 11 现代 Shell 组件限制**：现代任务栏、开始菜单与通知中心高度依赖 XAML / UWP 组件及 `sihost.exe`、`ctfmon.exe` 等伴生进程；在隔离桌面上直接拉起 `explorer.exe` 可能导致现代 UI 浮层异常、托盘图标缺失（Sysinternals Desktops 文档明确指出大多数托盘程序只会出现在第一个桌面的任务栏中）。
3. **窗口强绑定、不可跨桌面移动**：Windows 不提供将已创建窗口从一个桌面对象迁移到另一个桌面对象的 API。
4. **桌面对象清理困难**：正在被交互或仍有线程/窗口占用的桌面无法安全关闭，因此 Sysinternals Desktops 干脆不提供「关闭单个桌面」按钮，而是建议通过注销来清理环境。

**来源：**
- *Desktops - Sysinternals*（Microsoft Learn）：<https://learn.microsoft.com/en-us/sysinternals/downloads/desktops>

### 6.2 如何实现桌面切换（`SwitchDesktop` 与热键架构）

切换可见及接收输入焦点的桌面对象，使用的是 Win32 API **`SwitchDesktop`**：

```cpp
BOOL SwitchDesktop(
  [in] HDESK hDesktop
);
```

关键条件与语义：
- 调用方持有的 `hDesktop` 必须包含 **`DESKTOP_SWITCHDESKTOP` (`0x0100L`)** 权限。
- 目标桌面必须属于当前交互式窗口站 **`WinSta0`**（属于非交互/隐藏窗口站会失败）。
- 若当前系统正处于保护桌面（如 `Winlogon` 或 `ScreenSaver`），普通进程调用 `SwitchDesktop` 会因权限不足而失败（Access Denied）。
- 常用句柄来源：
  - `GetThreadDesktop(GetCurrentThreadId())`：获取当前线程关联桌面（例如切走前先保存默认桌面句柄；**该函数返回的句柄无需调用 `CloseDesktop`**）。
  - `OpenDesktopW(L"Default", 0, FALSE, DESKTOP_SWITCHDESKTOP)`：按名称打开已有桌面（用完需 `CloseDesktop`）。
  - `OpenInputDesktop(0, FALSE, DESKTOP_SWITCHDESKTOP)`：打开当前正接收用户输入的桌面（用完需 `CloseDesktop`）。

**「切过去之后怎么切回来」的关键架构（每桌面独立线程模型）：**

`SwitchDesktop` 只切换物理显示与输入目标，**不会把原桌面上的线程或消息循环迁移过去**；而 `RegisterHotKey` 虽然是全局热键，但 `WM_HOTKEY` 消息只会投递到**注册该热键的线程所在桌面的消息队列**。如果在 `Default` 桌面注册了热键，切到 `MyDesktop` 后该热键将无法触发。

因此标准的跨桌面热键切换模式是：

1. **为每个目标桌面创建一个专用工作线程**（在线程还未创建任何窗口、消息队列或 Hook 之前）。
2. 在该线程入口处立刻调用 `SetThreadDesktop(hTargetDesk)` 将线程绑定到对应桌面。
3. 在该线程内调用 `RegisterHotKey` 注册切换热键，并运行 `GetMessage` / `DispatchMessage` 消息循环。
4. 任意桌面上的线程收到 `WM_HOTKEY` 后，调用 `SwitchDesktop(hNextDesk)` 完成切换。

> **实验提醒**：在调试阶段建议先加上保底自动切回机制（例如切过去几秒后自动调用 `SwitchDesktop(hOriginalDesk)`），避免因热键线程未绑定成功而滞留在空白新桌面中。

**来源：**
- *SwitchDesktop function (winuser.h)*（Microsoft Learn）
- *OpenInputDesktop function (winuser.h)*（Microsoft Learn）
- *GetThreadDesktop function (winuser.h)*（Microsoft Learn）
- *SetThreadDesktop function (winuser.h)*（Microsoft Learn）
- *RegisterHotKey function (winuser.h)*（Microsoft Learn）
