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
	HANDLE                 hBackEvent = nullptr;
	HANDLE                 hSuspendEvent      = nullptr;
	HANDLE                 hResumedEvent      = nullptr;
	HANDLE                 hExitRequestEvent  = nullptr;
	bool                   suspendHotkeyRegistered = false;
	int                    hovered        = -1;
	int                    wallpaperIndex = 0;
	int                    wallpaperFrom  = 0;
	WORD                   lastMinute     = 0xFFFF;
	bool                   trackingMouse  = false;
	bool                   pinBottom      = false;
};

static AppState* g_AppState   = nullptr;
static bool      g_ForceD2D10 = false;

static void InitCatalog(AppCatalog& catalog)
{
	catalog.AddSource(std::make_unique<PinnedDefaultsSource>());
	catalog.AddSource(std::make_unique<StartMenuAppSource>());
	catalog.AddSource(std::make_unique<CustomAppSource>());
	catalog.Reload();
}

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
	g_AppState->anim.RestartTween(AnimId::Make("wallpaper.fade", 0), 0.f);
	g_AppState->wallpaperIndex = (g_AppState->wallpaperIndex + 1) % kWallpaperCount;
	SaveWallpaperIndex(g_AppState->wallpaperIndex);
	InvalidateRect(hwnd, nullptr, FALSE);
}

struct ShellLayout
{
	Rect screen;

	// #panel (32px top bar)
	Rect topBar;
	Rect activitiesPill;
	Rect clockPill;
	Rect searchPill;
	Rect suspendPill;
	Rect powerPill;
};

static ShellLayout MakeLayout(float pixelWidth, float pixelHeight, float dpi)
{
	float scale = 96.f / (dpi > 0.f ? dpi : 96.f);
	ShellLayout L{};
	L.screen = Rect::FromSize(pixelWidth * scale, pixelHeight * scale);

	// GNOME #panel: 32px full-width black top bar. The #dash dock is no
	// longer part of this surface: it lives in its own transparent window.
	Rect work = L.screen;
	L.topBar  = work.TakeTop(32.f);
	{
		auto row         = RowLayout::Inside(L.topBar, 6.f, 4.f);
		L.activitiesPill = row.NextLeft(70.f);
		L.powerPill      = row.NextRight(36.f, 4.f);
		L.suspendPill    = row.NextRight(32.f, 4.f);
		L.searchPill     = row.NextRight(32.f);
		L.clockPill      = L.topBar.Center(168.f, 24.f);
	}
	return L;
}

static ShellLayout MakeLayout(HWND hwnd)
{
	RECT client{};
	GetClientRect(hwnd, &client);
	return MakeLayout(static_cast<float>(client.right), static_cast<float>(client.bottom),
		static_cast<float>(GetDpiForWindow(hwnd)));
}

static int HitTest(const ShellLayout& L, float x, float y)
{
	if (L.powerPill.Contains(x, y)) return 100;
	if (L.activitiesPill.Contains(x, y)) return 101;
	if (L.clockPill.Contains(x, y)) return 102;
	if (L.searchPill.Contains(x, y)) return 103;
	if (L.suspendPill.Contains(x, y)) return 104;
	return -1;
}

static void UpdateMouse(HWND hwnd, LPARAM lParam)
{
	auto& state = *g_AppState;
	float scale = 96.f / static_cast<float>(GetDpiForWindow(hwnd));
	state.input.mouseX = static_cast<float>(GET_X_LPARAM(lParam)) * scale;
	state.input.mouseY = static_cast<float>(GET_Y_LPARAM(lParam)) * scale;

	auto layout  = MakeLayout(hwnd);
	int  hovered = HitTest(layout, state.input.mouseX, state.input.mouseY);
	if (hovered != state.hovered)
	{
		state.hovered = hovered;
		InvalidateRect(hwnd, nullptr, FALSE);
	}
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
		RegisterHotKey(hwnd, kHotkeySuspendId, underway::ipc::kToggleModifiers, underway::ipc::kToggleVk) != FALSE;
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
	if (g_AppState->spotlight.IsVisible())
		g_AppState->spotlight.Hide(false);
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
	if (g_AppState->pinBottom && !GetForegroundWindow() && !g_AppState->spotlight.IsVisible())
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

struct FrameActions
{
	bool exitClicked     = false;
	bool suspendClicked  = false;
	bool switchWallpaper = false;
	bool toggleSpotlight = false;
};

static FrameActions RenderShellFrame(HWND hwnd)
{
	FrameActions actions{};
	auto&        state = *g_AppState;
	auto&        d2d   = state.d2d;
	auto&        input = state.input;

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
		UiContext ui{d2d, state.anim, input};

		// 1. Embedded SVG desktop wallpaper + gradient scrim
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
		if (PanelSearchButton(ui, layout.searchPill))
			actions.toggleSpotlight = true;
		if (PanelSuspendButton(ui, layout.suspendPill))
			actions.suspendClicked = true;
		if (PanelPowerButton(ui, layout.powerPill))
			actions.exitClicked = true;

		UINT64 epoch = d2d.epoch;
		d2d.EndFrame();
		if (hwnd && epoch != d2d.epoch) InvalidateRect(hwnd, nullptr, FALSE);
	}

	state.anim.EndFrame();
	input.clicked = false;
	return actions;
}

static void HandleFrameActions(HWND hwnd, const FrameActions& actions)
{
	if (!g_AppState) return;
	if (actions.exitClicked) PostMessageW(hwnd, WM_CLOSE, 0, 0);
	if (actions.suspendClicked) TriggerSuspend(hwnd);
	if (actions.switchWallpaper) ToggleWallpaper(hwnd);
	if (actions.toggleSpotlight) g_AppState->spotlight.Toggle();
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	if (g_AppState && g_AppState->desktopShell.HandleMessage(msg, wParam, lParam))
	{
		// Shell hook events and the coalesced WinEvent notification both land
		// here: the window list is fresh again, so re-evaluate Intellihide.
		g_AppState->dash.OnWindowsChanged();
		if (g_AppState->pinBottom && !GetForegroundWindow() && !g_AppState->spotlight.IsVisible())
			SetForegroundWindow(hwnd);
		InvalidateRect(hwnd, nullptr, FALSE);
		return 0;
	}

	switch (msg)
	{
		case WM_WINDOWPOSCHANGING:
			if (g_AppState && g_AppState->pinBottom && !g_AppState->desktopShell.IsShellRegistered())
			{
				auto* wp = reinterpret_cast<WINDOWPOS*>(lParam);
				wp->hwndInsertAfter = HWND_BOTTOM;
				wp->flags &= ~SWP_NOZORDER;
			}
			return 0;

		case WM_ERASEBKGND:
			return 1;

		case WM_CREATE:
		{
			auto* cs    = reinterpret_cast<const CREATESTRUCTW*>(lParam);
			auto* state = new AppState();
			state->pinBottom      = cs && cs->lpCreateParams != nullptr;
			state->wallpaperIndex = LoadWallpaperIndex();
			state->wallpaperFrom  = state->wallpaperIndex;
			state->hBackEvent        = OpenEventW(EVENT_MODIFY_STATE, FALSE, underway::ipc::kBackEvent);
			state->hSuspendEvent     = OpenEventW(EVENT_MODIFY_STATE, FALSE, underway::ipc::kSuspendEvent);
			state->hResumedEvent     = OpenEventW(SYNCHRONIZE, FALSE, underway::ipc::kResumedNotifyEvent);
			state->hExitRequestEvent = OpenEventW(SYNCHRONIZE, FALSE, underway::ipc::kExitRequestEvent);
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

			SYSTEMTIME t{};
			GetLocalTime(&t);
			state->lastMinute = t.wMinute;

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

		case WM_TIMER:
			if (wParam == 1 && g_AppState)
			{
				if (g_AppState->pinBottom && !GetForegroundWindow() && !g_AppState->spotlight.IsVisible())
					SetForegroundWindow(hwnd);
				SYSTEMTIME t{};
				GetLocalTime(&t);
				if (t.wMinute != g_AppState->lastMinute)
				{
					g_AppState->lastMinute = t.wMinute;
					InvalidateRect(hwnd, nullptr, FALSE);
				}
			}
			return 0;

		case WM_KEYDOWN:
			if (wParam == VK_F2)
			{
				ToggleWallpaper(hwnd);
				return 0;
			}
			return DefWindowProcW(hwnd, msg, wParam, lParam);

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

			HandleFrameActions(hwnd, actions);
			return 0;
		}

		case WM_APP_TOGGLE_SPOTLIGHT:
			if (g_AppState) g_AppState->spotlight.Toggle();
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
				g_AppState->dash.Destroy();
				g_AppState->desktopShell.Shutdown();
				g_AppState->spotlight.Destroy();
				if (g_AppState->hBackEvent) CloseHandle(g_AppState->hBackEvent);
				if (g_AppState->hSuspendEvent) CloseHandle(g_AppState->hSuspendEvent);
				if (g_AppState->hResumedEvent) CloseHandle(g_AppState->hResumedEvent);
				if (g_AppState->hExitRequestEvent) CloseHandle(g_AppState->hExitRequestEvent);
				delete g_AppState;
				g_AppState = nullptr;
			}
			PostQuitMessage(0);
			return 0;

		default:
			return DefWindowProcW(hwnd, msg, wParam, lParam);
	}
}

static int WriteWicPng(IWICImagingFactory* wicFactory, IWICBitmap* wicBitmap, const wchar_t* filename)
{
	Microsoft::WRL::ComPtr<IWICStream>            stream;
	Microsoft::WRL::ComPtr<IWICBitmapEncoder>     encoder;
	Microsoft::WRL::ComPtr<IWICBitmapFrameEncode> frame;
	UINT kW = 0, kH = 0;
	wicBitmap->GetSize(&kW, &kH);

	HRESULT hr = wicFactory->CreateStream(stream.GetAddressOf());
	if (SUCCEEDED(hr)) hr = stream->InitializeFromFilename(filename, GENERIC_WRITE);
	if (SUCCEEDED(hr)) hr = wicFactory->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.GetAddressOf());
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
			if (spotlightMode)
			{
				auto results = state.catalog.Query(L"", {}, 7);
				state.clock.Tick();
				state.anim.BeginFrame(0.f);
				if (state.d2d.BeginFrame(nullptr))
				{
					UiContext            ui{state.d2d, state.anim, state.input};
				// UNDERWAY_SELFTEST_STATE=mid renders a synthetic mid-animation
				// frame (typed query, scrolled list, appear=0.6) so the layer-
				// composited entrance path is pixel-verified offline too.
				// UNDERWAY_SELFTEST_STATE=files appends a real folder row and a
				// real file row: native SHGetFileInfo icons, folded subtitles
				// and the Folder/extension badges become pixel-verifiable.
				wchar_t stateBuf[32]{};
				DWORD stateLen = GetEnvironmentVariableW(L"UNDERWAY_SELFTEST_STATE", stateBuf, 32);
				const std::wstring_view selftestState(stateBuf, stateLen < 32 ? stateLen : 0);
				const bool midAnim   = !selftestState.empty() && selftestState != L"files";
				const bool filesMode = selftestState == L"files";
				auto queryResults = midAnim ? state.catalog.Query(L"note", {}, 7) : results;
				if (filesMode)
				{
					// Inserted at the HEAD: the render caps at 7 visible rows,
					// so trailing additions would fall outside the viewport.
					std::vector<AppSearchResult> fileRows;
					AppItem folder{};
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

					queryResults.insert(queryResults.begin(),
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
					midAnim ? 0.6f : 1.f};
					RenderSpotlightContents(ui, Rect::FromSize(static_cast<float>(kW), static_cast<float>(kH)), rs, false);
					state.d2d.EndFrame();
				}
				state.anim.EndFrame();
				rc = WriteWicPng(state.d2d.wicFactory.Get(), wicBitmap.Get(), L"selftest_spotlight.png");
				if (rc == 0) wprintf(L"selftest-spotlight: wrote selftest_spotlight.png (%ux%u, items=%zu)\n", kW, kH, state.catalog.AllItems().size());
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
					const auto& pinned = state.catalog.DashItems();
					std::vector<RunningWindowInfo> fakeWindows;
					for (size_t i : {size_t(0), size_t(2)})
					{
						if (i >= pinned.size()) break;
						RunningWindowInfo w{};
						w.hwnd     = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1000 + i));
						w.title    = pinned[i].title;
						w.exePath  = pinned[i].exePath;
						w.active   = (i == 0); // notepad owns the foreground → elongated focus pill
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
					calc.hwnd     = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x2002));
					calc.title    = L"Calculator";
					calc.exePath  = L"C:\\Windows\\System32\\calc.exe";
					calc.boundsPx = RECT{0, 0, 400, 300};
					fakeWindows.push_back(std::move(calc));
					state.desktopShell.SetRunningWindowsForTesting(std::move(fakeWindows));
				}
				DashModel model;
				model.Sync(state.catalog.DashItems(), state.catalog.AllItems(),
					state.desktopShell.RunningWindows(), static_cast<float>(kW));
				const DashSnapshot& snapshot = model.Snapshot();
				// Simulate the live window's entrance seeding so the dynamic
				// icons settle INSIDE the 30-frame loop instead of popping.
				for (const auto& key : model.ConsumeNewDynamicKeys())
					state.anim.Seed(AnimId::MakeKey("dash.appear", DashHashWide(key)), 0.f);

				const float canvasCenterX = static_cast<float>(kW) * 0.5f;
				const float pillTopY      = static_cast<float>(kH) - kDashRestingGap - kDashPillHeight;
				if (snapshot.pinned.size() > 1)
				{
					const float relX = DashSlotCenterRelX(false, 1, snapshot.pinned.size(), snapshot.dynamic.size());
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
						RenderDashContents(ui, canvasCenterX, pillTopY, snapshot, state.catalog, nullptr);
						state.d2d.EndFrame();
					}
					state.anim.EndFrame();
				}
				rc = WriteWicPng(state.d2d.wicFactory.Get(), wicBitmap.Get(), L"selftest_hover.png");
				if (rc == 0) wprintf(L"selftest-hover: wrote selftest_hover.png (%ux%u)\n", kW, kH);
			}
			else
			{
				RenderShellFrame(nullptr);
				rc = WriteWicPng(state.d2d.wicFactory.Get(), wicBitmap.Get(), L"selftest_shell.png");
				if (rc == 0) wprintf(L"selftest: wrote selftest_shell.png (%ux%u)\n", kW, kH);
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
	const HRESULT comHr     = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	const bool    pinBottom = pCmdLine && wcsstr(pCmdLine, L"--wallpaper") != nullptr;
	g_ForceD2D10            = pCmdLine && wcsstr(pCmdLine, L"--d2d10") != nullptr;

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


	g_AppState->desktopShell.Attach(hwnd, g_AppState->spotlight.Handle(), g_AppState->dash.Handle(), pinBottom);
	if (pinBottom && !g_AppState->desktopShell.IsShellRegistered())
		SetWindowPos(hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);

	// Input hooks: Win-key tap targets the desktop host window, the bottom
	// edge mouse probe posts its state changes straight into the dash window.
	g_AppState->desktopShell.InstallInputHooks(hwnd, g_AppState->dash.Handle());
	g_AppState->dash.OnWindowsChanged();
	{
		bool elevated = false;
		if (HANDLE token = nullptr; OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
		{
			TOKEN_ELEVATION te{};
			DWORD len = 0;
			if (GetTokenInformation(token, TokenElevation, &te, sizeof(te), &len))
				elevated = te.TokenIsElevated != 0;
			CloseHandle(token);
		}
		wchar_t diag[256]{};
		swprintf_s(diag, L"startup shellRegistered=%d hookRegistered=%d elevated=%d pinBottom=%d",
			g_AppState->desktopShell.IsShellRegistered() ? 1 : 0,
			g_AppState->desktopShell.IsShellHookRegistered() ? 1 : 0,
			elevated ? 1 : 0,
			pinBottom ? 1 : 0);
		LogShellDiagnostic(diag);
	}
	RegisterHotKey(hwnd, 1, MOD_CONTROL | MOD_SHIFT | MOD_ALT | MOD_NOREPEAT, 'Q');
	RegisterHotKey(hwnd, 2, MOD_ALT | MOD_NOREPEAT, VK_SPACE);
	RegisterSuspendHotKey(hwnd);

	for (;;)
	{
		const bool deskAnim = g_AppState && g_AppState->anim.HasActiveAnimations();
		const bool spotAnim = g_AppState && g_AppState->spotlight.HasActiveAnimations();
		const bool dashAnim = g_AppState && g_AppState->dash.HasActiveAnimations();

		if (!deskAnim && !spotAnim && !dashAnim)
		{
			// Idle: sleep inside a single kernel wait that wakes for window
			// messages AND for the launcher telling us the input desktop is
			// back (resume) or that the session is shutting down.
			HANDLE waits[2] = {};
			int    count    = 0;
			if (g_AppState && g_AppState->hResumedEvent)     waits[count++] = g_AppState->hResumedEvent;
			if (g_AppState && g_AppState->hExitRequestEvent) waits[count++] = g_AppState->hExitRequestEvent;

			if (count > 0)
			{
				MsgWaitForMultipleObjects(static_cast<DWORD>(count), waits, FALSE, INFINITE, QS_ALLINPUT);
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
			FrameActions actions = RenderShellFrame(hwnd);
			ValidateRect(hwnd, nullptr);
			HandleFrameActions(hwnd, actions);
		}
		if (g_AppState && g_AppState->spotlight.HasActiveAnimations())
			g_AppState->spotlight.RenderAnimatedFrame();
		if (g_AppState && g_AppState->dash.HasActiveAnimations())
			g_AppState->dash.RenderAnimatedFrame();

		QueryPerformanceCounter(&t1);
		QueryPerformanceFrequency(&freq);
		const float frameMs = 1000.f * static_cast<float>(t1.QuadPart - t0.QuadPart) / static_cast<float>(freq.QuadPart);
		if (frameMs < 2.f && (g_AppState && (g_AppState->anim.HasActiveAnimations() || g_AppState->spotlight.HasActiveAnimations() || g_AppState->dash.HasActiveAnimations())))
		{
			if (FAILED(DwmFlush()))
				Sleep(14);
		}
	}

quit:
	if (SUCCEEDED(comHr)) CoUninitialize();
	return 0;
}
