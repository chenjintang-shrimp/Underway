module;
#include <Windows.h>
#include <cwctype>
#include <string>
#include <string_view>
#include <vector>

export module shell.desktop;
import shell.catalog;

export inline constexpr UINT WM_APP_TOGGLE_SPOTLIGHT = WM_APP + 1;

// Manages Win32 Desktop Shell registration on IsolatedDesktop (SetShellWindow,
// SetTaskmanWindow, RegisterShellHookWindow, SPI_SETWORKAREA) as well as the
// low-level Win-key tap hook and live window list.
export class DesktopShellController
{
public:
	void Attach(HWND desktopHwnd, HWND spotlightHwnd, bool registerAsShell);
	void Shutdown();

	void InstallWinKeyHook(HWND targetHwnd);
	void RemoveWinKeyHook();

	bool HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);
	void RefreshRunningWindows();

	bool IsShellRegistered() const { return shellRegistered_; }
	bool IsShellHookRegistered() const { return shellHookRegistered_; }
	bool HasActiveWindows() const { return !runningWindows_.empty(); }
	const std::vector<RunningWindowInfo>& RunningWindows() const { return runningWindows_; }
	bool IsExeRunning(std::wstring_view exePath) const;

private:
	HWND                           desktopHwnd_{nullptr};
	HWND                           spotlightHwnd_{nullptr};
	UINT                           shellHookMsg_{0};
	RECT                           savedWorkArea_{};
	bool                           workAreaModified_{false};
	bool                           shellRegistered_{false};
	bool                           shellHookRegistered_{false};
	std::vector<RunningWindowInfo> runningWindows_;
};

module :private;

namespace
{
HHOOK g_winHook       = nullptr;
HWND  g_hookTarget    = nullptr;
bool  g_winDown       = false;
bool  g_winChordUsed  = false;

LRESULT CALLBACK LowLevelKeyboardProc(int code, WPARAM wParam, LPARAM lParam)
{
	if (code == HC_ACTION && lParam)
	{
		const auto* kb      = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
		const bool  isWin   = kb->vkCode == VK_LWIN || kb->vkCode == VK_RWIN;
		const bool  isDown  = wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN;
		const bool  isUp    = wParam == WM_KEYUP || wParam == WM_SYSKEYUP;

		if (isWin)
		{
			if (isDown)
			{
				if (!g_winDown)
				{
					g_winDown      = true;
					g_winChordUsed = false;
				}
			}
			else if (isUp && g_winDown)
			{
				const bool pureTap = !g_winChordUsed;
				g_winDown          = false;
				g_winChordUsed     = false;
				if (pureTap && g_hookTarget)
					PostMessageW(g_hookTarget, WM_APP_TOGGLE_SPOTLIGHT, 0, 0);
			}
		}
		else if (g_winDown && isDown)
		{
			g_winChordUsed = true;
		}
	}
	return CallNextHookEx(nullptr, code, wParam, lParam);
}

std::wstring QueryProcessExePath(HWND hwnd)
{
	DWORD pid = 0;
	GetWindowThreadProcessId(hwnd, &pid);
	if (!pid) return {};
	HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (!proc) return {};
	wchar_t buf[32768]{};
	DWORD   size = static_cast<DWORD>(std::size(buf));
	std::wstring result;
	if (QueryFullProcessImageNameW(proc, 0, buf, &size))
		result.assign(buf, size);
	CloseHandle(proc);
	return result;
}

bool EqualsPathCI(std::wstring_view a, std::wstring_view b)
{
	if (a.size() != b.size()) return false;
	for (size_t i = 0; i < a.size(); ++i)
	{
		if (std::towlower(a[i]) != std::towlower(b[i])) return false;
	}
	return true;
}

struct EnumContext
{
	HWND                           desktopHwnd;
	HWND                           spotlightHwnd;
	HWND                           fgHwnd;
	std::vector<RunningWindowInfo>* out;
};

BOOL CALLBACK EnumTopWindowProc(HWND hwnd, LPARAM lParam)
{
	auto* ctx = reinterpret_cast<EnumContext*>(lParam);
	if (!ctx || hwnd == ctx->desktopHwnd || hwnd == ctx->spotlightHwnd) return TRUE;
	if (!IsWindowVisible(hwnd)) return TRUE;

	LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
	if ((exStyle & WS_EX_TOOLWINDOW) && !(exStyle & WS_EX_APPWINDOW)) return TRUE;
	if (GetWindow(hwnd, GW_OWNER) && !(exStyle & WS_EX_APPWINDOW)) return TRUE;

	int len = GetWindowTextLengthW(hwnd);
	if (len <= 0) return TRUE;
	std::wstring title(static_cast<size_t>(len) + 1, L'\0');
	int copied = GetWindowTextW(hwnd, title.data(), static_cast<int>(title.size()));
	if (copied <= 0) return TRUE;
	title.resize(static_cast<size_t>(copied));

	RunningWindowInfo info{};
	info.hwnd    = hwnd;
	info.title   = std::move(title);
	info.exePath = QueryProcessExePath(hwnd);
	info.active  = (hwnd == ctx->fgHwnd);
	ctx->out->push_back(std::move(info));
	return TRUE;
}
} // namespace

void DesktopShellController::Attach(HWND desktopHwnd, HWND spotlightHwnd, bool registerAsShell)
{
	desktopHwnd_   = desktopHwnd;
	spotlightHwnd_ = spotlightHwnd;
	shellHookMsg_  = RegisterWindowMessageW(L"SHELLHOOK");

	if (desktopHwnd_)
		shellHookRegistered_ = RegisterShellHookWindow(desktopHwnd_) != FALSE;

	if (registerAsShell && desktopHwnd_)
	{
		using SetWindowFn = BOOL(WINAPI*)(HWND);
		HMODULE user32 = GetModuleHandleW(L"user32.dll");
		if (user32)
		{
			auto setShell   = reinterpret_cast<SetWindowFn>(GetProcAddress(user32, "SetShellWindow"));
			auto setTaskman = reinterpret_cast<SetWindowFn>(GetProcAddress(user32, "SetTaskmanWindow"));
			if (setShell && setShell(desktopHwnd_))
				shellRegistered_ = true;
			if (setTaskman)
				setTaskman(desktopHwnd_);
		}

		if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &savedWorkArea_, 0))
		{
			UINT dpi = GetDpiForWindow(desktopHwnd_);
			int  panelPx = MulDiv(32, static_cast<int>(dpi ? dpi : 96), 96);
			RECT work{
				0,
				panelPx,
				GetSystemMetrics(SM_CXSCREEN),
				GetSystemMetrics(SM_CYSCREEN),
			};
			if (SystemParametersInfoW(SPI_SETWORKAREA, 0, &work, 0))
				workAreaModified_ = true;
		}
	}

	RefreshRunningWindows();
}

void DesktopShellController::Shutdown()
{
	RemoveWinKeyHook();
	if (workAreaModified_)
	{
		SystemParametersInfoW(SPI_SETWORKAREA, 0, &savedWorkArea_, 0);
		workAreaModified_ = false;
	}
	if (shellHookRegistered_ && desktopHwnd_)
	{
		DeregisterShellHookWindow(desktopHwnd_);
		shellHookRegistered_ = false;
	}
	if (shellRegistered_)
	{
		using SetWindowFn = BOOL(WINAPI*)(HWND);
		if (HMODULE user32 = GetModuleHandleW(L"user32.dll"))
		{
			if (auto setTaskman = reinterpret_cast<SetWindowFn>(GetProcAddress(user32, "SetTaskmanWindow")))
				setTaskman(nullptr);
			if (auto setShell = reinterpret_cast<SetWindowFn>(GetProcAddress(user32, "SetShellWindow")))
			{
				if (GetShellWindow() == desktopHwnd_) setShell(nullptr);
			}
		}
		shellRegistered_ = false;
	}
}

void DesktopShellController::InstallWinKeyHook(HWND targetHwnd)
{
	RemoveWinKeyHook();
	g_hookTarget   = targetHwnd;
	g_winDown      = false;
	g_winChordUsed = false;
	g_winHook      = SetWindowsHookExW(WH_KEYBOARD_LL, LowLevelKeyboardProc, GetModuleHandleW(nullptr), 0);
}

void DesktopShellController::RemoveWinKeyHook()
{
	if (g_winHook)
	{
		UnhookWindowsHookEx(g_winHook);
		g_winHook = nullptr;
	}
	g_hookTarget   = nullptr;
	g_winDown      = false;
	g_winChordUsed = false;
}

bool DesktopShellController::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam)
{
	if (!shellHookMsg_ || msg != shellHookMsg_) return false;

	switch (wParam)
	{
		case HSHELL_WINDOWCREATED:
		case HSHELL_WINDOWDESTROYED:
		case HSHELL_WINDOWACTIVATED:
		case HSHELL_RUDEAPPACTIVATED:
		case HSHELL_REDRAW:
			RefreshRunningWindows();
			return true;
		default:
			return false;
	}
}

void DesktopShellController::RefreshRunningWindows()
{
	runningWindows_.clear();
	EnumContext ctx{desktopHwnd_, spotlightHwnd_, GetForegroundWindow(), &runningWindows_};
	EnumWindows(EnumTopWindowProc, reinterpret_cast<LPARAM>(&ctx));
}

bool DesktopShellController::IsExeRunning(std::wstring_view exePath) const
{
	if (exePath.empty()) return false;
	for (const auto& w : runningWindows_)
	{
		if (EqualsPathCI(w.exePath, exePath)) return true;
	}
	return false;
}
