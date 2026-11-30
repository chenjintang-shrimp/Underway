module;
#include <Windows.h>
#include <windowsx.h>
#include <cwchar>
#include <algorithm>
#include <functional>
#include <string_view>
#include <vector>

export module shell.panel;
import shell.layout;
import shell.color;
import shell.d2d;
import shell.anim;
import shell.ui;
import shell.catalog;
import shell.sys_status;

// ---------------------------------------------------------------------------
// shell.panel — the independent GNOME 48 #panel window.
//
// The top bar lives on its own WS_EX_TOPMOST | WS_EX_TOOLWINDOW |
// WS_EX_NOACTIVATE HWND so dragged windows can never cover it, clicks never
// steal foreground focus or IME state, and a real fullscreen window can push
// it out of the way. The right side follows the GNOME 48 language exactly:
// search + IME capsule + one aggregated system-status capsule (wheel over it
// adjusts the volume, clicking it toggles Quick Settings) — no standalone
// power/suspend buttons.
// ---------------------------------------------------------------------------

// Posted to the panel window by the shell controller's low-level mouse hook
// when the wheel spins over the status capsule. wParam = detents.
export inline constexpr UINT WM_APP_PANEL_WHEEL = WM_APP + 22;

export struct PanelLayout
{
	Rect bar;
	Rect activitiesPill; // left: wallpaper dot indicator
	Rect clockPill;      // centre: date clock
	Rect statusPill;     // right: aggregated system status capsule
	Rect imePill;        // left of statusPill
	Rect searchPill;     // left of imePill
};

// 32 DIP full-width bar. Right side, from the screen edge inward with 4 DIP
// margins/gaps: status capsule (68 DIP, or 112 with a battery percentage),
// IME capsule (40), search (32). The clock is centred regardless.
export inline PanelLayout MakePanelLayout(float widthDip, float heightDip, const SystemStatusSnapshot& status)
{
	PanelLayout L{};
	L.bar = Rect::FromSize(widthDip, heightDip);

	const float rightEdge = widthDip - 4.f;
	const float rowH      = 24.f;
	const float rowY      = (heightDip - rowH) * 0.5f;
	const float statusW   = status.hasBattery ? 112.f : 68.f;

	float x = rightEdge;
	x -= statusW;
	L.statusPill = Rect{x, rowY, statusW, rowH};
	x -= 4.f + 40.f;
	L.imePill = Rect{x, rowY, 40.f, rowH};
	x -= 4.f + 32.f;
	L.searchPill = Rect{x, rowY, 32.f, rowH};

	L.activitiesPill = Rect{4.f, rowY, 70.f, rowH};
	L.clockPill      = L.bar.Center(168.f, rowH);
	return L;
}

// A window obstructs the panel only when it truly covers the whole screen —
// top at 0 and bottom past the screen height. Maximized windows sit at y=32
// thanks to the work-area reservation, so they never count.
export inline bool IsFullscreenObstructingPanel(const RunningWindowInfo& w, int screenW, int screenH)
{
	if (w.minimized) return false;
	return w.boundsPx.left <= 0 && w.boundsPx.top <= 0
		&& w.boundsPx.right >= screenW && w.boundsPx.bottom >= screenH;
}

// GNOME clock format shared by the live window and the selftest:
// "Nov 29  21:04" (month abbreviated English, day unpadded).
export inline void FormatGnomeClockText(wchar_t* buf, size_t count)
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

export enum class PanelHit { None, Activities, Clock, Search, Ime, Status };

// Pure render helper shared by the live window and the WIC selftest.
export inline PanelHit RenderPanelContents(
	UiContext& ui,
	const PanelLayout& L,
	const SystemStatusSnapshot& s,
	bool qsOpen,
	int wallpaperIndex,
	int wallpaperCount,
	std::wstring_view clockText)
{
	PanelHit hit = PanelHit::None;
	if (PanelActivitiesIndicator(ui, L.activitiesPill, wallpaperIndex, wallpaperCount))
		hit = PanelHit::Activities;
	if (PanelTextPill(ui, L.clockPill, clockText))
		hit = PanelHit::Clock;
	if (PanelImePill(ui, L.imePill, s.imeShortLabel))
		hit = PanelHit::Ime;
	if (PanelSearchButton(ui, L.searchPill))
		hit = PanelHit::Search;
	if (PanelSystemStatusPill(ui, L.statusPill, s, qsOpen))
		hit = PanelHit::Status;
	return hit;
}

export class PanelWindow
{
public:
	bool Create(HINSTANCE hInstance, HWND desktopHwnd, bool forceD2D10, bool animationsEnabled);
	void Destroy();

	HWND Handle() const { return hwnd_; }

	void OnStatusChanged(const SystemStatusSnapshot& snapshot);
	void SetQuickSettingsOpen(bool open);
	void OnWindowsChanged(const std::vector<RunningWindowInfo>& windows, bool qsOpen);

	void SetWallpaperState(int index, int count) { wallpaperIndex_ = index; wallpaperCount_ = count; if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE); }
	bool HasActiveAnimations() const { return hwnd_ && anim_.HasActiveAnimations(); }
	void RenderAnimatedFrame();

	// The status capsule in SCREEN PIXELS — the low-level mouse hook matches
	// wheel events against this rect. Valid after the first layout.
	RECT StatusPillScreenRectPx() const;

	// Action callbacks (wired by main.cpp).
	std::function<void()>     onSearchClicked;
	std::function<void()>     onActivitiesClicked;
	std::function<void()>     onStatusClicked;
	std::function<void()>     onImeClicked;
	void SetWheelCallback(std::function<void(int)> cb) { wheelCb_ = std::move(cb); }

private:
	static constexpr UINT_PTR kClockTimerId = 1;

	static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
	LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

	float       DpiScale() const;
	PanelLayout CurrentLayout() const;
	void        UpdateMouseInput(HWND hwnd, LPARAM lParam);
	void        RenderFrame();

	HWND       hwnd_{nullptr};
	HWND       desktopHwnd_{nullptr};
	D2DContext d2d_;
	Animator   anim_;
	FrameClock clock_;
	UiInput    input_;

	SystemStatusSnapshot snapshot_;
	bool forceD2D10_{false};
	bool qsOpen_{false};
	bool fullscreenHidden_{false};
	bool trackingMouse_{false};
	int  wallpaperIndex_{0};
	int  wallpaperCount_{4};
	std::function<void(int)> wheelCb_;
};

module :private;

float PanelWindow::DpiScale() const
{
	if (!hwnd_) return 1.f;
	UINT dpi = GetDpiForWindow(hwnd_);
	return static_cast<float>(dpi ? dpi : 96) / 96.f;
}

PanelLayout PanelWindow::CurrentLayout() const
{
	RECT rc{};
	if (hwnd_) GetClientRect(hwnd_, &rc);
	const float scale = DpiScale();
	return MakePanelLayout(
		static_cast<float>(rc.right - rc.left) / scale,
		static_cast<float>(rc.bottom - rc.top) / scale,
		snapshot_);
}

RECT PanelWindow::StatusPillScreenRectPx() const
{
	if (!hwnd_) return RECT{};
	const PanelLayout L = CurrentLayout();
	const float scale = DpiScale();
	// The panel window is anchored at the screen origin, so client pixels
	// ARE screen pixels.
	RECT out{};
	out.left   = static_cast<LONG>(L.statusPill.x * scale + 0.5f);
	out.top    = static_cast<LONG>(L.statusPill.y * scale + 0.5f);
	out.right  = static_cast<LONG>(L.statusPill.Right() * scale + 0.5f);
	out.bottom = static_cast<LONG>(L.statusPill.Bottom() * scale + 0.5f);
	return out;
}

bool PanelWindow::Create(HINSTANCE hInstance, HWND desktopHwnd, bool forceD2D10, bool animationsEnabled)
{
	desktopHwnd_ = desktopHwnd;
	forceD2D10_  = forceD2D10;
	anim_.SetAnimationsEnabled(animationsEnabled);

	WNDCLASSEXW wc{sizeof(wc)};
	wc.style         = CS_HREDRAW | CS_VREDRAW;
	wc.lpfnWndProc   = StaticWndProc;
	wc.hInstance     = hInstance;
	wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
	wc.lpszClassName = L"UnderwayPanelWnd";
	RegisterClassExW(&wc);

	// Birth geometry: GetDpiForSystem matches the primary monitor where the
	// bar lives (the dash birth-size lesson — WM_DPICHANGED never fires for
	// the initial DPI).
	const float scale = static_cast<float>(GetDpiForSystem() ? GetDpiForSystem() : 96) / 96.f;
	const int w = GetSystemMetrics(SM_CXSCREEN);
	const int h = static_cast<int>(32.f * scale + 0.5f);

	hwnd_ = CreateWindowExW(
		WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
		wc.lpszClassName,
		L"Underway Panel",
		WS_POPUP,
		0, 0, w, h,
		nullptr, nullptr, hInstance, this);
	if (!hwnd_) return false;

	SetTimer(hwnd_, kClockTimerId, 1000, nullptr);
	ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
	InvalidateRect(hwnd_, nullptr, FALSE);
	return true;
}

void PanelWindow::Destroy()
{
	if (hwnd_)
	{
		KillTimer(hwnd_, kClockTimerId);
		DestroyWindow(hwnd_);
		hwnd_ = nullptr;
	}
}

void PanelWindow::OnStatusChanged(const SystemStatusSnapshot& snapshot)
{
	const bool widthChanged = snapshot_.hasBattery != snapshot.hasBattery;
	snapshot_ = snapshot;
	if (hwnd_)
		InvalidateRect(hwnd_, nullptr, FALSE);
	// The width flip re-lays the capsule row; the hook rect is re-pushed by
	// the host after this returns (it reads StatusPillScreenRectPx).
	(void)widthChanged;
}

void PanelWindow::SetQuickSettingsOpen(bool open)
{
	if (qsOpen_ == open) return;
	qsOpen_ = open;
	if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void PanelWindow::OnWindowsChanged(const std::vector<RunningWindowInfo>& windows, bool qsOpen)
{
	if (!hwnd_) return;
	const int sw = GetSystemMetrics(SM_CXSCREEN);
	const int sh = GetSystemMetrics(SM_CYSCREEN);
	bool obstructing = false;
	for (const auto& w : windows)
	{
		if (IsFullscreenObstructingPanel(w, sw, sh)) { obstructing = true; break; }
	}

	// Quick Settings stays reachable in fullscreen: the bar remains while QS
	// is open even when a fullscreen window is up.
	const bool wantHidden = obstructing && !qsOpen;
	if (wantHidden != fullscreenHidden_)
	{
		fullscreenHidden_ = wantHidden;
		ShowWindow(hwnd_, wantHidden ? SW_HIDE : SW_SHOWNOACTIVATE);
	}
}

void PanelWindow::RenderFrame()
{
	if (!hwnd_) return;

	const float dt = clock_.Tick();
	anim_.BeginFrame(dt);

	PanelHit hit = PanelHit::None;
	if (d2d_.BeginFrame(hwnd_))
	{
		d2d_.Clear(Gnome::kPanelBg, 1.f);

		wchar_t clockBuf[32]{};
		FormatGnomeClockText(clockBuf, static_cast<size_t>(std::size(clockBuf)));

		UiContext ui{d2d_, anim_, input_};
		const PanelLayout L = CurrentLayout();
		hit = RenderPanelContents(ui, L, snapshot_, qsOpen_,
			wallpaperIndex_, wallpaperCount_, clockBuf);

		UINT64 epoch = d2d_.epoch;
		d2d_.EndFrame();
		if (epoch != d2d_.epoch) InvalidateRect(hwnd_, nullptr, FALSE);
	}
	anim_.EndFrame();
	input_.clicked = false;

	switch (hit)
	{
		case PanelHit::Search:
			if (onSearchClicked) onSearchClicked();
			break;
		case PanelHit::Activities:
			if (onActivitiesClicked) onActivitiesClicked();
			break;
		case PanelHit::Status:
			if (onStatusClicked) onStatusClicked();
			break;
		case PanelHit::Ime:
			if (onImeClicked) onImeClicked();
			break;
		default:
			break;
	}
}

void PanelWindow::RenderAnimatedFrame()
{
	RenderFrame();
	if (hwnd_) ValidateRect(hwnd_, nullptr);
}

void PanelWindow::UpdateMouseInput(HWND hwnd, LPARAM lParam)
{
	const float scale = DpiScale();
	input_.mouseX = static_cast<float>(GET_X_LPARAM(lParam)) / scale;
	input_.mouseY = static_cast<float>(GET_Y_LPARAM(lParam)) / scale;
}

LRESULT CALLBACK PanelWindow::StaticWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	if (msg == WM_NCCREATE)
	{
		auto* cs   = reinterpret_cast<const CREATESTRUCTW*>(lParam);
		auto* self = static_cast<PanelWindow*>(cs->lpCreateParams);
		SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
		if (self) self->hwnd_ = hwnd;
	}
	auto* self = reinterpret_cast<PanelWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
	if (self) return self->HandleMessage(hwnd, msg, wParam, lParam);
	return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT PanelWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	switch (msg)
	{
		case WM_CREATE:
			// Opaque surface: the bar is solid black end to end.
			if (FAILED(d2d_.InitIndependent(forceD2D10_, false))) return -1;
			return 0;

		case WM_MOUSEACTIVATE:
			return MA_NOACTIVATE;

		case WM_ERASEBKGND:
			return 1;

		case WM_SIZE:
			d2d_.Resize(LOWORD(lParam), HIWORD(lParam));
			return 0;

		case WM_DPICHANGED:
			d2d_.SetDpi(static_cast<float>(HIWORD(wParam)));
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;

		case WM_TIMER:
			if (wParam == kClockTimerId)
			{
				InvalidateRect(hwnd, nullptr, FALSE);
				return 0;
			}
			return 0;

		case WM_MOUSEWHEEL:
		{
			// Fallback path: the primary volume-wheel channel is the shell
			// controller's low-level hook (WM_APP_PANEL_WHEEL), which swallows
			// the event before it ever arrives here. When the system routes
			// hover-wheel messages to this non-activating window anyway, the
			// hook never saw them — handle them directly without double fire.
			POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
			ScreenToClient(hwnd, &pt);
			const float scale = DpiScale();
			const PanelLayout L = CurrentLayout();
			if (L.statusPill.Contains(static_cast<float>(pt.x) / scale, static_cast<float>(pt.y) / scale))
			{
				if (wheelCb_)
					wheelCb_(GET_WHEEL_DELTA_WPARAM(wParam) / WHEEL_DELTA);
			}
			return 0;
		}

		case WM_APP_PANEL_WHEEL:
			if (wheelCb_)
				wheelCb_(static_cast<int>(static_cast<short>(LOWORD(wParam))));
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
			KillTimer(hwnd, kClockTimerId);
			return 0;

		default:
			return DefWindowProcW(hwnd, msg, wParam, lParam);
	}
}
