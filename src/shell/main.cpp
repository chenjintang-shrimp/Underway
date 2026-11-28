//
// Created by jimmy on 2026/11/27.
//
#include <Windows.h>
#include <windowsx.h>
#include <imm.h>
#include <d2d1.h>
#include <dwmapi.h>
#include <wincodec.h>
#include <wrl/client.h>
#include "../common/resource.h"
#include <algorithm>
#include <array>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

import shell.layout;
import shell.color;
import shell.d2d;
import shell.anim;
import shell.ui;
import shell.ime;
import shell.apps;

struct AppEntry
{
	const wchar_t* title;
	const wchar_t* relExe;
	const wchar_t* keywords;
};

static constexpr std::array<AppEntry, 4> kApps = {{
	{L"Notepad",      L"notepad.exe", L"记事本"},
	{L"Terminal",     L"cmd.exe", L"终端 命令行"},
	{L"PowerShell",   L"WindowsPowerShell\\v1.0\\powershell.exe", L"终端 命令行"},
	{L"Task Manager", L"taskmgr.exe", L"任务管理器 taskmgr"},
}};

struct AppState
{
	D2DContext                  d2d;
	Animator                  anim;
	FrameClock                clock;
	UiInput                     input;
	ImeController               ime;
	HANDLE                      hBackEvent = nullptr;
	std::array<std::wstring, 4> appPaths;
	std::wstring                searchQuery;
	int                         hovered        = -1;
	int                         wallpaperIndex = 0;
	int                         wallpaperFrom  = 0; // crossfade source side
	WORD                        lastMinute     = 0xFFFF;
	bool                        trackingMouse  = false;
	bool                        pinBottom      = false;
};

static AppState* g_AppState   = nullptr;
static bool      g_ForceD2D10 = false;

static std::filesystem::path WallpaperConfigPath()
{
	wchar_t local[32768]{};
	DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, static_cast<DWORD>(std::size(local)));
	if (!n || n >= std::size(local)) return {};
	return std::filesystem::path(local) / L"Underway" / L"wallpaper.cfg";
}

static constexpr int kWallpaperCount = 4;

static int LoadWallpaperIndex()
{
	auto path = WallpaperConfigPath();
	if (path.empty()) return 0;
	std::ifstream in(path);
	int idx = 0;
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
	// Restart the crossfade from zero towards the new index; the render pass
	// tweens it to completion in 320ms.
	g_AppState->anim.RestartTween(AnimId::Make("wallpaper.fade", 0), 0.f);
	g_AppState->wallpaperIndex = (g_AppState->wallpaperIndex + 1) % kWallpaperCount;
	SaveWallpaperIndex(g_AppState->wallpaperIndex);
	InvalidateRect(hwnd, nullptr, FALSE);
}


static bool ContainsCaseInsensitive(std::wstring_view haystack, std::wstring_view needle)
{
	if (needle.empty()) return true;
	auto it = std::search(
		haystack.begin(), haystack.end(),
		needle.begin(), needle.end(),
		[](wchar_t a, wchar_t b) { return std::towlower(a) == std::towlower(b); });
	return it != haystack.end();
}

static std::vector<size_t> FilterApps(std::wstring_view query)
{
	std::vector<size_t> indices;
	indices.reserve(kApps.size());
	for (size_t i = 0; i < kApps.size(); ++i)
	{
		if (ContainsCaseInsensitive(kApps[i].title, query) ||
			ContainsCaseInsensitive(kApps[i].relExe, query) || ContainsCaseInsensitive(kApps[i].keywords, query))
		{
			indices.push_back(i);
		}
	}
	return indices;
}

struct ShellLayout
{
	Rect screen;

	// #panel (32px top bar)
	Rect topBar;
	Rect activitiesPill;
	Rect clockPill;
	Rect powerPill;

	// Overview search + direct app grid on #222226
	Rect searchEntry;
	Rect gridArea;

	// #dash bottom dock
	Rect                dashBg;
	std::array<Rect, 4> dashApps;
	Rect                dashSep;
	Rect                dashPower;
};

static ShellLayout MakeLayout(float pixelWidth, float pixelHeight, float dpi)
{
	float scale = 96.f / dpi;
	ShellLayout L{};
	L.screen = Rect::FromSize(pixelWidth * scale, pixelHeight * scale);

	// 1. GNOME #panel: 32px full-width black top bar
	Rect work = L.screen;
	L.topBar  = work.TakeTop(32.f);
	{
		auto row         = RowLayout::Inside(L.topBar, 6.f, 4.f);
		L.activitiesPill = row.NextLeft(70.f);
		L.powerPill      = row.NextRight(36.f);
		L.clockPill      = L.topBar.Center(168.f, 24.f);
	}

	// 2. GNOME #dash: centered flat matte pill at bottom.
	// Tiles are square overview-tiles (radius 24 in the widget layer); the
	// container insets them by 8px vertically so the icon sits optically
	// centered with uniform breathing room — GNOME 51.1 proportions.
	constexpr float kDashTile = 56.f;
	constexpr float kDashGap  = 8.f;
	constexpr float kDashPadX = 12.f;
	constexpr float kDashSepW = 10.f;
	float dashW = kDashPadX * 2.f + kDashTile * 5.f + kDashGap * 4.f + kDashSepW + 4.f;
	Rect  dashZone = work.TakeBottom(96.f);
	L.dashBg = dashZone.Center((std::min)(dashW, work.w - 32.f), 72.f);
	{
		auto row = RowLayout::Inside(L.dashBg, kDashPadX, 8.f);
		for (size_t i = 0; i < kApps.size(); ++i)
			L.dashApps[i] = row.NextLeft(kDashTile, kDashGap);
		Rect sepSlot = row.NextLeft(kDashSepW, 4.f);
		L.dashSep    = sepSlot.Center(1.5f, 40.f);
		L.dashPower  = row.NextLeft(kDashTile);
	}

	// 3. GNOME Overview: .search-entry at top + open .app-grid centered in remaining space
	Rect searchZone = work.TakeTop(92.f);
	float searchW   = (std::clamp)(work.w * 0.34f, 440.f, 540.f);
	L.searchEntry   = searchZone.Center((std::min)(searchW, work.w - 48.f), 40.f);

	constexpr float kTileSize = 126.f;
	constexpr float kTileGap  = 20.f;
	float gridW = kTileSize * 4.f + kTileGap * 3.f;
	L.gridArea  = work.Center((std::min)(gridW, work.w - 48.f), kTileSize);
	return L;
}

static ShellLayout MakeLayout(HWND hwnd)
{
	RECT client{};
	GetClientRect(hwnd, &client);
	return MakeLayout(static_cast<float>(client.right), static_cast<float>(client.bottom),
		static_cast<float>(GetDpiForWindow(hwnd)));
}

static Rect AppTileRect(const ShellLayout& L, size_t visibleIndex, size_t visibleCount)
{
	if (visibleCount == 0 || visibleIndex >= visibleCount) return {};
	constexpr float kTileSize = 126.f;
	constexpr float kTileGap  = 20.f;
	float totalW = static_cast<float>(visibleCount) * kTileSize + static_cast<float>(visibleCount - 1) * kTileGap;
	float startX = L.gridArea.CenterX() - totalW * 0.5f;
	return {startX + static_cast<float>(visibleIndex) * (kTileSize + kTileGap), L.gridArea.y, kTileSize, kTileSize};
}

static int HitTest(const ShellLayout& L, const std::vector<size_t>& filtered, float x, float y)
{
	if (L.powerPill.Contains(x, y)) return 100;
	if (L.activitiesPill.Contains(x, y)) return 101;
	if (L.clockPill.Contains(x, y)) return 102;
	if (L.searchEntry.Contains(x, y)) return 103;
	if (L.dashPower.Contains(x, y)) return 200;
	for (size_t i = 0; i < L.dashApps.size(); ++i)
		if (L.dashApps[i].Contains(x, y)) return 210 + static_cast<int>(i);
	for (size_t i = 0; i < filtered.size(); ++i)
		if (AppTileRect(L, i, filtered.size()).Contains(x, y))
			return 300 + static_cast<int>(i);
	return -1;
}

static void UpdateMouse(HWND hwnd, LPARAM lParam)
{
	auto& state = *g_AppState;
	float scale = 96.f / static_cast<float>(GetDpiForWindow(hwnd));
	state.input.mouseX = static_cast<float>(GET_X_LPARAM(lParam)) * scale;
	state.input.mouseY = static_cast<float>(GET_Y_LPARAM(lParam)) * scale;

	auto layout   = MakeLayout(hwnd);
	auto filtered = FilterApps(state.searchQuery);
	int  hovered  = HitTest(layout, filtered, state.input.mouseX, state.input.mouseY);
	if (hovered != state.hovered)
	{
		state.hovered = hovered;
		InvalidateRect(hwnd, nullptr, FALSE);
	}
}

static void LaunchApp(size_t index)
{
	if (index == 1) LaunchTerminal();
	else if (index == 2) LaunchConhostApp(g_AppState->appPaths[index]);
	else LaunchAppWithDiagnostics(g_AppState->appPaths[index]);
}

static void FormatGnomeClock(wchar_t* buf, size_t count)
{
	static constexpr const wchar_t* kMonths[] = {
		L"", L"Jan", L"Feb", L"Mar", L"Apr", L"May", L"Jun",
		L"Jul", L"Aug", L"Sep", L"Oct", L"Nov", L"Dec"
	};
	SYSTEMTIME t{};
	GetLocalTime(&t);
	const wchar_t* month = (t.wMonth >= 1 && t.wMonth <= 12) ? kMonths[t.wMonth] : L"";
	swprintf_s(buf, count, L"%s %u  %02u:%02u", month, t.wDay, t.wHour, t.wMinute);
}

// Query the Windows reduced-motion setting (System Properties → Performance
// → "Animate controls and elements inside windows").
static bool SystemAnimationsEnabled()
{
	BOOL enabled = TRUE;
	SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0);
	return enabled != FALSE;
}

struct FrameActions
{
	bool exitClicked     = false;
	bool switchWallpaper = false;
	int  launchIndex     = -1;
};

// One complete render pass — shared by WM_PAINT and active animation frames.
// Steps the animation clock, draws the shell and consumes the click edge.
static FrameActions RenderShellFrame(HWND hwnd)
{
	FrameActions actions{};
	auto&        state = *g_AppState;
	auto&        d2d   = state.d2d;
	auto&        input = state.input;

	LARGE_INTEGER t0{}, t1{};
	QueryPerformanceCounter(&t0);

	const float dt = state.clock.Tick();
	state.anim.BeginFrame(dt);

	RECT rc{0, 0, 1707, 1067};
	float frameDpi = 96.f;
	if (hwnd)
	{
		GetClientRect(hwnd, &rc);
		frameDpi = static_cast<float>(GetDpiForWindow(hwnd));
	}
	if (d2d.BeginFrame(hwnd))
	{
		auto layout   = MakeLayout(static_cast<float>(rc.right - rc.left), static_cast<float>(rc.bottom - rc.top), frameDpi);
		auto filtered = FilterApps(state.searchQuery);
		UiContext ui{d2d, state.anim, input};

		// 1. Embedded SVG desktop wallpaper + gradient scrim. Crossfade between
		//    the previous and current wallpaper over 320ms.
		d2d.Clear(Gnome::kOverviewBg);
		Rect workArea{0.f, layout.topBar.Bottom(), layout.screen.w, (std::max)(0.f, layout.screen.h - layout.topBar.h)};
		static constexpr UINT kWallpaperIds[kWallpaperCount] = {
			IDR_WALLPAPER_MOSAIC,
			IDR_WALLPAPER_PRISMS,
			IDR_WALLPAPER_LCD,
			IDR_WALLPAPER_BLOBS,
		};
		static constexpr float kWallpaperScrim[kWallpaperCount] = {0.22f, 0.16f, 0.12f, 0.14f};
		int wIdx = (std::clamp)(state.wallpaperIndex, 0, kWallpaperCount - 1);

		float fade = state.anim.TweenFloat(AnimId::Make("wallpaper.fade", 0), 1.f, 0.32f, ease::InOutCubic);
		int   from = (std::clamp)(state.wallpaperFrom, 0, kWallpaperCount - 1);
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

		// Gradient scrim: deeper at the very top (behind #panel) and bottom
		// (behind #dash), translucent in the middle — scaled per wallpaper.
		{
			const float s = kWallpaperScrim[wIdx];
			LinearGradient scrim{};
			scrim.x0 = 0.f; scrim.y0 = 0.f; scrim.x1 = 0.f; scrim.y1 = 1.f;
			scrim.stops = {
				{0.00f, Color::FromHex(0x0E121B, (std::min)(1.f, s * 2.2f))},
				{0.30f, Color::FromHex(0x0E121B, s * 0.7f)},
				{0.72f, Color::FromHex(0x0E121B, s * 0.8f)},
				{1.00f, Color::FromHex(0x0E121B, (std::min)(1.f, s * 2.6f))},
			};
			d2d.FillRect(workArea, Paint{scrim});
		}

		// 2. #panel (solid #000000 32px top bar)
		d2d.FillRect(layout.topBar, Gnome::kPanelBg, 1.f);
		if (PanelActivitiesIndicator(ui, layout.activitiesPill, wIdx, kWallpaperCount))
			actions.switchWallpaper = true;
		{
			wchar_t clockBuf[32]{};
			FormatGnomeClock(clockBuf, 32);
			PanelTextPill(ui, layout.clockPill, clockBuf);
		}
		if (PanelPowerButton(ui, layout.powerPill))
			actions.exitClicked = true;

		// 3. .search-entry pill
		DrawGnomeSearchEntry(ui, layout.searchEntry,
			state.searchQuery, state.ime.preedit, !state.searchQuery.empty() || !state.ime.preedit.empty());

		// 4. Open .app-grid directly on overview surface (zero outer box card)
		if (filtered.empty())
		{
			d2d.DrawLabel(layout.gridArea, L"No results", 14.f, Gnome::kFgMuted, 0.9f,
				TextAlign::Center, FontWeight::Regular);
		}
		else
		{
			for (size_t i = 0; i < filtered.size(); ++i)
			{
				size_t idx  = filtered[i];
				Rect   tile = AppTileRect(layout, i, filtered.size());
				if (OverviewAppTile(ui, tile, static_cast<int>(idx), state.appPaths[idx], kApps[idx].title))
					actions.launchIndex = static_cast<int>(idx);
			}
		}

		// 5. #dash floating pill: elevation shadow + gradient surface + hairline
		DrawDashSurface(ui, layout.dashBg);
		for (size_t i = 0; i < kApps.size(); ++i)
		{
			if (DashAppIcon(ui, layout.dashApps[i], static_cast<int>(i), state.appPaths[i], kApps[i].title))
				actions.launchIndex = static_cast<int>(i);
		}
		d2d.FillRect(layout.dashSep, 0xFFFFFF, 0.16f);
		if (DashPowerButton(ui, layout.dashPower))
			actions.exitClicked = true;

		UINT64 epoch = d2d.epoch;
		d2d.EndFrame();
		if (hwnd && epoch != d2d.epoch) InvalidateRect(hwnd, nullptr, FALSE);
	}

	state.anim.EndFrame();
	// Click edges are consumed exactly once, in the first frame rendered after
	// WM_LBUTTONUP — subsequent animation frames cannot replay them.
	input.clicked = false;

	// Frame pacing guard: when presentation did not block on VSync (occluded
	// window, or the pure D2D 1.0 Hwnd fallback), an active animation would
	// spin the CPU at 100%. DwmFlush waits for the composition engine instead.
	QueryPerformanceCounter(&t1);
	LARGE_INTEGER freq{};
	QueryPerformanceFrequency(&freq);
	const float frameMs = 1000.f * static_cast<float>(t1.QuadPart - t0.QuadPart) / static_cast<float>(freq.QuadPart);
	if (frameMs < 2.f && state.anim.HasActiveAnimations())
	{
		if (FAILED(DwmFlush()))
			Sleep(14);
	}

	return actions;
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	switch (msg)
	{
		case WM_WINDOWPOSCHANGING:
			if (g_AppState && g_AppState->pinBottom)
			{
				auto* wp           = reinterpret_cast<WINDOWPOS*>(lParam);
				wp->hwndInsertAfter = HWND_BOTTOM;
				wp->flags &= ~SWP_NOZORDER;
			}
			return 0;

		case WM_ERASEBKGND:
			return 1;

		case WM_CREATE:
		{
			auto* cs          = reinterpret_cast<const CREATESTRUCTW*>(lParam);
			auto* state       = new AppState();
			state->pinBottom      = cs && cs->lpCreateParams != nullptr;
			state->wallpaperIndex = LoadWallpaperIndex();
			state->wallpaperFrom  = state->wallpaperIndex;
			state->hBackEvent     = OpenEventW(EVENT_MODIFY_STATE, FALSE, L"Local\\UnderwayBackEvent");
			if (FAILED(state->d2d.InitIndependent(g_ForceD2D10)))
			{
				if (state->hBackEvent) CloseHandle(state->hBackEvent);
				delete state;
				return -1;
			}
			state->anim.SetAnimationsEnabled(SystemAnimationsEnabled());
			for (size_t i = 0; i < kApps.size(); ++i)
				state->appPaths[i] = i == 1 ? ResolveBestTerminal() : ResolveSystemBinary(kApps[i].relExe);

			SYSTEMTIME t{};
			GetLocalTime(&t);
			state->lastMinute = t.wMinute;

			g_AppState = state;
			// Poll every 2s and ONLY invalidate when the displayed minute actually changes (zero idle GPU!)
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
				g_AppState->anim.SetAnimationsEnabled(SystemAnimationsEnabled());
			return 0;

		case WM_TIMER:
			if (wParam == 1 && g_AppState)
			{
				if (g_AppState->pinBottom && !GetForegroundWindow()) SetForegroundWindow(hwnd);
				SYSTEMTIME t{};
				GetLocalTime(&t);
				if (t.wMinute != g_AppState->lastMinute)
				{
					g_AppState->lastMinute = t.wMinute;
					InvalidateRect(hwnd, nullptr, FALSE);
				}
			}
			return 0;

		case WM_SETFOCUS:
			if (g_AppState)
			{
				auto layout = MakeLayout(hwnd);
				float caret = kSearchEntryTextOffset + g_AppState->d2d.MeasureTextWidth(g_AppState->searchQuery, 13.5f);
				g_AppState->ime.UpdateAnchor(hwnd, layout.searchEntry, caret);
			}
			return 0;

		case WM_IME_STARTCOMPOSITION:
			if (g_AppState)
			{
				auto layout = MakeLayout(hwnd);
				float caret = kSearchEntryTextOffset + g_AppState->d2d.MeasureTextWidth(g_AppState->searchQuery, 13.5f);
				g_AppState->ime.UpdateAnchor(hwnd, layout.searchEntry, caret);
			}
			return 0;

		case WM_IME_COMPOSITION:
			if (g_AppState)
			{
				auto event = g_AppState->ime.HandleComposition(hwnd, lParam);
				if (event.hasCommit) g_AppState->searchQuery += event.committed;
				auto layout = MakeLayout(hwnd);
				float offset = kSearchEntryTextOffset
					+ g_AppState->d2d.MeasureTextWidth(g_AppState->searchQuery, 13.5f)
					+ g_AppState->d2d.MeasureTextWidth(g_AppState->ime.preedit, 13.5f);
				g_AppState->ime.UpdateAnchor(hwnd, layout.searchEntry, offset);
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;

		case WM_IME_REQUEST:
			if (g_AppState && wParam == IMR_QUERYCHARPOSITION)
			{
				auto* pos    = reinterpret_cast<const IMECHARPOSITION*>(lParam);
				auto  layout = MakeLayout(hwnd);
				size_t charIdx = pos ? (std::min<size_t>)(pos->dwCharPos, g_AppState->ime.preedit.size()) : 0;
				std::wstring_view prefix(g_AppState->ime.preedit.data(), charIdx);
				float offset = kSearchEntryTextOffset
					+ g_AppState->d2d.MeasureTextWidth(g_AppState->searchQuery, 13.5f)
					+ g_AppState->d2d.MeasureTextWidth(prefix, 13.5f);
				if (g_AppState->ime.HandleCharPositionRequest(hwnd, lParam, layout.searchEntry, offset))
					return TRUE;
			}
			return DefWindowProcW(hwnd, msg, wParam, lParam);

		case WM_IME_ENDCOMPOSITION:
			if (g_AppState) { g_AppState->ime.ClearPreedit(); InvalidateRect(hwnd, nullptr, FALSE); }
			return 0;

		case WM_KEYDOWN:
			if (wParam == VK_F2)
			{
				ToggleWallpaper(hwnd);
				return 0;
			}
			return DefWindowProcW(hwnd, msg, wParam, lParam);

		case WM_CHAR:
			if (g_AppState)
			{
				auto ch = static_cast<wchar_t>(wParam);
				if (ch == L'\b')
				{
					if (!g_AppState->searchQuery.empty())
					{
						g_AppState->searchQuery.pop_back();
						InvalidateRect(hwnd, nullptr, FALSE);
					}
				}
				else if (ch == L'\r')
				{
					auto filtered = FilterApps(g_AppState->searchQuery);
					if (!filtered.empty())
						LaunchApp(filtered[0]);
				}
				else if (ch == 27)
				{
					if (!g_AppState->searchQuery.empty())
					{
						g_AppState->searchQuery.clear();
						InvalidateRect(hwnd, nullptr, FALSE);
					}
				}
				else if (ch >= 32 && g_AppState->searchQuery.size() < 40)
				{
					g_AppState->searchQuery.push_back(ch);
					InvalidateRect(hwnd, nullptr, FALSE);
				}
			}
			return 0;

		case WM_MOUSEMOVE:
			if (g_AppState)
			{
				UpdateMouse(hwnd, lParam);
				if (!g_AppState->trackingMouse)
				{
					TRACKMOUSEEVENT tracking{sizeof(tracking), TME_LEAVE, hwnd, 0};
					g_AppState->trackingMouse = TrackMouseEvent(&tracking) != FALSE;
				}
			}
			return 0;

		case WM_MOUSELEAVE:
			if (g_AppState)
			{
				g_AppState->trackingMouse = false;
				g_AppState->input.mouseX = g_AppState->input.mouseY = -1.f;
				if (g_AppState->hovered != -1)
				{
					g_AppState->hovered = -1;
					InvalidateRect(hwnd, nullptr, FALSE);
				}
			}
			return 0;

		case WM_LBUTTONDOWN:
			if (g_AppState)
			{
				SetForegroundWindow(hwnd);
				SetFocus(hwnd);
				UpdateMouse(hwnd, lParam);
				auto& input     = g_AppState->input;
				input.pressX    = input.mouseX;
				input.pressY    = input.mouseY;
				input.mouseDown = true;
				SetCapture(hwnd);
				if (g_AppState->hovered != -1) InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;

		case WM_LBUTTONUP:
			if (g_AppState && g_AppState->input.mouseDown)
			{
				UpdateMouse(hwnd, lParam);
				auto& input     = g_AppState->input;
				input.mouseDown = false;
				input.clicked   = true;
				ReleaseCapture();
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;

		case WM_CAPTURECHANGED:
			if (g_AppState && g_AppState->input.mouseDown)
			{
				g_AppState->input.mouseDown = false;
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;

		case WM_PAINT:
		{
			PAINTSTRUCT  ps{};
			FrameActions actions{};

			BeginPaint(hwnd, &ps);
			if (g_AppState)
				actions = RenderShellFrame(hwnd);
			EndPaint(hwnd, &ps);

			if (actions.exitClicked) PostMessageW(hwnd, WM_CLOSE, 0, 0);
			if (actions.switchWallpaper) ToggleWallpaper(hwnd);
			if (actions.launchIndex >= 0) LaunchApp(static_cast<size_t>(actions.launchIndex));
			return 0;
		}

		case WM_HOTKEY:
			if (wParam == 1) SendMessageW(hwnd, WM_CLOSE, 0, 0);
			return 0;

		case WM_CLOSE:
			if (g_AppState && g_AppState->hBackEvent) SetEvent(g_AppState->hBackEvent);
			DestroyWindow(hwnd);
			return 0;

		case WM_DESTROY:
			KillTimer(hwnd, 1);
			UnregisterHotKey(hwnd, 1);
			if (g_AppState)
			{
				if (g_AppState->hBackEvent) CloseHandle(g_AppState->hBackEvent);
				delete g_AppState;
				g_AppState = nullptr;
			}
			PostQuitMessage(0);
			return 0;

		default:
			return DefWindowProcW(hwnd, msg, wParam, lParam);
	}
}

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR pCmdLine, int)
{
	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	const bool    pinBottom = pCmdLine && wcsstr(pCmdLine, L"--wallpaper") != nullptr;
	g_ForceD2D10            = pCmdLine && wcsstr(pCmdLine, L"--d2d10") != nullptr;

	// --selftest: render one frame into a WIC bitmap render target (pure D2D
	// 1.0, no swapchain) and write it as a PNG next to the working directory.
	// This is the ground-truth pixel verification path — immune to whatever
	// PrintWindow/DWM do with flip-model surfaces.
	if (pCmdLine && wcsstr(pCmdLine, L"--selftest") != nullptr && wcsstr(pCmdLine, L"--selftest-hover") == nullptr)
	{
		const UINT kW = 1707, kH = 1067;
		int        rc  = 0;
		// Scoped: all D2D/WIC COM members of AppState must release BEFORE
		// CoUninitialize tears the apartment down, or teardown is UB.
		{
		AppState   state{};
		state.wallpaperIndex = LoadWallpaperIndex();
		state.wallpaperFrom  = state.wallpaperIndex;
		state.anim.SetAnimationsEnabled(SystemAnimationsEnabled());
		for (size_t i = 0; i < kApps.size(); ++i)
			state.appPaths[i] = i == 1 ? ResolveBestTerminal() : ResolveSystemBinary(kApps[i].relExe);
		SYSTEMTIME st{};
		GetLocalTime(&st);
		state.lastMinute = st.wMinute;

		if (FAILED(state.d2d.InitIndependent(false)))
		{
			fwprintf(stderr, L"selftest: InitIndependent failed\n");
			if (SUCCEEDED(comHr)) CoUninitialize();
			return 10;
		}
		g_AppState = &state;

		Microsoft::WRL::ComPtr<IWICBitmap> wicBitmap;
		Microsoft::WRL::ComPtr<ID2D1RenderTarget> wicTarget;
		HRESULT hr = state.d2d.wicFactory->CreateBitmap(kW, kH,
			GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnDemand, wicBitmap.GetAddressOf());
		if (SUCCEEDED(hr))
		{
			auto props = D2D1::RenderTargetProperties(
				D2D1_RENDER_TARGET_TYPE_DEFAULT,
				D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
				96.f, 96.f);
			hr = state.d2d.d2dFactory->CreateWicBitmapRenderTarget(
				wicBitmap.Get(), &props, wicTarget.GetAddressOf());
		}
		if (SUCCEEDED(hr))
		{
			state.d2d.AdoptExternalTarget(wicTarget.Get());
			RenderShellFrame(nullptr);

			// PNG encode: copy into an encoder-initialized frame.
			Microsoft::WRL::ComPtr<IWICStream> stream;
			Microsoft::WRL::ComPtr<IWICBitmapEncoder> encoder;
			Microsoft::WRL::ComPtr<IWICBitmapFrameEncode> frame;
			hr = state.d2d.wicFactory->CreateStream(stream.GetAddressOf());
			if (SUCCEEDED(hr)) hr = stream->InitializeFromFilename(L"selftest_shell.png", GENERIC_WRITE);
			if (SUCCEEDED(hr)) hr = state.d2d.wicFactory->CreateEncoder(
				GUID_ContainerFormatPng, nullptr, encoder.GetAddressOf());
			if (SUCCEEDED(hr)) hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
			if (SUCCEEDED(hr)) hr = encoder->CreateNewFrame(frame.GetAddressOf(), nullptr);
			if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
			if (SUCCEEDED(hr)) hr = frame->SetSize(kW, kH);
			WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppPBGRA;
			if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&fmt);
			if (SUCCEEDED(hr)) hr = frame->WriteSource(wicBitmap.Get(), nullptr);
			if (SUCCEEDED(hr)) hr = frame->Commit();
			if (SUCCEEDED(hr)) hr = encoder->Commit();
			if (FAILED(hr))
			{
				fwprintf(stderr, L"selftest: encode failed %08lx\n", (unsigned long)hr);
				rc = 11;
			}
			else
			{
				wprintf(L"selftest: wrote selftest_shell.png (%ux%u)\n", kW, kH);
			}
		}
		else
		{
			fwprintf(stderr, L"selftest: render target creation failed %08lx\n", (unsigned long)hr);
			rc = 12;
		}
		g_AppState = nullptr;
		state.d2d.AdoptExternalTarget(nullptr);
		wicTarget.Reset();
		wicBitmap.Reset();
		} // state dies here, while COM is still alive
		if (SUCCEEDED(comHr)) CoUninitialize();
		return rc;
	}
	// --selftest-hover: like --selftest, but parks the mouse over the first
	// app-grid tile and steps 30 fixed-dt frames so the hover springs settle
	// into their steady state — the ground truth for interaction visuals.
	if (pCmdLine && wcsstr(pCmdLine, L"--selftest-hover") != nullptr)
	{
		const UINT kW = 1707, kH = 1067;
		int        rc  = 0;
		{
		AppState   state{};
		state.wallpaperIndex = LoadWallpaperIndex();
		state.wallpaperFrom  = state.wallpaperIndex;
		state.anim.SetAnimationsEnabled(true);
		for (size_t i = 0; i < kApps.size(); ++i)
			state.appPaths[i] = i == 1 ? ResolveBestTerminal() : ResolveSystemBinary(kApps[i].relExe);
		SYSTEMTIME st{};
		GetLocalTime(&st);
		state.lastMinute = st.wMinute;

		if (FAILED(state.d2d.InitIndependent(false)))
		{
			fwprintf(stderr, L"selftest-hover: InitIndependent failed\n");
			if (SUCCEEDED(comHr)) CoUninitialize();
			return 10;
		}
		g_AppState = &state;

		// Mouse over tile 0 of the app grid: rows are centered, tile width
		// 126, tile row at workArea center (see MakeLayout).
		ShellLayout probeLayout = MakeLayout(static_cast<float>(kW), static_cast<float>(kH), 96.f);
		if (wcsstr(pCmdLine, L"--selftest-hover-dash"))
		{
			// Park the mouse over the second dash tile (Terminal) so the
			// snug-tile state fill is exercised instead of the grid tile.
			state.input.mouseX = probeLayout.dashApps[1].CenterX();
			state.input.mouseY = probeLayout.dashApps[1].CenterY();
		}
		else
		{
			Rect tile0 = AppTileRect(probeLayout, 0, 4);
			state.input.mouseX = tile0.CenterX();
			state.input.mouseY = tile0.CenterY();
		}

		Microsoft::WRL::ComPtr<IWICBitmap> wicBitmap;
		Microsoft::WRL::ComPtr<ID2D1RenderTarget> wicTarget;
		HRESULT hr = state.d2d.wicFactory->CreateBitmap(kW, kH,
			GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnDemand, wicBitmap.GetAddressOf());
		if (SUCCEEDED(hr))
		{
			auto props = D2D1::RenderTargetProperties(
				D2D1_RENDER_TARGET_TYPE_DEFAULT,
				D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
				96.f, 96.f);
			hr = state.d2d.d2dFactory->CreateWicBitmapRenderTarget(
				wicBitmap.Get(), &props, wicTarget.GetAddressOf());
		}
		if (SUCCEEDED(hr))
		{
			state.d2d.AdoptExternalTarget(wicTarget.Get());
			// Fixed-dt stepping: FrameClock is wall-clock driven, so drive the
			// animator's time base directly for a deterministic settle.
			for (int frame = 0; frame < 30; ++frame)
			{
				// RenderShellFrame steps the clock itself; sleep enough that
				// each frame advances ~16ms.
				Sleep(16);
				RenderShellFrame(nullptr);
			}

			Microsoft::WRL::ComPtr<IWICStream> stream;
			Microsoft::WRL::ComPtr<IWICBitmapEncoder> encoder;
			Microsoft::WRL::ComPtr<IWICBitmapFrameEncode> frame;
			hr = state.d2d.wicFactory->CreateStream(stream.GetAddressOf());
			if (SUCCEEDED(hr)) hr = stream->InitializeFromFilename(L"selftest_hover.png", GENERIC_WRITE);
			if (SUCCEEDED(hr)) hr = state.d2d.wicFactory->CreateEncoder(
				GUID_ContainerFormatPng, nullptr, encoder.GetAddressOf());
			if (SUCCEEDED(hr)) hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
			if (SUCCEEDED(hr)) hr = encoder->CreateNewFrame(frame.GetAddressOf(), nullptr);
			if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
			if (SUCCEEDED(hr)) hr = frame->SetSize(kW, kH);
			WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppPBGRA;
			if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&fmt);
			if (SUCCEEDED(hr)) hr = frame->WriteSource(wicBitmap.Get(), nullptr);
			if (SUCCEEDED(hr)) hr = frame->Commit();
			if (SUCCEEDED(hr)) hr = encoder->Commit();
			if (FAILED(hr))
			{
				fwprintf(stderr, L"selftest-hover: encode failed %08lx\n", (unsigned long)hr);
				rc = 11;
			}
			else
			{
				wprintf(L"selftest-hover: wrote selftest_hover.png (%ux%u)\n", kW, kH);
			}
		}
		else
		{
			fwprintf(stderr, L"selftest-hover: render target creation failed %08lx\n", (unsigned long)hr);
			rc = 12;
		}
		g_AppState = nullptr;
		state.d2d.AdoptExternalTarget(nullptr);
		wicTarget.Reset();
		wicBitmap.Reset();
		}
		if (SUCCEEDED(comHr)) CoUninitialize();
		return rc;
	}


	WNDCLASSEXW wc{sizeof(wc)};
	wc.style         = CS_HREDRAW | CS_VREDRAW;
	wc.lpfnWndProc   = WndProc;
	wc.hInstance     = hInstance;
	wc.hIcon         = static_cast<HICON>(LoadImageW(
        hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
	wc.hIconSm       = static_cast<HICON>(LoadImageW(
        hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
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
		0, 0, sw, sh,
		nullptr, nullptr, hInstance,
		pinBottom ? reinterpret_cast<LPVOID>(1) : nullptr);
	if (!hwnd)
	{
		if (SUCCEEDED(comHr)) CoUninitialize();
		return -2;
	}

	if (pinBottom)
		SetWindowPos(hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);

	RegisterHotKey(hwnd, 1, MOD_CONTROL | MOD_SHIFT | MOD_ALT | MOD_NOREPEAT, 'Q');

	// Hybrid on-demand frame scheduling:
	//   idle   — block in GetMessageW, zero CPU/GPU;
	//   active — drain the queue non-blocking, then render one VSync-paced
	//            frame per loop iteration until every animation comes to rest.
	for (;;)
	{
		const bool animated = g_AppState && g_AppState->anim.HasActiveAnimations();

		if (!animated)
		{
			MSG  msg{};
			BOOL r = GetMessageW(&msg, nullptr, 0, 0);
			if (r == 0 || r == -1) break;
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
			continue;
		}

		MSG msg{};
		while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
		{
			if (msg.message == WM_QUIT) goto quit;
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
		if (!g_AppState) break;

		{
			FrameActions actions = RenderShellFrame(hwnd);
			ValidateRect(hwnd, nullptr);
			if (actions.exitClicked) PostMessageW(hwnd, WM_CLOSE, 0, 0);
			if (actions.switchWallpaper) ToggleWallpaper(hwnd);
			if (actions.launchIndex >= 0) LaunchApp(static_cast<size_t>(actions.launchIndex));
		}
	}

quit:
	if (SUCCEEDED(comHr)) CoUninitialize();
	return 0;
}
