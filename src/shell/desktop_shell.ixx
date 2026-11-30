module;
#include <Windows.h>
#include <functional>
#include <algorithm>
#include <dwmapi.h>
#include <cwctype>
#include <string>
#include <string_view>
#include <vector>

export module shell.desktop;
import shell.catalog;
import shell.apps;
import shell.dash_model;

export inline constexpr UINT WM_APP_TOGGLE_SPOTLIGHT = WM_APP + 1;
// Posted to the dash window by the low-level mouse hook: wParam = 1 when the
// cursor enters the bottom-most 2px screen edge strip, 0 when it leaves.
export inline constexpr UINT WM_APP_DASH_EDGE_STATE  = WM_APP + 2;
// Posted to the desktop host window (coalesced) whenever a tracked WinEvent
// signals that the window list or window geometry may have changed.
export inline constexpr UINT WM_APP_WINDOWS_CHANGED  = WM_APP + 3;
// Posted to the panel window by the low-level mouse hook when the wheel
// spins inside the status capsule; wParam's low word is the signed detent
// count. The hook swallows the original event, so the panel's own
// WM_MOUSEWHEEL fallback can never double-fire.
export inline constexpr UINT WM_APP_PANEL_WHEEL      = WM_APP + 22;

// Manages Win32 Desktop Shell registration on IsolatedDesktop (SetShellWindow,
// SetTaskmanWindow, RegisterShellHookWindow, SPI_SETWORKAREA), the low-level
// Win-key tap hook, the bottom-edge mouse probe feeding #dash peeking, the
// WinEvent geometry tracker and the live window list.
export class DesktopShellController
{
public:
	void Attach(HWND desktopHwnd, bool registerAsShell);

	// Transitional overload kept while the shell host migrates to the
	// registration model: equivalent to Attach + RegisterOwnWindow for the
	// two historical chrome windows.
	void Attach(HWND desktopHwnd, HWND spotlightHwnd, HWND dashHwnd, bool registerAsShell)
	{
		Attach(desktopHwnd, registerAsShell);
		RegisterOwnWindow(spotlightHwnd);
		RegisterOwnWindow(dashHwnd);
	}

	// The floating shell chrome (spotlight/dash/panel/quick settings/osd/
	// tooltip/menu) must never appear in the running-window list nor block
	// Intellihide. Registration replaces the old fixed hwnd triple; tool
	// windows are already skipped by style, this is the explicit guarantee.
	void RegisterOwnWindow(HWND hwnd);
	void UnregisterOwnWindow(HWND hwnd);

	void Shutdown();

	// Installs both low-level hooks: the Win-key tap targeting keyboardTarget
	// (Spotlight toggle) and the bottom-edge mouse probe targeting dashHwnd.
	void InstallInputHooks(HWND keyboardTarget, HWND dashHwnd);
	void RemoveInputHooks();

	bool HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);
	void RefreshRunningWindows();

	bool IsShellRegistered() const { return shellRegistered_; }
	bool IsShellHookRegistered() const { return shellHookRegistered_; }
	bool HasActiveWindows() const { return !runningWindows_.empty(); }
	const std::vector<RunningWindowInfo>& RunningWindows() const { return runningWindows_; }
	bool IsExeRunning(std::wstring_view exePath) const;

	// True when any visible, non-minimized window intersects the given
	// screen-pixel rectangle — the Intellihide obstruction primitive.
	bool IsRectObstructed(const RECT& zonePx) const;

	// Best-matching live window for a catalog entry: exact executable path
	// first, then same-filename, then the conhost disambiguation (PowerShell
	// windows are title-matched so cmd-hosted terminals never steal them).
	HWND FindRunningWindow(const AppItem& item) const;

	// Replaces the live list wholesale — WIC selftests use this to render
	// deterministic running-dot state without any real windows on screen.
	void SetRunningWindowsForTesting(std::vector<RunningWindowInfo> windows)
	{
		runningWindows_ = std::move(windows);
	}

	// WinEvent hook callback entry point (single-controller-per-process).
	void NotifyWindowsChanged();

	// Feed for the status-capsule wheel hook: the panel pushes its capsule
	// screen-pixel rect on every layout so the LL hook hit-tests precisely.
	void SetPanelStatusPillRectPx(const RECT& rectPx);
	void SetPanelHookTarget(HWND panelHwnd);

	// Volume-key channel: shell-hook APPCOMMAND delivery forwards the raw
	// app command id (APPCOMMAND_VOLUME_UP/DOWN/MUTE) into this callback.
	void SetAppCommandCallback(std::function<void(int)> cb) { appCommandCb_ = std::move(cb); }

	// Latest foreground window not belonging to this shell — the IME toggle
	// target. nullptr when no such window exists.
	HWND LastNonShellForeground() const { return lastNonShellFgHwnd_; }

private:
	HWND                           desktopHwnd_{nullptr};
	UINT                           shellHookMsg_{0};
	bool                           shellRegistered_{false};
	bool                           shellHookRegistered_{false};
	bool                           eventPostPending_{false};
	HWINEVENTHOOK                  fgHook_{nullptr};
	HWINEVENTHOOK                  shellStateHook_{nullptr};
	HWINEVENTHOOK                  locationHook_{nullptr};
	std::vector<RunningWindowInfo> runningWindows_;
	std::vector<HWND>              ownWindows_;
	HWND                           lastNonShellFgHwnd_{nullptr};
	std::function<void(int)>       appCommandCb_;
};

module :private;

namespace
{
HHOOK g_winHook       = nullptr;
HWND  g_hookTarget    = nullptr;
bool  g_winDown       = false;
bool  g_winChordUsed  = false;

HHOOK g_mouseHook     = nullptr;

// Status-capsule wheel route: the panel pushes its exact screen-pixel rect
// on every layout; the hook swallows wheel events inside it and re-posts
// them as WM_APP_PANEL_WHEEL so the NOACTIVATE panel never depends on the
// hover-scroll system setting. Same thread as the UI pump: plain globals.
HWND g_panelTarget = nullptr;
RECT g_statusPillPx{0, 0, 0, 0};
HWND  g_dashTarget    = nullptr;
bool  g_inBottomEdge  = false;

DesktopShellController* g_controller = nullptr;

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

// Bottom-edge probe: every mouse move is classified against the bottom 2px
// strip of the primary screen; only threshold crossings are posted so the
// dash window sees clean enter/leave edges for its 90ms dwell state machine.
LRESULT CALLBACK LowLevelMouseProc(int code, WPARAM wParam, LPARAM lParam)
{
	if (code == HC_ACTION && wParam == WM_MOUSEWHEEL && lParam)
	{
		const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
		if (g_panelTarget &&
			ms->pt.x >= g_statusPillPx.left && ms->pt.x < g_statusPillPx.right &&
			ms->pt.y >= g_statusPillPx.top && ms->pt.y < g_statusPillPx.bottom)
		{
			const short detents = static_cast<short>(HIWORD(ms->mouseData)) / WHEEL_DELTA;
			PostMessageW(g_panelTarget, WM_APP_PANEL_WHEEL, static_cast<WPARAM>(detents), 0);
			return 1; // swallowed — the panel's WM_MOUSEWHEEL fallback never double-fires
		}
	}
	if (code == HC_ACTION && wParam == WM_MOUSEMOVE && lParam)
	{
		const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
		const int   screenBottom = GetSystemMetrics(SM_CYSCREEN);
		const bool  inside       = ms->pt.y >= screenBottom - 3;
		if (inside != g_inBottomEdge)
		{
			g_inBottomEdge = inside;
			if (g_dashTarget)
				PostMessageW(g_dashTarget, WM_APP_DASH_EDGE_STATE, inside ? 1 : 0, 0);
		}
	}
	return CallNextHookEx(nullptr, code, wParam, lParam);
}

void CALLBACK WinEventProc(
	HWINEVENTHOOK, DWORD event, HWND hwnd,
	LONG idObject, LONG idChild, DWORD, DWORD)
{
	if (!hwnd) return;
	// Only top-level window geometry/lifecycle is relevant; child object
	// location changes inside windows must not spam the refresh path.
	if (event == EVENT_OBJECT_LOCATIONCHANGE && (idObject != OBJID_WINDOW || idChild != CHILDID_SELF))
		return;
	if (idObject != OBJID_WINDOW && event == EVENT_OBJECT_LOCATIONCHANGE)
		return;
	if (g_controller)
		g_controller->NotifyWindowsChanged();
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


// The extended frame bounds are the actually visible window rectangle
// (excluding the invisible DWM resize borders); obstructed-area detection
// against plain GetWindowRect would over-hide the dash by ~8px per side.
RECT QueryWindowFrameRect(HWND hwnd)
{
	RECT rc{};
	if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc))))
		return rc;
	GetWindowRect(hwnd, &rc);
	return rc;
}

struct EnumContext
{
	HWND                           desktopHwnd;
	const std::vector<HWND>*       ownWindows;
	HWND                           fgHwnd;
	std::vector<RunningWindowInfo>* out;
};

BOOL CALLBACK EnumTopWindowProc(HWND hwnd, LPARAM lParam)
{
	auto* ctx = reinterpret_cast<EnumContext*>(lParam);
	if (!ctx || hwnd == ctx->desktopHwnd) return TRUE;
	if (ctx->ownWindows &&
		std::find(ctx->ownWindows->begin(), ctx->ownWindows->end(), hwnd) != ctx->ownWindows->end())
		return TRUE;
	if (!IsWindowVisible(hwnd)) return TRUE;

	// Cloaked windows (suspended UWP, shell infrastructure) are invisible to
	// the user: they must neither obstruct the dock nor appear as switchable.
	BOOL cloaked = FALSE;
	DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
	if (cloaked) return TRUE;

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
	info.hwnd      = hwnd;
	info.title     = std::move(title);
	info.exePath   = QueryProcessExePath(hwnd);
	info.boundsPx  = QueryWindowFrameRect(hwnd);
	info.active    = (hwnd == ctx->fgHwnd);
	info.minimized = IsIconic(hwnd) != FALSE;
	ctx->out->push_back(std::move(info));
	return TRUE;
}
} // namespace

void DesktopShellController::Attach(HWND desktopHwnd, bool registerAsShell)
{
	desktopHwnd_   = desktopHwnd;
	shellHookMsg_  = RegisterWindowMessageW(L"SHELLHOOK");
	if (desktopHwnd_) RegisterOwnWindow(desktopHwnd);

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
	}

	// Live geometry tracking: foreground switches, capture/move/minimize
	// lifecycle and raw location changes. OUTOFCONTEXT keeps everything on
	// this thread; SKIPOWNPROCESS filters out the shell's own windows.
	g_controller     = this;
	const DWORD hookFlags = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;
	fgHook_ = SetWinEventHook(
		EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
		nullptr, WinEventProc, 0, 0, hookFlags);
	shellStateHook_ = SetWinEventHook(
		EVENT_SYSTEM_CAPTURESTART, EVENT_SYSTEM_MINIMIZEEND,
		nullptr, WinEventProc, 0, 0, hookFlags);
	locationHook_ = SetWinEventHook(
		EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE,
		nullptr, WinEventProc, 0, 0, hookFlags);

	RefreshRunningWindows();
}

void DesktopShellController::RegisterOwnWindow(HWND hwnd)
{
	if (!hwnd) return;
	if (std::find(ownWindows_.begin(), ownWindows_.end(), hwnd) == ownWindows_.end())
		ownWindows_.push_back(hwnd);
}

void DesktopShellController::UnregisterOwnWindow(HWND hwnd)
{
	ownWindows_.erase(std::remove(ownWindows_.begin(), ownWindows_.end(), hwnd), ownWindows_.end());
}

void DesktopShellController::SetPanelStatusPillRectPx(const RECT& rectPx)
{
	g_statusPillPx = rectPx;
}

void DesktopShellController::SetPanelHookTarget(HWND panelHwnd)
{
	g_panelTarget = panelHwnd;
}

void DesktopShellController::Shutdown()
{
	RemoveInputHooks();
	if (fgHook_)         { UnhookWinEvent(fgHook_);         fgHook_ = nullptr; }
	if (shellStateHook_) { UnhookWinEvent(shellStateHook_); shellStateHook_ = nullptr; }
	if (locationHook_)   { UnhookWinEvent(locationHook_);   locationHook_ = nullptr; }
	if (g_controller == this) g_controller = nullptr;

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

void DesktopShellController::InstallInputHooks(HWND keyboardTarget, HWND dashHwnd)
{
	RemoveInputHooks();
	g_hookTarget   = keyboardTarget;
	g_winDown      = false;
	g_winChordUsed = false;
	g_winHook      = SetWindowsHookExW(WH_KEYBOARD_LL, LowLevelKeyboardProc, GetModuleHandleW(nullptr), 0);

	g_dashTarget   = dashHwnd;
	g_inBottomEdge = false;
	if (dashHwnd)
		g_mouseHook = SetWindowsHookExW(WH_MOUSE_LL, LowLevelMouseProc, GetModuleHandleW(nullptr), 0);
}

void DesktopShellController::RemoveInputHooks()
{
	if (g_winHook)
	{
		UnhookWindowsHookEx(g_winHook);
		g_winHook = nullptr;
	}
	if (g_mouseHook)
	{
		UnhookWindowsHookEx(g_mouseHook);
		g_mouseHook = nullptr;
	}
	g_hookTarget   = nullptr;
	g_dashTarget   = nullptr;
	// NOTE: g_panelTarget/g_statusPillPx survive hook reinstalls — they track
	// the panel window's lifetime, not the hook's; Shutdown tears the whole
	// controller down anyway.
	g_winDown      = false;
	g_winChordUsed = false;
	g_inBottomEdge = false;
}

void DesktopShellController::NotifyWindowsChanged()
{
	if (!desktopHwnd_ || eventPostPending_) return;
	eventPostPending_ = true;
	PostMessageW(desktopHwnd_, WM_APP_WINDOWS_CHANGED, 0, 0);
}

bool DesktopShellController::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam)
{
	if (msg == WM_APP_WINDOWS_CHANGED)
	{
		// Coalesced refresh: several WinEvents collapse into one enumeration
		// because eventPostPending_ is only cleared here, on message retrieval.
		eventPostPending_ = false;
		RefreshRunningWindows();
		return true;
	}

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
		case HSHELL_APPCOMMAND:
			// On the isolated desktop there is no explorer to consume media
			// keys: unhandled WM_APPCOMMAND chains land here instead.
			if (appCommandCb_) appCommandCb_(static_cast<int>(lParam));
			return true;
		default:
			return false;
	}
}

void DesktopShellController::RefreshRunningWindows()
{
	runningWindows_.clear();
	EnumContext ctx{desktopHwnd_, &ownWindows_, GetForegroundWindow(), &runningWindows_};
	EnumWindows(EnumTopWindowProc, reinterpret_cast<LPARAM>(&ctx));

	// Foreground memory: only windows outside the shell's own chrome count
	// as IME-toggle targets; the probe is refreshed with the same cadence.
	if (HWND fg = GetForegroundWindow())
	{
		if (fg != desktopHwnd_ &&
			std::find(ownWindows_.begin(), ownWindows_.end(), fg) == ownWindows_.end())
			lastNonShellFgHwnd_ = fg;
	}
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

bool DesktopShellController::IsRectObstructed(const RECT& zonePx) const
{
	for (const auto& w : runningWindows_)
	{
		if (w.minimized) continue;
		RECT dummy{};
		if (IntersectRect(&dummy, &w.boundsPx, &zonePx)) return true;
	}
	return false;
}

HWND DesktopShellController::FindRunningWindow(const AppItem& item) const
{
	if (item.exePath.empty()) return nullptr;

	HWND best      = nullptr;
	int  bestScore = -1;
	for (const auto& w : runningWindows_)
	{
		const int base = ScoreWindowForPinned(w.exePath, w.title, item.exePath, item.useConhost, item.useBestTerminal);
		if (base <= 0) continue;

		const int score = base + (w.active ? 10 : 0) + (!w.minimized ? 5 : 0);
		if (score > bestScore)
		{
			bestScore = score;
			best      = w.hwnd;
		}
	}
	return best;
}
