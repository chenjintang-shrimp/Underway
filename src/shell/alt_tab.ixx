module;
#include <Windows.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <algorithm>
#include <cwchar>
#include <vector>

export module shell.alt_tab;
import shell.layout;
import shell.color;
import shell.d2d;
import shell.anim;
import shell.ui;
import shell.catalog;
import shell.desktop;
import shell.apps;
import shell.log;

// ---------------------------------------------------------------------------
// shell.alt_tab — the GNOME 48 style window switcher.
//
// A session is a LOCKED MRU snapshot taken on the first Tab press: windows
// born mid-session never join, windows that die are dropped. Releasing Alt
// within the 100ms grace delay activates the target without the overlay ever
// appearing — the classic quick-flip. Held sessions surface the card strip
// with live DWM thumbnails (DwmRegisterThumbnail) composited by the desktop
// window manager itself, so videos and scrolling terminals stay live inside
// the picker. The window is a plain opaque WS_POPUP surface: no layered or
// redirection-bitmap trickery, which keeps DWM thumbnail compositing on the
// officially supported path.
// ---------------------------------------------------------------------------

export constexpr float kAltTabCardW      = 200.f;
export constexpr float kAltTabCardH      = 156.f;
export constexpr float kAltTabCardGap    = 12.f;
export constexpr float kAltTabPadX       = 18.f;
export constexpr float kAltTabPadTop     = 18.f;
export constexpr int   kAltTabMaxVisible = 5;
export constexpr float kAltTabThumbBarH  = 28.f; // in-card bottom icon+title strip

export struct AltTabLayout
{
	Rect windowRectDip; // window-sized rect in DIP, origin at the client top-left
	int visibleStart{0};
	int visibleCount{0};
	std::vector<Rect> cardRects; // length visibleCount, window DIP coordinates
	std::vector<Rect> thumbRects; // per-card live thumbnail slots
	std::vector<Rect> cardIconRects; // per-card 18x18 bottom-strip icon
	std::vector<Rect> cardTitleRects; // per-card bottom-strip title text
};

// Pure layout: horizontal card strip of at most kAltTabMaxVisible cards, the
// viewport following the selection one card at a time. Every formula is
// unit-tested offline; the window class consumes the result verbatim.
export inline AltTabLayout ComputeAltTabLayout(
	int itemCount,
	int selectedIndex,
	int prevVisibleStart)
{
	AltTabLayout L{};
	const int    count        = (std::max)(0, itemCount);
	const int    visibleCount = (std::min)(count, kAltTabMaxVisible);
	const int    maxStart     = (std::max)(0, count - visibleCount);

	int start = (std::clamp)(prevVisibleStart, 0, maxStart);
	if (visibleCount > 0)
	{
		if (selectedIndex < start)
			start = selectedIndex;
		else if (selectedIndex >= start + visibleCount)
			start = selectedIndex - visibleCount + 1;
		start = (std::clamp)(start, 0, maxStart);
	}
	L.visibleStart = start;
	L.visibleCount = visibleCount;

	const float contentW = visibleCount > 0
		                       ? static_cast<float>(visibleCount) * kAltTabCardW +
		                       static_cast<float>(visibleCount - 1) * kAltTabCardGap
		                       : 0.f;
	const float windowW = contentW + 2.f * kAltTabPadX;
	// No footer row: the accent ring and the thumbnails already answer which
	// window is selected — repeating it as text is redundant chrome. Padding
	// stays symmetric top and bottom. An empty session degenerates to a bare
	// strip shell without card height.
	const float windowH = 2.f * kAltTabPadTop + (visibleCount > 0 ? kAltTabCardH : 0.f);
	L.windowRectDip     = Rect{0.f, 0.f, windowW, windowH};

	for (int i = 0; i < visibleCount; ++i)
	{
		const float cardX = kAltTabPadX + static_cast<float>(i) * (kAltTabCardW +
			kAltTabCardGap);
		const Rect card{cardX, kAltTabPadTop, kAltTabCardW, kAltTabCardH};
		L.cardRects.push_back(card);
		L.thumbRects.push_back(
			Rect{
				card.x + 4.f,
				card.y + 4.f,
				card.w - 8.f,
				card.h - 8.f - kAltTabThumbBarH
			});
		const Rect icon{card.x + 8.f, card.Bottom() - kAltTabThumbBarH + 5.f, 18.f, 18.f};
		L.cardIconRects.push_back(icon);
		L.cardTitleRects.push_back(
			Rect{
				icon.Right() + 6.f,
				card.Bottom() - kAltTabThumbBarH + 2.f,
				(std::max)(0.f, card.Right() - 8.f - (icon.Right() + 6.f)),
				24.f
			});
	}
	return L;
}

// Aspect-preserving fit of a source rectangle into a container, centered.
// A degenerate source (zero or negative extent) yields the container itself.
export inline Rect FitRectAspect(Rect container, int srcW, int srcH)
{
	if (srcW <= 0 || srcH <= 0 || container.w <= 0.f || container.h <= 0.f)
		return container;
	const float sw    = static_cast<float>(srcW);
	const float sh    = static_cast<float>(srcH);
	const float scale = (std::min)(container.w / sw, container.h / sh);
	const float w     = sw * scale;
	const float h     = sh * scale;
	return Rect{
		container.x + (container.w - w) * 0.5f,
		container.y + (container.h - h) * 0.5f,
		w,
		h
	};
}

// The classic quick-flip invariant: with the MRU-most-recent window being
// the foreground one, a single Tab press must land on the PREVIOUS window —
// index 1. Anything else (single window, foreground not leading) starts at 0.
export inline int InitialAltTabSelection(int itemCount, bool firstItemIsForeground)
{
	return (itemCount >= 2 && firstItemIsForeground) ? 1 : 0;
}

// Shared renderer for the live window and the offline WIC selftest. Real
// thumbnails are composited by the DWM on top of the dark plate; offline
// (or for minimized windows, whose thumbnails are unreliable) the plate
// carries a centered 44x44 application icon instead.
export void RenderAltTabContents(
	UiContext &                           ui,
	const AltTabLayout &                  layout,
	const std::vector<RunningWindowInfo> &items,
	int                                   selectedIndex,
	int                                   hoveredVisibleIdx,
	bool                                  drawThumbPlaceholders)
{
	auto &d2d = ui.d2d;

	// Solid popover-dark strip with a hairline 10% white rim, rounded like
	// the DWMWCP_ROUND corner preference the live window carries.
	d2d.FillRoundRect(layout.windowRectDip, 12.f, Gnome::kOverviewBg, 1.f);
	d2d.DrawRoundRect(layout.windowRectDip.Inset(0.5f), 11.5f, 0xFFFFFF, 0.10f, 1.f);

	for (int i = 0; i < layout.visibleCount; ++i)
	{
		const int idx = layout.visibleStart + i;
		if (idx < 0 || static_cast<size_t>(idx) >= items.size()) continue;
		const RunningWindowInfo &item  = items[static_cast<size_t>(idx)];
		const Rect               card  = layout.cardRects[static_cast<size_t>(i)];
		const Rect               thumb = layout.thumbRects[static_cast<size_t>(i)];

		if (idx == selectedIndex)
			d2d.FillRoundRect(card, 12.f, 0xFFFFFF, 0.12f);
		else if (i == hoveredVisibleIdx)
			d2d.FillRoundRect(card, 12.f, 0xFFFFFF, 0.06f);

		// The thumbnail plate is always painted: live thumbnails letterbox
		// inside it and the uncovered margins must not glow through. Icons
		// only appear when the slot is a placeholder (offline fixture or a
		// minimized window) — otherwise the live DWM thumbnail owns the area.
		d2d.FillRoundRect(thumb, 8.f, 0x18181B, 1.f);
		if (drawThumbPlaceholders || item.minimized)
			d2d.DrawExeIcon(thumb.Center(44.f, 44.f), item.exePath);

		if (idx == selectedIndex)
		{
			// The accent ring hugs the thumbnail rect from OUTSIDE: the live
			// thumbnail is clipped to its destination by the DWM itself, so
			// ring and pixels can never overdraw each other.
			d2d.DrawRoundRect(thumb.Expand(2.f), 10.f, Gnome::kAccent, 1.f, 2.f);
		}

		d2d.DrawExeIcon(layout.cardIconRects[static_cast<size_t>(i)], item.exePath);
		d2d.DrawLabel(
			layout.cardTitleRects[static_cast<size_t>(i)],
			item.title,
			12.f,
			0xFFFFFF,
			0.87f);
	}
}

export class AltTabWindow
{
public:
	bool Create(
		HINSTANCE               hInstance,
		HWND                    desktopHwnd,
		DesktopShellController &desktopShell,
		bool                    forceD2D10,
		bool                    animationsEnabled);

	void Destroy();

	HWND Handle() const
	{
		return hwnd_;
	}

	void Step(int delta);

	// first press locks the session snapshot; repeats move the selection
	void Commit(); // activate the selection and end the session
	void Cancel(); // end without activating
	bool IsActive() const
	{
		return active_;
	}

	void OnWindowsChanged(); // drop dead windows from the live session snapshot

private:
	static constexpr UINT_PTR kShowDelayTimerId   = 1;
	static constexpr UINT_PTR kAltWatchdogTimerId = 2;
	static constexpr UINT     kShowDelayMs        = 100;
	static constexpr UINT     kWatchdogMs         = 100;

	static LRESULT CALLBACK StaticWndProc(
		HWND   hwnd,
		UINT   msg,
		WPARAM wParam,
		LPARAM lParam);

	LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

	float DpiScale() const;

	void Relayout();

	void ShowOverlay();

	void RegisterThumbnails();

	void ReleaseAllThumbnails();

	void EndSession();

	void RenderFrame();

	int  CardIndexAt(float xDip, float yDip) const; // visible-row index, -1 when none
	void UpdateMouseInput(HWND hwnd, LPARAM lParam);

	HWND                    hwnd_{nullptr};
	HWND                    desktopHwnd_{nullptr};
	DesktopShellController *desktopShell_{nullptr};
	D2DContext              d2d_;
	Animator                anim_;
	FrameClock              clock_;
	UiInput                 input_;

	std::vector<RunningWindowInfo> items_;
	std::vector<HTHUMBNAIL>        thumbnails_;
	// parallel to visible rows; nullptr where skipped/failed
	AltTabLayout                   layout_{};
	int                            selected_{0};
	int                            visibleStart_{0};
	int                            hoveredVisibleIdx_{-1};
	bool                           active_{false};
	bool                           overlayShown_{false};
	bool                           forceD2D10_{false};
	bool                           animationsEnabled_{true};
	bool                           trackingMouse_{false};
};

module :private;

float AltTabWindow::DpiScale() const
{
	if (!hwnd_) return 1.f;
	UINT dpi = GetDpiForWindow(hwnd_);
	return static_cast<float>(dpi ? dpi : 96) / 96.f;
}

bool AltTabWindow::Create(
	HINSTANCE               hInstance,
	HWND                    desktopHwnd,
	DesktopShellController &desktopShell,
	bool                    forceD2D10,
	bool                    animationsEnabled)
{
	desktopHwnd_       = desktopHwnd;
	desktopShell_      = &desktopShell;
	forceD2D10_        = forceD2D10;
	animationsEnabled_ = animationsEnabled;
	anim_.SetAnimationsEnabled(animationsEnabled);

	WNDCLASSEXW wc{sizeof(wc)};
	wc.style         = CS_HREDRAW | CS_VREDRAW;
	wc.lpfnWndProc   = StaticWndProc;
	wc.hInstance     = hInstance;
	wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
	wc.lpszClassName = L"UnderwayAltTabWnd";
	RegisterClassExW(&wc);

	// Opaque plain popup: deliberately NO WS_EX_LAYERED and NO
	// WS_EX_NOREDIRECTIONBITMAP — DwmRegisterThumbnail only composites onto
	// regular redirected surfaces, and a layered window would silently drop
	// every live thumbnail.
	hwnd_ = CreateWindowExW(
		WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
		wc.lpszClassName,
		L"Underway AltTab",
		WS_POPUP,
		0,
		0,
		64,
		64,
		nullptr,
		nullptr,
		hInstance,
		this);
	if (!hwnd_) return false;

	const DWORD cornerPref = DWMWCP_ROUND;
	DwmSetWindowAttribute(
		hwnd_,
		DWMWA_WINDOW_CORNER_PREFERENCE,
		&cornerPref,
		sizeof(cornerPref));
	return true;
}

void AltTabWindow::Destroy()
{
	if (hwnd_)
	{
		EndSession();
		DestroyWindow(hwnd_);
		hwnd_ = nullptr;
	}
}

void AltTabWindow::Relayout()
{
	layout_ = ComputeAltTabLayout(
		static_cast<int>(items_.size()),
		selected_,
		visibleStart_);
	visibleStart_ = layout_.visibleStart;
}

void AltTabWindow::Step(int delta)
{
	if (!hwnd_ || !desktopShell_) return;

	if (!active_)
	{
		// Session birth: lock the MRU snapshot. Nothing is displayed yet —
		// the 100ms grace delay decides whether this becomes a visible picker
		// or stays a silent quick-flip.
		items_ = desktopShell_->MruOrderedWindows();
		if (items_.empty())
		{
			// Never leave the hook believing a session exists when none was
			// born: its commit/cancel branches depend on this state being
			// truthful.
			desktopShell_->ForceResetAltTabHookState();
			LogShellDiagnostic(L"alttab step: no windows, session refused");
			return;
		}
		// The enumeration-time `active` flag is polluted whenever any shell
		// surface (dash, panel, spotlight) was foreground at the last refresh
		// — the controller's LastNonShellForeground memory is the only
		// truthful source for which window the USER is actually on.
		const HWND fgTruth = desktopShell_->LastNonShellForeground();
		const bool firstIsFg = fgTruth != nullptr && items_.front().hwnd == fgTruth;
		selected_ = InitialAltTabSelection(static_cast<int>(items_.size()), firstIsFg);
		visibleStart_ = 0;
		active_ = true;
		overlayShown_ = false;
		hoveredVisibleIdx_ = -1;
		Relayout();
		SetTimer(hwnd_, kShowDelayTimerId, kShowDelayMs, nullptr);
		SetTimer(hwnd_, kAltWatchdogTimerId, kWatchdogMs, nullptr);
		{
			wchar_t buf[160]{};
			swprintf_s(
				buf,
				L"alttab session born: items=%d initial=%d firstIsFg=%d fgTruth=%p head=%p",
				static_cast<int>(items_.size()),
				selected_,
				firstIsFg ? 1 : 0,
				reinterpret_cast<void *>(fgTruth),
				reinterpret_cast<void *>(items_.front().hwnd));
			LogShellDiagnostic(buf);
		}
		return;
	}

	if (items_.empty())
	{
		Cancel();
		return;
	}
	const int count = static_cast<int>(items_.size());
	selected_       = (selected_ + delta + count) % count;
	Relayout();

	if (!overlayShown_)
	{
		// A second Tab press inside the grace window proves intent: skip the
		// rest of the delay and surface the picker immediately.
		KillTimer(hwnd_, kShowDelayTimerId);
		ShowOverlay();
	}
	else
	{
		RegisterThumbnails();
		InvalidateRect(hwnd_, nullptr, FALSE);
	}
}

void AltTabWindow::ShowOverlay()
{
	if (!hwnd_ || !active_) return;

	const float scale = DpiScale();
	const int w = (std::max)(1, static_cast<int>(layout_.windowRectDip.w * scale + 0.5f));
	const int h = (std::max)(1, static_cast<int>(layout_.windowRectDip.h * scale + 0.5f));
	const int x = (GetSystemMetrics(SM_CXSCREEN) - w) / 2;
	const int y = (GetSystemMetrics(SM_CYSCREEN) - h) / 2;
	SetWindowPos(hwnd_, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
	if (!overlayShown_)
	{
		ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
		overlayShown_ = true;
	}
	RegisterThumbnails();
	InvalidateRect(hwnd_, nullptr, FALSE);
}

void AltTabWindow::RegisterThumbnails()
{
	ReleaseAllThumbnails();
	if (!hwnd_ || !overlayShown_) return;

	const float scale = DpiScale();
	thumbnails_.assign(static_cast<size_t>(layout_.visibleCount), nullptr);

	for (int i = 0; i < layout_.visibleCount; ++i)
	{
		const int idx = layout_.visibleStart + i;
		if (idx < 0 || static_cast<size_t>(idx) >= items_.size()) continue;
		const RunningWindowInfo &item = items_[static_cast<size_t>(idx)];
		// Minimized windows produce unreliable or frozen thumbnails: their
		// slot is owned by the fallback icon plate instead.
		if (item.minimized || !item.hwnd || !IsWindow(item.hwnd)) continue;

		// Source size for the aspect fit: prefer the visible frame extent,
		// fall back to the raw window rect, skip entirely when neither works.
		RECT srcRc{};
		bool haveSrc = SUCCEEDED(
			DwmGetWindowAttribute(
				item.hwnd,
				DWMWA_EXTENDED_FRAME_BOUNDS,
				&srcRc,
				sizeof(srcRc)));
		if (!haveSrc)
			haveSrc = GetWindowRect(item.hwnd, &srcRc) != FALSE;
		if (!haveSrc) continue;
		const int srcW = static_cast<int>(srcRc.right - srcRc.left);
		const int srcH = static_cast<int>(srcRc.bottom - srcRc.top);

		HTHUMBNAIL thumb = nullptr;
		if (FAILED(DwmRegisterThumbnail(hwnd_, item.hwnd, &thumb)) || !thumb) continue;

		// rcDestination is in the DESTINATION WINDOW'S CLIENT coordinates
		// (physical pixels): the DIP layout rect scaled by the window DPI.
		const Rect fit = FitRectAspect(
			layout_.thumbRects[static_cast<size_t>(i)],
			srcW,
			srcH);
		DWM_THUMBNAIL_PROPERTIES props{};
		props.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_VISIBLE | DWM_TNP_OPACITY |
				DWM_TNP_SOURCECLIENTAREAONLY;
		props.rcDestination = RECT{
			static_cast<LONG>(fit.x * scale + 0.5f),
			static_cast<LONG>(fit.y * scale + 0.5f),
			static_cast<LONG>(fit.Right() * scale + 0.5f),
			static_cast<LONG>(fit.Bottom() * scale + 0.5f)
		};
		props.fVisible              = TRUE;
		props.opacity               = 255;
		props.fSourceClientAreaOnly = FALSE; // full frame: title bar included
		if (FAILED(DwmUpdateThumbnailProperties(thumb, &props)))
		{
			DwmUnregisterThumbnail(thumb);
			continue;
		}
		thumbnails_[static_cast<size_t>(i)] = thumb;
	}
}

void AltTabWindow::ReleaseAllThumbnails()
{
	for (HTHUMBNAIL thumb: thumbnails_)
	{
		if (thumb) DwmUnregisterThumbnail(thumb);
	}
	thumbnails_.clear();
}

void AltTabWindow::EndSession()
{
	if (hwnd_)
	{
		KillTimer(hwnd_, kShowDelayTimerId);
		KillTimer(hwnd_, kAltWatchdogTimerId);
	}
	ReleaseAllThumbnails();
	if (hwnd_ && overlayShown_)
		ShowWindow(hwnd_, SW_HIDE);
	overlayShown_ = false;
	active_       = false;
	items_.clear();
	selected_          = 0;
	visibleStart_      = 0;
	hoveredVisibleIdx_ = -1;
}

void AltTabWindow::Commit()
{
	if (!active_) return;
	HWND target = nullptr;
	if (selected_ >= 0 && static_cast<size_t>(selected_) < items_.size())
		target = items_[static_cast<size_t>(selected_)].hwnd;
	EndSession();
	// Activation runs AFTER the overlay hides so the target never inherits a
	// focus fight with a dying surface. UIPI-blocked targets fail silently.
	if (target && IsWindow(target))
	{
		const bool ok = ActivateWindow(target);
		wchar_t    buf[160]{};
		swprintf_s(
			buf,
			L"alttab commit: target=%p activated=%d fgNow=%p",
			reinterpret_cast<void *>(target),
			ok ? 1 : 0,
			reinterpret_cast<void *>(GetForegroundWindow()));
		LogShellDiagnostic(buf);
	}
	else
	{
		LogShellDiagnostic(L"alttab commit: no valid target");
	}
}

void AltTabWindow::Cancel()
{
	if (!active_) return;
	EndSession();
}

void AltTabWindow::OnWindowsChanged()
{
	if (!active_ || !desktopShell_) return;

	// Mid-session births never join (the snapshot is locked); deaths are
	// pruned. Selection clamps into range, empty sessions cancel outright.
	std::vector<RunningWindowInfo> live = desktopShell_->MruOrderedWindows();
	items_.erase(
		std::remove_if(
			items_.begin(),
			items_.end(),
			[&](const RunningWindowInfo &w)
			{
				return std::none_of(
					live.begin(),
					live.end(),
					[&](const RunningWindowInfo &l)
					{
						return l.hwnd == w.hwnd;
					});
			}),
		items_.end());

	if (items_.empty())
	{
		Cancel();
		return;
	}
	selected_ = (std::clamp)(selected_, 0, static_cast<int>(items_.size()) - 1);
	Relayout();
	if (overlayShown_)
	{
		// Resizing happens through ShowOverlay again: cards may have shifted
		// and the window shrinks with the strip.
		ShowOverlay();
	}
}

int AltTabWindow::CardIndexAt(float xDip, float yDip) const
{
	for (int i = 0; i < layout_.visibleCount; ++i)
	{
		if (layout_.cardRects[static_cast<size_t>(i)].Contains(xDip, yDip))
			return i;
	}
	return -1;
}

void AltTabWindow::UpdateMouseInput(HWND hwnd, LPARAM lParam)
{
	const float scale = DpiScale();
	input_.mouseX     = static_cast<float>(GET_X_LPARAM(lParam)) / scale;
	input_.mouseY     = static_cast<float>(GET_Y_LPARAM(lParam)) / scale;
}

void AltTabWindow::RenderFrame()
{
	if (!hwnd_ || !overlayShown_) return;
	if (d2d_.BeginFrame(hwnd_))
	{
		d2d_.Clear(Gnome::kOverviewBg, 1.f);
		UiContext ui{d2d_, anim_, input_};
		RenderAltTabContents(ui, layout_, items_, selected_, hoveredVisibleIdx_, false);
		UINT64 epoch = d2d_.epoch;
		d2d_.EndFrame();
		if (epoch != d2d_.epoch) InvalidateRect(hwnd_, nullptr, FALSE);
	}
}

LRESULT CALLBACK AltTabWindow::StaticWndProc(
	HWND   hwnd,
	UINT   msg,
	WPARAM wParam,
	LPARAM lParam)
{
	if (msg == WM_NCCREATE)
	{
		auto *cs   = reinterpret_cast<const CREATESTRUCTW *>(lParam);
		auto *self = static_cast<AltTabWindow *>(cs->lpCreateParams);
		SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
		if (self) self->hwnd_ = hwnd;
	}
	auto *self = reinterpret_cast<AltTabWindow *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
	if (self) return self->HandleMessage(hwnd, msg, wParam, lParam);
	return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT AltTabWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	switch (msg)
	{
		case WM_CREATE:
			// Opaque surface — same compositor path as the panel window.
			if (FAILED(d2d_.InitIndependent(forceD2D10_, false))) return -1;
			return 0;

		case WM_MOUSEACTIVATE:
			// Clicks act on the picker but must never steal foreground/IME
			// state from the windows being switched between.
			return MA_NOACTIVATE;

		case WM_ERASEBKGND:
			return 1;

		case WM_SIZE:
			d2d_.Resize(LOWORD(lParam), HIWORD(lParam));
			return 0;

		case WM_DPICHANGED:
			d2d_.SetDpi(static_cast<float>(HIWORD(wParam)));
			if (overlayShown_)
				ShowOverlay();
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;

		case WM_TIMER:
			if (wParam == kShowDelayTimerId)
			{
				// One-shot semantics: the grace delay elapsed while the
				// session is still alive, so the picker surfaces now.
				KillTimer(hwnd, kShowDelayTimerId);
				if (active_) ShowOverlay();
				return 0;
			}
			if (wParam == kAltWatchdogTimerId)
			{
				// Failsafe for a lost Alt key-up (focus theft, debugger
				// breaks): releasing Alt ALWAYS commits, never strands the
				// picker. The hook state is reset alongside so no swallowed
				// Tab lingers in the chord machine.
				if (active_ && (GetAsyncKeyState(VK_MENU) & 0x8000) == 0)
				{
					Commit();
					if (desktopShell_) desktopShell_->ForceResetAltTabHookState();
				}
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
			if (overlayShown_)
			{
				const int hitIdx = CardIndexAt(input_.mouseX, input_.mouseY);
				if (hitIdx != hoveredVisibleIdx_)
				{
					hoveredVisibleIdx_ = hitIdx;
					InvalidateRect(hwnd, nullptr, FALSE);
				}
			}
			return 0;

		case WM_MOUSELEAVE:
			trackingMouse_ = false;
			input_.mouseX = input_.mouseY = -1.f;
			if (hoveredVisibleIdx_ != -1)
			{
				hoveredVisibleIdx_ = -1;
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;

		case WM_LBUTTONDOWN:
			UpdateMouseInput(hwnd, lParam);
			if (active_ && overlayShown_)
			{
				const int hitIdx = CardIndexAt(input_.mouseX, input_.mouseY);
				if (hitIdx >= 0)
				{
					// Mouse commit: the user may still be holding Alt, so the
					// hook's session flag is force-cleared alongside — without
					// this the next plain Tab would keep being swallowed.
					selected_ = layout_.visibleStart + hitIdx;
					Commit();
					if (desktopShell_) desktopShell_->ForceResetAltTabHookState();
				}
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
			ReleaseAllThumbnails();
			return 0;

		default:
			return DefWindowProcW(hwnd, msg, wParam, lParam);
	}
}
