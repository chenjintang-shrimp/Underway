module;
#include <Windows.h>
#include <windowsx.h>
#include <cmath>
#include <algorithm>
#include <cwchar>
#include <string>
#include <string_view>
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
import shell.dash_model;
import shell.popup_menu;
import shell.log;

// ---------------------------------------------------------------------------
// shell.dash — the independent floating hybrid #dash window.
//
// The dock lives on its own WS_EX_NOACTIVATE layered/composition HWND so it
// can slide below the screen edge (Intellihide) and float over the wallpaper
// with a real transparent shadow margin, without ever stealing foreground
// focus or IME state from the windows it manages.
//
// Width strategy: the pill is always exactly centred inside the window, so
// canvas resizing never shifts a slot by a pixel. Growth resizes the window
// IMMEDIATELY and lets the pill/relx springs unfold inside the new canvas;
// shrink keeps the window wide until every spring settles, then snaps the
// surplus transparent canvas away in one invisible step. Hit-testing outside
// the pill passes through via WM_NCHITTEST, so the spare canvas never eats
// clicks.
// ---------------------------------------------------------------------------

export struct DashHit
{
	bool isDynamic{false};
	int  index{-1}; // index within its own group; -1 when nothing was hit
};

// Pure render + hit-test helper shared by the live window and the WIC
// selftest. `canvasCenterX` is the horizontal centre of the canvas DIP
// coordinate space the input points are expressed in; the pill is centred on
// it in every width state. Writes the spring-driven pill width into
// outAnimatedPillW (nullable) for the WM_NCHITTEST hit region. Returns what
// the frame's click (if any) resolved to.
export DashHit RenderDashContents(
	UiContext &         ui,
	float               canvasCenterX,
	float               pillTopY,
	const DashSnapshot &snapshot,
	const AppCatalog &  catalog,
	float *             outAnimatedPillW)
{
	DashHit      hit{};
	const size_t pinnedCount  = snapshot.pinned.size();
	const size_t dynamicCount = snapshot.dynamic.size();

	const float targetPillW   = DashPillWidthDip(pinnedCount, dynamicCount);
	const float animatedPillW = ui.anim.SpringFloat(
		AnimId::Make("dash.pillw", 0),
		targetPillW,
		SpringParams::Snappy());
	if (outAnimatedPillW) *outAnimatedPillW = animatedPillW;

	Rect pillRect{
		canvasCenterX - animatedPillW * 0.5f,
		pillTopY,
		animatedPillW,
		kDashPillHeight
	};
	DrawDashSurface(ui, pillRect);

	const float tileY           = pillTopY + (kDashPillHeight - kDashTile) * 0.5f;
	float       lastPinnedDrawX = 0.f;

	auto slotRect = [&](float centerX)
	{
		return Rect{centerX - kDashTile * 0.5f, tileY, kDashTile, kDashTile};
	};

	const auto &pinnedItems = catalog.DashItems();
	for (size_t i = 0; i < pinnedCount; ++i)
	{
		const DashPinnedSlot &slot = snapshot.pinned[i];
		const float targetRelX = DashSlotCenterRelX(false, i, pinnedCount, dynamicCount);
		const float animRelX = ui.anim.SpringFloat(
			AnimId::MakeKey("dash.relx", slot.animKey),
			targetRelX,
			SpringParams::Snappy());
		const Rect targetRect = slotRect(canvasCenterX + targetRelX);
		const Rect drawRect   = slotRect(canvasCenterX + animRelX);
		lastPinnedDrawX       = canvasCenterX + animRelX;
		if (slot.index >= pinnedItems.size()) continue;
		const AppItem &item = pinnedItems[slot.index];
		if (DashAppIcon(
			ui,
			drawRect,
			targetRect,
			slot.animKey,
			item.EffectiveIconPath(),
			item.iconIndex,
			item.title,
			slot.running,
			slot.focused,
			1.f))
		{
			hit.isDynamic = false;
			hit.index     = static_cast<int>(i);
		}
	}

	for (size_t i = 0; i < dynamicCount; ++i)
	{
		const DashDynamicSlot &slot = snapshot.dynamic[i];
		const float targetRelX = DashSlotCenterRelX(true, i, pinnedCount, dynamicCount);
		const float animRelX = ui.anim.SpringFloat(
			AnimId::MakeKey("dash.relx", slot.animKey),
			targetRelX,
			SpringParams::Snappy());
		const Rect  targetRect = slotRect(canvasCenterX + targetRelX);
		const Rect  drawRect   = slotRect(canvasCenterX + animRelX);
		const float appearT    = ui.anim.SpringFloat(
			AnimId::MakeKey("dash.appear", slot.animKey),
			1.f,
			SpringParams::Snappy());
		const std::wstring_view iconPath = slot.iconPath.empty()
			                                   ? std::wstring_view(slot.exePath)
			                                   : std::wstring_view(slot.iconPath);
		if (DashAppIcon(
			ui,
			drawRect,
			targetRect,
			slot.animKey,
			iconPath,
			slot.iconIndex,
			slot.title,
			true,
			slot.focused,
			appearT))
		{
			hit.isDynamic = true;
			hit.index     = static_cast<int>(i);
		}
	}

	// The separator only exists while BOTH groups do; its alpha tweens out so
	// the divider fades instead of popping when the last dynamic app closes.
	const float sepAlpha = ui.anim.TweenFloat(
		AnimId::Make("dash.sep.alpha", 0),
		(pinnedCount > 0 && dynamicCount > 0) ? 0.16f : 0.f,
		0.12f,
		ease::OutCubic);
	if (sepAlpha > 0.003f && pinnedCount > 0)
	{
		const float sepX = lastPinnedDrawX + kDashTile * 0.5f + kDashSepSlotW * 0.5f;
		ui.d2d.FillRect(
			Rect{sepX - 0.75f, pillTopY + (kDashPillHeight - 40.f) * 0.5f, 1.5f, 40.f},
			0xFFFFFF,
			sepAlpha);
	}

	return hit;
}

export class DashWindow
{
public:
	bool Create(
		HINSTANCE               hInstance,
		HWND                    desktopHwnd,
		AppCatalog &            catalog,
		DesktopShellController &desktopShell,
		bool                    forceD2D10,
		bool                    animationsEnabled);

	void Destroy();

	HWND Handle() const
	{
		return hwnd_;
	}

	// Drives the model sync and the Intellihide obstruction evaluation after
	// the window list or any window geometry changed.
	void OnWindowsChanged();

	bool HasActiveAnimations() const;

	void RenderAnimatedFrame();

	// Win+1..9 direct access: the pinned and dynamic groups merged are the
	// left-to-right slots 0..N-1. forceNewInstance carries the Shift semantic.
	// Behavior is identical to a mouse click on the same slot; out-of-range
	// indices report false without any side effect.
	bool ActivateSlotByIndex(size_t index, bool forceNewInstance);

private:
	static constexpr UINT_PTR kDwellTimerId   = 1;
	static constexpr UINT_PTR kPollTimerId    = 2;
	static constexpr UINT_PTR kTooltipTimerId = 3;
	static constexpr UINT     kTooltipMs      = 600;
	static constexpr UINT     kDwellMs        = 90;

	static AnimId SlideId()
	{
		return AnimId::Make("dash.slide", 0);
	}

	static LRESULT CALLBACK StaticWndProc(
		HWND   hwnd,
		UINT   msg,
		WPARAM wParam,
		LPARAM lParam);

	LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

	float DpiScale() const;

	// Window pixel geometry: width follows the canvas pill width, height is
	// constant; only Y animates for Intellihide.
	void WindowPixelSize(int &w, int &h) const;

	int RestingWindowX() const;

	int RestingWindowY() const;

	RECT RestingPillScreenRectPx() const;

	void EnsureShown();

	void EvalSettle();

	void SyncWindowPosition();

	void UpdateMouseInput(HWND hwnd, LPARAM lParam);

	bool CursorInsidePeekHotZone() const;

	void RenderFrame();

	void ApplyWidthState();

	HWND                    hwnd_{nullptr};
	HWND                    desktopHwnd_{nullptr};
	AppCatalog *            catalog_{nullptr};
	DesktopShellController *desktopShell_{nullptr};

	D2DContext d2d_;
	Animator   anim_;
	FrameClock clock_;
	UiInput    input_;

	DashModel model_;
	uint64_t lastRevision_{0};
	float canvasPillW_{0.f}; // canvas pill width DIP — the window width tracks this
	float targetPillW_{0.f}; // model-driven target pill width DIP
	float animatedPillW_{0.f}; // spring-driven pill width as rendered (hit-test region)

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

	// Owned child floaters: the activatable context menu and the NOACTIVATE
	// hover tooltip. Both are plain members so their lifetime follows the dash.
	PopupMenuWindow popupMenu_;
	TooltipWindow   tooltip_;

	// Hover-tooltip state machine: the 600ms one-shot timer arms on slot entry
	// and re-arms whenever the hovered slot identity changes.
	uint64_t hoverSlotKey_{0};
	bool     tooltipVisible_{false};

	// Context-menu target snapshot: resolved once when the menu opens so the
	// click dispatcher survives later model revisions.
	bool              menuDynamic_{false};
	int               menuSlotIndex_{-1};
	std::wstring      menuExePath_;
	std::wstring      menuTitle_;
	std::wstring      menuIconPath_;
	std::vector<HWND> menuWindows_;

	void OpenContextMenu(int slotHit, bool isDynamic, int screenXpx, int screenYpx);

	void OnPopupItemClicked(int index);

	void UpdateTooltipHover();

	void HideTooltip();

	void ShowTooltipForSlot(uint64_t key);

	int SlotAtInputPoint() const; // DashSlotIndexAtRelX encoding, 0 = none

	// The single activation dispatcher shared by mouse clicks and the
	// Win+digit shortcut: activate/rotate an existing window or launch a
	// (new) instance, per the exact slot-type semantics of the click path.
	void ActivateSlot(bool isDynamic, int slotIndex, bool shift);
};

module :private;

float DashWindow::DpiScale() const
{
	if (!hwnd_) return 1.f;
	UINT dpi = GetDpiForWindow(hwnd_);
	return static_cast<float>(dpi ? dpi : 96) / 96.f;
}

void DashWindow::WindowPixelSize(int &w, int &h) const
{
	const float scale = DpiScale();
	w = static_cast<int>((canvasPillW_ + 2.f * kDashShadowPad) * scale + 0.5f);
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
	int         w     = 0, h = 0;
	WindowPixelSize(w, h);
	const int bottomGap = static_cast<int>(kDashRestingGap * scale + 0.5f);
	const int pillH     = static_cast<int>(kDashPillHeight * scale + 0.5f);
	const int pad       = static_cast<int>(kDashShadowPad * scale + 0.5f);
	return GetSystemMetrics(SM_CYSCREEN) - bottomGap - pillH - pad;
}

RECT DashWindow::RestingPillScreenRectPx() const
{
	const float scale = DpiScale();
	int         w     = 0, h = 0;
	WindowPixelSize(w, h);
	const int pad = static_cast<int>(kDashShadowPad * scale + 0.5f);
	// The trigger zone tracks the TARGET pill width: the user hovering over a
	// freshly appeared dynamic icon must not pull the dock back down.
	const int x = RestingWindowX() + pad + static_cast<int>((canvasPillW_ - targetPillW_)
		* scale * 0.5f + 0.5f);
	const int y     = RestingWindowY() + pad;
	const int pillW = static_cast<int>(targetPillW_ * scale + 0.5f);
	const int pillH = h - 2 * pad;
	return RECT{x, y, x + pillW, y + pillH};
}

bool DashWindow::Create(
	HINSTANCE               hInstance,
	HWND                    desktopHwnd,
	AppCatalog &            catalog,
	DesktopShellController &desktopShell,
	bool                    forceD2D10,
	bool                    animationsEnabled)
{
	desktopHwnd_  = desktopHwnd;
	catalog_      = &catalog;
	desktopShell_ = &desktopShell;
	forceD2D10_   = forceD2D10;
	anim_.SetAnimationsEnabled(animationsEnabled);

	// Birth geometry: the dynamic area is always empty at startup, so the
	// canvas starts exactly at the pinned-only pill width.
	canvasPillW_ = targetPillW_ = animatedPillW_ = DashPillWidthDip(
		catalog_ ? catalog_->DashItems().size() : 0,
		0);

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
	exStyle       |= forceD2D10 ? WS_EX_LAYERED : WS_EX_NOREDIRECTIONBITMAP;

	int         w     = 0, h = 0;
	// The window does not exist yet, so GetDpiForWindow is unavailable; the
	// system DPI matches it on the primary monitor where the dock lives.
	// Hardcoding scale 1.0 here used to birth the window undersized on
	// scaled displays and WM_DPICHANGED never fires for the initial DPI.
	const float scale = static_cast<float>(GetDpiForSystem() ? GetDpiForSystem() : 96) /
			96.f;
	w = static_cast<int>((canvasPillW_ + 2.f * kDashShadowPad) * scale + 0.5f);
	h = static_cast<int>((kDashPillHeight + 2.f * kDashShadowPad) * scale + 0.5f);

	hwnd_ = CreateWindowExW(
		exStyle,
		wc.lpszClassName,
		L"Underway Dash",
		WS_POPUP,
		0,
		GetSystemMetrics(SM_CYSCREEN),
		w,
		h,
		nullptr,
		nullptr,
		hInstance,
		this);
	if (!hwnd_) return false;

	// Owned child floaters: the activatable context menu and the passive
	// hover tooltip. The menu routes its selection back here by id.
	if (popupMenu_.Create(hInstance, forceD2D10))
		popupMenu_.onSelect = [this](int id)
		{
			OnPopupItemClicked(id);
		};
	tooltip_.Create(hInstance, forceD2D10);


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
		KillTimer(hwnd_, kTooltipTimerId);
		popupMenu_.Destroy();
		KillTimer(hwnd_, kPollTimerId);
		tooltip_.Destroy();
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

	// Shrink-on-settle: while visible the window deliberately stays wide so
	// the closing animation never flickers; once every spring rests, the
	// surplus transparent canvas is cut away in one step. All content is
	// centred on the canvas centre, which IS the window centre, so nothing
	// visible moves by even a pixel.
	if (shown_ && targetPillW_ < canvasPillW_ - 0.5f && !anim_.HasActiveAnimations())
	{
		canvasPillW_ = targetPillW_;
		SyncWindowPosition();
		InvalidateRect(hwnd_, nullptr, FALSE);
	}
}

// Width state machine. Growth applies instantly (window + canvas widen in
// one SetWindowPos, springs unfold inside); shrink while visible is deferred
// to EvalSettle; while hidden everything snaps immediately — frozen tracks
// must never replay a stale width animation on the next wake.
void DashWindow::ApplyWidthState()
{
	if (!shown_)
	{
		if (canvasPillW_ != targetPillW_)
		{
			canvasPillW_ = targetPillW_;
			anim_.SnapSpring(AnimId::Make("dash.pillw", 0), targetPillW_);
			const DashSnapshot &snap         = model_.Snapshot();
			const size_t        pinnedCount  = snap.pinned.size();
			const size_t        dynamicCount = snap.dynamic.size();
			for (size_t i = 0; i < pinnedCount; ++i)
				anim_.SnapSpring(
					AnimId::MakeKey("dash.relx", snap.pinned[i].animKey),
					DashSlotCenterRelX(false, i, pinnedCount, dynamicCount));
			for (size_t i = 0; i < dynamicCount; ++i)
				anim_.SnapSpring(
					AnimId::MakeKey("dash.relx", snap.dynamic[i].animKey),
					DashSlotCenterRelX(true, i, pinnedCount, dynamicCount));
			posValid_ = false;
		}
		return;
	}

	if (targetPillW_ > canvasPillW_)
	{
		canvasPillW_ = targetPillW_;
		SyncWindowPosition();
		InvalidateRect(hwnd_, nullptr, FALSE);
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
	if (!hwnd_ || !desktopShell_ || !catalog_) return;

	// 1. Model sync — the single source of truth for slots, grouping and order.
	const float scale          = DpiScale();
	const float screenWidthDip = static_cast<float>(GetSystemMetrics(SM_CXSCREEN)) /
			scale;
	const uint64_t rev = model_.Sync(
		catalog_->DashItems(),
		catalog_->AllItems(),
		desktopShell_->RunningWindows(),
		screenWidthDip);

	const DashSnapshot &snap = model_.Snapshot();
	targetPillW_             = DashPillWidthDip(snap.pinned.size(), snap.dynamic.size());

	if (rev != lastRevision_)
	{
		// 2. Seed entrance animations for newly visible dynamic groups: the
		//    icon scales/fades in place (relx births AT its target so the
		//    insertion motion is carried entirely by the neighbours).
		for (const auto &key: model_.ConsumeNewDynamicKeys())
		{
			const uint64_t animKey = DashHashWide(key);
			anim_.Seed(AnimId::MakeKey("dash.appear", animKey), 0.f);
			for (size_t i = 0; i < snap.dynamic.size(); ++i)
			{
				if (snap.dynamic[i].key == key)
				{
					anim_.Seed(
						AnimId::MakeKey("dash.relx", animKey),
						DashSlotCenterRelX(
							true,
							i,
							snap.pinned.size(),
							snap.dynamic.size()));
					break;
				}
			}
		}
		lastRevision_ = rev;
		// Live-state repaint: running dots, focus pills and dynamic icons
		// change without any mouse input, so the frame must refresh.
		if (shown_) InvalidateRect(hwnd_, nullptr, FALSE);
	}

	// 3. Width strategy (expand immediately / shrink on settle / snap hidden).
	ApplyWidthState();

	// 4. Intellihide obstruction evaluation (unchanged logic).
	RECT trigger = RestingPillScreenRectPx();
	InflateRect(&trigger, 4, 4);
	const bool obstructed = desktopShell_->IsRectObstructed(trigger);
	obstructed_           = obstructed;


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
	const float scale   = DpiScale();
	RECT        pill    = RestingPillScreenRectPx();
	const int   vHyst   = static_cast<int>(16.f * scale + 0.5f);
	const int   hHyst   = static_cast<int>(24.f * scale + 0.5f);
	const bool  insideY = pt.y >= pill.top - vHyst;
	const bool  insideX = pt.x >= pill.left - hHyst && pt.x <= pill.right + hHyst;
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
	const int curY     = restingY + static_cast<int>((1.f - slideT_) * static_cast<float>(
		hiddenY - restingY) + 0.5f);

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

	slideT_ = anim_.SpringFloat(
		SlideId(),
		targetOpen_ ? 1.f : 0.f,
		SpringParams::Snappy());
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

		const float canvasCenterX = (canvasPillW_ + 2.f * kDashShadowPad) * 0.5f;
		UiContext   ui{d2d_, anim_, input_};
		hit = RenderDashContents(
			ui,
			canvasCenterX,
			kDashShadowPad,
			model_.Snapshot(),
			*catalog_,
			&animatedPillW_);

		UINT64 epoch = d2d_.epoch;
		d2d_.EndFrame();
		if (epoch != d2d_.epoch) InvalidateRect(hwnd_, nullptr, FALSE);
	}
	anim_.EndFrame();
	input_.clicked = false;

	if (hit.index >= 0 && catalog_ && desktopShell_)
		ActivateSlot(hit.isDynamic, hit.index, (GetKeyState(VK_SHIFT) & 0x8000) != 0);

	EvalSettle();
}

void DashWindow::ActivateSlot(bool isDynamic, int slotIndex, bool shift)
{
	if (!catalog_ || slotIndex < 0) return;
	const DashSnapshot &snap = model_.Snapshot();
	if (!isDynamic)
	{
		if (static_cast<size_t>(slotIndex) < snap.pinned.size())
		{
			const DashPinnedSlot &slot      = snap.pinned[static_cast<size_t>(slotIndex)];
			const auto &          items     = catalog_->DashItems();
			bool                  activated = false;
			HWND                  target    = nullptr;
			if (!shift && !slot.windows.empty())
			{
				target = PickActivationWindow(slot.windows);
				if (target)
					activated = ActivateWindow(target);
			}
			{
				wchar_t dbg[192]{};
				swprintf_s(
					dbg,
					L"dash slot: pinned=%d windows=%zu target=%p activated=%d shift=%d launching=%d",
					slotIndex,
					slot.windows.size(),
					reinterpret_cast<void *>(target),
					activated ? 1 : 0,
					shift ? 1 : 0,
					(!activated && slot.index < items.size()) ? 1 : 0);
				LogShellDiagnostic(dbg);
			}
			if (!activated && slot.index < items.size())
				AppCatalog::Launch(items[slot.index]);
		}
	}
	else
	{
		if (static_cast<size_t>(slotIndex) < snap.dynamic.size())
		{
			const DashDynamicSlot &slot = snap.dynamic[static_cast<size_t>(slotIndex)];
			bool                   activated = false;
			HWND                   target = nullptr;
			if (!shift && !slot.windows.empty())
			{
				target = PickActivationWindow(slot.windows);
				if (target)
					activated = ActivateWindow(target);
			}
			{
				wchar_t dbg[192]{};
				swprintf_s(
					dbg,
					L"dash slot: dynamic=%d windows=%zu target=%p activated=%d shift=%d launchable=%d",
					slotIndex,
					slot.windows.size(),
					reinterpret_cast<void *>(target),
					activated ? 1 : 0,
					shift ? 1 : 0,
					slot.launchable ? 1 : 0);
				LogShellDiagnostic(dbg);
			}
			// Shift+click force-launches a new instance — except for the
			// UWP frame host, whose windows can never be relaunched by path.
			if (!activated && shift && slot.launchable)
				LaunchAppWithDiagnostics(slot.exePath);
		}
	}
}

bool DashWindow::ActivateSlotByIndex(size_t index, bool forceNewInstance)
{
	if (!catalog_ || !desktopShell_) return false;
	const DashSnapshot &snap = model_.Snapshot();
	if (index < snap.pinned.size())
	{
		ActivateSlot(false, static_cast<int>(index), forceNewInstance);
		return true;
	}
	const size_t dynIdx = index - snap.pinned.size();
	if (dynIdx < snap.dynamic.size())
	{
		ActivateSlot(true, static_cast<int>(dynIdx), forceNewInstance);
		return true;
	}
	return false;
}

void DashWindow::RenderAnimatedFrame()
{
	RenderFrame();
	if (hwnd_) ValidateRect(hwnd_, nullptr);
}

void DashWindow::UpdateMouseInput(HWND hwnd, LPARAM lParam)
{
	// Input lives in window-content DIP space (origin at the window's top
	// left); the pill is centred in that space in every width state.
	const float scale = DpiScale();
	input_.mouseX     = static_cast<float>(GET_X_LPARAM(lParam)) / scale;
	input_.mouseY     = static_cast<float>(GET_Y_LPARAM(lParam)) / scale;
}

// --- Context menu + hover tooltip -------------------------------------------

int DashWindow::SlotAtInputPoint() const
{
	// Only the pill strip counts; the shadow margin is dead space.
	if (input_.mouseY < kDashShadowPad || input_.mouseY >= kDashShadowPad +
		kDashPillHeight)
		return 0;
	const auto &snap    = model_.Snapshot();
	const float centerX = (canvasPillW_ + 2.f * kDashShadowPad) * 0.5f;
	return DashSlotIndexAtRelX(
		input_.mouseX - centerX,
		snap.pinned.size(),
		snap.dynamic.size());
}

void DashWindow::OpenContextMenu(
	int  slotHit,
	bool isDynamic,
	int  screenXpx,
	int  screenYpx)
{
	if (!catalog_ || slotHit < 0) return;
	const auto &snap = model_.Snapshot();

	bool                      pinnedSlot  = false;
	bool                      launchable  = false;
	size_t                    pinnedIndex = 0;
	std::vector<std::wstring> titles;
	size_t                    focusedIndex = 0;
	menuWindows_.clear();
	menuExePath_.clear();
	menuTitle_.clear();
	menuIconPath_.clear();

	if (!isDynamic)
	{
		if (static_cast<size_t>(slotHit) >= snap.pinned.size()) return;
		const DashPinnedSlot &slot = snap.pinned[static_cast<size_t>(slotHit)];
		pinnedSlot                 = true;
		pinnedIndex                = slotHit;
		menuSlotIndex_             = slotHit;
		const auto &items          = catalog_->DashItems();
		if (slot.index < items.size())
		{
			menuExePath_  = items[slot.index].exePath;
			menuTitle_    = items[slot.index].title;
			menuIconPath_ = items[slot.index].iconPath;
		}
		launchable = !menuExePath_.empty();
		for (const auto &w: slot.windows)
		{
			titles.push_back(w.title);
			menuWindows_.push_back(w.hwnd);
			if (w.active) focusedIndex = titles.size() - 1;
		}
	}
	else
	{
		if (static_cast<size_t>(slotHit) >= snap.dynamic.size()) return;
		const DashDynamicSlot &slot = snap.dynamic[static_cast<size_t>(slotHit)];
		menuSlotIndex_              = slotHit;
		menuDynamic_                = true;
		menuExePath_                = slot.exePath;
		menuTitle_                  = slot.title;
		menuIconPath_               = slot.iconPath;
		launchable                  = slot.launchable;
		for (const auto &w: slot.windows)
		{
			titles.push_back(w.title);
			menuWindows_.push_back(w.hwnd);
			if (w.active) focusedIndex = titles.size() - 1;
		}
	}
	menuDynamic_ = isDynamic;

	auto items = BuildDashContextMenuItems(
		pinnedSlot,
		launchable,
		pinnedIndex,
		snap.pinned.size(),
		titles,
		focusedIndex);
	if (items.empty()) return;
	HideTooltip();
	popupMenu_.Show(std::move(items), screenXpx, screenYpx);
}

void DashWindow::OnPopupItemClicked(int id)
{
	if (!catalog_ || menuSlotIndex_ < 0) return;
	const size_t slotIndex = static_cast<size_t>(menuSlotIndex_);

	if (id >= kMenuIdWindowBase)
	{
		const size_t wi = static_cast<size_t>(id - kMenuIdWindowBase);
		if (wi < menuWindows_.size() && menuWindows_[wi])
			ActivateWindow(menuWindows_[wi]);
		return;
	}

	switch (id)
	{
		case kMenuIdNewWindow:
			if (!menuExePath_.empty())
				LaunchAppWithDiagnostics(menuExePath_);
			break;

		case kMenuIdMoveLeft:
			if (!menuDynamic_) catalog_->MovePinnedInDash(slotIndex, -1);
			break;
		case kMenuIdMoveRight:
			if (!menuDynamic_) catalog_->MovePinnedInDash(slotIndex, +1);
			break;

		case kMenuIdUnpin:
			if (!menuDynamic_) catalog_->UnpinFromDash(slotIndex);
			break;
		case kMenuIdPin:
			if (menuDynamic_ && !menuExePath_.empty())
			{
				DashPinRecord record{};
				record.id       = menuExePath_;
				record.title    = menuTitle_;
				record.exePath  = menuExePath_;
				record.iconPath = menuIconPath_;
				catalog_->PinToDash(record);
			}
			break;

		case kMenuIdCloseWindow:
			if (!menuWindows_.empty() && menuWindows_[0])
				PostMessageW(menuWindows_[0], WM_CLOSE, 0, 0);
			break;
		case kMenuIdCloseAllWindows:
			for (HWND w: menuWindows_)
				if (w) PostMessageW(w, WM_CLOSE, 0, 0);
			break;
	}
}

void DashWindow::HideTooltip()
{
	if (tooltipVisible_ || tooltip_.IsVisible())
		tooltip_.Hide();
	tooltipVisible_ = false;
	hoverSlotKey_   = 0;
	if (hwnd_) KillTimer(hwnd_, kTooltipTimerId);
}

void DashWindow::ShowTooltipForSlot(uint64_t key)
{
	const auto & snap = model_.Snapshot();
	std::wstring text;
	int          slotCenterXDip = 0;

	const float centerX = (canvasPillW_ + 2.f * kDashShadowPad) * 0.5f;
	const float pillW   = DashPillWidthDip(snap.pinned.size(), snap.dynamic.size());

	for (size_t i = 0; i < snap.pinned.size(); ++i)
	{
		if (snap.pinned[i].animKey != key) continue;
		const auto &items = catalog_->DashItems();
		if (snap.pinned[i].index < items.size()) text = items[snap.pinned[i].index].title;
		slotCenterXDip = static_cast<int>(centerX + DashSlotCenterRelX(
			false,
			i,
			snap.pinned.size(),
			snap.dynamic.size()) + 0.5f);
		break;
	}
	if (text.empty())
	{
		for (size_t i = 0; i < snap.dynamic.size(); ++i)
		{
			if (snap.dynamic[i].animKey != key) continue;
			text           = snap.dynamic[i].title;
			slotCenterXDip = static_cast<int>(centerX + DashSlotCenterRelX(
				true,
				i,
				snap.pinned.size(),
				snap.dynamic.size()) + 0.5f);
			break;
		}
	}
	if (text.empty()) return;

	RECT winRc{};
	GetWindowRect(hwnd_, &winRc);
	const float scale = DpiScale();
	const int centerXpx = winRc.left + static_cast<int>(slotCenterXDip * scale + 0.5f);
	// Anchor the tooltip's bottom at the pill's top edge in screen pixels.
	const int bottomYpx = winRc.top + static_cast<int>(kDashShadowPad * scale + 0.5f) - 4;
	tooltip_.Show(text, centerXpx, bottomYpx);
	tooltipVisible_ = true;
}

void DashWindow::UpdateTooltipHover()
{
	if (!shown_ || popupMenu_.IsVisible())
	{
		HideTooltip();
		return;
	}
	const int hit = SlotAtInputPoint();
	if (hit == 0)
	{
		HideTooltip();
		return;
	}
	const bool   isDynamic = hit < 0;
	const size_t idx       = static_cast<size_t>((std::abs)(hit) - 1);
	const auto & snap      = model_.Snapshot();
	uint64_t     key       = 0;
	if (!isDynamic)
	{
		if (idx >= snap.pinned.size())
		{
			HideTooltip();
			return;
		}
		key = snap.pinned[idx].animKey;
	}
	else
	{
		if (idx >= snap.dynamic.size())
		{
			HideTooltip();
			return;
		}
		key = snap.dynamic[idx].animKey;
	}
	if (key != hoverSlotKey_)
	{
		// Slot hop while visible: zero-delay retarget instead of re-arming
		// the dwell timer — GNOME switches instantly once the tooltip is up.
		hoverSlotKey_ = key;
		if (tooltipVisible_)
		{
			ShowTooltipForSlot(key);
			return;
		}
		KillTimer(hwnd_, kTooltipTimerId);
		SetTimer(hwnd_, kTooltipTimerId, kTooltipMs, nullptr);
	}
}

LRESULT CALLBACK DashWindow::StaticWndProc(
	HWND   hwnd,
	UINT   msg,
	WPARAM wParam,
	LPARAM lParam)
{
	if (msg == WM_NCCREATE)
	{
		auto *cs   = reinterpret_cast<const CREATESTRUCTW *>(lParam);
		auto *self = static_cast<DashWindow *>(cs->lpCreateParams);
		SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
		if (self) self->hwnd_ = hwnd;
	}
	auto *self = reinterpret_cast<DashWindow *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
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
			// margin AND the spare canvas of a not-yet-shrunk window pass
			// every click straight through to the windows below.
			POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
			RECT  winRc{};
			GetWindowRect(hwnd, &winRc);
			const float scale = DpiScale();
			const float dipX = (static_cast<float>(pt.x) - static_cast<float>(winRc.left))
					/ scale;
			const float dipY = (static_cast<float>(pt.y) - static_cast<float>(winRc.top))
					/ scale;
			const float centerX = (canvasPillW_ + 2.f * kDashShadowPad) * 0.5f;
			if (std::fabs(dipX - centerX) < animatedPillW_ * 0.5f &&
				dipY >= kDashShadowPad && dipY < kDashShadowPad + kDashPillHeight)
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
				if (peeking_ && !input_.mouseDown && !popupMenu_.IsVisible() && !
					CursorInsidePeekHotZone())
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
					slideT_ = anim_.SpringFloat(
						SlideId(),
						targetOpen_ ? 1.f : 0.f,
						SpringParams::Snappy());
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
			if (wParam == kTooltipTimerId)
			{
				KillTimer(hwnd, kTooltipTimerId);
				if (!tooltipVisible_ && hoverSlotKey_ != 0 && !popupMenu_.IsVisible())
					ShowTooltipForSlot(hoverSlotKey_);
				return 0;
			}
			return 0;

		case WM_MOUSEMOVE:
			UpdateMouseInput(hwnd, lParam);
			UpdateTooltipHover();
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
			HideTooltip();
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

		case WM_RBUTTONUP:
		{
			UpdateMouseInput(hwnd, lParam);
			const int hit = SlotAtInputPoint();
			if (hit != 0)
			{
				POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
				ClientToScreen(hwnd, &pt);
				OpenContextMenu((std::abs)(hit) - 1, hit < 0, pt.x, pt.y);
			}
			return 0;
		}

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
			KillTimer(hwnd, kTooltipTimerId);
			HideTooltip();
			popupMenu_.Hide();
			KillTimer(hwnd, kPollTimerId);
			return 0;

		default:
			return DefWindowProcW(hwnd, msg, wParam, lParam);
	}
}
