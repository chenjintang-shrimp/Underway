//
// UnderwayFiles — native GNOME 48 CSD file manager shell (M0 skeleton).
//
// M0 scope: pure chrome. Header bar, sidebar toggle, breadcrumb end capsule,
// window controls and the resize/move hit regions. Bodies stay blank by
// design (docs/underway-files-design.md anti-patterns apply).
//
#include <Windows.h>
#include <windowsx.h>
#include <d2d1.h>
#include <dwmapi.h>
#include <wincodec.h>
#include <wrl/client.h>
#include "../common/resource.h"
#include <algorithm>
#include <cmath>
#include <cwchar>
#include <filesystem>
#include <string>

import shell.layout;
import shell.color;
import shell.d2d;
import shell.anim;
import shell.ui_core;
import files.layout;

// Newer DWM attributes guarded against older SDK headers. The values are the
// documented ABI constants (Windows 11 21H2+), cast into DWMWINDOWATTRIBUTE.
#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
static constexpr int UW_DWMWA_USE_IMMERSIVE_DARK_MODE = 20;
#else
static constexpr int UW_DWMWA_USE_IMMERSIVE_DARK_MODE = DWMWA_USE_IMMERSIVE_DARK_MODE;
#endif
#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
static constexpr int UW_DWMWA_WINDOW_CORNER_PREFERENCE = 33;
#else
static constexpr int UW_DWMWA_WINDOW_CORNER_PREFERENCE = DWMWA_WINDOW_CORNER_PREFERENCE;
#endif
#ifndef DWMWCP_ROUND
static constexpr int UW_DWMWCP_ROUND = 2;
#else
static constexpr int UW_DWMWCP_ROUND = DWMWCP_ROUND;
#endif

struct FilesAppState
{
	D2DContext   d2d;
	Animator     anim;
	FrameClock   clock;
	UiInput      input;
	std::wstring initialPath;
	bool         sidebarVisible = true;
	bool         trackingMouse  = false;
};

static FilesAppState* g_AppState   = nullptr;
static bool           g_ForceD2D10 = false;
// Static handoff for the positional path into the WIC selftest (the selftest
// never creates the window, so its state object is built separately).
static std::wstring   g_selftestInitialPath;

static float DipScale(HWND hwnd)
{
	const UINT dpi = GetDpiForWindow(hwnd);
	return 96.f / (dpi ? static_cast<float>(dpi) : 96.f);
}

// Last path segment for the breadcrumb end capsule; falls back to the full
// string for drive roots and odd paths.
static std::wstring LastPathSegment(const std::wstring& path)
{
	const std::wstring name = std::filesystem::path(path).filename().wstring();
	return name.empty() ? path : name;
}

// --- header chrome painting (DIP coordinates, y-down) -------------------------

// 22px circular window-control button: grey disc at rest, white veil on
// hover/press — except close, which fades GNOME destructive red instead.
static void PaintWinControl(UiContext& ui, Rect hitRect, FilesChromeButton button, bool zoomed)
{
	const bool hovered = ui.input.IsHovered(hitRect);
	const bool pressed = ui.input.IsPressed(hitRect);

	const char* key = button == FilesChromeButton::WinMin ? "files.winmin" :
	                  button == FilesChromeButton::WinMax ? "files.winmax" : "files.winclose";
	const bool isClose = button == FilesChromeButton::WinClose;
	float t = OverlayAlpha(ui, AnimId::Make(key, 0), hovered, pressed, 0.16f, 0.24f);

	const float cx = hitRect.CenterX();
	const float cy = kFilesHeaderH * 0.5f;
	ui.d2d.FillCircle(cx, cy, 11.f, 0xFFFFFF, 0.07f);
	if (t > 0.003f)
	{
		if (isClose)
			ui.d2d.FillCircle(cx, cy, 11.f, Gnome::kDanger, t);
		else
			ui.d2d.FillCircle(cx, cy, 11.f, 0xFFFFFF, t);
	}

	constexpr float ink = 0.88f;
	if (button == FilesChromeButton::WinMin)
	{
		ui.d2d.DrawLine(cx - 4.f, cy, cx + 4.f, cy, Gnome::kFg, ink, 1.5f);
	}
	else if (button == FilesChromeButton::WinMax)
	{
		if (zoomed)
		{
			// Restore glyph: two offset rounded squares. The front square is
			// knocked out of the rear one with an opaque header-coloured fill.
			ui.d2d.DrawRoundRect(Rect{cx - 4.5f, cy - 5.5f, 7.f, 7.f}, 1.2f, Gnome::kFg, ink, 1.4f);
			ui.d2d.FillRoundRect(Rect{cx - 2.5f, cy - 3.5f, 7.f, 7.f}, 1.2f, Gnome::kOverviewBg, 1.f);
			ui.d2d.DrawRoundRect(Rect{cx - 2.5f, cy - 3.5f, 7.f, 7.f}, 1.2f, Gnome::kFg, ink, 1.4f);
		}
		else
		{
			ui.d2d.DrawRoundRect(Rect{cx - 4.f, cy - 4.f, 8.f, 8.f}, 1.2f, Gnome::kFg, ink, 1.4f);
		}
	}
	else
	{
		ui.d2d.DrawLine(cx - 3.5f, cy - 3.5f, cx + 3.5f, cy + 3.5f, Gnome::kFg, ink, 1.5f);
		ui.d2d.DrawLine(cx + 3.5f, cy - 3.5f, cx - 3.5f, cy + 3.5f, Gnome::kFg, ink, 1.5f);
	}
}

// The whole chrome frame. Pure painting — every hit rectangle comes from
// files.layout so the render can never disagree with WM_NCHITTEST.
static void RenderFilesContents(UiContext& ui, const FilesShellLayout& L,
	std::wstring_view path, bool zoomed)
{
	auto& d2d = ui.d2d;
	const float w = L.window.w;
	const float h = L.window.h;

	// 1. Surfaces.
	d2d.Clear(Gnome::kViewBg);
	if (L.sidebarVisible)
	{
		d2d.FillRect(Rect{0.f, 0.f, kFilesSidebarW, h}, Gnome::kSidebarBg, 1.f);
		d2d.FillRect(Rect{0.f, 0.f, kFilesSidebarW, kFilesHeaderH}, Gnome::kSidebarHeaderBg, 1.f);
	}
	d2d.FillRect(L.mainHeader, Gnome::kOverviewBg, 1.f);

	// 2. Hairlines: the full-width header bottom edge and the sidebar spine.
	d2d.FillRect(Rect{0.f, 45.5f, w, 1.f}, 0xFFFFFF, 0.07f);
	if (L.sidebarVisible)
		d2d.FillRect(Rect{kFilesSidebarW - 0.5f, 0.f, 1.f, h}, 0xFFFFFF, 0.07f);

	auto overlayFor = [&](const char* key, Rect rect) {
		const bool hovered = ui.input.IsHovered(rect);
		const bool pressed = ui.input.IsPressed(rect);
		return OverlayAlpha(ui, AnimId::Make(key, 0), hovered, pressed, 0.08f, 0.14f);
	};

	// 3. Sidebar toggle: rounded-square button, sidebar glyph inside.
	{
		const Rect r = L.sidebarToggleBtn;
		const float overlay = overlayFor("files.sidebartoggle", r);
		if (overlay > 0.003f)
			d2d.FillRoundRect(r, 7.f, 0xFFFFFF, overlay);
		const float cx = r.CenterX();
		const float cy = r.CenterY();
		const Rect glyph{cx - 7.f, cy - 6.f, 14.f, 12.f};
		d2d.DrawRoundRect(glyph, 2.f, Gnome::kFg, 0.88f, 1.4f);
		const float gx = glyph.x + glyph.w / 3.f;
		d2d.DrawLine(gx, glyph.y, gx, glyph.y + glyph.h, Gnome::kFg, 0.88f, 1.4f);
	}

	// 4. Search button.
	{
		const Rect r = L.searchBtn;
		const float overlay = overlayFor("files.searchbtn", r);
		if (overlay > 0.003f)
			d2d.FillRoundRect(r, 7.f, 0xFFFFFF, overlay);
		DrawSymbolicSearch(d2d, r.CenterX(), r.CenterY(), 15.f, Gnome::kFg, 0.88f);
	}

	// 5. Back/forward joint capsule. Each half carries its own hover overlay,
	// clipped to the half so the pill's outer corner radius survives.
	{
		d2d.FillRoundRect(L.navGroup, 8.f, Gnome::kControlBg, 1.f);
		d2d.DrawLine(L.navGroup.x + 28.5f, 9.f + 5.f, L.navGroup.x + 28.5f, 9.f + 23.f, 0xFFFFFF, 0.08f, 1.f);

		struct Half { const char* key; Rect half; bool back; };
		for (const Half half : { Half{"files.backbtn", L.backBtn, true}, Half{"files.forwardbtn", L.forwardBtn, false} })
		{
			const float overlay = overlayFor(half.key, half.half);
			if (overlay > 0.003f)
			{
				auto clip = d2d.PushClip(half.half, true);
				d2d.FillRoundRect(L.navGroup, 8.f, 0xFFFFFF, overlay);
			}
		}

		// 5x10 chevrons centred in each 29x28 half; forward stays dimmed in
		// M0 — there is no navigation history yet.
		const float cy = 9.f + 14.f;
		const float bx = L.backBtn.CenterX();
		const float fx = L.forwardBtn.CenterX();
		d2d.DrawLine(bx + 2.5f, cy - 5.f, bx - 2.5f, cy, Gnome::kFg, 0.92f, 1.6f);
		d2d.DrawLine(bx - 2.5f, cy, bx + 2.5f, cy + 5.f, Gnome::kFg, 0.92f, 1.6f);
		d2d.DrawLine(fx - 2.5f, cy - 5.f, fx + 2.5f, cy, Gnome::kFg, 0.38f, 1.6f);
		d2d.DrawLine(fx + 2.5f, cy, fx - 2.5f, cy + 5.f, Gnome::kFg, 0.38f, 1.6f);
	}

	// 6. Breadcrumb bar: M0 shows only the trailing segment capsule.
	{
		const Rect r = L.breadcrumbBar;
		d2d.FillRoundRect(r, 9.f, Gnome::kControlBg, 1.f);
		d2d.DrawRoundRect(r.Inset(0.5f), 8.5f, 0xFFFFFF, 0.08f, 1.f);
		if (!path.empty() && r.w > 40.f)
		{
			const std::wstring last = LastPathSegment(std::wstring(path));
			const float textW  = d2d.MeasureTextWidth(last, 12.5f, FontWeight::SemiBold);
			const float capsuleW = textW + 20.f;
			const Rect capsule{r.x + 14.f, r.y + (r.h - 24.f) * 0.5f, capsuleW, 24.f};
			if (capsule.Right() < r.Right() - 4.f)
			{
				d2d.FillRoundRect(capsule, 6.f, 0xFFFFFF, 0.10f);
				d2d.DrawLabel(capsule.Inset(10.f, 0.f), last, 12.5f, Gnome::kFg, 0.96f,
					TextAlign::Center, FontWeight::SemiBold);
			}
		}
	}

	// 7. Split + view capsules.
	{
		const Rect r = L.splitBtn;
		d2d.FillRoundRect(r, 8.f, Gnome::kControlBg, 1.f);
		const float overlay = overlayFor("files.splitbtn", r);
		if (overlay > 0.003f)
			d2d.FillRoundRect(r, 8.f, 0xFFFFFF, overlay);
		const float cx = r.CenterX();
		const float cy = r.CenterY();
		const Rect glyph{cx - 8.f, cy - 6.f, 16.f, 12.f};
		d2d.DrawRoundRect(glyph, 2.f, Gnome::kFg, 0.85f, 1.4f);
		d2d.DrawLine(cx, glyph.y, cx, glyph.y + glyph.h, Gnome::kFg, 0.85f, 1.4f);
	}
	{
		const Rect r = L.viewBtn;
		d2d.FillRoundRect(r, 8.f, Gnome::kControlBg, 1.f);
		const float overlay = overlayFor("files.viewbtn", r);
		if (overlay > 0.003f)
			d2d.FillRoundRect(r, 8.f, 0xFFFFFF, overlay);
		const float cx = r.CenterX();
		const float cy = r.CenterY();
		d2d.DrawLine(cx - 7.f, cy - 4.f, cx + 7.f, cy - 4.f, Gnome::kFg, 0.85f, 1.5f);
		d2d.DrawLine(cx - 7.f, cy,       cx + 7.f, cy,       Gnome::kFg, 0.85f, 1.5f);
		d2d.DrawLine(cx - 7.f, cy + 4.f, cx + 3.f, cy + 4.f, Gnome::kFg, 0.85f, 1.5f);
	}

	// 8. Window-control divider + the three circular window controls.
	{
		const float dividerX = w - 32.f - 60.f - 15.f - 12.f;
		d2d.FillRect(Rect{dividerX, 13.f, 1.f, 20.f}, 0xFFFFFF, 0.09f);
	}
	PaintWinControl(ui, L.winMinBtn, FilesChromeButton::WinMin, zoomed);
	PaintWinControl(ui, L.winMaxBtn, FilesChromeButton::WinMax, zoomed);
	PaintWinControl(ui, L.winCloseBtn, FilesChromeButton::WinClose, zoomed);
}

static void RenderFilesFrame(HWND hwnd, bool zoomed)
{
	auto& state = *g_AppState;
	const float dt = state.clock.Tick();
	state.anim.BeginFrame(dt);

	if (state.d2d.BeginFrame(hwnd))
	{
		float scale = 96.f / 96.f;
		float pxW = 1080.f, pxH = 680.f;
		if (hwnd)
		{
			RECT rc{};
			GetClientRect(hwnd, &rc);
			pxW = static_cast<float>(rc.right - rc.left);
			pxH = static_cast<float>(rc.bottom - rc.top);
			scale = DipScale(hwnd);
		}
		const FilesShellLayout L = ComputeFilesShellLayout(pxW * scale, pxH * scale, state.sidebarVisible);
		UiContext ui{state.d2d, state.anim, state.input};
		RenderFilesContents(ui, L, state.initialPath, zoomed);
		state.d2d.EndFrame();
	}
	state.anim.EndFrame();
}

// --- WIC selftest --------------------------------------------------------------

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

static void RenderFilesFrame(HWND hwnd, bool zoomed);

static int RunFilesSelfTest()
{
	constexpr UINT kW = 1080;
	constexpr UINT kH = 680;
	int rc = 0;

	FilesAppState state{};
	state.anim.SetAnimationsEnabled(true);
	state.sidebarVisible = true;

	wchar_t stateBuf[32]{};
	DWORD stateLen = GetEnvironmentVariableW(L"UNDERWAY_SELFTEST_STATE", stateBuf, 32);
	const std::wstring_view selftestState(stateBuf, stateLen < 32 ? stateLen : 0);
	if (selftestState == L"collapsed")
		state.sidebarVisible = false;

	state.initialPath = g_selftestInitialPath.empty()
		? std::wstring(L"D:\\sectl\\GoingThrough\\src")
		: g_selftestInitialPath;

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
		// One settle frame lets every overlay tween rest before the screenshot.
		for (int frame = 0; frame < 4; ++frame)
			RenderFilesFrame(nullptr, false);

		const wchar_t* outName = state.sidebarVisible ? L"selftest_files_m0.png" : L"selftest_files_m0_collapsed.png";
		rc = WriteWicPng(state.d2d.wicFactory.Get(), wicBitmap.Get(), outName);
		if (rc == 0)
			wprintf(L"selftest-files: wrote %ls (%ux%u, sidebar=%d)\n", outName, kW, kH, state.sidebarVisible ? 1 : 0);
	}
	else
	{
		rc = 12;
	}

	g_AppState = nullptr;
	state.d2d.AdoptExternalTarget(nullptr);
	wicTarget.Reset();
	wicBitmap.Reset();
	return rc;
}

// --- window procedure ------------------------------------------------------------

static FilesShellLayout CurrentLayout(HWND hwnd)
{
	RECT rc{};
	GetClientRect(hwnd, &rc);
	const float scale = DipScale(hwnd);
	return ComputeFilesShellLayout(
		static_cast<float>(rc.right - rc.left) * scale,
		static_cast<float>(rc.bottom - rc.top) * scale,
		g_AppState ? g_AppState->sidebarVisible : true);
}

static LRESULT CALLBACK FilesWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	switch (msg)
	{
		case WM_NCCALCSIZE:
			if (wParam == TRUE)
			{
				// Zero non-client area everywhere. Maximized, the frame would
				// otherwise hang off-screen — clamp the rect into rcWork.
				if (IsZoomed(hwnd))
				{
					MONITORINFO mi{sizeof(mi)};
					if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi))
					{
						auto* rc = reinterpret_cast<RECT*>(lParam);
						rc->left   = (std::max)(rc->left,   mi.rcWork.left);
						rc->top    = (std::max)(rc->top,    mi.rcWork.top);
						rc->right  = (std::min)(rc->right,  mi.rcWork.right);
						rc->bottom = (std::min)(rc->bottom, mi.rcWork.bottom);
					}
				}
				return 0;
			}
			break;

		case WM_NCHITTEST:
		{
			POINT screenPt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
			POINT clientPt = screenPt;
			ScreenToClient(hwnd, &clientPt);
			const float scale = DipScale(hwnd);
			const float x = static_cast<float>(clientPt.x) * scale;
			const float y = static_cast<float>(clientPt.y) * scale;
			const FilesShellLayout L = CurrentLayout(hwnd);
			switch (HitTestCsdWindow(L, x, y, IsZoomed(hwnd) != FALSE))
			{
				case CsdHitKind::Caption:          return HTCAPTION;
				case CsdHitKind::ResizeLeft:       return HTLEFT;
				case CsdHitKind::ResizeRight:      return HTRIGHT;
				case CsdHitKind::ResizeTop:        return HTTOP;
				case CsdHitKind::ResizeBottom:     return HTBOTTOM;
				case CsdHitKind::ResizeTopLeft:    return HTTOPLEFT;
				case CsdHitKind::ResizeTopRight:   return HTTOPRIGHT;
				case CsdHitKind::ResizeBottomLeft: return HTBOTTOMLEFT;
				case CsdHitKind::ResizeBottomRight:return HTBOTTOMRIGHT;
				case CsdHitKind::Client:
				default:                           return HTCLIENT;
			}
		}

		case WM_GETMINMAXINFO:
		{
			const float dpi = static_cast<float>(GetDpiForWindow(hwnd));
			auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
			mmi->ptMinTrackSize.x = static_cast<LONG>(std::lround(kFilesMinWindowW * dpi / 96.f));
			mmi->ptMinTrackSize.y = static_cast<LONG>(std::lround(kFilesMinWindowH * dpi / 96.f));
			return 0;
		}

		case WM_CREATE:
		{
			auto* state = new FilesAppState();
			state->anim.SetAnimationsEnabled(true);
			if (FAILED(state->d2d.InitIndependent(g_ForceD2D10)))
			{
				delete state;
				return -1;
			}
					g_AppState = state;
		// The D2D device independent factories default to 96 DPI; adopt the
		// real monitor DPI immediately so the first frame never renders at a
		// stale scale (WM_DPICHANGED only fires on actual monitor moves).
		state->d2d.SetDpi(static_cast<float>(GetDpiForWindow(hwnd)));
		return 0;
	}

	case WM_ERASEBKGND:
			return 1;

		case WM_SIZE:
			if (g_AppState)
			{
				g_AppState->d2d.Resize(LOWORD(lParam), HIWORD(lParam));
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;

		case WM_DPICHANGED:
		{
			if (g_AppState)
				g_AppState->d2d.SetDpi(static_cast<float>(HIWORD(wParam)));
			const auto* suggested = reinterpret_cast<const RECT*>(lParam);
			SetWindowPos(hwnd, nullptr,
				suggested->left, suggested->top,
				suggested->right - suggested->left, suggested->bottom - suggested->top,
				SWP_NOZORDER | SWP_NOACTIVATE);
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;
		}

		case WM_MOUSEMOVE:
		{
			if (g_AppState)
			{
				const float scale = DipScale(hwnd);
				g_AppState->input.mouseX = static_cast<float>(GET_X_LPARAM(lParam)) * scale;
				g_AppState->input.mouseY = static_cast<float>(GET_Y_LPARAM(lParam)) * scale;
				if (!g_AppState->trackingMouse)
				{
					TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
					TrackMouseEvent(&tme);
					g_AppState->trackingMouse = true;
				}
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;
		}

		case WM_MOUSELEAVE:
			if (g_AppState)
			{
				g_AppState->trackingMouse = false;
				g_AppState->input.mouseX = -1.f;
				g_AppState->input.mouseY = -1.f;
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;

		case WM_LBUTTONDOWN:
		{
			if (g_AppState)
			{
				SetCapture(hwnd);
				const float scale = DipScale(hwnd);
				g_AppState->input.pressX    = static_cast<float>(GET_X_LPARAM(lParam)) * scale;
				g_AppState->input.pressY    = static_cast<float>(GET_Y_LPARAM(lParam)) * scale;
				g_AppState->input.mouseX    = g_AppState->input.pressX;
				g_AppState->input.mouseY    = g_AppState->input.pressY;
				g_AppState->input.mouseDown = true;
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;
		}

		case WM_LBUTTONUP:
		{
			if (g_AppState)
			{
				ReleaseCapture();
				const float scale = DipScale(hwnd);
				const float x = static_cast<float>(GET_X_LPARAM(lParam)) * scale;
				const float y = static_cast<float>(GET_Y_LPARAM(lParam)) * scale;
				g_AppState->input.mouseX    = x;
				g_AppState->input.mouseY    = y;
				g_AppState->input.mouseDown = false;

				// A click counts only when press and release land on the same
				// chrome button — window-control semantics, not web buttons.
				const FilesShellLayout L = CurrentLayout(hwnd);
				const FilesChromeButton up     = HitTestChromeButton(L, x, y);
				const FilesChromeButton down   = HitTestChromeButton(L, g_AppState->input.pressX, g_AppState->input.pressY);
				if (up != FilesChromeButton::None && up == down)
				{
					switch (up)
					{
						case FilesChromeButton::SidebarToggle:
							g_AppState->sidebarVisible = !g_AppState->sidebarVisible;
							break;
						case FilesChromeButton::WinMin:
							SendMessageW(hwnd, WM_SYSCOMMAND, SC_MINIMIZE, 0);
							break;
						case FilesChromeButton::WinMax:
							SendMessageW(hwnd, WM_SYSCOMMAND,
								IsZoomed(hwnd) ? SC_RESTORE : SC_MAXIMIZE, 0);
							break;
						case FilesChromeButton::WinClose:
							SendMessageW(hwnd, WM_CLOSE, 0, 0);
							break;
						default:
							// M0: the remaining controls are visual only.
							break;
					}
				}
				g_AppState->input.pressX = -1.f;
				g_AppState->input.pressY = -1.f;
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;
		}

		case WM_PAINT:
		{
			PAINTSTRUCT ps{};
			BeginPaint(hwnd, &ps);
			if (g_AppState)
				RenderFilesFrame(hwnd, IsZoomed(hwnd) != FALSE);
			EndPaint(hwnd, &ps);
			return 0;
		}

		case WM_CLOSE:
			DestroyWindow(hwnd);
			return 0;

		case WM_DESTROY:
			if (g_AppState)
			{
				delete g_AppState;
				g_AppState = nullptr;
			}
			PostQuitMessage(0);
			return 0;

		default:
			break;
	}
	return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// --- entry -----------------------------------------------------------------------

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR pCmdLine, int)
{
	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	g_ForceD2D10 = pCmdLine && wcsstr(pCmdLine, L"--d2d10") != nullptr;

	// Positional argument: the first token not starting with '-' is the
	// initial folder. M0 only displays it in the breadcrumb — no validation.
	std::wstring initialPath;
	if (pCmdLine)
	{
		std::wstring cmd(pCmdLine);
			size_t i = 0;
		while (i < cmd.size())
		{
			while (i < cmd.size() && iswspace(cmd[i])) ++i;
			if (i >= cmd.size()) break;
			const size_t start = i;
			std::wstring token;
			if (cmd[i] == L'"')
			{
				++i;
				const size_t qstart = i;
				while (i < cmd.size() && cmd[i] != L'"') ++i;
				token = cmd.substr(qstart, i - qstart);
				if (i < cmd.size()) ++i;
			}
			else
			{
				while (i < cmd.size() && !iswspace(cmd[i])) ++i;
				token = cmd.substr(start, i - start);
			}
			if (!token.empty() && token[0] != L'-')
			{
				initialPath = token;
				break;
			}
		}
	}

	if (pCmdLine && wcsstr(pCmdLine, L"--selftest") != nullptr)
	{
		g_selftestInitialPath = initialPath;
		int rc = RunFilesSelfTest();
		if (SUCCEEDED(comHr)) CoUninitialize();
		return rc;
	}

	WNDCLASSEXW wc{sizeof(wc)};
	wc.style         = CS_HREDRAW | CS_VREDRAW;
	wc.lpfnWndProc   = FilesWndProc;
	wc.hInstance     = hInstance;
	wc.hIcon         = static_cast<HICON>(LoadImageW(
		hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
		GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
	wc.hIconSm       = static_cast<HICON>(LoadImageW(
		hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
		GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
	wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
	wc.hbrBackground = nullptr;
	wc.lpszClassName = L"UnderwayFilesWnd";
	if (!RegisterClassExW(&wc))
	{
		if (SUCCEEDED(comHr)) CoUninitialize();
		return -1;
	}

	// DIP default size scaled by the PRIMARY MONITOR's DPI — not
	// GetDpiForSystem(), which reports the system DPI (96 on this machine)
	// and would create the window at the wrong physical size so DXGI stretch
	// scaling smears the entire surface. GetDpiForWindow(GetDesktopWindow())
	// is the per-monitor aware answer for the default monitor.
	const float sysDpi = static_cast<float>(GetDpiForWindow(GetDesktopWindow()));
	const int pxW = static_cast<int>(std::lround(kFilesDefaultW * sysDpi / 96.f));
	const int pxH = static_cast<int>(std::lround(kFilesDefaultH * sysDpi / 96.f));
	MONITORINFO mi{sizeof(mi)};
	GetMonitorInfoW(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
	const int workW = mi.rcWork.right - mi.rcWork.left;
	const int workH = mi.rcWork.bottom - mi.rcWork.top;
	const int posX = mi.rcWork.left + (std::max)(0, (workW - pxW) / 2);
	const int posY = mi.rcWork.top + (std::max)(0, (workH - pxH) / 2);

	// Style recipe: no WS_CAPTION — with it, DWM composes the system title
	// bar glass over our zeroed non-client area no matter what WM_NCCALCSIZE
	// returns. WS_POPUP | WS_THICKFRAME keeps resizable borders, Win+arrow
	// snapping, minimize/maximize animation and the DWM shadow; the caption
	// surface is 100% ours (hit-tested as HTCAPTION through the header).
	HWND hwnd = CreateWindowExW(
		0,
		wc.lpszClassName,
		L"Underway Files",
		WS_POPUP | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_VISIBLE,
		posX, posY, pxW, pxH,
		nullptr, nullptr, hInstance, nullptr);
	if (!hwnd || !g_AppState)
	{
		if (SUCCEEDED(comHr)) CoUninitialize();
		return -2;
	}

	// CSD chrome: immersive dark + rounded corners so DWM never paints the
	// light system titlebar we removed with WM_NCCALCSIZE.
	{
		BOOL dark = TRUE;
		DwmSetWindowAttribute(hwnd, static_cast<DWMWINDOWATTRIBUTE>(UW_DWMWA_USE_IMMERSIVE_DARK_MODE), &dark, sizeof(dark));
		int corner = UW_DWMWCP_ROUND;
		DwmSetWindowAttribute(hwnd, static_cast<DWMWINDOWATTRIBUTE>(UW_DWMWA_WINDOW_CORNER_PREFERENCE), &corner, sizeof(corner));
	}

	if (!initialPath.empty())
		g_AppState->initialPath = initialPath;

	// Frame pump: GetMessage while idle, DwmFlush-paced spin only while an
	// animation (hover veils, tweens) is in flight — mirrors the shell.
	for (;;)
	{
		const bool anyAnim = g_AppState && g_AppState->anim.HasActiveAnimations();
		if (!anyAnim)
		{
			MSG msg{};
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

		if (g_AppState->anim.HasActiveAnimations())
		{
			RenderFilesFrame(hwnd, IsZoomed(hwnd) != FALSE);
			ValidateRect(hwnd, nullptr);
		}
		if (FAILED(DwmFlush()))
			Sleep(14);
	}

quit:
	if (SUCCEEDED(comHr)) CoUninitialize();
	return 0;
}
