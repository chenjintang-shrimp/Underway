module;
#include <Windows.h>
#include <windowsx.h>
#include <d2d1.h>
#include <wrl/client.h>
#include <cwchar>
#include <algorithm>
#include <cstdint>
#include <functional>
#include <string>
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
import shell.tray_wire;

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
	Rect            bar;
	Rect            activitiesPill; // left: wallpaper dot indicator
	Rect            clockPill;      // centre: date clock
	Rect            statusPill;     // right: aggregated system status capsule
	Rect            imePill;        // left of statusPill
	Rect            searchPill;     // left of imePill
	TrayStripLayout tray;           // left of searchPill: inline icons + overflow chevron
};

// 32 DIP full-width bar. Right side, from the screen edge inward with 4 DIP
// margins/gaps: status capsule (68 DIP, or 112 with a battery percentage),
// IME capsule (40), search (32). The clock is centred regardless. The tray
// strip hugs the search pill's left edge and grows leftward toward the
// clock, collapsing into the overflow chevron when more than four icons are
// visible or the clock band gets too close.
export inline PanelLayout MakePanelLayout(
	float                       widthDip,
	float                       heightDip,
	const SystemStatusSnapshot &status,
	size_t                      visibleTrayCount = 0)
{
	PanelLayout L{};
	L.bar = Rect::FromSize(widthDip, heightDip);

	const float rightEdge = widthDip - 4.f;
	const float rowH      = 24.f;
	const float rowY      = (heightDip - rowH) * 0.5f;
	const float statusW   = status.hasBattery ? 112.f : 68.f;

	float x      = rightEdge;
	x            -= statusW;
	L.statusPill = Rect{x, rowY, statusW, rowH};
	x            -= 4.f + 40.f;
	L.imePill    = Rect{x, rowY, 40.f, rowH};
	x            -= 4.f + 32.f;
	L.searchPill = Rect{x, rowY, 32.f, rowH};

	L.activitiesPill = Rect{4.f, rowY, 70.f, rowH};
	L.clockPill      = L.bar.Center(168.f, rowH);

	// Tray strip: [clockPill.Right()+8, searchPill.x-4], right-aligned so
	// the rightmost icon always kisses the search pill and the chevron sits
	// nearest the clock (Windows ordering mirrored into GNOME geometry).
	L.tray = ComputeTrayStripLayout(
		L.clockPill.Right() + 8.f,
		L.searchPill.x - 4.f,
		rowY,
		rowH,
		visibleTrayCount,
		4);
	return L;
}

// A window obstructs the panel only when it truly covers the whole screen —
// top at 0 and bottom past the screen height. Maximized windows sit at y=32
// thanks to the work-area reservation, so they never count.
export inline bool IsFullscreenObstructingPanel(
	const RunningWindowInfo &w,
	int                      screenW,
	int                      screenH)
{
	if (w.minimized) return false;
	return w.boundsPx.left <= 0 && w.boundsPx.top <= 0
			&& w.boundsPx.right >= screenW && w.boundsPx.bottom >= screenH;
}

// GNOME clock format shared by the live window and the selftest:
// "Nov 29  21:04" (month abbreviated English, day unpadded).
export inline void FormatGnomeClockText(wchar_t *buf, size_t count)
{
	static constexpr const wchar_t *kMonths[] = {
		L"",
		L"Jan",
		L"Feb",
		L"Mar",
		L"Apr",
		L"May",
		L"Jun",
		L"Jul",
		L"Aug",
		L"Sep",
		L"Oct",
		L"Nov",
		L"Dec"
	};
	SYSTEMTIME t{};
	GetLocalTime(&t);
	const wchar_t *month = (t.wMonth >= 1 && t.wMonth <= 12) ? kMonths[t.wMonth] : L"";
	swprintf_s(buf, count, L"%s %u  %02u:%02u", month, t.wDay, t.wHour, t.wMinute);
}

export enum class PanelHit { None, Activities, Clock, Search, Ime, Status };

// Pure render helper shared by the live window and the WIC selftest —
// tray-aware overload. Inline tray icons never flow through PanelHit (their
// clicks dispatch per-button in the window's mouse handlers); they are pure
// painting here plus hover/press feedback from ui.input.
export inline PanelHit RenderPanelContents(
	UiContext &                                                    ui,
	const PanelLayout &                                            L,
	const SystemStatusSnapshot &                                   s,
	bool                                                           qsOpen,
	int                                                            wallpaperIndex,
	int                                                            wallpaperCount,
	std::wstring_view                                              clockText,
	const std::vector<TrayIconSnapshot> &                          trayIcons,
	bool                                                           trayOverflowOpen,
	bool                                                           imeMenuOpen,
	const std::function<ID2D1Bitmap * (const TrayIconSnapshot &)> &resolveBitmap)
{
	PanelHit hit = PanelHit::None;
	if (PanelActivitiesIndicator(ui, L.activitiesPill, wallpaperIndex, wallpaperCount))
		hit = PanelHit::Activities;
	if (PanelTextPill(ui, L.clockPill, clockText))
		hit = PanelHit::Clock;
	if (PanelImePill(ui, L.imePill, s.imeShortLabel, imeMenuOpen))
		hit = PanelHit::Ime;
	if (PanelSearchButton(ui, L.searchPill))
		hit = PanelHit::Search;
	if (PanelSystemStatusPill(ui, L.statusPill, s, qsOpen))
		hit = PanelHit::Status;

	// Tray strip: chevron first (it sits at the strip's left end), then the
	// inline icons in registration order — stable per-icon AnimId hashing
	// keeps hover tweens attached to identity across reorderings.
	if (L.tray.hasOverflow)
		PanelTrayOverflowButton(ui, L.tray.overflowPill, trayOverflowOpen);
	const size_t inlineN = (std::min)(L.tray.inlineCount, trayIcons.size());
	for (size_t i = 0; i < inlineN; ++i)
	{
		const TrayIconSnapshot &icon = trayIcons[i];
		uint64_t keyHash = static_cast<uint64_t>(icon.key.hwnd32) ^ (static_cast<uint64_t>
			(icon.key.uid) << 21);
		if (icon.key.hasGuid)
			keyHash = static_cast<uint64_t>(icon.key.guid.Data1) ^ (static_cast<uint64_t>(
				icon.key.guid.Data2) << 32);
		const AnimId id  = AnimId::MakeKey("panel.trayicon", keyHash);
		ID2D1Bitmap *bmp = resolveBitmap ? resolveBitmap(icon) : nullptr;
		PanelTrayIconButton(ui, L.tray.inlineIconRects[i], id, bmp);
	}
	return hit;
}

// Legacy signature preserved as a thin forwarder (no tray icons, no menus).
export inline PanelHit RenderPanelContents(
	UiContext &                 ui,
	const PanelLayout &         L,
	const SystemStatusSnapshot &s,
	bool                        qsOpen,
	int                         wallpaperIndex,
	int                         wallpaperCount,
	std::wstring_view           clockText)
{
	return RenderPanelContents(
		ui,
		L,
		s,
		qsOpen,
		wallpaperIndex,
		wallpaperCount,
		clockText,
		{},
		false,
		false,
		nullptr);
}

export class PanelWindow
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

	void OnStatusChanged(const SystemStatusSnapshot &snapshot);

	void SetQuickSettingsOpen(bool open);

	void OnWindowsChanged(const std::vector<RunningWindowInfo> &windows, bool qsOpen);

	void SetWallpaperState(int index, int count)
	{
		wallpaperIndex_ = index;
		wallpaperCount_ = count;
		if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
	}

	bool HasActiveAnimations() const
	{
		return hwnd_ && anim_.HasActiveAnimations();
	}

	void RenderAnimatedFrame();

	// The status capsule in SCREEN PIXELS — the low-level mouse hook matches
	// wheel events against this rect. Valid after the first layout.
	RECT StatusPillScreenRectPx() const;

	// --- tray strip surface -------------------------------------------------
	void SetTrayIcons(std::vector<TrayIconSnapshot> icons);

	void SetTrayOverflowOpen(bool open);

	void SetImeMenuOpen(bool open);

	size_t VisibleTrayCount() const
	{
		return trayIcons_.size();
	}

	// Icons currently drawn inline (the rest live in the overflow popover).
	size_t InlineTrayCount() const
	{
		if (!hwnd_) return 0;
		const PanelLayout L = const_cast<PanelWindow *>(this)->CurrentLayout();
		return (std::min)(L.tray.inlineCount, trayIcons_.size());
	}

	// Screen-pixel anchors for the popovers the host positions.
	POINT ImePillAnchorPx() const; // bottom-centre of the IME capsule
	RECT  ImePillScreenRectPx() const;

	POINT TrayOverflowAnchorPx() const; // right-bottom of the chevron
	// Exact screen-pixel rect of one tray icon: its inline slot, or the
	// overflow chevron when the icon is collapsed into the popover.
	bool  QueryTrayIconScreenRectPx(const TrayIconKey &key, RECT &outPx) const;

	// Action callbacks (wired by main.cpp).
	std::function<void()>                                           onSearchClicked;
	std::function<void()>                                           onActivitiesClicked;
	std::function<void()>                                           onStatusClicked;
	std::function<void()>                                           onImeClicked;
	std::function<void(const TrayIconKey &, TrayMouseEvent, POINT)> onTrayIconMouse;
	std::function<void()>                                           onTrayOverflowClicked;
	std::function<void(const std::wstring &, int, int)>             onTrayTooltipShow;
	// tip, centerXpx, bottomYpx
	std::function<void()>                                           onTrayTooltipHide;

	void SetWheelCallback(std::function<void(int)> cb)
	{
		wheelCb_ = std::move(cb);
	}

private:
	static constexpr UINT_PTR kClockTimerId   = 1;
	static constexpr UINT_PTR kTrayTipTimerId = 2;

	static LRESULT CALLBACK StaticWndProc(
		HWND   hwnd,
		UINT   msg,
		WPARAM wParam,
		LPARAM lParam);

	LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

	float DpiScale() const;

	PanelLayout CurrentLayout() const;

	void UpdateMouseInput(HWND hwnd, LPARAM lParam);

	void RenderFrame();

	// Hit-tests the tray strip in client DIP coordinates: returns the icon
	// index when over an inline icon, -2 over the overflow chevron, -1 else.
	int TrayHit(float xDip, float yDip, const PanelLayout &L) const;

	void DispatchTrayMouse(UINT msg, LPARAM lParam);

	void HideTrayTooltip();

	ID2D1Bitmap *ResolveTrayBitmap(const TrayIconSnapshot &icon);

	HWND       hwnd_{nullptr};
	HWND       desktopHwnd_{nullptr};
	D2DContext d2d_;
	Animator   anim_;
	FrameClock clock_;
	UiInput    input_;

	SystemStatusSnapshot          snapshot_;
	bool                          forceD2D10_{false};
	bool                          qsOpen_{false};
	bool                          fullscreenHidden_{false};
	bool                          trackingMouse_{false};
	bool                          trayTipShown_{false};
	bool                          suppressNextLeftClick_{false};
	bool                          trayOverflowOpen_{false};
	bool                          imeMenuOpen_{false};
	int                           wallpaperIndex_{0};
	int                           wallpaperCount_{4};
	std::vector<TrayIconSnapshot> trayIcons_;
	std::function<void(int)>      wheelCb_;

	struct BitmapEntry
	{
		TrayIconKey                         key{};
		std::uint64_t                       gen{0};
		UINT64                              epoch{0};
		Microsoft::WRL::ComPtr<ID2D1Bitmap> bitmap;
	};

	std::vector<BitmapEntry> bitmapCache_;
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
		snapshot_,
		trayIcons_.size());
}

// --- tray strip implementation ------------------------------------------------

void PanelWindow::SetTrayIcons(std::vector<TrayIconSnapshot> icons)
{
	trayIcons_ = std::move(icons);
	if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void PanelWindow::SetTrayOverflowOpen(bool open)
{
	if (trayOverflowOpen_ == open) return;
	trayOverflowOpen_ = open;
	if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void PanelWindow::SetImeMenuOpen(bool open)
{
	if (imeMenuOpen_ == open) return;
	imeMenuOpen_ = open;
	if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

POINT PanelWindow::ImePillAnchorPx() const
{
	if (!hwnd_) return POINT{};
	const PanelLayout L     = CurrentLayout();
	const float       scale = DpiScale();
	// Bottom-centre of the IME capsule; the menu reads it as its top anchor.
	return POINT{
		static_cast<LONG>((L.imePill.x + L.imePill.w * 0.5f) * scale + 0.5f),
		static_cast<LONG>(L.imePill.Bottom() * scale + 0.5f)
	};
}

RECT PanelWindow::ImePillScreenRectPx() const
{
	if (!hwnd_) return RECT{};
	const PanelLayout L     = CurrentLayout();
	const float       scale = DpiScale();
	return RECT{
		static_cast<LONG>(L.imePill.x * scale + 0.5f),
		static_cast<LONG>(L.imePill.y * scale + 0.5f),
		static_cast<LONG>(L.imePill.Right() * scale + 0.5f),
		static_cast<LONG>(L.imePill.Bottom() * scale + 0.5f)
	};
}

POINT PanelWindow::TrayOverflowAnchorPx() const
{
	if (!hwnd_) return POINT{};
	const PanelLayout L     = CurrentLayout();
	const float       scale = DpiScale();
	// Right-bottom of the chevron — the popover's right edge kisses it.
	return POINT{
		static_cast<LONG>(L.tray.overflowPill.Right() * scale + 0.5f),
		static_cast<LONG>(L.tray.overflowPill.Bottom() * scale + 0.5f)
	};
}

bool PanelWindow::QueryTrayIconScreenRectPx(const TrayIconKey &key, RECT &outPx) const
{
	if (!hwnd_) return false;
	const PanelLayout L     = CurrentLayout();
	const float       scale = DpiScale();

	auto emitRect = [&](const Rect &r)
	{
		outPx = RECT{
			static_cast<LONG>(r.x * scale + 0.5f),
			static_cast<LONG>(r.y * scale + 0.5f),
			static_cast<LONG>(r.Right() * scale + 0.5f),
			static_cast<LONG>(r.Bottom() * scale + 0.5f)
		};
		return true;
	};

	// Inline slot first: the icon answers with its exact on-screen pill.
	const size_t inlineN = (std::min)(L.tray.inlineCount, trayIcons_.size());
	for (size_t i = 0; i < inlineN; ++i)
		if (trayIcons_[i].key == key)
			return emitRect(L.tray.inlineIconRects[i]);
	// Collapsed icons answer with the chevron — Windows does exactly this
	// for icons living in the overflow flyout.
	for (size_t i = inlineN; i < trayIcons_.size(); ++i)
		if (trayIcons_[i].key == key && L.tray.hasOverflow)
			return emitRect(L.tray.overflowPill);
	return false;
}

int PanelWindow::TrayHit(float xDip, float yDip, const PanelLayout &L) const
{
	if (L.tray.hasOverflow && L.tray.overflowPill.Contains(xDip, yDip))
		return -2;
	const size_t inlineN = (std::min)(L.tray.inlineCount, trayIcons_.size());
	for (size_t i = 0; i < inlineN; ++i)
		if (L.tray.inlineIconRects[i].Contains(xDip, yDip))
			return static_cast<int>(i);
	return -1;
}

void PanelWindow::HideTrayTooltip()
{
	if (trayTipShown_)
	{
		trayTipShown_ = false;
		if (onTrayTooltipHide) onTrayTooltipHide();
	}
	KillTimer(hwnd_, kTrayTipTimerId);
}

ID2D1Bitmap *PanelWindow::ResolveTrayBitmap(const TrayIconSnapshot &icon)
{
	if (icon.bgraPixels.empty() || icon.iconWidth == 0 || icon.iconHeight == 0)
		return nullptr;
	for (auto &e: bitmapCache_)
		if (e.key == icon.key && e.gen == icon.iconGen && e.epoch == d2d_.epoch)
			return e.bitmap.Get();
	auto bmp = d2d_.CreateBitmapFromMemory(
		icon.bgraPixels.data(),
		icon.iconWidth,
		icon.iconHeight);
	if (!bmp) return nullptr;
	BitmapEntry entry;
	entry.key    = icon.key;
	entry.gen    = icon.iconGen;
	entry.epoch  = d2d_.epoch;
	entry.bitmap = bmp;
	auto *raw    = bmp.Get();
	bitmapCache_.push_back(std::move(entry));
	return raw;
}

void PanelWindow::DispatchTrayMouse(UINT msg, LPARAM lParam)
{
	UpdateMouseInput(hwnd_, lParam);
	const PanelLayout L   = CurrentLayout();
	const int         hit = TrayHit(input_.mouseX, input_.mouseY, L);
	if (hit == -1) return;

	if (hit == -2)
	{
		// The chevron only ever sees left-up (opening toggle) — Explorer
		// swallows every other button there too.
		if (msg == WM_LBUTTONUP && onTrayOverflowClicked)
		{
			HideTrayTooltip();
			onTrayOverflowClicked();
		}
		return;
	}

	if (hit < 0 || hit >= static_cast<int>(trayIcons_.size())) return;
	TrayMouseEvent ev;
	switch (msg)
	{
		case WM_LBUTTONUP:
			ev = TrayMouseEvent::LeftClick;
			break;
		case WM_LBUTTONDBLCLK:
			ev = TrayMouseEvent::DoubleClick;
			break;
		case WM_RBUTTONUP:
			ev = TrayMouseEvent::RightClick;
			break;
		case WM_MBUTTONUP:
			ev = TrayMouseEvent::MiddleClick;
			break;
		default:
			return;
	}
	POINT screenPt{};
	GetCursorPos(&screenPt);
	HideTrayTooltip();
	if (onTrayIconMouse)
		onTrayIconMouse(trayIcons_[static_cast<size_t>(hit)].key, ev, screenPt);
}

RECT PanelWindow::StatusPillScreenRectPx() const
{
	if (!hwnd_) return RECT{};
	const PanelLayout L     = CurrentLayout();
	const float       scale = DpiScale();
	// The panel window is anchored at the screen origin, so client pixels
	// ARE screen pixels.
	RECT              out{};
	out.left   = static_cast<LONG>(L.statusPill.x * scale + 0.5f);
	out.top    = static_cast<LONG>(L.statusPill.y * scale + 0.5f);
	out.right  = static_cast<LONG>(L.statusPill.Right() * scale + 0.5f);
	out.bottom = static_cast<LONG>(L.statusPill.Bottom() * scale + 0.5f);
	return out;
}

bool PanelWindow::Create(
	HINSTANCE hInstance,
	HWND      desktopHwnd,
	bool      forceD2D10,
	bool      animationsEnabled)
{
	desktopHwnd_ = desktopHwnd;
	forceD2D10_  = forceD2D10;
	anim_.SetAnimationsEnabled(animationsEnabled);

	WNDCLASSEXW wc{sizeof(wc)};
	wc.style         = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
	wc.lpfnWndProc   = StaticWndProc;
	wc.hInstance     = hInstance;
	wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
	wc.lpszClassName = L"UnderwayPanelWnd";
	RegisterClassExW(&wc);

	// Birth geometry: GetDpiForSystem matches the primary monitor where the
	// bar lives (the dash birth-size lesson — WM_DPICHANGED never fires for
	// the initial DPI).
	const float scale = static_cast<float>(GetDpiForSystem() ? GetDpiForSystem() : 96) /
			96.f;
	const int w = GetSystemMetrics(SM_CXSCREEN);
	const int h = static_cast<int>(32.f * scale + 0.5f);

	hwnd_ = CreateWindowExW(
		WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
		wc.lpszClassName,
		L"Underway Panel",
		WS_POPUP,
		0,
		0,
		w,
		h,
		nullptr,
		nullptr,
		hInstance,
		this);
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
		KillTimer(hwnd_, kTrayTipTimerId);
		DestroyWindow(hwnd_);
		hwnd_ = nullptr;
	}
	bitmapCache_.clear();
	trayIcons_.clear();
}

void PanelWindow::OnStatusChanged(const SystemStatusSnapshot &snapshot)
{
	const bool widthChanged = snapshot_.hasBattery != snapshot.hasBattery;
	snapshot_               = snapshot;
	if (hwnd_)
		InvalidateRect(hwnd_, nullptr, FALSE);
	// The width flip re-lays the capsule row; the hook rect is re-pushed by
	// the host after this returns (it reads StatusPillScreenRectPx).
	(void) widthChanged;
}

void PanelWindow::SetQuickSettingsOpen(bool open)
{
	if (qsOpen_ == open) return;
	qsOpen_ = open;
	if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void PanelWindow::OnWindowsChanged(
	const std::vector<RunningWindowInfo> &windows,
	bool                                  qsOpen)
{
	if (!hwnd_) return;
	const int sw          = GetSystemMetrics(SM_CXSCREEN);
	const int sh          = GetSystemMetrics(SM_CYSCREEN);
	bool      obstructing = false;
	for (const auto &w: windows)
	{
		if (IsFullscreenObstructingPanel(w, sw, sh))
		{
			obstructing = true;
			break;
		}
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

		UiContext         ui{d2d_, anim_, input_};
		const PanelLayout L = CurrentLayout();
		hit                 = RenderPanelContents(
			ui,
			L,
			snapshot_,
			qsOpen_,
			wallpaperIndex_,
			wallpaperCount_,
			clockBuf,
			trayIcons_,
			trayOverflowOpen_,
			imeMenuOpen_,
			[this](const TrayIconSnapshot &icon)
			{
				return ResolveTrayBitmap(icon);
			});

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
	input_.mouseX     = static_cast<float>(GET_X_LPARAM(lParam)) / scale;
	input_.mouseY     = static_cast<float>(GET_Y_LPARAM(lParam)) / scale;
}

LRESULT CALLBACK PanelWindow::StaticWndProc(
	HWND   hwnd,
	UINT   msg,
	WPARAM wParam,
	LPARAM lParam)
{
	if (msg == WM_NCCREATE)
	{
		auto *cs   = reinterpret_cast<const CREATESTRUCTW *>(lParam);
		auto *self = static_cast<PanelWindow *>(cs->lpCreateParams);
		SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
		if (self) self->hwnd_ = hwnd;
	}
	auto *self = reinterpret_cast<PanelWindow *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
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
			if (wParam == kTrayTipTimerId)
			{
				KillTimer(hwnd, kTrayTipTimerId);
				// 400ms stationary hover over one inline tray icon — fire the
				// tooltip once (re-armed by the next mouse move).
				const PanelLayout L   = CurrentLayout();
				const int         hit = TrayHit(input_.mouseX, input_.mouseY, L);
				if (hit >= 0 && hit < static_cast<int>(trayIcons_.size()) &&
					onTrayTooltipShow)
				{
					const auto &icon = trayIcons_[static_cast<size_t>(hit)];
					if (!icon.tip.empty())
					{
						const float scale = DpiScale();
						const Rect r = L.tray.inlineIconRects[static_cast<size_t>(hit)];
						const int centerX = static_cast<int>((r.x + r.w * 0.5f) * scale +
							0.5f);
						const int bottomY = static_cast<int>(r.Bottom() * scale + 0.5f);
						trayTipShown_     = true;
						onTrayTooltipShow(icon.tip, centerX, bottomY);
					}
				}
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
			const float       scale = DpiScale();
			const PanelLayout L     = CurrentLayout();
			if (L.statusPill.Contains(
				static_cast<float>(pt.x) / scale,
				static_cast<float>(pt.y) / scale))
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
			{
				// Tray tooltip arming: any movement re-arms the 400ms timer
				// while over an inline icon, disarms/hides everywhere else.
				const PanelLayout L   = CurrentLayout();
				const int         hit = TrayHit(input_.mouseX, input_.mouseY, L);
				if (hit >= 0)
					SetTimer(hwnd, kTrayTipTimerId, 400, nullptr);
				else
					HideTrayTooltip();
			}
			if (!trackingMouse_)
			{
				TRACKMOUSEEVENT tr{sizeof(tr), TME_LEAVE, hwnd, 0};
				trackingMouse_ = TrackMouseEvent(&tr) != FALSE;
			}
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;

		case WM_MOUSELEAVE:
			trackingMouse_ = false;
			input_.mouseX = input_.mouseY = -1.f;
			HideTrayTooltip();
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
				ReleaseCapture();
				// Tray strip first: icons and the chevron own their clicks
				// and never fall through to the pill hit-test paint pass.
				{
					const PanelLayout L       = CurrentLayout();
					const int         trayHit = TrayHit(input_.mouseX, input_.mouseY, L);
					if (trayHit != -1)
					{
						if (suppressNextLeftClick_)
						{
							// Windows pairs every double click with a physical
							// second UP — already dispatched as DoubleClick.
							suppressNextLeftClick_ = false;
						}
						else
						{
							DispatchTrayMouse(WM_LBUTTONUP, lParam);
						}
						InvalidateRect(hwnd, nullptr, FALSE);
						return 0;
					}
				}
				input_.clicked = true;
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;

		case WM_LBUTTONDBLCLK:
			UpdateMouseInput(hwnd, lParam);
			{
				const PanelLayout L = CurrentLayout();
				if (TrayHit(input_.mouseX, input_.mouseY, L) >= 0)
				{
					suppressNextLeftClick_ = true;
					DispatchTrayMouse(WM_LBUTTONDBLCLK, lParam);
					InvalidateRect(hwnd, nullptr, FALSE);
				}
			}
			return 0;

		case WM_RBUTTONUP:
		case WM_MBUTTONUP:
			UpdateMouseInput(hwnd, lParam);
			{
				const PanelLayout L = CurrentLayout();
				if (TrayHit(input_.mouseX, input_.mouseY, L) >= 0)
				{
					DispatchTrayMouse(msg, lParam);
					InvalidateRect(hwnd, nullptr, FALSE);
				}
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
