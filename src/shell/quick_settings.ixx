module;
#include <Windows.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <cwchar>
#include <algorithm>
#include <functional>
#include <string>
#include <string_view>

export module shell.quick_settings;
import shell.layout;
import shell.color;
import shell.d2d;
import shell.anim;
import shell.ui;
import shell.sys_status;

// ---------------------------------------------------------------------------
// shell.quick_settings — the GNOME 51.1 Quick Settings card.
//
// An activatable WS_POPUP floating card anchored under the right end of the
// panel, faithful to the upstream HIG language: pill-shaped quick toggles,
// solid accent blue for checked state, accent-filled sliders with the 16px
// disc handle, circular system action buttons. Activating anything else or
// pressing Esc closes it. Sliders write live: volume applies immediately,
// brightness funnels through the service's 40ms debounce. The panel is
// NOACTIVATE so clicking the status capsule never auto-closes the card —
// open/close is a pure toggle.
// ---------------------------------------------------------------------------

export constexpr float kQsWidthDip     = 400.f;
export constexpr float kQsShadowPadDip = 56.f;

export struct QuickSettingsLayout
{
	Rect card;
	Rect batteryPill; // bare readout rect, only valid when snapshot has battery
	Rect suspendBtn;  // circle, only valid when hosted
	Rect powerBtn;
	Rect muteBtn;
	Rect volumeTrack; // slider hit zone (vertically inflated)
	bool hasBrightness{false};
	Rect brightnessIcon;
	Rect brightnessTrack;
	Rect networkTile;
	Rect imeTile;
};

// Card content height: 15px top pad + 32 system + 10 + 28 volume + (10 + 28
// brightness) + 10 + 48 tiles + 15 bottom pad.
export inline float QuickSettingsHeightDip(bool brightnessSupported)
{
	return brightnessSupported ? 196.f : 158.f;
}

// Upstream vertical rhythm, top to bottom:
//   system row (battery PowerToggle pill + suspend/power icon-buttons)
//   → volume slider (mute icon-button + slider)
//   → brightness slider (glyph button + slider)
//   → quick-toggle grid.
// Card padding 15 DIP is the shell-scale reading of upstream's 3× base
// padding (18); the 10 DIP row spacing follows the 2× grid spacing.
export inline QuickSettingsLayout MakeQuickSettingsLayout(const SystemStatusSnapshot &s)
{
	QuickSettingsLayout L{};
	const float         W = kQsWidthDip;
	const float         pad = 15.f;
	L.card = Rect::FromSize(W, QuickSettingsHeightDip(s.brightnessSupported));

	// Row 1 — system actions: 32 DIP circles on the right, 8 DIP apart
	// (upstream .quick-settings-system-item spacing 2× base); the battery
	// PowerToggle pill hugs the left edge, ~84 DIP wide for a two-digit read.
	L.powerBtn         = Rect{W - pad - 32.f, pad, 32.f, 32.f};
	L.suspendBtn       = Rect{W - pad - 32.f - 8.f - 32.f, pad, 32.f, 32.f};
	// Pill width tracks content: 32px diameter + 9px text slot per digit +
	// symmetric breathing room; two-digit reads land at ~74 DIP.
	const int   digits = s.batteryPercent >= 100 ? 3 : s.batteryPercent >= 10 ? 2 : 1;
	const float pillW  = 45.f + static_cast<float>(digits) * 9.f + 11.f;
	L.batteryPill      = Rect{pad, pad, pillW, 32.f};

	float y = pad + 32.f + 10.f;

	// Row 2 — volume: 28 DIP flat mute icon-button + slider.
	L.muteBtn          = Rect{pad, y, 28.f, 28.f};
	const float trackX = pad + 28.f + 6.f;
	L.volumeTrack      = Rect{trackX, y, W - pad - trackX, 28.f};
	y                  += 28.f + 10.f;

	// Row 3 — brightness (optional): leading glyph button + slider.
	L.hasBrightness = s.brightnessSupported;
	if (s.brightnessSupported)
	{
		L.brightnessIcon  = Rect{pad, y, 28.f, 28.f};
		L.brightnessTrack = Rect{trackX, y, W - pad - trackX, 28.f};
		y                 += 28.f + 10.f;
	}

	// Row 4 — quick toggles: two equal pills, 12 DIP gutter (2× base).
	const float tileW = (W - pad * 2.f - 12.f) * 0.5f;
	L.networkTile     = Rect{pad, y, tileW, 48.f};
	L.imeTile         = Rect{pad + tileW + 12.f, y, tileW, 48.f};
	return L;
}

export enum class QuickSettingsHit { None, Suspend, Power, Mute, NetworkTile, ImeTile };

// Pure render helper shared by the live window and the WIC selftest. `appearT`
// drives the 250ms fade+rise entrance; slider values come straight from the
// snapshot plus the owner's drag state. Colors and metrics follow gnome-shell
// 51.1: popover radius $modal_radius × 1.25 = 20px, pill toggles, accent
// slider fill, circular icon-buttons.
export inline QuickSettingsHit RenderQuickSettingsContents(
	UiContext &                 ui,
	const QuickSettingsLayout & L,
	const SystemStatusSnapshot &s,
	bool                        hostedMode,
	bool                        draggingVolume,
	bool                        draggingBrightness,
	float                       appearT)
{
	auto &           d2d = ui.d2d;
	QuickSettingsHit hit = QuickSettingsHit::None;

	const float appear  = (std::clamp)(appearT, 0.f, 1.f);
	auto        shift   = d2d.PushTranslate(0.f, (1.f - appear) * 8.f);
	auto        opacity = ScopedOpacity(d2d, appear);

	// Upstream popover surface: soft shadow, solid #36363a ($bg_color dark —
	// every panel menu wears it), 20px radius, subtle hairline.
	d2d.DrawElevation(L.card, 20.f, Elevation::Dock, 0.92f);
	d2d.FillRoundRect(L.card, 20.f, Gnome::kPopoverBg, 1.f);
	d2d.DrawRoundRect(L.card.Inset(0.5f), 19.5f, 0xFFFFFF, 0.08f, 1.f);

	// --- system row: battery PowerToggle pill left (grey capsule + icon +
	// bold percentage), round action circles right — the upstream structure.
	if (s.hasBattery)
	{
		Rect        pill = L.batteryPill;
		const float cy   = pill.CenterY();
		d2d.FillRoundRect(pill, pill.h * 0.5f, 0xFFFFFF, 0.071f);
		d2d.DrawSymbolicBattery(
			pill.x + 19.f,
			cy,
			15.f,
			s.batteryPercent,
			s.charging,
			Gnome::kFg,
			0.94f);
		wchar_t pct[8]{};
		swprintf_s(pct, L"%d%%", s.batteryPercent);
		d2d.DrawLabel(
			Rect{pill.x + 37.f, pill.y, pill.w - 37.f, pill.h},
			pct,
			13.5f,
			Gnome::kFg,
			0.94f,
			TextAlign::Left,
			FontWeight::Bold);
	}

	// Icon-button circles in the upstream grey mix: fg 9% over the popover
	// base ≈ 7% white at rest, hover lightens toward the flat factors.
	auto roundButton = [&](Rect rect, AnimId id, bool power) -> bool
	{
		bool  hovered = ui.input.IsHovered(rect);
		bool  pressed = ui.input.IsPressed(rect);
		float target  = pressed ? 0.135f : hovered ? 0.099f : 0.071f;
		float fill    = ui.anim.TweenFloat(
			AnimId::MakeKey("qs.roundbtn", id.value),
			target,
			0.13f,
			ease::OutCubic);
		d2d.FillCircle(rect.CenterX(), rect.CenterY(), rect.w * 0.5f, 0xFFFFFF, fill);
		if (power)
			d2d.DrawPowerGlyph(
				rect.CenterX(),
				rect.CenterY(),
				15.f,
				Gnome::kFg,
				0.94f,
				1.6f);
		else
			d2d.DrawSwitchDesktopGlyph(
				rect.CenterX(),
				rect.CenterY(),
				15.f,
				Gnome::kFg,
				0.94f,
				1.55f);
		return ui.input.IsClicked(rect);
	};

	if (hostedMode && roundButton(L.suspendBtn, AnimId::Make("qs.suspend", 0), false))
		hit = QuickSettingsHit::Suspend;
	if (roundButton(L.powerBtn, AnimId::Make("qs.power", 0), true))
		hit = QuickSettingsHit::Power;

	// --- volume row: .icon-button.flat (transparent at rest) + slider --------
	{
		Rect  mb      = L.muteBtn;
		bool  hovered = ui.input.IsHovered(mb);
		bool  pressed = ui.input.IsPressed(mb);
		float target  = pressed ? 0.18f : hovered ? 0.10f : 0.f;
		float fill    = ui.anim.TweenFloat(
			AnimId::Make("qs.mutebtn", 0),
			target,
			0.13f,
			ease::OutCubic);
		if (fill > 0.003f)
			d2d.FillCircle(mb.CenterX(), mb.CenterY(), mb.w * 0.5f, 0xFFFFFF, fill);
		d2d.DrawSymbolicVolume(
			mb.CenterX(),
			mb.CenterY(),
			16.f,
			VolumeIconTier(s.volume, s.muted),
			Gnome::kFg,
			0.94f);
		if (s.audioAvailable && ui.input.IsClicked(mb))
			hit = QuickSettingsHit::Mute;

		GnomeSlider(
			ui,
			L.volumeTrack,
			AnimId::Make("qs.volslider", 0),
			s.volume,
			draggingVolume);
	}

	// --- brightness row -----------------------------------------------------
	if (L.hasBrightness)
	{
		// Same flat icon-button treatment as the volume row's mute button.
		{
			Rect  ib      = L.brightnessIcon;
			bool  bhov    = ui.input.IsHovered(ib);
			bool  bprs    = ui.input.IsPressed(ib);
			float btarget = bprs ? 0.18f : bhov ? 0.10f : 0.f;
			float bfill   = ui.anim.TweenFloat(
				AnimId::Make("qs.bribtn", 0),
				btarget,
				0.13f,
				ease::OutCubic);
			if (bfill > 0.003f)
				d2d.FillCircle(ib.CenterX(), ib.CenterY(), ib.w * 0.5f, 0xFFFFFF, bfill);
		}
		d2d.DrawSymbolicBrightness(
			L.brightnessIcon.CenterX(),
			L.brightnessIcon.CenterY(),
			16.f,
			Gnome::kFg,
			0.94f);
		GnomeSlider(
			ui,
			L.brightnessTrack,
			AnimId::Make("qs.brislider", 0),
			s.brightnessPercent / 100.f,
			draggingBrightness);
	}

	// --- quick toggles --------------------------------------------------------
	{
		std::wstring netTitle = s.networkName.empty() ? L"Network" : s.networkName;
		std::wstring netSub;
		bool         netActive = s.networkKind != NetworkKind::Offline;
		if (s.networkKind == NetworkKind::Wifi)
		{
			wchar_t buf[48]{};
			swprintf_s(buf, L"Wi-Fi · %d%%", s.wifiSignal);
			netSub = buf;
		}
		else if (s.networkKind == NetworkKind::Ethernet)
		{
			netSub = L"Ethernet";
		}
		else
		{
			netTitle = L"Offline";
			netSub   = L"No connection";
		}
		const NetworkKind netKind = s.networkKind;
		const int         netBars = WifiSignalBars(s.wifiSignal);
		if (GnomeQuickToggleTile(
			ui,
			L.networkTile,
			AnimId::Make("qs.nettile", 0),
			netTitle,
			netSub,
			netActive,
			[&](Rect ic)
			{
				const float cx = ic.CenterX(), cy = ic.CenterY();
				if (netKind == NetworkKind::Ethernet)
					d2d.DrawSymbolicEthernet(cx, cy, 16.f, 0xFFFFFF, 0.94f);
				else
					d2d.DrawSymbolicWifi(
						cx,
						cy,
						16.f,
						netBars,
						netKind == NetworkKind::Offline,
						0xFFFFFF,
						0.94f);
			}))
			hit = QuickSettingsHit::NetworkTile;

		// Input method is a switcher, not a state toggle: it never wears the
		// accent tint — that would read as a persistent "on" state.
		// The external TSF provider reports the real profile label
		// (小狼毫 / English / …); the IMM32 fallback only knows the coarse
		// Chinese/English bucket, so it keeps the legacy generic titles.
		const bool   chinese  = s.imeState == ImeIndicatorState::Chinese;
		std::wstring imeTitle = chinese ? L"中文" : L"English";
		if (s.imeState == ImeIndicatorState::Other) imeTitle = s.imeShortLabel;
		if (!s.imeDisplayName.empty()) imeTitle = s.imeDisplayName;
		if (GnomeQuickToggleTile(
			ui,
			L.imeTile,
			AnimId::Make("qs.imetile", 0),
			imeTitle,
			L"Click to switch",
			false,
			[&](Rect ic)
			{
				d2d.DrawSymbolicKeyboard(
					ic.CenterX(),
					ic.CenterY(),
					16.f,
					0xFFFFFF,
					0.94f);
			},
			false))
			hit = QuickSettingsHit::ImeTile;
	}

	return hit;
}

export class QuickSettingsWindow
{
public:
	bool Create(
		HINSTANCE hInstance,
		HWND      desktopHwnd,
		bool      forceD2D10,
		bool      animationsEnabled);

	void Destroy();

	HWND Handle() const
	{
		return hwnd_;
	}

	bool IsVisible() const
	{
		return visible_;
	}

	bool IsDraggingSlider() const
	{
		return draggingVolume_ || draggingBrightness_;
	}

	void Toggle();

	void Show();

	void Hide();

	void OnStatusChanged(const SystemStatusSnapshot &snapshot);

	void SetHostedMode(bool hosted)
	{
		hostedMode_ = hosted;
	}

	bool HasActiveAnimations() const
	{
		return visible_ && anim_.HasActiveAnimations();
	}

	void RenderAnimatedFrame();

	std::function<void()>      onSuspend;
	std::function<void()>      onExit;
	std::function<void(float)> onVolumeChanged;
	std::function<void()>      onMuteToggled;
	std::function<void(int)>   onBrightnessChanged;
	std::function<void()>      onImeTileClicked;
	std::function<void()>      onClose;

private:
	static constexpr AnimId AppearId()
	{
		return AnimId::Make("qs.appear", 0);
	}

	static LRESULT CALLBACK StaticWndProc(
		HWND   hwnd,
		UINT   msg,
		WPARAM wParam,
		LPARAM lParam);

	LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

	float DpiScale() const;

	void UpdateWindowBounds();

	void UpdateMouseInput(HWND hwnd, LPARAM lParam);

	void RenderFrame();

	QuickSettingsLayout CurrentLayout() const
	{
		return MakeQuickSettingsLayout(snapshot_);
	}

	HWND       hwnd_{nullptr};
	HWND       desktopHwnd_{nullptr};
	D2DContext d2d_;
	Animator   anim_;
	FrameClock clock_;
	UiInput    input_;

	SystemStatusSnapshot snapshot_;
	bool                 forceD2D10_{false};
	bool                 visible_{false};
	bool                 hostedMode_{false};
	bool                 draggingVolume_{false};
	bool                 draggingBrightness_{false};
	bool                 trackingMouse_{false};
	int                  lastW_{0}, lastH_{0}, lastX_{0}, lastY_{0};
};

module :private;

namespace
{
	void ForceForegroundWnd(HWND hwnd)
	{
		if (SetForegroundWindow(hwnd)) return;
		HWND fg = GetForegroundWindow();
		if (!fg || fg == hwnd) return;
		DWORD fgThread  = GetWindowThreadProcessId(fg, nullptr);
		DWORD curThread = GetCurrentThreadId();
		if (fgThread && fgThread != curThread && AttachThreadInput(
			curThread,
			fgThread,
			TRUE))
		{
			SetForegroundWindow(hwnd);
			AttachThreadInput(curThread, fgThread, FALSE);
		}
	}
}

float QuickSettingsWindow::DpiScale() const
{
	if (!hwnd_) return 1.f;
	UINT dpi = GetDpiForWindow(hwnd_);
	return static_cast<float>(dpi ? dpi : 96) / 96.f;
}

bool QuickSettingsWindow::Create(
	HINSTANCE hInstance,
	HWND      desktopHwnd,
	bool      forceD2D10,
	bool      animationsEnabled)
{
	desktopHwnd_ = desktopHwnd;
	forceD2D10_  = forceD2D10;
	anim_.SetAnimationsEnabled(animationsEnabled);

	WNDCLASSEXW wc{sizeof(wc)};
	wc.style         = CS_HREDRAW | CS_VREDRAW;
	wc.lpfnWndProc   = StaticWndProc;
	wc.hInstance     = hInstance;
	wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
	wc.lpszClassName = L"UnderwayQuickSettingsWnd";
	RegisterClassExW(&wc);

	const float scale = static_cast<float>(GetDpiForSystem() ? GetDpiForSystem() : 96) /
			96.f;
	const int w = static_cast<int>((kQsWidthDip + 2.f * kQsShadowPadDip) * scale + 0.5f);
	const int h = static_cast<int>((QuickSettingsHeightDip(false) + 2.f * kQsShadowPadDip)
		* scale + 0.5f);
	DWORD exStyle = WS_EX_TOPMOST | WS_EX_TOOLWINDOW;
	exStyle       |= forceD2D10 ? WS_EX_LAYERED : WS_EX_NOREDIRECTIONBITMAP;

	hwnd_ = CreateWindowExW(
		exStyle,
		wc.lpszClassName,
		L"Underway Quick Settings",
		WS_POPUP,
		0,
		0,
		w,
		h,
		nullptr,
		nullptr,
		hInstance,
		this);
	if (hwnd_)
	{
		// No DWM rounding: it would clip the transparent surface's corners —
		// the card alpha shape already carries the corners.
		DWM_WINDOW_CORNER_PREFERENCE preference = DWMWCP_DONOTROUND;
		DwmSetWindowAttribute(
			hwnd_,
			DWMWA_WINDOW_CORNER_PREFERENCE,
			&preference,
			sizeof(preference));
	}
	return hwnd_ != nullptr;
}

void QuickSettingsWindow::Destroy()
{
	Hide();
	if (hwnd_)
	{
		DestroyWindow(hwnd_);
		hwnd_ = nullptr;
	}
}

void QuickSettingsWindow::UpdateWindowBounds()
{
	if (!hwnd_) return;
	const float scale = DpiScale();
	const int padPx = static_cast<int>(kQsShadowPadDip * scale + 0.5f);
	const int w = static_cast<int>((kQsWidthDip + 2.f * kQsShadowPadDip) * scale + 0.5f);
	const int h = static_cast<int>((QuickSettingsHeightDip(snapshot_.brightnessSupported)
		+ 2.f * kQsShadowPadDip) * scale + 0.5f);
	const int sw    = GetSystemMetrics(SM_CXSCREEN);
	const int cardW = static_cast<int>(kQsWidthDip * scale + 0.5f);
	const int x     = sw - cardW - static_cast<int>(8.f * scale + 0.5f) - padPx;
	const int y     = static_cast<int>(38.f * scale + 0.5f) - padPx;

	if (w == lastW_ && h == lastH_ && x == lastX_ && y == lastY_) return;
	lastW_ = w;
	lastH_ = h;
	lastX_ = x;
	lastY_ = y;
	SetWindowPos(hwnd_, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
	d2d_.Resize(static_cast<UINT>((std::max)(1, w)), static_cast<UINT>((std::max)(1, h)));
}

void QuickSettingsWindow::Toggle()
{
	if (visible_) Hide();
	else Show();
}

void QuickSettingsWindow::Show()
{
	if (!hwnd_ || visible_) return;
	anim_.RestartTween(AppearId(), 0.f);
	lastW_ = lastH_ = lastX_ = lastY_ = 0;
	UpdateWindowBounds();
	visible_ = true;
	ShowWindow(hwnd_, SW_SHOW);
	ForceForegroundWnd(hwnd_);
	SetFocus(hwnd_);
	InvalidateRect(hwnd_, nullptr, FALSE);
}

void QuickSettingsWindow::Hide()
{
	if (!hwnd_ || !visible_) return;
	visible_        = false;
	draggingVolume_ = draggingBrightness_ = false;
	if (GetCapture() == hwnd_) ReleaseCapture();
	input_.mouseDown = false;
	input_.clicked   = false;
	ShowWindow(hwnd_, SW_HIDE);
	if (onClose) onClose();
}

void QuickSettingsWindow::OnStatusChanged(const SystemStatusSnapshot &snapshot)
{
	const bool geometryFlip = snapshot_.brightnessSupported != snapshot.
			brightnessSupported;
	snapshot_ = snapshot;
	if (geometryFlip && visible_) UpdateWindowBounds();
	if (visible_ && hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void QuickSettingsWindow::RenderFrame()
{
	if (!hwnd_ || !visible_) return;

	const float dt = clock_.Tick();
	anim_.BeginFrame(dt);

	const float appearT = anim_.TweenFloat(AppearId(), 1.f, 0.25f, ease::OutQuad);
	UpdateWindowBounds();

	QuickSettingsHit hit = QuickSettingsHit::None;
	if (d2d_.BeginFrame(hwnd_))
	{
		d2d_.Clear(0, 0.f);
		auto    padShift  = d2d_.PushTranslate(kQsShadowPadDip, kQsShadowPadDip);
		UiInput cardInput = input_;
		cardInput.mouseY  -= (1.f - appearT) * 8.f;
		cardInput.pressY  -= (1.f - appearT) * 8.f;
		{
			UiContext cardUi{d2d_, anim_, cardInput};
			hit = RenderQuickSettingsContents(
				cardUi,
				CurrentLayout(),
				snapshot_,
				hostedMode_,
				draggingVolume_,
				draggingBrightness_,
				appearT);
		}

		UINT64 epoch = d2d_.epoch;
		d2d_.EndFrame();
		if (epoch != d2d_.epoch) InvalidateRect(hwnd_, nullptr, FALSE);
	}
	anim_.EndFrame();
	input_.clicked = false;

	switch (hit)
	{
		case QuickSettingsHit::Suspend:
			if (onSuspend) onSuspend();
			break;
		case QuickSettingsHit::Power:
			if (onExit) onExit();
			break;
		case QuickSettingsHit::Mute:
			if (snapshot_.audioAvailable && onMuteToggled) onMuteToggled();
			break;
		case QuickSettingsHit::ImeTile:
			if (onImeTileClicked) onImeTileClicked();
			break;
		default:
			break;
	}
}

void QuickSettingsWindow::RenderAnimatedFrame()
{
	RenderFrame();
	if (hwnd_) ValidateRect(hwnd_, nullptr);
}

void QuickSettingsWindow::UpdateMouseInput(HWND hwnd, LPARAM lParam)
{
	const float scale = DpiScale();
	input_.mouseX = static_cast<float>(GET_X_LPARAM(lParam)) / scale - kQsShadowPadDip;
	input_.mouseY = static_cast<float>(GET_Y_LPARAM(lParam)) / scale - kQsShadowPadDip;
}

LRESULT CALLBACK QuickSettingsWindow::StaticWndProc(
	HWND   hwnd,
	UINT   msg,
	WPARAM wParam,
	LPARAM lParam)
{
	if (msg == WM_NCCREATE)
	{
		auto *cs   = reinterpret_cast<const CREATESTRUCTW *>(lParam);
		auto *self = static_cast<QuickSettingsWindow *>(cs->lpCreateParams);
		SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
		if (self) self->hwnd_ = hwnd;
	}
	auto *self = reinterpret_cast<QuickSettingsWindow *>(GetWindowLongPtrW(
		hwnd,
		GWLP_USERDATA));
	if (self) return self->HandleMessage(hwnd, msg, wParam, lParam);
	return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT QuickSettingsWindow::HandleMessage(
	HWND   hwnd,
	UINT   msg,
	WPARAM wParam,
	LPARAM lParam)
{
	auto inSliderZone = [&](Rect trackCard, float x, float y)
	{
		return trackCard.Expand(2.f, 4.f).Contains(x, y);
	};

	switch (msg)
	{
		case WM_CREATE:
			// Transparent surface: the card's own alpha shape carries the
			// corners, so DWM window rounding is disabled (same trick as the OSD).
			if (FAILED(d2d_.InitIndependent(forceD2D10_, true))) return -1;
			return 0;

		case WM_ERASEBKGND:
			return 1;

		case WM_NCHITTEST:
		{
			POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
			ScreenToClient(hwnd, &pt);
			const float scale = DpiScale();
			const float x     = static_cast<float>(pt.x) / scale - kQsShadowPadDip;
			const float y     = static_cast<float>(pt.y) / scale - kQsShadowPadDip;
			return CurrentLayout().card.Contains(x, y) ? HTCLIENT : HTTRANSPARENT;
		}

		case WM_SIZE:
			d2d_.Resize(LOWORD(lParam), HIWORD(lParam));
			return 0;

		case WM_DPICHANGED:
			d2d_.SetDpi(static_cast<float>(HIWORD(wParam)));
			lastW_ = lastH_ = lastX_ = lastY_ = 0;
			if (visible_) UpdateWindowBounds();
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;

		case WM_ACTIVATE:
			if (LOWORD(wParam) == WA_INACTIVE && visible_)
				Hide();
			return 0;

		case WM_KEYDOWN:
			if (wParam == VK_ESCAPE)
			{
				Hide();
				return 0;
			}
			return DefWindowProcW(hwnd, msg, wParam, lParam);

		case WM_MOUSEMOVE:
		{
			UpdateMouseInput(hwnd, lParam);
			const QuickSettingsLayout L = CurrentLayout();
			if (draggingVolume_ && snapshot_.audioAvailable && onVolumeChanged)
				onVolumeChanged(SliderValueFromX(L.volumeTrack, input_.mouseX));
			if (draggingBrightness_ && onBrightnessChanged)
				onBrightnessChanged(
					static_cast<int>(SliderValueFromX(L.brightnessTrack, input_.mouseX) *
						100.f + 0.5f));
			if (!trackingMouse_)
			{
				TRACKMOUSEEVENT tr{sizeof(tr), TME_LEAVE, hwnd, 0};
				trackingMouse_ = TrackMouseEvent(&tr) != FALSE;
			}
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;
		}

		case WM_MOUSELEAVE:
			trackingMouse_ = false;
			input_.mouseX = input_.mouseY = -1.f;
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;

		case WM_LBUTTONDOWN:
		{
			UpdateMouseInput(hwnd, lParam);
			input_.pressX    = input_.mouseX;
			input_.pressY    = input_.mouseY;
			input_.mouseDown = true;
			SetCapture(hwnd);

			const QuickSettingsLayout L = CurrentLayout();
			if (snapshot_.audioAvailable && inSliderZone(
				L.volumeTrack,
				input_.mouseX,
				input_.mouseY))
			{
				draggingVolume_ = true;
				if (onVolumeChanged)
					onVolumeChanged(SliderValueFromX(L.volumeTrack, input_.mouseX));
			}
			else if (L.hasBrightness && inSliderZone(
				L.brightnessTrack,
				input_.mouseX,
				input_.mouseY))
			{
				draggingBrightness_ = true;
				if (onBrightnessChanged)
					onBrightnessChanged(
						static_cast<int>(SliderValueFromX(
							L.brightnessTrack,
							input_.mouseX) * 100.f + 0.5f));
			}
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;
		}

		case WM_LBUTTONUP:
			if (input_.mouseDown)
			{
				UpdateMouseInput(hwnd, lParam);
				const QuickSettingsLayout L = CurrentLayout();
				const bool wasDragging = draggingVolume_ || draggingBrightness_;
				if (draggingVolume_ && snapshot_.audioAvailable && onVolumeChanged)
					onVolumeChanged(SliderValueFromX(L.volumeTrack, input_.mouseX));
				if (draggingBrightness_ && onBrightnessChanged)
					onBrightnessChanged(
						static_cast<int>(SliderValueFromX(
							L.brightnessTrack,
							input_.mouseX) * 100.f + 0.5f));
				input_.mouseDown = false;
				input_.clicked   = !wasDragging;
				draggingVolume_  = draggingBrightness_ = false;
				if (GetCapture() == hwnd) ReleaseCapture();
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;

		case WM_CAPTURECHANGED:
			if (input_.mouseDown)
			{
				input_.mouseDown = false;
				draggingVolume_  = draggingBrightness_ = false;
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

		default:
			return DefWindowProcW(hwnd, msg, wParam, lParam);
	}
}
