module;
#include <Windows.h>
#include <windowsx.h>
#include <algorithm>
#include <variant>
#include <vector>

export module shell.dash;
import shell.layout;
import shell.color;
import shell.d2d;
import shell.anim;
import shell.ui;
import shell.apps;
import shell.catalog;
import shell.desktop;

// ---------------------------------------------------------------------------
// shell.dash — the independent floating #dash window.
//
// The dock lives on its own WS_EX_NOACTIVATE layered/composition HWND so it
// can slide below the screen edge (Intellihide) and float over the wallpaper
// with a real transparent shadow margin, without ever stealing foreground
// focus or IME state from the windows it manages.
// ---------------------------------------------------------------------------

export constexpr float kDashTile        = 56.f;
export constexpr float kDashGap         = 8.f;
export constexpr float kDashPadX        = 12.f;
export constexpr float kDashSepW        = 10.f;
export constexpr float kDashPillHeight  = 72.f;
// Transparent margin around the pill inside the window, per side. Must cover
// the FULL Elevation::Dock ambient blur reach — sigma = blurRadius/2 = 14 and
// the nine-slice patch truncates at 3σ+1 ≈ 43 DIP, plus 1 DIP spread: 44 DIP
// on the sides and top. Anything smaller hard-clips the gaussian tail at the
// window edge and reads as a sharp rectangular rim instead of a soft shadow.
// The bottom is equally sized even though it lands off-screen: the visible
// 12 DIP strip then shows a naturally fading tail instead of a cut edge.
export constexpr float kDashShadowPad   = 48.f;
// Resting gap between the pill's bottom edge and the screen bottom.
export constexpr float kDashRestingGap  = 12.f;

export inline float DashPillWidthDip(size_t itemCount)
{
	const float n = static_cast<float>(itemCount);
	return kDashPadX * 2.f + kDashTile * (n + 1.f) + kDashGap * n + kDashSepW + 4.f;
}

export struct DashHit
{
	int  launchIndex{-1};
	bool power{false};
};

// Pure render + hit-test helper shared by the live window and the WIC
// selftest. `pillRect` is the dock surface rectangle in the same DIP
// coordinate space the input points are expressed in. Returns what the
// frame's click (if any) resolved to.
export DashHit RenderDashContents(
	UiContext& ui,
	Rect pillRect,
	const std::vector<AppItem>& dashItems,
	const DesktopShellController* desktopShell)
{
	DashHit hit{};
	DrawDashSurface(ui, pillRect);

	auto row = RowLayout::Inside(pillRect, kDashPadX, 8.f);
	for (size_t i = 0; i < dashItems.size(); ++i)
	{
		Rect tile = row.NextLeft(kDashTile, kDashGap);
		const auto& item    = dashItems[i];
		const bool  running = desktopShell && desktopShell->FindRunningWindow(item) != nullptr;
		if (DashAppIcon(ui, tile, static_cast<int>(i), item.EffectiveIconPath(), item.title, running))
			hit.launchIndex = static_cast<int>(i);
	}

	Rect sepSlot = row.NextLeft(kDashSepW, 4.f);
	ui.d2d.FillRect(sepSlot.Center(1.5f, 40.f), 0xFFFFFF, 0.16f);

	Rect powerTile = row.NextLeft(kDashTile);
	if (DashPowerButton(ui, powerTile))
		hit.power = true;
	return hit;
}

export class DashWindow
{
public:
	bool Create(
		HINSTANCE hInstance,
		HWND desktopHwnd,
		AppCatalog& catalog,
		DesktopShellController& desktopShell,
		bool forceD2D10,
		bool animationsEnabled);
	void Destroy();

	HWND Handle() const { return hwnd_; }

	// Drives the Intellihide obstruction evaluation after the window list or
	// any window geometry changed.
	void OnWindowsChanged();

	bool HasActiveAnimations() const;
	void RenderAnimatedFrame();

private:
	static constexpr UINT_PTR kDwellTimerId = 1;
	static constexpr UINT_PTR kPollTimerId  = 2;
	static constexpr UINT     kDwellMs      = 90;

	static AnimId SlideId() { return AnimId::Make("dash.slide", 0); }

	static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
	LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

	size_t ItemCount() const;
	float  PillWidthDip() const { return DashPillWidthDip(ItemCount()); }
	float  DpiScale() const;

	// Window pixel geometry: constant size, only Y animates.
	void  WindowPixelSize(int& w, int& h) const;
	int   RestingWindowX() const;
	int   RestingWindowY() const;
	RECT  RestingPillScreenRectPx() const;

	void  EnsureShown();
	void  EvalSettle();
	void  SyncWindowPosition();
	void  UpdateMouseInput(HWND hwnd, LPARAM lParam);
	bool  CursorInsidePeekHotZone() const;
	void  RenderFrame();

	HWND                    hwnd_{nullptr};
	HWND                    desktopHwnd_{nullptr};
	AppCatalog*             catalog_{nullptr};
	DesktopShellController* desktopShell_{nullptr};

	D2DContext  d2d_;
	Animator    anim_;
	FrameClock  clock_;
	UiInput     input_;

	bool  forceD2D10_{false};
	bool  shown_{false};
	bool  obstructed_{false};
	bool  peeking_{false};
	bool  dwellActive_{false};
	bool  targetOpen_{true};
	bool  trackingMouse_{false};
	float slideT_{0.f};
	int   lastX_{0};
	int   lastY_{0};
	bool  posValid_{false};
};

module :private;

size_t DashWindow::ItemCount() const
{
	return catalog_ ? catalog_->DashItems().size() : 0;
}

float DashWindow::DpiScale() const
{
	if (!hwnd_) return 1.f;
	UINT dpi = GetDpiForWindow(hwnd_);
	return static_cast<float>(dpi ? dpi : 96) / 96.f;
}

void DashWindow::WindowPixelSize(int& w, int& h) const
{
	const float scale = DpiScale();
	w = static_cast<int>((PillWidthDip() + 2.f * kDashShadowPad) * scale + 0.5f);
	h = static_cast<int>((kDashPillHeight + 2.f * kDashShadowPad) * scale + 0.5f);
}

int DashWindow::RestingWindowX() const
{
	int w = 0, h = 0;
	WindowPixelSize(w, h);
	return (GetSystemMetrics(SM_CXSCREEN) - w) / 2;
}

int DashWindow::RestingWindowY() const
{
	const float scale = DpiScale();
	int w = 0, h = 0;
	WindowPixelSize(w, h);
	const int bottomGap = static_cast<int>(kDashRestingGap * scale + 0.5f);
	const int pillH     = static_cast<int>(kDashPillHeight * scale + 0.5f);
	const int pad       = static_cast<int>(kDashShadowPad * scale + 0.5f);
	return GetSystemMetrics(SM_CYSCREEN) - bottomGap - pillH - pad;
}

RECT DashWindow::RestingPillScreenRectPx() const
{
	const float scale = DpiScale();
	int w = 0, h = 0;
	WindowPixelSize(w, h);
	const int pad    = static_cast<int>(kDashShadowPad * scale + 0.5f);
	const int x      = RestingWindowX() + pad;
	const int y      = RestingWindowY() + pad;
	const int pillW  = w - 2 * pad;
	const int pillH  = h - 2 * pad;
	return RECT{x, y, x + pillW, y + pillH};
}

bool DashWindow::Create(
	HINSTANCE hInstance,
	HWND desktopHwnd,
	AppCatalog& catalog,
	DesktopShellController& desktopShell,
	bool forceD2D10,
	bool animationsEnabled)
{
	desktopHwnd_   = desktopHwnd;
	catalog_       = &catalog;
	desktopShell_  = &desktopShell;
	forceD2D10_    = forceD2D10;
	anim_.SetAnimationsEnabled(animationsEnabled);

	WNDCLASSEXW wc{sizeof(wc)};
	wc.style         = CS_HREDRAW | CS_VREDRAW;
	wc.lpfnWndProc   = StaticWndProc;
	wc.hInstance     = hInstance;
	wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
	wc.lpszClassName = L"UnderwayDashWnd";
	RegisterClassExW(&wc);

	DWORD exStyle = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
	// The composition path needs no layered redirection bitmap; the D2D 1.0
	// fallback paints through UpdateLayeredWindow instead.
	exStyle |= forceD2D10 ? WS_EX_LAYERED : WS_EX_NOREDIRECTIONBITMAP;

	int w = 0, h = 0;
	// The window does not exist yet, so GetDpiForWindow is unavailable; the
	// system DPI matches it on the primary monitor where the dock lives.
	// Hardcoding scale 1.0 here used to birth the window undersized on
	// scaled displays and WM_DPICHANGED never fires for the initial DPI.
	const float scale = static_cast<float>(GetDpiForSystem() ? GetDpiForSystem() : 96) / 96.f;
	w = static_cast<int>((PillWidthDip() + 2.f * kDashShadowPad) * scale + 0.5f);
	h = static_cast<int>((kDashPillHeight + 2.f * kDashShadowPad) * scale + 0.5f);

	hwnd_ = CreateWindowExW(
		exStyle,
		wc.lpszClassName,
		L"Underway Dash",
		WS_POPUP,
		0, GetSystemMetrics(SM_CYSCREEN), w, h,
		nullptr, nullptr, hInstance, this);
	if (!hwnd_) return false;


	// The slide track gets garbage-collected while the window sleeps hidden;
	// every EnsureShown re-seeds from the last rendered value. Birth starts
	// fully submerged so first appearance springs up from below the edge.
	anim_.Seed(SlideId(), slideT_);
	SetTimer(hwnd_, kPollTimerId, 60, nullptr);
	EnsureShown();
	InvalidateRect(hwnd_, nullptr, FALSE);
	return true;
}

void DashWindow::Destroy()
{
	if (hwnd_)
	{
		KillTimer(hwnd_, kDwellTimerId);
		KillTimer(hwnd_, kPollTimerId);
		DestroyWindow(hwnd_);
		hwnd_ = nullptr;
	}
}

void DashWindow::EnsureShown()
{
	if (!hwnd_) return;
	if (!shown_)
	{
		// Re-seed the birth value in case the track was collected while the
		// window slept — the spring then continues from where it visually was.
		anim_.Seed(SlideId(), slideT_);
		ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
		shown_ = true;
	}
}

void DashWindow::EvalSettle()
{
	// Once fully submerged and motionless the window drops off the screen
	// entirely: no input surface, no composition cost, no ghost hit area.
	if (!targetOpen_ && slideT_ <= 0.005f && !anim_.HasActiveAnimations() && shown_)
	{
		ShowWindow(hwnd_, SW_HIDE);
		shown_ = false;
	}
}

bool DashWindow::HasActiveAnimations() const
{
	// No shown_ gate: while the window sleeps hidden there is no WM_PAINT,
	// and gating here would deadlock the slide spring — the pump must stay
	// reachable so a peek or unobstructed transition can animate back up.
	return anim_.HasActiveAnimations();
}

void DashWindow::OnWindowsChanged()
{
	if (!hwnd_ || !desktopShell_) return;

	RECT trigger = RestingPillScreenRectPx();
	InflateRect(&trigger, 4, 4);
	const bool obstructed = desktopShell_->IsRectObstructed(trigger);
	obstructed_ = obstructed;


	if (!obstructed)
	{
		if (dwellActive_)
		{
			KillTimer(hwnd_, kDwellTimerId);
			dwellActive_ = false;
		}
		peeking_ = false;
		if (!targetOpen_)
		{
			targetOpen_ = true;
			EnsureShown();
			InvalidateRect(hwnd_, nullptr, FALSE);
		}
	}
	else if (!peeking_ && targetOpen_)
	{
		targetOpen_ = false;
		InvalidateRect(hwnd_, nullptr, FALSE);
	}
}

bool DashWindow::CursorInsidePeekHotZone() const
{
	POINT pt{};
	GetCursorPos(&pt);
	const float scale  = DpiScale();
	RECT pill          = RestingPillScreenRectPx();
	const int vHyst    = static_cast<int>(16.f * scale + 0.5f);
	const int hHyst    = static_cast<int>(24.f * scale + 0.5f);
	const bool insideY = pt.y >= pill.top - vHyst;
	const bool insideX = pt.x >= pill.left - hHyst && pt.x <= pill.right + hHyst;
	return insideX && insideY;
}

void DashWindow::SyncWindowPosition()
{
	if (!hwnd_) return;
	int w = 0, h = 0;
	WindowPixelSize(w, h);
	const int screenH  = GetSystemMetrics(SM_CYSCREEN);
	const int restingX = RestingWindowX();
	const int restingY = RestingWindowY();
	const int hiddenY  = screenH;
	const int curY     = restingY + static_cast<int>((1.f - slideT_) * static_cast<float>(hiddenY - restingY) + 0.5f);

	if (!posValid_ || curY != lastY_ || restingX != lastX_)
	{
		SetWindowPos(hwnd_, HWND_TOPMOST, restingX, curY, w, h, SWP_NOACTIVATE);
		lastX_    = restingX;
		lastY_    = curY;
		posValid_ = true;
	}
}

void DashWindow::RenderFrame()
{
	if (!hwnd_) return;

	// The slide spring must integrate even while the window sleeps hidden:
	// visibility is the spring's own consequence, so skipping integration
	// when hidden used to deadlock every wake-up at slideT 0. Rendering
	// below is the only part guarded by visibility.
	const float dt = clock_.Tick();
	anim_.BeginFrame(dt);

	slideT_ = anim_.SpringFloat(SlideId(), targetOpen_ ? 1.f : 0.f, SpringParams::Snappy());
	SyncWindowPosition();

	if (!shown_)
	{
		anim_.EndFrame();
		input_.clicked = false;
		EvalSettle();
		return;
	}

	DashHit hit{};
	if (d2d_.BeginFrame(hwnd_))
	{
		// Fully transparent canvas: the pill and its shadow are the only ink.
		d2d_.Clear(0, 0.f);

		const float pad = kDashShadowPad;
		Rect  pillRect{pad, pad, PillWidthDip(), kDashPillHeight};
		UiContext ui{d2d_, anim_, input_};
		static const std::vector<AppItem> kEmptyItems;
		hit = RenderDashContents(ui, pillRect, catalog_ ? catalog_->DashItems() : kEmptyItems, desktopShell_);

		UINT64 epoch = d2d_.epoch;
		d2d_.EndFrame();
		if (epoch != d2d_.epoch) InvalidateRect(hwnd_, nullptr, FALSE);
	}
	anim_.EndFrame();
	input_.clicked = false;

	if (hit.launchIndex >= 0 && catalog_)
	{
		const auto& items = catalog_->DashItems();
		if (static_cast<size_t>(hit.launchIndex) < items.size())
		{
			const auto& item  = items[static_cast<size_t>(hit.launchIndex)];
			const bool  shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
			bool        activated = false;
			if (!shift && desktopShell_)
			{
				if (HWND target = desktopShell_->FindRunningWindow(item))
					activated = ActivateWindow(target);
			}
			if (!activated)
				AppCatalog::Launch(item);
		}
	}
	else if (hit.power && desktopHwnd_)
	{
		PostMessageW(desktopHwnd_, WM_CLOSE, 0, 0);
	}

	EvalSettle();
}

void DashWindow::RenderAnimatedFrame()
{
	RenderFrame();
	if (hwnd_) ValidateRect(hwnd_, nullptr);
}

void DashWindow::UpdateMouseInput(HWND hwnd, LPARAM lParam)
{
	// Input lives in window-content DIP space (origin at the window's top
	// left), so the pill hit-rect is simply (pad, pad, pillW, pillH) — the
	// exact rectangle the renderer fills, in every slide phase.
	const float scale = DpiScale();
	input_.mouseX = static_cast<float>(GET_X_LPARAM(lParam)) / scale;
	input_.mouseY = static_cast<float>(GET_Y_LPARAM(lParam)) / scale;
}

LRESULT CALLBACK DashWindow::StaticWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	if (msg == WM_NCCREATE)
	{
		auto* cs   = reinterpret_cast<const CREATESTRUCTW*>(lParam);
		auto* self = static_cast<DashWindow*>(cs->lpCreateParams);
		SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
		if (self) self->hwnd_ = hwnd;
	}
	auto* self = reinterpret_cast<DashWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
	if (self) return self->HandleMessage(hwnd, msg, wParam, lParam);
	return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT DashWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	switch (msg)
	{
		case WM_CREATE:
			if (FAILED(d2d_.InitIndependent(forceD2D10_, true))) return -1;
			return 0;

		case WM_MOUSEACTIVATE:
			// The dock must never steal foreground focus or IME state —
			// clicks act on other windows while their focus stays untouched.
			return MA_NOACTIVATE;

		case WM_NCHITTEST:
		{
			// Only the visible pill is interactive; the transparent shadow
			// margin passes every click straight through to the windows below.
			POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
			RECT  winRc{};
			GetWindowRect(hwnd, &winRc);
			const float scale = DpiScale();
			const float dipX  = (static_cast<float>(pt.x) - static_cast<float>(winRc.left)) / scale;
			const float dipY  = (static_cast<float>(pt.y) - static_cast<float>(winRc.top)) / scale;
			const float pad   = kDashShadowPad;
			if (dipX >= pad && dipX < pad + PillWidthDip() &&
				dipY >= pad && dipY < pad + kDashPillHeight)
				return HTCLIENT;
			return HTTRANSPARENT;
		}

		case WM_ERASEBKGND:
			return 1;

		case WM_SIZE:
			d2d_.Resize(LOWORD(lParam), HIWORD(lParam));
			return 0;

		case WM_DPICHANGED:
			d2d_.SetDpi(static_cast<float>(HIWORD(wParam)));
			posValid_ = false;
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;

		case WM_APP_DASH_EDGE_STATE:
			if (!obstructed_) return 0;
			if (wParam == 1)
			{
				if (!peeking_ && !dwellActive_)
				{
					SetTimer(hwnd, kDwellTimerId, kDwellMs, nullptr);
					dwellActive_ = true;
				}
			}
			else if (dwellActive_)
			{
				KillTimer(hwnd, kDwellTimerId);
				dwellActive_ = false;
			}
			return 0;

		case WM_TIMER:
			if (wParam == kDwellTimerId)
			{
				KillTimer(hwnd, kDwellTimerId);
				dwellActive_ = false;
				if (obstructed_ && !peeking_)
				{
					// Re-verify against the live cursor, not the stale edge
					// event: a fast sweep across the corner must not pop the dock.
					POINT pt{};
					GetCursorPos(&pt);
					if (pt.y >= GetSystemMetrics(SM_CYSCREEN) - 8)
					{
						peeking_    = true;
						targetOpen_ = true;
						EnsureShown();
						InvalidateRect(hwnd, nullptr, FALSE);
					}
				}
				return 0;
			}
			if (wParam == kPollTimerId)
			{
				if (peeking_ && !input_.mouseDown && !CursorInsidePeekHotZone())
				{
					peeking_    = false;
					targetOpen_ = false;
					InvalidateRect(hwnd, nullptr, FALSE);
				}
				// Hidden windows receive no WM_PAINT; step the slide spring here
				// so sleep/wake transitions cannot deadlock mid-travel. Rendering
				// is skipped while hidden — only position and visibility advance.
				if (!shown_ && anim_.HasActiveAnimations())
				{
					const float dt = clock_.Tick();
					anim_.BeginFrame(dt);
					slideT_ = anim_.SpringFloat(SlideId(), targetOpen_ ? 1.f : 0.f, SpringParams::Snappy());
					anim_.EndFrame();
					if (targetOpen_)
					{
						EnsureShown();
						InvalidateRect(hwnd, nullptr, FALSE);
					}
				}
				EvalSettle();
				return 0;
			}
			return 0;

		case WM_MOUSEMOVE:
			UpdateMouseInput(hwnd, lParam);
			if (!trackingMouse_)
			{
				TRACKMOUSEEVENT tr{sizeof(tr), TME_LEAVE, hwnd, 0};
				trackingMouse_ = TrackMouseEvent(&tr) != FALSE;
			}
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;

		case WM_MOUSELEAVE:
			trackingMouse_ = false;
			input_.mouseX  = input_.mouseY = -1.f;
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;

		case WM_LBUTTONDOWN:
			UpdateMouseInput(hwnd, lParam);
			input_.pressX    = input_.mouseX;
			input_.pressY    = input_.mouseY;
			input_.mouseDown = true;
			SetCapture(hwnd);
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;

		case WM_LBUTTONUP:
			if (input_.mouseDown)
			{
				UpdateMouseInput(hwnd, lParam);
				input_.mouseDown = false;
				input_.clicked   = true;
				ReleaseCapture();
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;

		case WM_CAPTURECHANGED:
			if (input_.mouseDown)
			{
				input_.mouseDown = false;
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;

		case WM_PAINT:
		{
			PAINTSTRUCT ps{};
			BeginPaint(hwnd, &ps);
			RenderFrame();
			EndPaint(hwnd, &ps);
			return 0;
		}

		case WM_DESTROY:
			KillTimer(hwnd, kDwellTimerId);
			KillTimer(hwnd, kPollTimerId);
			return 0;

		default:
			return DefWindowProcW(hwnd, msg, wParam, lParam);
	}
}
