//
// Created by jimmy on 2026/11/27.
//
#include <Windows.h>
#include <windowsx.h>
#include <d2d1.h>
#include <dwmapi.h>
#include <wincodec.h>
#include <wrl/client.h>
#include "../common/resource.h"
#include "../common/session_ipc.hpp"
#include <algorithm>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

import shell.layout;
import shell.color;
import shell.d2d;
import shell.anim;
import shell.ui;
import shell.apps;
import shell.catalog;
import shell.desktop;
import shell.spotlight;
import shell.dash;
import shell.dash_model;
import shell.sys_status;
import shell.panel;
import shell.quick_settings;
import shell.osd;
import shell.popup_menu;
import shell.window_mgr;
import shell.alt_tab;
import shell.tray_wire;
import shell.tray_host;
import shell.tray_overflow;
import shell.ime_model;
import shell.ime_service;
import shell.ime_osd;

// Push-driven IME state updates: ImeService posts this to the shell host
// window whenever the TSF/InputSwitch snapshot actually changed.
static constexpr UINT WM_APP_IME_CHANGED = WM_APP + 23;

struct AppState
{
	D2DContext             d2d;
	Animator               anim;
	FrameClock             clock;
	UiInput                input;
	AppCatalog             catalog;
	DesktopShellController desktopShell;
	SpotlightWindow        spotlight;
	DashWindow             dash;
	SystemStatusService    systemStatus;
	PanelWindow            panel;
	QuickSettingsWindow    quickSettings;
	OsdWindow              osd;
	WindowManager          windowMgr;
	AltTabWindow           altTab;
	TrayHost               trayHost;
	TrayOverflowWindow     trayOverflow;
	ImeService             imeService;
	PopupMenuWindow        imeMenu;
	TooltipWindow          panelTooltip;
	ImeSwitcherOsdWindow   imeOsd;
	HANDLE                 hBackEvent              = nullptr;
	HANDLE                 hSuspendEvent           = nullptr;
	HANDLE                 hResumedEvent           = nullptr;
	HANDLE                 hExitRequestEvent       = nullptr;
	bool                   suspendHotkeyRegistered = false;
	int                    hovered                 = -1;
	int                    wallpaperIndex          = 0;
	int                    wallpaperFrom           = 0;
	WORD                   lastMinute              = 0xFFFF;
	bool                   trackingMouse           = false;
	bool                   pinBottom               = false;
	bool                   takeoverKeys            = false;
};

static AppState *g_AppState   = nullptr;
static bool      g_ForceD2D10 = false;

// GNOME 48 input-source dropdown anchored on the panel's IME capsule.
// Returns false when nothing could be shown (no sources AND no mode toggle
// is still rendered as the disabled placeholder row, so this practically
// means "the window itself refused").
static bool ShowImeDropdown()
{
	if (!g_AppState) return false;
	const ImeSnapshot          snap  = g_AppState->imeService.Snapshot();
	std::vector<PopupMenuItem> items = BuildImeDropdownMenuItems(snap);
	const RECT                 pill  = g_AppState->panel.ImePillScreenRectPx();
	const int                  cx    = (pill.left + pill.right) / 2;
	// Anchored at the pill's bottom edge: the flip logic inside
	// ComputePopupMenuWindowRect drops the card just below the 32 DIP bar.
	g_AppState->imeMenu.Show(std::move(items), cx, pill.bottom);
	const bool open = g_AppState->imeMenu.IsVisible();
	g_AppState->panel.SetImeMenuOpen(open);
	return open;
}

static void InitCatalog(AppCatalog &catalog)
{
	catalog.AddSource(std::make_unique<PinnedDefaultsSource>());
	catalog.AddSource(std::make_unique<StartMenuAppSource>());
	catalog.AddSource(std::make_unique<CustomAppSource>());
	catalog.Reload();
}

static std::filesystem::path WallpaperConfigPath()
{
	wchar_t local[32768]{};
	DWORD   n = GetEnvironmentVariableW(
		L"LOCALAPPDATA",
		local,
		static_cast<DWORD>(std::size(local)));
	if (!n || n >= std::size(local)) return {};
	return std::filesystem::path(local) / L"Underway" / L"wallpaper.cfg";
}

static constexpr int kWallpaperCount = 4;

static int LoadWallpaperIndex()
{
	auto path = WallpaperConfigPath();
	if (path.empty()) return 0;
	std::ifstream in(path);
	int           idx = 0;
	if (in >> idx && idx >= 0 && idx < kWallpaperCount) return idx;
	return 0;
}

static void SaveWallpaperIndex(int idx)
{
	auto path = WallpaperConfigPath();
	if (path.empty()) return;
	std::error_code ec;
	std::filesystem::create_directories(path.parent_path(), ec);
	std::ofstream out(path, std::ios::trunc);
	if (out) out << idx << '\n';
}

static void ToggleWallpaper(HWND hwnd)
{
	if (!g_AppState) return;
	g_AppState->anim.RestartTween(AnimId::Make("wallpaper.fade", 0), 0.f);
	g_AppState->wallpaperIndex = (g_AppState->wallpaperIndex + 1) % kWallpaperCount;
	SaveWallpaperIndex(g_AppState->wallpaperIndex);
	InvalidateRect(hwnd, nullptr, FALSE);
}

// The wallpaper surface no longer owns the panel geometry — the top bar is
// an independent window. `topBar` remains only so the wallpaper scrim knows
// which strip the panel covers.
struct ShellLayout
{
	Rect screen;
	Rect topBar;
};

static ShellLayout MakeLayout(float pixelWidth, float pixelHeight, float dpi)
{
	float       scale = 96.f / (dpi > 0.f ? dpi : 96.f);
	ShellLayout L{};
	L.screen  = Rect::FromSize(pixelWidth * scale, pixelHeight * scale);
	Rect work = L.screen;
	L.topBar  = work.TakeTop(32.f);
	return L;
}

static ShellLayout MakeLayout(HWND hwnd)
{
	RECT client{};
	GetClientRect(hwnd, &client);
	return MakeLayout(
		static_cast<float>(client.right),
		static_cast<float>(client.bottom),
		static_cast<float>(GetDpiForWindow(hwnd)));
}


static bool SystemAnimationsEnabled()
{
	BOOL enabled = TRUE;
	SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0);
	return enabled != FALSE;
}

// --- suspend/resume session wiring -----------------------------------------
//
// The toggle hotkey table is shared across the whole window station, so the
// shell registers the chord ONLY while it owns the isolated desktop and the
// launcher registers it while suspended on the default desktop. The launcher
// flips ownership through the IPC events opened in WM_CREATE; running the
// shell standalone (plain debugging) leaves every handle null and the whole
// pipeline degrades to no-ops.

static constexpr int kHotkeySuspendId = 3;

static void RegisterSuspendHotKey(HWND hwnd)
{
	if (!g_AppState || !g_AppState->hSuspendEvent || g_AppState->suspendHotkeyRegistered)
		return;
	g_AppState->suspendHotkeyRegistered =
			RegisterHotKey(
				hwnd,
				kHotkeySuspendId,
				underway::ipc::kToggleModifiers,
				underway::ipc::kToggleVk) != FALSE;
	if (!g_AppState->suspendHotkeyRegistered)
		LogShellDiagnostic(L"suspend hotkey registration failed");
}

static void UnregisterSuspendHotKey(HWND hwnd)
{
	if (!g_AppState || !g_AppState->suspendHotkeyRegistered)
		return;
	UnregisterHotKey(hwnd, kHotkeySuspendId);
	g_AppState->suspendHotkeyRegistered = false;
}

static void TriggerSuspend(HWND hwnd)
{
	if (!g_AppState || !g_AppState->hSuspendEvent)
		return;
	// Hide the overlay before the screenshot-worthy transition, then release
	// the hotkey slot BEFORE signaling so the launcher can register the same
	// chord on the default desktop without a collision window.
	if (g_AppState->altTab.IsActive())
		g_AppState->altTab.Cancel();
	if (g_AppState->imeOsd.IsActive())
		g_AppState->imeOsd.Cancel();
	if (g_AppState->imeMenu.IsVisible())
		g_AppState->imeMenu.Hide();
	if (g_AppState->trayOverflow.IsVisible())
	{
		g_AppState->trayOverflow.Hide();
		g_AppState->panel.SetTrayOverflowOpen(false);
	}
	if (g_AppState->spotlight.IsVisible())
		g_AppState->spotlight.Hide(false);
	// A suspended session must never resume with a phantom switcher session
	// behind it: the Win modifier bookkeeping lives in the keyboard hook.
	g_AppState->desktopShell.ForceResetImeSwitchHookState();
	g_AppState->desktopShell.ForceResetAltTabHookState();
	UnregisterSuspendHotKey(hwnd);
	SetEvent(g_AppState->hSuspendEvent);
}

static void HandleResumedFromDefault(HWND hwnd)
{
	if (!g_AppState)
		return;
	RegisterSuspendHotKey(hwnd);
	g_AppState->desktopShell.RefreshRunningWindows();
	g_AppState->dash.OnWindowsChanged();
	if (g_AppState->pinBottom && !GetForegroundWindow() && !g_AppState->spotlight.
		IsVisible())
		SetForegroundWindow(hwnd);
	InvalidateRect(hwnd, nullptr, FALSE);
}

// Non-blocking drain of the two shell-side session events. Called at the top
// of every animated frame and after every idle wait so a resume or a graceful
// exit request is never queued behind rendering work.
static void PollSessionEvents(HWND hwnd)
{
	if (!g_AppState)
		return;
	if (g_AppState->hResumedEvent
		&& WaitForSingleObject(g_AppState->hResumedEvent, 0) == WAIT_OBJECT_0)
		HandleResumedFromDefault(hwnd);
	if (g_AppState->hExitRequestEvent
		&& WaitForSingleObject(g_AppState->hExitRequestEvent, 0) == WAIT_OBJECT_0)
		PostMessageW(hwnd, WM_CLOSE, 0, 0);
}


static void RenderShellFrame(HWND hwnd)
{
	auto &state = *g_AppState;
	auto &d2d   = state.d2d;

	const float dt = state.clock.Tick();
	state.anim.BeginFrame(dt);

	RECT  rc{0, 0, 1707, 1067};
	float frameDpi = 96.f;
	if (hwnd)
	{
		GetClientRect(hwnd, &rc);
		frameDpi = static_cast<float>(GetDpiForWindow(hwnd));
	}

	if (d2d.BeginFrame(hwnd))
	{
		auto layout = MakeLayout(
			static_cast<float>(rc.right - rc.left),
			static_cast<float>(rc.bottom - rc.top),
			frameDpi);
		UiContext ui{d2d, state.anim, state.input};

		// 1. Embedded SVG desktop wallpaper + gradient scrim
		d2d.Clear(Gnome::kOverviewBg);
		Rect workArea{
			0.f,
			layout.topBar.Bottom(),
			layout.screen.w,
			(std::max)(0.f, layout.screen.h - layout.topBar.h)
		};
		static constexpr UINT kWallpaperIds[kWallpaperCount] = {
			IDR_WALLPAPER_MOSAIC,
			IDR_WALLPAPER_PRISMS,
			IDR_WALLPAPER_LCD,
			IDR_WALLPAPER_BLOBS,
		};
		static constexpr float kWallpaperScrim[kWallpaperCount] = {
			0.22f,
			0.16f,
			0.12f,
			0.14f
		};
		int wIdx = (std::clamp)(state.wallpaperIndex, 0, kWallpaperCount - 1);

		float fade = state.anim.TweenFloat(
			AnimId::Make("wallpaper.fade", 0),
			1.f,
			0.32f,
			ease::InOutCubic);
		int from = (std::clamp)(state.wallpaperFrom, 0, kWallpaperCount - 1);
		if (fade >= 0.999f || from == wIdx)
		{
			state.wallpaperFrom = wIdx;
			d2d.DrawSvgWallpaperCover(workArea, kWallpaperIds[wIdx]);
		}
		else
		{
			d2d.DrawSvgWallpaperCover(workArea, kWallpaperIds[from], 1.f);
			d2d.DrawSvgWallpaperCover(workArea, kWallpaperIds[wIdx], fade);
		}

		{
			const float    s = kWallpaperScrim[wIdx];
			LinearGradient scrim{};
			scrim.x0    = 0.f;
			scrim.y0    = 0.f;
			scrim.x1    = 0.f;
			scrim.y1    = 1.f;
			scrim.stops = {
				{0.00f, Color::FromHex(0x0E121B, (std::min)(1.f, s * 2.2f))},
				{0.30f, Color::FromHex(0x0E121B, s * 0.7f)},
				{0.72f, Color::FromHex(0x0E121B, s * 0.8f)},
				{1.00f, Color::FromHex(0x0E121B, (std::min)(1.f, s * 2.6f))},
			};
			d2d.FillRect(workArea, Paint{scrim});
		}

		// 2. #panel — only inside the WIC selftest. Live, the top bar is the
		// independent PanelWindow floating over this wallpaper surface.
		if (!hwnd)
		{
			d2d.FillRect(layout.topBar, Gnome::kPanelBg, 1.f);
			wchar_t clockBuf[32]{};
			FormatGnomeClockText(clockBuf, 32);
			// The selftest never starts the service: composite the synthetic
			// snapshot the plan fixes for pixel verification (wifi 3 bars,
			// volume 0.65, battery 82% discharging, chinese IME).
			SystemStatusSnapshot snap{};
			snap.hasBattery          = true;
			snap.charging            = false;
			snap.batteryPercent      = 82;
			snap.audioAvailable      = true;
			snap.muted               = false;
			snap.volume              = 0.65f;
			snap.brightnessSupported = true;
			snap.brightnessPercent   = 70;
			snap.networkKind         = NetworkKind::Wifi;
			snap.wifiSignal          = 62;
			snap.networkName         = L"HomeWifi";
			snap.imeState            = ImeIndicatorState::Chinese;
			snap.imeShortLabel       = L"中";
			const auto panelLayout   = MakePanelLayout(
				layout.screen.w,
				layout.topBar.h,
				snap);
			RenderPanelContents(
				ui,
				panelLayout,
				snap,
				false,
				wIdx,
				kWallpaperCount,
				clockBuf);
		}

		UINT64 epoch = d2d.epoch;
		d2d.EndFrame();
		if (hwnd && epoch != d2d.epoch) InvalidateRect(hwnd, nullptr, FALSE);
	}

	state.anim.EndFrame();
	state.input.clicked = false;
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	if (g_AppState && g_AppState->desktopShell.HandleMessage(msg, wParam, lParam))
	{
		// Shell hook events and the coalesced WinEvent notification both land
		// here: the window list is fresh again, so re-evaluate Intellihide.
		g_AppState->dash.OnWindowsChanged();
		if (g_AppState->altTab.IsActive())
			g_AppState->altTab.OnWindowsChanged();
		g_AppState->panel.OnWindowsChanged(
			g_AppState->desktopShell.RunningWindows(),
			g_AppState->quickSettings.IsVisible());
		g_AppState->systemStatus.PollImeNow(
			g_AppState->desktopShell.LastNonShellForeground());
		// Tray icons may belong to apps that just opened or closed windows;
		// the IME snapshot tracks whichever non-shell window owns the focus.
		if (g_AppState->trayHost.IsActive())
			g_AppState->trayHost.PruneDeadIcons();
		if (g_AppState->imeService.IsRunning())
			g_AppState->imeService.RefreshForForeground(
				g_AppState->desktopShell.LastNonShellForeground());
		if (g_AppState->pinBottom && !GetForegroundWindow() && !g_AppState->spotlight.
			IsVisible())
			SetForegroundWindow(hwnd);
		InvalidateRect(hwnd, nullptr, FALSE);
		return 0;
	}

	switch (msg)
	{
		case WM_WINDOWPOSCHANGING:
			if (g_AppState && g_AppState->pinBottom && !g_AppState->desktopShell.
				IsShellRegistered())
			{
				auto *wp            = reinterpret_cast<WINDOWPOS *>(lParam);
				wp->hwndInsertAfter = HWND_BOTTOM;
				wp->flags           &= ~SWP_NOZORDER;
			}
			return 0;

		case WM_ERASEBKGND:
			return 1;

		case WM_CREATE:
		{
			auto *         cs          = reinterpret_cast<const CREATESTRUCTW *>(lParam);
			auto *         state       = new AppState();
			// lpCreateParams is a bitmask: bit0 = pin-to-desktop (--wallpaper
			// isolated mode), bit1 = keyboard takeover. Plain desktop debugging
			// passes zero, leaving every system shortcut to the real shell.
			const intptr_t createFlags = cs
				                             ? reinterpret_cast<intptr_t>(cs->
					                             lpCreateParams)
				                             : 0;
			state->pinBottom      = (createFlags & 1) != 0;
			state->takeoverKeys   = (createFlags & 2) != 0;
			state->wallpaperIndex = LoadWallpaperIndex();
			state->wallpaperFrom  = state->wallpaperIndex;
			state->hBackEvent     = OpenEventW(
				EVENT_MODIFY_STATE,
				FALSE,
				underway::ipc::kBackEvent);
			state->hSuspendEvent = OpenEventW(
				EVENT_MODIFY_STATE,
				FALSE,
				underway::ipc::kSuspendEvent);
			state->hResumedEvent = OpenEventW(
				SYNCHRONIZE,
				FALSE,
				underway::ipc::kResumedNotifyEvent);
			state->hExitRequestEvent = OpenEventW(
				SYNCHRONIZE,
				FALSE,
				underway::ipc::kExitRequestEvent);
			if (FAILED(state->d2d.InitIndependent(g_ForceD2D10)))
			{
				if (state->hBackEvent) CloseHandle(state->hBackEvent);
				if (state->hSuspendEvent) CloseHandle(state->hSuspendEvent);
				if (state->hResumedEvent) CloseHandle(state->hResumedEvent);
				if (state->hExitRequestEvent) CloseHandle(state->hExitRequestEvent);
				delete state;
				return -1;
			}
			state->anim.SetAnimationsEnabled(SystemAnimationsEnabled());
			InitCatalog(state->catalog);
			state->systemStatus.Start(hwnd);


			g_AppState = state;
			SetTimer(hwnd, 1, 2000, nullptr);
			return 0;
		}

		case WM_SIZE:
			if (g_AppState) g_AppState->d2d.Resize(LOWORD(lParam), HIWORD(lParam));
			return 0;

		case WM_DPICHANGED:
			if (g_AppState)
				g_AppState->d2d.SetDpi(static_cast<float>(HIWORD(wParam)));
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;

		case WM_SETTINGCHANGE:
			if (g_AppState)
			{
				bool enabled = SystemAnimationsEnabled();
				g_AppState->anim.SetAnimationsEnabled(enabled);
			}
			return 0;

		case WM_POWERBROADCAST:
			if (g_AppState) g_AppState->systemStatus.NotifyPowerBroadcast();
			return TRUE;

		case WM_APP_SYS_STATUS_CHANGED:
			if (g_AppState)
			{
				const SystemStatusSnapshot snap = g_AppState->systemStatus.Snapshot();
				g_AppState->panel.OnStatusChanged(snap);
				g_AppState->quickSettings.OnStatusChanged(snap);
				g_AppState->desktopShell.SetPanelStatusPillRectPx(
					g_AppState->panel.StatusPillScreenRectPx());
			}
			return 0;

		case WM_APP_OSD_TRIGGER:
			if (g_AppState && !g_AppState->quickSettings.IsDraggingSlider())
			{
				const SystemStatusSnapshot snap = g_AppState->systemStatus.Snapshot();
				const bool volume = static_cast<OsdKind>(wParam) == OsdKind::Volume;
				g_AppState->osd.Show(
					static_cast<OsdKind>(wParam),
					volume ? snap.volume : snap.brightnessPercent / 100.f,
					volume ? snap.muted : !snap.brightnessSupported);
			}
			return 0;
		case WM_TIMER:
			if (wParam == 1 && g_AppState)
			{
				if (g_AppState->pinBottom && !GetForegroundWindow() && !g_AppState->
					spotlight.IsVisible())
					SetForegroundWindow(hwnd);
				g_AppState->systemStatus.PollTick(
					g_AppState->desktopShell.LastNonShellForeground());
				if (g_AppState->trayHost.IsActive())
					g_AppState->trayHost.PruneDeadIcons();
				if (g_AppState->imeService.IsRunning())
					g_AppState->imeService.RefreshForForeground(
						g_AppState->desktopShell.LastNonShellForeground());
			}
			return 0;

		case WM_APP_IME_CHANGED:
			if (g_AppState)
			{
				// Merge the precise TSF snapshot into the aggregate status
				// capsule; CommitImeState itself re-posts the panel/QS repaint
				// only when something actually changed.
				const ImeSnapshot ime   = g_AppState->imeService.Snapshot();
				ImeIndicatorState state = ImeIndicatorState::Unknown;
				if (ime.activeIndex >= 0 && ime.activeIndex < static_cast<int>(ime.sources
					.size()))
				{
					const LANGID lid = ime.sources[static_cast<size_t>(ime.activeIndex)].
							langId;
					if (PRIMARYLANGID(lid) == LANG_CHINESE)
						state = ime.isNativeMode
							        ? ImeIndicatorState::Chinese
							        : ImeIndicatorState::English;
					else if (PRIMARYLANGID(lid) == LANG_ENGLISH)
						state = ImeIndicatorState::English;
				}
				g_AppState->systemStatus.CommitImeState(
					state,
					ime.shortLabel,
					ime.activeDisplayName,
					ime.hasImeModeToggle);
				const SystemStatusSnapshot snap = g_AppState->systemStatus.Snapshot();
				g_AppState->panel.OnStatusChanged(snap);
				g_AppState->quickSettings.OnStatusChanged(snap);
				if (g_AppState->imeMenu.IsVisible())
				{
					// Live-rebuild the open dropdown so the radio follows
					// reality even when the source switched underneath it.
					std::vector<PopupMenuItem> items = BuildImeDropdownMenuItems(ime);
					const RECT pill = g_AppState->panel.ImePillScreenRectPx();
					g_AppState->imeMenu.Show(
						std::move(items),
						(pill.left + pill.right) / 2,
						pill.bottom);
				}
			}
			return 0;

		case WM_APP_IME_SWITCH_STEP:
			LogShellDiagnostic(L"imeswitch dispatch: step received");
			if (g_AppState)
			{
				// The input-source switcher is mutually exclusive with the
				// other floating chrome, same contract as the Alt+Tab picker.
				if (g_AppState->spotlight.IsVisible())
					g_AppState->spotlight.Hide(false);
				if (g_AppState->quickSettings.IsVisible())
					g_AppState->quickSettings.Toggle();
				if (g_AppState->imeMenu.IsVisible())
					g_AppState->imeMenu.Hide();
				if (g_AppState->trayOverflow.IsVisible())
				{
					g_AppState->trayOverflow.Hide();
					g_AppState->panel.SetTrayOverflowOpen(false);
				}
				g_AppState->imeOsd.Step(
					g_AppState->imeService.Snapshot().sources,
					g_AppState->imeService.Snapshot().activeIndex,
					static_cast<int>(wParam) == -1 ? -1 : +1);
			}
			return 0;

		case WM_APP_IME_SWITCH_COMMIT:
			LogShellDiagnostic(L"imeswitch dispatch: commit received");
			if (g_AppState) g_AppState->imeOsd.Commit();
			return 0;

		case WM_APP_IME_SWITCH_CANCEL:
			LogShellDiagnostic(L"imeswitch dispatch: cancel received");
			if (g_AppState) g_AppState->imeOsd.Cancel();
			return 0;


		case WM_KEYDOWN:
			if (wParam == VK_F2)
			{
				ToggleWallpaper(hwnd);
				return 0;
			}
			return DefWindowProcW(hwnd, msg, wParam, lParam);


		case WM_PAINT:
		{
			PAINTSTRUCT ps{};
			BeginPaint(hwnd, &ps);
			if (g_AppState)
				RenderShellFrame(hwnd);
			EndPaint(hwnd, &ps);
			return 0;
		}

		case WM_APP_TOGGLE_SPOTLIGHT:
			if (g_AppState) g_AppState->spotlight.Toggle();
			return 0;

		case WM_APP_WIN_SHORTCUT:
			if (g_AppState)
			{
				{
					wchar_t dbg[96]{};
					swprintf_s(
						dbg,
						L"winshortcut dispatch: action=%d lparam=%lld",
						static_cast<int>(wParam),
						static_cast<long long>(lParam));
					LogShellDiagnostic(dbg);
				}
				switch (static_cast<WinShortcutAction>(wParam))
				{
					case WinShortcutAction::SnapLeft:
					case WinShortcutAction::SnapRight:
					case WinShortcutAction::SnapUp:
					case WinShortcutAction::SnapDown:
					{
						HWND target = g_AppState->desktopShell.LastNonShellForeground();
						if (target)
						{
							const SnapDir dir =
									static_cast<WinShortcutAction>(wParam) ==
									WinShortcutAction::SnapLeft
										? SnapDir::Left
										: static_cast<WinShortcutAction>(wParam) ==
										  WinShortcutAction::SnapRight
											  ? SnapDir::Right
											  : static_cast<WinShortcutAction>(wParam) ==
											    WinShortcutAction::SnapUp
												    ? SnapDir::Up
												    : SnapDir::Down;
							g_AppState->windowMgr.ApplySnap(target, dir);
						}
						break;
					}
					case WinShortcutAction::ToggleShowDesktop:
						g_AppState->windowMgr.ToggleShowDesktop(
							g_AppState->desktopShell.RunningWindows());
						break;
					case WinShortcutAction::MinimizeAll:
						g_AppState->windowMgr.MinimizeAll(
							g_AppState->desktopShell.RunningWindows());
						break;
					case WinShortcutAction::SnapSlot:
						g_AppState->dash.ActivateSlotByIndex(
							static_cast<size_t>(DecodeWinSlotIndex(lParam)),
							DecodeWinSlotShift(lParam));
						break;
				}
			}
			return 0;

		case WM_APP_ALTTAB_STEP:
			if (g_AppState)
			{
				// The picker and the launch surfaces are mutually exclusive:
				// opening the switcher dismisses whatever is floating.
				if (g_AppState->spotlight.IsVisible())
					g_AppState->spotlight.Hide(false);
				if (g_AppState->quickSettings.IsVisible())
					g_AppState->quickSettings.Toggle();
				LogShellDiagnostic(L"alttab dispatch: step received");
				g_AppState->altTab.Step(static_cast<int>(wParam) == -1 ? -1 : +1);
			}
			return 0;

		case WM_APP_ALTTAB_COMMIT:
			LogShellDiagnostic(L"alttab dispatch: commit received");
			if (g_AppState) g_AppState->altTab.Commit();
			return 0;

		case WM_APP_ALTTAB_CANCEL:
			LogShellDiagnostic(L"alttab dispatch: cancel received");
			if (g_AppState) g_AppState->altTab.Cancel();
			return 0;

		case WM_HOTKEY:
			if (wParam == 1) SendMessageW(hwnd, WM_CLOSE, 0, 0);
			else if (wParam == 2 && g_AppState) g_AppState->spotlight.Toggle();
			else if (wParam == kHotkeySuspendId) TriggerSuspend(hwnd);
			return 0;

		case WM_CLOSE:
			if (g_AppState && g_AppState->hBackEvent) SetEvent(g_AppState->hBackEvent);
			DestroyWindow(hwnd);
			return 0;

		case WM_DESTROY:
			KillTimer(hwnd, 1);
			UnregisterHotKey(hwnd, 1);
			UnregisterHotKey(hwnd, 2);
			UnregisterHotKey(hwnd, kHotkeySuspendId);
			if (g_AppState)
			{
				g_AppState->systemStatus.Stop();
				// Chrome and popovers first, then the background services:
				// the tray host and the IME service outlive every window that
				// ever queries them, and both die before the hook controller.
				g_AppState->imeOsd.Destroy();
				g_AppState->trayOverflow.Destroy();
				g_AppState->imeMenu.Destroy();
				g_AppState->panelTooltip.Destroy();
				g_AppState->imeService.Stop();
				g_AppState->trayHost.Destroy();
				g_AppState->panel.Destroy();
				g_AppState->quickSettings.Destroy();
				g_AppState->osd.Destroy();
				g_AppState->altTab.Destroy();
				g_AppState->dash.Destroy();
				g_AppState->desktopShell.Shutdown();
				g_AppState->spotlight.Destroy();
				if (g_AppState->hBackEvent) CloseHandle(g_AppState->hBackEvent);
				if (g_AppState->hSuspendEvent) CloseHandle(g_AppState->hSuspendEvent);
				if (g_AppState->hResumedEvent) CloseHandle(g_AppState->hResumedEvent);
				if (g_AppState->hExitRequestEvent) CloseHandle(
					g_AppState->hExitRequestEvent);
				delete g_AppState;
				g_AppState = nullptr;
			}
			PostQuitMessage(0);
			return 0;

		default:
			return DefWindowProcW(hwnd, msg, wParam, lParam);
	}
}

static int WriteWicPng(
	IWICImagingFactory *wicFactory,
	IWICBitmap *        wicBitmap,
	const wchar_t *     filename)
{
	Microsoft::WRL::ComPtr<IWICStream>            stream;
	Microsoft::WRL::ComPtr<IWICBitmapEncoder>     encoder;
	Microsoft::WRL::ComPtr<IWICBitmapFrameEncode> frame;
	UINT                                          kW = 0, kH = 0;
	wicBitmap->GetSize(&kW, &kH);

	HRESULT hr = wicFactory->CreateStream(stream.GetAddressOf());
	if (SUCCEEDED(hr)) hr = stream->InitializeFromFilename(filename, GENERIC_WRITE);
	if (SUCCEEDED(hr)) hr = wicFactory->CreateEncoder(
		GUID_ContainerFormatPng,
		nullptr,
		encoder.GetAddressOf());
	if (SUCCEEDED(hr)) hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
	if (SUCCEEDED(hr)) hr = encoder->CreateNewFrame(frame.GetAddressOf(), nullptr);
	if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
	if (SUCCEEDED(hr)) hr = frame->SetSize(kW, kH);
	WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppPBGRA;
	if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&fmt);
	if (SUCCEEDED(hr)) hr = frame->WriteSource(wicBitmap, nullptr);
	if (SUCCEEDED(hr)) hr = frame->Commit();
	if (SUCCEEDED(hr)) hr = encoder->Commit();
	return SUCCEEDED(hr) ? 0 : 11;
}

// Builds a synthetic 16×16 solid-color tray icon snapshot — the fixtures
// need the real DrawBitmap path verified, so a null-bitmap fallback dot
// would not be enough evidence.
static TrayIconSnapshot MakeFixtureTrayIcon(
	std::uint32_t  hwnd32,
	std::uint32_t  uid,
	std::uint8_t   r,
	std::uint8_t   g,
	std::uint8_t   b,
	const wchar_t *tip)
{
	TrayIconSnapshot icon{};
	icon.key.hwnd32 = hwnd32;
	icon.key.uid    = uid;
	icon.tip        = tip;
	icon.iconWidth  = 16;
	icon.iconHeight = 16;
	icon.iconGen    = 1;
	icon.bgraPixels.resize(16u * 16u * 4u);
	for (size_t i = 0; i < 16u * 16u; ++i)
	{
		icon.bgraPixels[i * 4 + 0] = b;
		icon.bgraPixels[i * 4 + 1] = g;
		icon.bgraPixels[i * 4 + 2] = r;
		icon.bgraPixels[i * 4 + 3] = 0xFF;
	}
	return icon;
}

static int RunSelfTest(bool hoverDash, bool spotlightMode)
{
	const UINT kW = spotlightMode ? 620 : 1707;
	const UINT kH = spotlightMode ? 426 : 1067;
	int        rc = 0;

	{
		AppState state{};
		state.wallpaperIndex = LoadWallpaperIndex();
		state.wallpaperFrom  = state.wallpaperIndex;
		state.anim.SetAnimationsEnabled(true);
		InitCatalog(state.catalog);
		SYSTEMTIME st{};
		GetLocalTime(&st);
		state.lastMinute = st.wMinute;

		if (FAILED(state.d2d.InitIndependent(false)))
			return 10;
		g_AppState = &state;

		Microsoft::WRL::ComPtr<IWICBitmap>        wicBitmap;
		Microsoft::WRL::ComPtr<ID2D1RenderTarget> wicTarget;
		HRESULT                                   hr = state.d2d.wicFactory->CreateBitmap(
			kW,
			kH,
			GUID_WICPixelFormat32bppPBGRA,
			WICBitmapCacheOnDemand,
			wicBitmap.GetAddressOf());
		if (SUCCEEDED(hr))
		{
			auto props = D2D1::RenderTargetProperties(
				D2D1_RENDER_TARGET_TYPE_DEFAULT,
				D2D1::PixelFormat(
					DXGI_FORMAT_B8G8R8A8_UNORM,
					D2D1_ALPHA_MODE_PREMULTIPLIED),
				96.f,
				96.f);
			hr = state.d2d.d2dFactory->CreateWicBitmapRenderTarget(
				wicBitmap.Get(),
				&props,
				wicTarget.GetAddressOf());
		}
		if (SUCCEEDED(hr))
		{
			state.d2d.AdoptExternalTarget(wicTarget.Get());
			if (spotlightMode)
			{
				auto results = state.catalog.Query(L"", {}, 7);
				state.clock.Tick();
				state.anim.BeginFrame(0.f);
				if (state.d2d.BeginFrame(nullptr))
				{
					UiContext ui{state.d2d, state.anim, state.input};
					// UNDERWAY_SELFTEST_STATE=mid renders a synthetic mid-animation
					// frame (typed query, scrolled list, appear=0.6) so the layer-
					// composited entrance path is pixel-verified offline too.
					// UNDERWAY_SELFTEST_STATE=files appends a real folder row and a
					// real file row: native SHGetFileInfo icons, folded subtitles
					// and the Folder/extension badges become pixel-verifiable.
					wchar_t   stateBuf[32]{};
					DWORD     stateLen = GetEnvironmentVariableW(
						L"UNDERWAY_SELFTEST_STATE",
						stateBuf,
						32);
					const std::wstring_view selftestState(
						stateBuf,
						stateLen < 32 ? stateLen : 0);
					const bool midAnim = !selftestState.empty() && selftestState !=
							L"files";
					const bool filesMode    = selftestState == L"files";
					auto       queryResults = midAnim
						                          ? state.catalog.Query(L"note", {}, 7)
						                          : results;
					if (filesMode)
					{
						// Inserted at the HEAD: the render caps at 7 visible rows,
						// so trailing additions would fall outside the viewport.
						std::vector<AppSearchResult> fileRows;
						AppItem                      folder{};
						folder.kind     = AppSourceKind::Folder;
						folder.title    = L"Windows";
						folder.exePath  = L"C:\\Windows";
						folder.subtitle = L"C:\\";
						folder.id       = L"folder:C:\\Windows";
						fileRows.push_back({std::move(folder), 1, false});

						AppItem file{};
						file.kind     = AppSourceKind::File;
						file.title    = L"notepad.exe";
						file.exePath  = L"C:\\Windows\\notepad.exe";
						file.subtitle = L"C:\\Windows";
						file.id       = L"file:C:\\Windows\\notepad.exe";
						fileRows.push_back({std::move(file), 1, false});

						queryResults.insert(
							queryResults.begin(),
							std::make_move_iterator(fileRows.begin()),
							std::make_move_iterator(fileRows.end()));
					}
					SpotlightRenderState rs{
						midAnim ? std::wstring_view(L"note") : std::wstring_view(L""),
						L"",
						queryResults,
						midAnim ? 2 : 0,
						0,
						midAnim ? 30.f : 0.f,
						midAnim ? 0.6f : 1.f
					};
					RenderSpotlightContents(
						ui,
						Rect::FromSize(static_cast<float>(kW), static_cast<float>(kH)),
						rs,
						false);
					state.d2d.EndFrame();
				}
				state.anim.EndFrame();
				rc = WriteWicPng(
					state.d2d.wicFactory.Get(),
					wicBitmap.Get(),
					L"selftest_spotlight.png");
				if (rc == 0) wprintf(
					L"selftest-spotlight: wrote selftest_spotlight.png (%ux%u, items=%zu)\n",
					kW,
					kH,
					state.catalog.AllItems().size());
			}
			else if (hoverDash)
			{
				// The independent hybrid dock, rendered exactly like its live
				// window: fully transparent canvas, pill + shadow are the only
				// ink. Hover parks over the second pinned tile and 30 spring
				// frames settle the state; fake running windows feed the model
				// so pinned attribution, dynamic grouping and the focus-pill
				// indicator are all verified in one deterministic frame.
				{
					const auto &                   pinned = state.catalog.DashItems();
					std::vector<RunningWindowInfo> fakeWindows;
					for (size_t i: {size_t(0), size_t(2)})
					{
						if (i >= pinned.size()) break;
						RunningWindowInfo w{};
						w.hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1000 +
							i));
						w.title    = pinned[i].title;
						w.exePath  = pinned[i].exePath;
						w.active   = (i == 0);
						// notepad owns the foreground → elongated focus pill
						w.boundsPx = RECT{0, 0, 400, 300};
						fakeWindows.push_back(std::move(w));
					}
					// Two non-pinned dynamic groups. calc.exe is a path string
					// only — even where the binary no longer exists the icon
					// extraction failure itself verifies the letter-fallback
					// tile, so either outcome is a valid selftest render.
					RunningWindowInfo ex{};
					ex.hwnd     = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x2001));
					ex.title    = L"Documents";
					ex.exePath  = L"C:\\Windows\\explorer.exe";
					ex.boundsPx = RECT{0, 0, 400, 300};
					fakeWindows.push_back(std::move(ex));
					RunningWindowInfo calc{};
					calc.hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x2002));
					calc.title = L"Calculator";
					calc.exePath = L"C:\\Windows\\System32\\calc.exe";
					calc.boundsPx = RECT{0, 0, 400, 300};
					fakeWindows.push_back(std::move(calc));
					state.desktopShell.SetRunningWindowsForTesting(
						std::move(fakeWindows));
				}
				DashModel model;
				model.Sync(
					state.catalog.DashItems(),
					state.catalog.AllItems(),
					state.desktopShell.RunningWindows(),
					static_cast<float>(kW));
				const DashSnapshot &snapshot = model.Snapshot();
				// Simulate the live window's entrance seeding so the dynamic
				// icons settle INSIDE the 30-frame loop instead of popping.
				for (const auto &key: model.ConsumeNewDynamicKeys())
					state.anim.Seed(
						AnimId::MakeKey("dash.appear", DashHashWide(key)),
						0.f);

				const float canvasCenterX = static_cast<float>(kW) * 0.5f;
				const float pillTopY      = static_cast<float>(kH) - kDashRestingGap -
						kDashPillHeight;
				if (snapshot.pinned.size() > 1)
				{
					const float relX = DashSlotCenterRelX(
						false,
						1,
						snapshot.pinned.size(),
						snapshot.dynamic.size());
					state.input.mouseX = canvasCenterX + relX;
					state.input.mouseY = pillTopY + kDashPillHeight * 0.5f;
				}
				for (int frame = 0; frame < 30; ++frame)
				{
					Sleep(16);
					const float dt = state.clock.Tick();
					state.anim.BeginFrame(dt);
					if (state.d2d.BeginFrame(nullptr))
					{
						state.d2d.Clear(0, 0.f);
						UiContext ui{state.d2d, state.anim, state.input};
						RenderDashContents(
							ui,
							canvasCenterX,
							pillTopY,
							snapshot,
							state.catalog,
							nullptr);
						state.d2d.EndFrame();
					}
					state.anim.EndFrame();
				}
				rc = WriteWicPng(
					state.d2d.wicFactory.Get(),
					wicBitmap.Get(),
					L"selftest_hover.png");
				if (rc == 0) wprintf(
					L"selftest-hover: wrote selftest_hover.png (%ux%u)\n",
					kW,
					kH);
			}
			else
			{
				// Baseline desktop frame (wallpaper + panel strip), then per-state
				// overlay fixtures: qs/osd/dash_menu/dash_tip each produce their
				// own PNG so pixel verification never cross-contaminates.
				wchar_t stateBuf[32]{};
				DWORD   stateLen = GetEnvironmentVariableW(
					L"UNDERWAY_SELFTEST_STATE",
					stateBuf,
					32);
				const std::wstring_view selftestState(
					stateBuf,
					stateLen < 32 ? stateLen : 0);

				RenderShellFrame(nullptr);

				SystemStatusSnapshot snap{};
				snap.hasBattery          = true;
				snap.charging            = false;
				snap.batteryPercent      = 82;
				snap.audioAvailable      = true;
				snap.muted               = false;
				snap.volume              = 0.65f;
				snap.audioDeviceName     = L"Speakers (Realtek)";
				snap.brightnessSupported = true;
				snap.brightnessPercent   = 70;
				snap.networkKind         = NetworkKind::Wifi;
				snap.wifiSignal          = 62;
				snap.networkName         = L"HomeWifi";
				snap.imeState            = ImeIndicatorState::Chinese;
				snap.imeShortLabel       = L"中";

				const wchar_t *outName = L"selftest_shell.png";
				if (!selftestState.empty())
				{
					state.clock.Tick();
					state.anim.BeginFrame(0.f);
					if (state.d2d.BeginFrame(nullptr))
					{
						UiContext   ui{state.d2d, state.anim, state.input};
						const float kWf = static_cast<float>(kW);
						const float kHf = static_cast<float>(kH);
						if (selftestState == L"qs")
						{
							const auto layout = MakeQuickSettingsLayout(snap);
							auto       shift  = state.d2d.PushTranslate(
								kWf - layout.card.w - 8.f,
								38.f);
							RenderQuickSettingsContents(
								ui,
								layout,
								snap,
								true,
								false,
								false,
								1.f);
							outName = L"selftest_qs.png";
						}
						else if (selftestState == L"osd")
						{
							auto shift = state.d2d.PushTranslate(
								(kWf - kOsdWidthDip) * 0.5f,
								kHf - 120.f - kOsdHeightDip);
							RenderOsdContents(ui, OsdKind::Volume, 0.65f, false, 1.f);
							outName = L"selftest_osd.png";
						}
						else if (selftestState == L"dash_menu")
						{
							std::vector<PopupMenuItem> items = BuildDashContextMenuItems(
								true,
								true,
								1,
								4,
								{L"Notepad", L"Untitled - Notepad"},
								1);
							auto shift = state.d2d.PushTranslate(
								kWf * 0.5f - 90.f,
								kHf - 300.f);
							RenderPopupContents(ui, 220.f, items, 1, 0.f, 0.f);
							outName = L"selftest_dash_menu.png";
						}
						else if (selftestState == L"dash_tip")
						{
							auto shift = state.d2d.PushTranslate(
								kWf * 0.5f - 60.f,
								kHf - 200.f);
							RenderTooltipContents(ui, 120.f, L"Notepad (2)");
							outName = L"selftest_dash_tip.png";
						}
						else if (selftestState == L"tray_panel")
						{
							// Top-bar tray fixture: six synthetic icons (four
							// inline + chevron overflow), the 中 IME capsule,
							// then the overflow popover floating below-right
							// with its two collapsed icons — one frame proves
							// the strip geometry, the bitmap path and the
							// popover tile grid at once.
							std::vector<TrayIconSnapshot> icons;
							icons.push_back(
								MakeFixtureTrayIcon(
									0xAA01,
									1,
									0x4C,
									0x9A,
									0xFF,
									L"Alpha Sync"));
							icons.push_back(
								MakeFixtureTrayIcon(
									0xAA02,
									1,
									0x33,
									0xCC,
									0x66,
									L"Beta Net"));
							icons.push_back(
								MakeFixtureTrayIcon(
									0xAA03,
									7,
									0xFF,
									0xA5,
									0x2A,
									L"Gamma Vault"));
							icons.push_back(
								MakeFixtureTrayIcon(
									0xAA04,
									1,
									0xE5,
									0x39,
									0x80,
									L"Delta Notes"));
							icons.push_back(
								MakeFixtureTrayIcon(
									0xAA05,
									3,
									0x35,
									0xB4,
									0xFF,
									L"Epsilon Cloud"));
							icons.push_back(
								MakeFixtureTrayIcon(
									0xAA06,
									1,
									0xC0,
									0xC0,
									0xC8,
									L"Zeta Mixer"));

							const PanelLayout panelLayout = MakePanelLayout(
								kWf,
								32.f,
								snap,
								icons.size());
							auto resolveBitmap = [&state](
								const TrayIconSnapshot &icon) -> ID2D1Bitmap *
							{
								auto bmp = state.d2d.CreateBitmapFromMemory(
									icon.bgraPixels.data(),
									icon.iconWidth,
									icon.iconHeight);
								if (!bmp) return nullptr;
								// The fixture frame ends before the bitmaps do:
								// stash the owning ref in a static so WIC
								// capture order never fights destruction.
								static std::vector<Microsoft::WRL::ComPtr<ID2D1Bitmap> >
										keepAlive;
								keepAlive.push_back(bmp);
								return bmp.Get();
							};
							RenderPanelContents(
								ui,
								panelLayout,
								snap,
								false,
								0,
								kWallpaperCount,
								L"Thu 10:24",
								icons,
								true,
								false,
								resolveBitmap);

							const size_t inlineCount = (std::min)(
								panelLayout.tray.inlineCount,
								icons.size());
							std::vector<TrayIconSnapshot> over(
								icons.begin() + static_cast<std::ptrdiff_t>(inlineCount),
								icons.end());
							const TrayOverflowLayout overLayout =
									ComputeTrayOverflowLayout(over.size());
							auto shift = state.d2d.PushTranslate(
								kWf - overLayout.card.w - 10.f,
								32.f + 6.f);
							RenderTrayOverflowContents(
								ui,
								overLayout,
								over,
								resolveBitmap,
								1.f);
							outName = L"selftest_tray_panel.png";
						}
						else if (selftestState == L"ime_menu")
						{
							// IME capsule dropdown fixture: the pill in its
							// pressed menuOpen wash, the radio dropdown below
							// with three sources and the C/E mode toggle row.
							ImeSnapshot ime{};
							ime.indicatorState   = ImeIndicatorState::Chinese;
							ime.shortLabel       = L"中";
							ime.hasImeModeToggle = true;
							ime.isNativeMode     = true;
							ime.activeIndex      = 0;
							InputSourceItem weasel{};
							weasel.shortCode    = L"中";
							weasel.languageName = L"中文 (简体)";
							weasel.displayName  = L"小狼毫";
							ime.sources.push_back(weasel);
							InputSourceItem msPinyin{};
							msPinyin.shortCode    = L"中";
							msPinyin.languageName = L"中文 (简体)";
							msPinyin.displayName  = L"微软拼音";
							ime.sources.push_back(msPinyin);
							InputSourceItem us{};
							us.shortCode    = L"EN";
							us.languageName = L"English (United States)";
							us.displayName  = L"US";
							ime.sources.push_back(us);

							SystemStatusSnapshot menuSnap = snap;
							menuSnap.imeState             = ImeIndicatorState::Chinese;
							menuSnap.imeShortLabel        = L"中";
							const PanelLayout panelLayout = MakePanelLayout(
								kWf,
								32.f,
								menuSnap,
								0);
							RenderPanelContents(
								ui,
								panelLayout,
								menuSnap,
								false,
								0,
								kWallpaperCount,
								L"Thu 10:24",
								{},
								false,
								true,
								nullptr);

							std::vector<PopupMenuItem> items = BuildImeDropdownMenuItems(
								ime);
							const float menuW = 240.f;
							auto        shift = state.d2d.PushTranslate(
								panelLayout.imePill.CenterX() - menuW * 0.5f,
								32.f + 8.f);
							RenderPopupContents(ui, menuW, items, -1, 0.f, 0.f);
							outName = L"selftest_ime_menu.png";
						}
						else if (selftestState == L"ime_osd")
						{
							// Win+Space input-source switcher: three tiles,
							// the middle one selected — accent ring language.
							std::vector<InputSourceItem> sources;
							InputSourceItem              a{};
							a.shortCode   = L"中";
							a.displayName = L"小狼毫";
							InputSourceItem b{};
							b.shortCode   = L"中";
							b.displayName = L"微软拼音";
							InputSourceItem c{};
							c.shortCode   = L"EN";
							c.displayName = L"US";
							sources.push_back(a);
							sources.push_back(b);
							sources.push_back(c);

							const ImeSwitcherOsdLayout layout =
									ComputeImeSwitcherOsdLayout(
										static_cast<int>(sources.size()),
										1);
							auto shift = state.d2d.PushTranslate(
								(kWf - layout.card.w) * 0.5f,
								(kHf - layout.card.h) * 0.5f);
							RenderImeSwitcherOsdContents(ui, layout, sources, 1, 1.f);
							outName = L"selftest_ime_osd.png";
						}
						else if (selftestState == L"alttab")
						{
							// GNOME 48 picker fixture: four synthetic windows,
							// one minimized (fallback icon plate), one with a
							// deliberately long title (clip behavior), the
							// second card selected (accent ring) and the third
							// hovered — every visual state in one frame.
							std::vector<RunningWindowInfo> fixtures;
							auto                           pushFixture = [&](
								const wchar_t *title,
								const wchar_t *exe,
								bool           minimized,
								uintptr_t      fakeHwnd)
							{
								RunningWindowInfo w{};
								w.hwnd      = reinterpret_cast<HWND>(fakeHwnd);
								w.title     = title;
								w.exePath   = exe;
								w.minimized = minimized;
								fixtures.push_back(std::move(w));
							};
							pushFixture(
								L"Untitled - Notepad",
								L"C:\\Windows\\notepad.exe",
								false,
								0x3101);
							pushFixture(
								L"Windows PowerShell",
								L"C:\\Windows\\System32\\cmd.exe",
								false,
								0x3102);
							pushFixture(
								L"Documents",
								L"C:\\Windows\\explorer.exe",
								true,
								0x3103);
							pushFixture(
								L"A very long window title that must clip inside the card footer strip",
								L"C:\\Windows\\System32\\calc.exe",
								false,
								0x3104);

							const AltTabLayout layout = ComputeAltTabLayout(4, 1, 0);
							auto               shift  = state.d2d.PushTranslate(
								(kWf - layout.windowRectDip.w) * 0.5f,
								(kHf - layout.windowRectDip.h) * 0.5f);
							RenderAltTabContents(ui, layout, fixtures, 1, 2, true);
							outName = L"selftest_alttab.png";
						}
						state.d2d.EndFrame();
					}
					state.anim.EndFrame();
				}
				rc = WriteWicPng(state.d2d.wicFactory.Get(), wicBitmap.Get(), outName);
				if (rc == 0) wprintf(L"selftest: wrote %ls (%ux%u)\n", outName, kW, kH);
			}
		}
		else
		{
			rc = 12;
		}
		g_AppState = nullptr;
		state.d2d.AdoptExternalTarget(nullptr);
		wicTarget.Reset();
		wicBitmap.Reset();
	}
	return rc;
}

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR pCmdLine, int)
{
	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	const HRESULT comHr        = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	const bool    pinBottom    = pCmdLine && wcsstr(pCmdLine, L"--wallpaper") != nullptr;
	// Keyboard takeover is intrinsic to the isolated desktop (no explorer
	// owns the chords there) and opt-in everywhere else via --takeover-keys.
	const bool    takeoverKeys = pinBottom || (pCmdLine && wcsstr(
		pCmdLine,
		L"--takeover-keys") != nullptr);
	// The tray host is opt-in: on the isolated desktop it is the whole point,
	// on the default desktop it would fight explorer's own tray.
	const bool trayHost = pinBottom || (pCmdLine && wcsstr(pCmdLine, L"--tray-host") !=
		nullptr);
	g_ForceD2D10 = pCmdLine && wcsstr(pCmdLine, L"--d2d10") != nullptr;

	if (pCmdLine && wcsstr(pCmdLine, L"--selftest-spotlight") != nullptr)
	{
		int rc = RunSelfTest(false, true);
		if (SUCCEEDED(comHr)) CoUninitialize();
		return rc;
	}
	if (pCmdLine && wcsstr(pCmdLine, L"--selftest-hover-dash") != nullptr)
	{
		int rc = RunSelfTest(true, false);
		if (SUCCEEDED(comHr)) CoUninitialize();
		return rc;
	}
	if (pCmdLine && wcsstr(pCmdLine, L"--selftest") != nullptr)
	{
		int rc = RunSelfTest(false, false);
		if (SUCCEEDED(comHr)) CoUninitialize();
		return rc;
	}

	WNDCLASSEXW wc{sizeof(wc)};
	wc.style       = CS_HREDRAW | CS_VREDRAW;
	wc.lpfnWndProc = WndProc;
	wc.hInstance   = hInstance;
	wc.hIcon       = static_cast<HICON>(LoadImageW(
		hInstance,
		MAKEINTRESOURCEW(IDI_APP_ICON),
		IMAGE_ICON,
		GetSystemMetrics(SM_CXICON),
		GetSystemMetrics(SM_CYICON),
		LR_DEFAULTCOLOR));
	wc.hIconSm = static_cast<HICON>(LoadImageW(
		hInstance,
		MAKEINTRESOURCEW(IDI_APP_ICON),
		IMAGE_ICON,
		GetSystemMetrics(SM_CXSMICON),
		GetSystemMetrics(SM_CYSMICON),
		LR_DEFAULTCOLOR));
	wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
	wc.lpszClassName = L"UnderwayShellWnd";
	if (!RegisterClassExW(&wc))
	{
		if (SUCCEEDED(comHr)) CoUninitialize();
		return -1;
	}

	const int sw = GetSystemMetrics(SM_CXSCREEN);
	const int sh = GetSystemMetrics(SM_CYSCREEN);

	HWND hwnd = CreateWindowExW(
		0,
		wc.lpszClassName,
		L"Underway 暗渡",
		WS_POPUP | WS_VISIBLE,
		0,
		0,
		sw,
		sh,
		nullptr,
		nullptr,
		hInstance,
		reinterpret_cast<LPVOID>(static_cast<intptr_t>((pinBottom ? 1 : 0) | (
			takeoverKeys ? 2 : 0))));
	if (!hwnd || !g_AppState)
	{
		if (SUCCEEDED(comHr)) CoUninitialize();
		return -2;
	}


	g_AppState->spotlight.Create(
		hInstance,
		g_AppState->catalog,
		g_AppState->desktopShell,
		g_ForceD2D10,
		SystemAnimationsEnabled());


	if (!g_AppState->dash.Create(
		hInstance,
		hwnd,
		g_AppState->catalog,
		g_AppState->desktopShell,
		g_ForceD2D10,
		SystemAnimationsEnabled()))
	{
		LogShellDiagnostic(L"dash window creation failed");
	}


	g_AppState->desktopShell.Attach(hwnd, pinBottom);
	g_AppState->desktopShell.RegisterOwnWindow(g_AppState->spotlight.Handle());
	g_AppState->desktopShell.RegisterOwnWindow(g_AppState->dash.Handle());

	// The independent chrome trio: panel (opaque top bar), quick settings
	// (activatable card) and the click-through OSD. Failures are diagnostic
	// only — the shell stays useful without them.
	if (!g_AppState->panel.Create(
		hInstance,
		hwnd,
		g_ForceD2D10,
		SystemAnimationsEnabled()))
		LogShellDiagnostic(L"panel window creation failed");
	if (!g_AppState->quickSettings.Create(
		hInstance,
		hwnd,
		g_ForceD2D10,
		SystemAnimationsEnabled()))
		LogShellDiagnostic(L"quick settings creation failed");
	if (!g_AppState->osd.Create(hInstance, g_ForceD2D10, SystemAnimationsEnabled()))
		LogShellDiagnostic(L"osd creation failed");
	if (!g_AppState->altTab.Create(
		hInstance,
		hwnd,
		g_AppState->desktopShell,
		g_ForceD2D10,
		SystemAnimationsEnabled()))
		LogShellDiagnostic(L"alt-tab window creation failed");

	// Tray/IME subsystem: the host intercepts Shell_NotifyIcon wire traffic
	// on this desktop, the overflow popover and the shared panel tooltip are
	// pure chrome, and the IME service is the push-driven replacement for the
	// legacy 2s language-bar polling.
	int panelHeightPx = 32;
	if (HWND ph = g_AppState->panel.Handle())
	{
		RECT prc{};
		if (GetWindowRect(ph, &prc)) panelHeightPx = prc.bottom - prc.top;
	}
	if (!g_AppState->trayHost.Create(hInstance, trayHost, panelHeightPx))
		LogShellDiagnostic(L"tray host creation failed");
	if (!g_AppState->trayOverflow.Create(hInstance, g_ForceD2D10))
		LogShellDiagnostic(L"tray overflow creation failed");
	if (!g_AppState->imeMenu.Create(hInstance, g_ForceD2D10))
		LogShellDiagnostic(L"ime menu creation failed");
	if (!g_AppState->panelTooltip.Create(hInstance, g_ForceD2D10))
		LogShellDiagnostic(L"panel tooltip creation failed");
	if (!g_AppState->imeOsd.Create(hInstance, g_ForceD2D10, SystemAnimationsEnabled()))
		LogShellDiagnostic(L"ime osd creation failed");
	// The service never fails hard: InputSwitchControl loss degrades to the
	// TSF+IMM32 backend internally. Starting it freezes the coarse polling
	// path so the two never fight over the capsule label.
	g_AppState->imeService.Start(hwnd, WM_APP_IME_CHANGED);
	g_AppState->systemStatus.SetExternalImeProvider(true);
	g_AppState->imeService.RefreshForForeground(
		g_AppState->desktopShell.LastNonShellForeground());
	g_AppState->windowMgr.SetNotifyChanged(
		[]
		{
			if (g_AppState) g_AppState->desktopShell.NotifyWindowsChanged();
		});
	g_AppState->quickSettings.SetHostedMode(g_AppState->hSuspendEvent != nullptr);
	g_AppState->panel.SetWallpaperState(g_AppState->wallpaperIndex, kWallpaperCount);

	// Callback wiring: every panel/QS gesture routes to its owner subsystem.
	g_AppState->panel.onSearchClicked = []
	{
		if (g_AppState) g_AppState->spotlight.Toggle();
	};
	g_AppState->panel.onActivitiesClicked = [hwnd]
	{
		ToggleWallpaper(hwnd);
		if (g_AppState) g_AppState->panel.SetWallpaperState(
			g_AppState->wallpaperIndex,
			kWallpaperCount);
	};
	g_AppState->panel.onStatusClicked = []
	{
		if (!g_AppState) return;
		g_AppState->quickSettings.Toggle();
		g_AppState->panel.SetQuickSettingsOpen(g_AppState->quickSettings.IsVisible());
	};
	g_AppState->panel.onImeClicked = []
	{
		if (!g_AppState) return;
		if (g_AppState->imeService.IsRunning())
			ShowImeDropdown();
		else
			g_AppState->systemStatus.ToggleInputMethod(
				g_AppState->desktopShell.LastNonShellForeground());
	};
	g_AppState->panel.onTrayIconMouse = [](
				const TrayIconKey &key,
				TrayMouseEvent     ev,
				POINT              screenPt)
			{
				if (!g_AppState || !g_AppState->trayHost.IsActive()) return;
				// The host owns the whole gesture contract (foreground grant, the
				// app's version-dependent callback message, NIN_SELECT translation).
				g_AppState->trayHost.DispatchMouseEvent(key, ev, screenPt);
			};
	g_AppState->panel.onTrayOverflowClicked = []
	{
		if (!g_AppState) return;
		if (g_AppState->trayOverflow.IsVisible())
		{
			g_AppState->trayOverflow.Hide();
			g_AppState->panel.SetTrayOverflowOpen(false);
			return;
		}
		// Popovers are mutually exclusive on the panel strip.
		if (g_AppState->imeMenu.IsVisible()) g_AppState->imeMenu.Hide();
		if (g_AppState->quickSettings.IsVisible()) g_AppState->quickSettings.Toggle();
		const POINT anchor = g_AppState->panel.TrayOverflowAnchorPx();
		g_AppState->trayOverflow.Show(
			anchor.x,
			g_AppState->trayHost.VisibleIcons(),
			g_AppState->panel.InlineTrayCount());
		if (g_AppState->trayOverflow.IsVisible())
			g_AppState->panel.SetTrayOverflowOpen(true);
	};
	g_AppState->panel.onTrayTooltipShow = [](
				const std::wstring &tip,
				int                 centerXpx,
				int                 bottomYpx)
			{
				if (g_AppState && !tip.empty())
					g_AppState->panelTooltip.ShowBelow(tip, centerXpx, bottomYpx);
			};
	g_AppState->panel.onTrayTooltipHide = []
	{
		if (g_AppState) g_AppState->panelTooltip.Hide();
	};
	g_AppState->trayHost.onIconsChanged = []
	{
		if (!g_AppState) return;
		g_AppState->panel.SetTrayIcons(g_AppState->trayHost.VisibleIcons());
	};
	// Shell_NotifyIconGetRect answers with the icon's REAL on-screen slot:
	// its inline rect when visible, the chevron rect once it has collapsed
	// into the overflow popover. Without this the app's balloon/tooltips
	// anchor onto the void explorer's taskbar used to occupy.
	g_AppState->trayHost.onQueryIconRectPx = [](
				const TrayIconKey &key,
				RECT &             outPx) -> bool
			{
				return g_AppState && g_AppState->panel.QueryTrayIconScreenRectPx(
					key,
					outPx);
			};
	g_AppState->trayOverflow.onIconMouse = [](
				const TrayIconKey &key,
				TrayMouseEvent     ev,
				POINT              screenPt)
			{
				// Overflow icons share the exact click semantics of their inline twins.
				if (g_AppState && g_AppState->trayHost.IsActive())
					g_AppState->trayHost.DispatchMouseEvent(key, ev, screenPt);
			};
	g_AppState->trayOverflow.onIconHover = [](
				const std::wstring &tip,
				int                 centerXpx,
				int                 bottomYpx)
			{
				if (g_AppState && !tip.empty())
					g_AppState->panelTooltip.ShowBelow(tip, centerXpx, bottomYpx);
			};
	g_AppState->trayOverflow.onHoverCleared = []
	{
		if (g_AppState) g_AppState->panelTooltip.Hide();
	};
	g_AppState->trayOverflow.onClose = []
	{
		if (g_AppState) g_AppState->panel.SetTrayOverflowOpen(false);
	};
	g_AppState->imeMenu.onSelect = [](int id)
	{
		if (!g_AppState) return;
		if (id == kImeMenuToggleMode)
		{
			const RECT pill = g_AppState->panel.ImePillScreenRectPx();
			g_AppState->imeService.ToggleChineseEnglishMode(
				g_AppState->desktopShell.LastNonShellForeground(),
				pill);
		}
		else if (id >= kImeMenuSourceBase)
		{
			g_AppState->imeService.ActivateSource(
				static_cast<size_t>(id - kImeMenuSourceBase),
				g_AppState->desktopShell.LastNonShellForeground());
		}
	};
	g_AppState->imeMenu.onClose = []
	{
		if (g_AppState) g_AppState->panel.SetImeMenuOpen(false);
	};
	g_AppState->imeOsd.onCommitIndex = [](int index)
	{
		if (g_AppState)
			g_AppState->imeService.ActivateSource(
				static_cast<size_t>(index),
				g_AppState->desktopShell.LastNonShellForeground());
	};
	g_AppState->imeOsd.onResetHook = []
	{
		// The OSD watchdog committed a session the hook never saw end; drop
		// the modifier bookkeeping so the next Win tap starts clean.
		if (g_AppState) g_AppState->desktopShell.ForceResetImeSwitchHookState();
	};
	g_AppState->panel.SetWheelCallback(
		[](int detents)
		{
			if (g_AppState) g_AppState->systemStatus.AdjustVolumeByWheel(detents);
		});
	g_AppState->quickSettings.onSuspend = [hwnd]
	{
		TriggerSuspend(hwnd);
	};
	g_AppState->quickSettings.onExit = [hwnd]
	{
		PostMessageW(hwnd, WM_CLOSE, 0, 0);
	};
	g_AppState->quickSettings.onVolumeChanged = [](float v)
	{
		if (g_AppState) g_AppState->systemStatus.SetVolumeScalar(v);
	};
	g_AppState->quickSettings.onMuteToggled = []
	{
		if (g_AppState) g_AppState->systemStatus.ToggleMute(true);
	};
	g_AppState->quickSettings.onBrightnessChanged = [](int pct)
	{
		if (g_AppState) g_AppState->systemStatus.SetBrightnessPercent(pct);
	};
	g_AppState->quickSettings.onImeTileClicked = []
	{
		if (!g_AppState) return;
		if (g_AppState->imeService.IsRunning())
		{
			// The tile is a shortcut to the same dropdown the IME pill opens;
			// quick settings itself closes first so the menu never stacks on it.
			if (g_AppState->quickSettings.IsVisible()) g_AppState->quickSettings.Toggle();
			ShowImeDropdown();
		}
		else
			g_AppState->systemStatus.ToggleInputMethod(
				g_AppState->desktopShell.LastNonShellForeground());
	};
	g_AppState->quickSettings.onClose = []
	{
		if (g_AppState) g_AppState->panel.SetQuickSettingsOpen(false);
	};
	g_AppState->desktopShell.SetAppCommandCallback(
		[](int cmd)
		{
			if (!g_AppState) return;
			switch (cmd)
			{
				case APPCOMMAND_VOLUME_UP:
					g_AppState->systemStatus.AdjustVolumeByWheel(+1);
					break;
				case APPCOMMAND_VOLUME_DOWN:
					g_AppState->systemStatus.AdjustVolumeByWheel(-1);
					break;
				case APPCOMMAND_VOLUME_MUTE:
					g_AppState->systemStatus.ToggleMute(true);
					break;
				default:
					break;
			}
		});

	// Every piece of floating chrome joins the window-list exclusion set so
	// Intellihide never reacts to the shell's own surfaces.
	g_AppState->desktopShell.RegisterOwnWindow(g_AppState->panel.Handle());
	g_AppState->desktopShell.RegisterOwnWindow(g_AppState->quickSettings.Handle());
	g_AppState->desktopShell.RegisterOwnWindow(g_AppState->osd.Handle());
	g_AppState->desktopShell.RegisterOwnWindow(g_AppState->altTab.Handle());
	g_AppState->desktopShell.RegisterOwnWindow(g_AppState->trayOverflow.Handle());
	g_AppState->desktopShell.RegisterOwnWindow(g_AppState->imeMenu.Handle());
	g_AppState->desktopShell.RegisterOwnWindow(g_AppState->panelTooltip.Handle());
	g_AppState->desktopShell.RegisterOwnWindow(g_AppState->imeOsd.Handle());
	g_AppState->desktopShell.SetPanelHookTarget(g_AppState->panel.Handle());
	g_AppState->desktopShell.SetPanelStatusPillRectPx(
		g_AppState->panel.StatusPillScreenRectPx());
	if (pinBottom && !g_AppState->desktopShell.IsShellRegistered())
		SetWindowPos(
			hwnd,
			HWND_BOTTOM,
			0,
			0,
			0,
			0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);

	// Input hooks: Win-key tap targets the desktop host window, the bottom
	// edge mouse probe posts its state changes straight into the dash window.
	// Takeover mode additionally swallows the snap/desktop/digit chords and
	// the whole Alt+Tab family before win32k's own handlers ever see them.
	g_AppState->desktopShell.InstallInputHooks(
		hwnd,
		g_AppState->dash.Handle(),
		g_AppState->takeoverKeys);
	g_AppState->dash.OnWindowsChanged();
	{
		bool elevated = false;
		if (HANDLE token = nullptr; OpenProcessToken(
			GetCurrentProcess(),
			TOKEN_QUERY,
			&token))
		{
			TOKEN_ELEVATION te{};
			DWORD           len = 0;
			if (GetTokenInformation(token, TokenElevation, &te, sizeof(te), &len))
				elevated = te.TokenIsElevated != 0;
			CloseHandle(token);
		}
		wchar_t diag[256]{};
		swprintf_s(
			diag,
			L"startup shellRegistered=%d hookRegistered=%d elevated=%d pinBottom=%d takeover=%d",
			g_AppState->desktopShell.IsShellRegistered() ? 1 : 0,
			g_AppState->desktopShell.IsShellHookRegistered() ? 1 : 0,
			elevated ? 1 : 0,
			pinBottom ? 1 : 0,
			g_AppState->takeoverKeys ? 1 : 0);
		LogShellDiagnostic(diag);
	}
	RegisterHotKey(hwnd, 1, MOD_CONTROL | MOD_SHIFT | MOD_ALT | MOD_NOREPEAT, 'Q');
	RegisterHotKey(hwnd, 2, MOD_ALT | MOD_NOREPEAT, VK_SPACE);
	RegisterSuspendHotKey(hwnd);

	for (;;)
	{
		const bool anyAnim = g_AppState && (g_AppState->anim.HasActiveAnimations()
			|| g_AppState->spotlight.HasActiveAnimations()
			|| g_AppState->dash.HasActiveAnimations()
			|| g_AppState->panel.HasActiveAnimations()
			|| g_AppState->quickSettings.HasActiveAnimations()
			|| g_AppState->osd.HasActiveAnimations()
			|| g_AppState->imeOsd.HasActiveAnimations()
			|| g_AppState->trayOverflow.HasActiveAnimations());

		if (!anyAnim)
		{
			// Idle: sleep inside a single kernel wait that wakes for window
			// messages AND for the launcher telling us the input desktop is
			// back (resume) or that the session is shutting down.
			HANDLE waits[2] = {};
			int    count    = 0;
			if (g_AppState && g_AppState->hResumedEvent) waits[count++] = g_AppState->
					hResumedEvent;
			if (g_AppState && g_AppState->hExitRequestEvent) waits[count++] = g_AppState->
					hExitRequestEvent;

			if (count > 0)
			{
				MsgWaitForMultipleObjects(
					static_cast<DWORD>(count),
					waits,
					FALSE,
					INFINITE,
					QS_ALLINPUT);
				// Drain whatever combination of input and session events woke us.
				MSG  msg{};
				BOOL sawQuit = FALSE;
				while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
				{
					if (msg.message == WM_QUIT) sawQuit = TRUE;
					TranslateMessage(&msg);
					DispatchMessageW(&msg);
				}
				if (sawQuit) break;
				if (!g_AppState) break;
				PollSessionEvents(hwnd);
				// A WM_CLOSE posted by the exit request is dispatched on the
				// next pass through the loop's input branch.
				continue;
			}

			MSG  msg{};
			BOOL r = GetMessageW(&msg, nullptr, 0, 0);
			if (r == 0 || r == -1) break;
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
			continue;
		}

		// Animated: session events are polled once per frame so a resume or a
		// graceful exit request never waits behind rendering work.
		PollSessionEvents(hwnd);

		MSG msg{};
		while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
		{
			if (msg.message == WM_QUIT) goto quit;
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
		if (!g_AppState) break;

		LARGE_INTEGER t0{}, t1{}, freq{};
		QueryPerformanceCounter(&t0);

		if (g_AppState->anim.HasActiveAnimations())
		{
			RenderShellFrame(hwnd);
			ValidateRect(hwnd, nullptr);
		}
		if (g_AppState && g_AppState->spotlight.HasActiveAnimations())
			g_AppState->spotlight.RenderAnimatedFrame();
		if (g_AppState && g_AppState->dash.HasActiveAnimations())
			g_AppState->dash.RenderAnimatedFrame();
		if (g_AppState && g_AppState->panel.HasActiveAnimations())
			g_AppState->panel.RenderAnimatedFrame();
		if (g_AppState && g_AppState->quickSettings.HasActiveAnimations())
			g_AppState->quickSettings.RenderAnimatedFrame();
		if (g_AppState && g_AppState->osd.HasActiveAnimations())
			g_AppState->osd.RenderAnimatedFrame();
		if (g_AppState && g_AppState->imeOsd.HasActiveAnimations())
			g_AppState->imeOsd.RenderAnimatedFrame();
		if (g_AppState && g_AppState->trayOverflow.HasActiveAnimations())
			g_AppState->trayOverflow.RenderAnimatedFrame();

		QueryPerformanceCounter(&t1);
		QueryPerformanceFrequency(&freq);
		const float frameMs = 1000.f * static_cast<float>(t1.QuadPart - t0.QuadPart) /
				static_cast<float>(freq.QuadPart);
		if (frameMs < 2.f && g_AppState && (g_AppState->anim.HasActiveAnimations() ||
			g_AppState->spotlight.HasActiveAnimations() || g_AppState->dash.
			HasActiveAnimations() || g_AppState->panel.HasActiveAnimations() || g_AppState
			->quickSettings.HasActiveAnimations() || g_AppState->osd.HasActiveAnimations()
			|| g_AppState->imeOsd.HasActiveAnimations() || g_AppState->trayOverflow.
			HasActiveAnimations()))
		{
			if (FAILED(DwmFlush()))
				Sleep(14);
		}
	}

quit:
	if (SUCCEEDED(comHr)) CoUninitialize();
	return 0;
}
