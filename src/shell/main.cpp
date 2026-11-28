//
// Created by jimmy on 2026/11/27.
//
#include <Windows.h>
#include <windowsx.h>
#include <imm.h>
#include <d2d1.h>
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
import shell.d2d;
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
	UiInput                     input;
	ImeController               ime;
	HANDLE                      hBackEvent = nullptr;
	std::array<std::wstring, 4> appPaths;
	std::wstring                searchQuery;
	int                         hovered        = -1;
	int                         wallpaperIndex = 0;
	WORD                        lastMinute     = 0xFFFF;
	bool                        trackingMouse  = false;
	bool                        pinBottom      = false;
};

static AppState* g_AppState = nullptr;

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

static ShellLayout MakeLayout(HWND hwnd)
{
	RECT client{};
	GetClientRect(hwnd, &client);
	float scale = 96.f / static_cast<float>(GetDpiForWindow(hwnd));
	ShellLayout L{};
	L.screen = Rect::FromSize(client.right * scale, client.bottom * scale);

	// 1. GNOME #panel: 32px full-width black top bar
	Rect work = L.screen;
	L.topBar  = work.TakeTop(32.f);
	{
		auto row         = RowLayout::Inside(L.topBar, 6.f, 4.f);
		L.activitiesPill = row.NextLeft(70.f);
		L.powerPill      = row.NextRight(36.f);
		L.clockPill      = L.topBar.Center(168.f, 24.f);
	}

	// 2. GNOME #dash: centered flat matte pill at bottom
	constexpr float kDashTile = 52.f;
	constexpr float kDashGap  = 6.f;
	constexpr float kDashPadX = 12.f;
	float dashW = kDashPadX * 2.f + kDashTile * 5.f + kDashGap * 4.f + 17.f;
	Rect  dashZone = work.TakeBottom(96.f);
	L.dashBg = dashZone.Center((std::min)(dashW, work.w - 32.f), 72.f);
	{
		auto row = RowLayout::Inside(L.dashBg, kDashPadX, 10.f);
		for (size_t i = 0; i < kApps.size(); ++i)
			L.dashApps[i] = row.NextLeft(kDashTile, kDashGap);
		Rect sepSlot = row.NextLeft(13.f, 4.f);
		L.dashSep    = sepSlot.Center(1.f, 32.f);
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
			state->hBackEvent     = OpenEventW(EVENT_MODIFY_STATE, FALSE, L"Local\\UnderwayBackEvent");
			if (FAILED(state->d2d.InitIndependent()))
			{
				if (state->hBackEvent) CloseHandle(state->hBackEvent);
				delete state;
				return -1;
			}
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
			PAINTSTRUCT         ps{};
			bool                exitClicked     = false;
			bool                switchWallpaper = false;
			int                 launchIndex     = -1;

			BeginPaint(hwnd, &ps);
			if (g_AppState)
			{
				auto& d2d   = g_AppState->d2d;
				auto& input = g_AppState->input;
				if (d2d.BeginFrame(hwnd))
				{
					auto layout   = MakeLayout(hwnd);
					auto filtered = FilterApps(g_AppState->searchQuery);

					// 1. Embedded SVG desktop wallpaper rasterized on D2D 1.0 target + subtle Overview scrim
					d2d.Clear(Gnome::kOverviewBg);
					Rect workArea{0.f, layout.topBar.Bottom(), layout.screen.w, (std::max)(0.f, layout.screen.h - layout.topBar.h)};
					static constexpr UINT kWallpaperIds[kWallpaperCount] = {
						IDR_WALLPAPER_MOSAIC,
						IDR_WALLPAPER_PRISMS,
						IDR_WALLPAPER_LCD,
						IDR_WALLPAPER_BLOBS,
					};
					static constexpr float kWallpaperScrim[kWallpaperCount] = {0.22f, 0.16f, 0.12f, 0.14f};
					int wIdx = (std::clamp)(g_AppState->wallpaperIndex, 0, kWallpaperCount - 1);
					if (d2d.DrawSvgWallpaperCover(workArea, kWallpaperIds[wIdx]))
						d2d.FillRect(workArea, 0x0E121B, kWallpaperScrim[wIdx]);

					// 2. #panel (solid #000000 32px top bar)
					d2d.FillRect(layout.topBar, Gnome::kPanelBg, 1.f);
					if (PanelActivitiesIndicator(d2d, input, layout.activitiesPill, wIdx, kWallpaperCount))
						switchWallpaper = true;
					{
						wchar_t clockBuf[32]{};
						FormatGnomeClock(clockBuf, 32);
						PanelTextPill(d2d, input, layout.clockPill, clockBuf);
					}
					if (PanelPowerButton(d2d, input, layout.powerPill))
						exitClicked = true;

					// 3. .search-entry pill
					DrawGnomeSearchEntry(d2d, input, layout.searchEntry,
						g_AppState->searchQuery, g_AppState->ime.preedit, !g_AppState->searchQuery.empty() || !g_AppState->ime.preedit.empty());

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
							if (OverviewAppTile(d2d, input, tile, g_AppState->appPaths[idx], kApps[idx].title))
								launchIndex = static_cast<int>(idx);
						}
					}

					// 5. #dash floating flat dark pill at bottom
					d2d.FillRoundRect(layout.dashBg, 24.f, Gnome::kDashBg, 1.f);
					for (size_t i = 0; i < kApps.size(); ++i)
					{
						if (DashAppIcon(d2d, input, layout.dashApps[i], g_AppState->appPaths[i], kApps[i].title))
							launchIndex = static_cast<int>(i);
					}
					d2d.FillRect(layout.dashSep, 0xFFFFFF, 0.16f);
					if (DashPowerButton(d2d, input, layout.dashPower))
						exitClicked = true;

					UINT64 epoch = d2d.epoch;
					d2d.EndFrame();
					if (epoch != d2d.epoch) InvalidateRect(hwnd, nullptr, FALSE);
				}
				input.clicked = false;
			}
			EndPaint(hwnd, &ps);

			if (exitClicked) PostMessageW(hwnd, WM_CLOSE, 0, 0);
			if (switchWallpaper) ToggleWallpaper(hwnd);
			if (launchIndex >= 0) LaunchApp(static_cast<size_t>(launchIndex));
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

	MSG  msg{};
	BOOL bRet{};
	while ((bRet = GetMessageW(&msg, nullptr, 0, 0)) != 0)
	{
		if (bRet == -1) break;
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}

	if (SUCCEEDED(comHr)) CoUninitialize();
	return 0;
}
