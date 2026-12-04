module;
#include <Windows.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <algorithm>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

export module shell.popup_menu;
import shell.layout;
import shell.color;
import shell.d2d;
import shell.anim;
import shell.ui_core;

export constexpr int kPopupItemHeightDip      = 32;
export constexpr int kPopupPaddingDip         = 6;
export constexpr int kPopupSeparatorHeightDip = 11;
export constexpr int kPopupMinWidthDip        = 180;
export constexpr int kPopupMaxWidthDip        = 280;

export struct PopupMenuItem
{
	int          id{0};
	std::wstring label;
	bool         separator{false};
	bool         enabled{true};
	bool         checked{false};
	bool         danger{false};
	// True for items that CAN carry the selection dot (e.g. toggleable
	// options) even when currently unchecked. Any checkable item in a menu
	// indents every label to keep the left edge aligned (GNOME menu rule).
	bool         checkable{false};
};

export enum DashMenuId : int
{
	kMenuIdNewWindow = 1,
	kMenuIdMoveLeft,
	kMenuIdMoveRight,
	kMenuIdUnpin,
	kMenuIdPin,
	kMenuIdCloseWindow,
	kMenuIdCloseAllWindows,
	kMenuIdWindowBase = 100,
};

export inline std::vector<PopupMenuItem> BuildDashContextMenuItems(
	bool                             pinnedSlot,
	bool                             launchable,
	size_t                           pinnedIndex,
	size_t                           pinnedCount,
	const std::vector<std::wstring> &windowTitles,
	size_t                           focusedWindowIndex)
{
	std::vector<PopupMenuItem> items;
	const size_t visibleWindows = (std::min)(size_t{6}, windowTitles.size());
	items.reserve(visibleWindows + 7);
	for (size_t i = 0; i < visibleWindows; ++i)
	{
		const auto & title = windowTitles[i];
		std::wstring label;
		if (title.empty()) label = L"Window";
		else if (title.size() <= 40) label = title;
		else
		{
			const size_t count = title[38] >= 0xD800 && title[38] <= 0xDBFF ? 38 : 39;
			label              = title.substr(0, count) + L"…";
		}
		items.push_back(
			{
				kMenuIdWindowBase + static_cast<int>(i),
				std::move(label),
				false,
				true,
				i == focusedWindowIndex
			});
	}
	if (visibleWindows != 0 && (pinnedSlot || launchable)) items.push_back(
		{0, {}, true, false});
	if (pinnedSlot || launchable) items.push_back({kMenuIdNewWindow, L"New Window"});
	if (pinnedSlot)
	{
		items.push_back({kMenuIdMoveLeft, L"Move Left", false, pinnedIndex > 0});
		items.push_back(
			{kMenuIdMoveRight, L"Move Right", false, pinnedIndex + 1 < pinnedCount});
		items.push_back({kMenuIdUnpin, L"Unpin from Dash"});
	}
	else if (launchable) items.push_back({kMenuIdPin, L"Pin to Dash"});
	if (visibleWindows != 0)
	{
		items.push_back({0, {}, true, false});
		if (windowTitles.size() == 1)
			items.push_back(
				{kMenuIdCloseWindow, L"Close Window", false, true, false, true});
		else
			items.push_back(
				{
					kMenuIdCloseAllWindows,
					L"Close All Windows (" + std::to_wstring(windowTitles.size()) + L")",
					false,
					true,
					false,
					true
				});
	}
	return items;
}

export inline int PopupMenuHeightDip(const std::vector<PopupMenuItem> &items)
{
	int height = 2 * kPopupPaddingDip;
	for (const auto &item: items)
		height += item.separator ? kPopupSeparatorHeightDip : kPopupItemHeightDip;
	return height;
}

// Cursor-anchored context-menu placement (files list right-click): the menu
// opens with its top-left at the cursor, flipping left/up when the screen
// edge would clip it and clamping to an 8 DIP safe margin on every side.
// ComputePopupMenuWindowRect above stays bit-exact — dash anchoring is frozen.
export inline RECT ComputeContextMenuWindowRect(
	float cursorX,
	float cursorY,
	int   widthDip,
	int   heightDip,
	float screenW,
	float screenH)
{
	constexpr float gap   = 8.f;
	const int       width = (std::clamp)(
		widthDip,
		0,
		(std::max)(0, static_cast<int>(screenW - 2.f * gap)));
	const int height = (std::clamp)(
		heightDip,
		0,
		(std::max)(0, static_cast<int>(screenH - 2.f * gap)));
	float x = cursorX;
	if (x + width > screenW - gap) x = cursorX - static_cast<float>(width);
	float y = cursorY;
	if (y + height > screenH - gap) y = cursorY - static_cast<float>(height);
	x               = (std::clamp)(x, gap, (std::max)(gap, screenW - gap - width));
	y               = (std::clamp)(y, gap, (std::max)(gap, screenH - gap - height));
	const LONG left = static_cast<LONG>(x);
	const LONG top  = static_cast<LONG>(y);
	return RECT{left, top, left + width, top + height};
}

// Integral DIP bounds; the window converts them to physical pixels at its DPI.
export inline RECT ComputePopupMenuWindowRect(
	float anchorCenterX,
	float anchorBottomYInScreen,
	int   widthDip,
	int   heightDip,
	float screenW,
	float screenH)
{
	constexpr float gap   = 8.f;
	const int       width = (std::clamp)(
		widthDip,
		0,
		(std::max)(0, static_cast<int>(screenW - 2.f * gap)));
	const int height = (std::clamp)(
		heightDip,
		0,
		(std::max)(0, static_cast<int>(screenH - 2.f * gap)));
	const float x = (std::clamp)(
		anchorCenterX - width * 0.5f,
		gap,
		(std::max)(gap, screenW - gap - width));
	const float above = anchorBottomYInScreen - gap - height;
	const float y     = (std::clamp)(
		above >= gap ? above : anchorBottomYInScreen + gap,
		gap,
		(std::max)(gap, screenH - gap - height));
	const LONG left = static_cast<LONG>(x);
	const LONG top  = static_cast<LONG>(y);
	return RECT{left, top, left + width, top + height};
}

// Menus containing ANY checkable item reserve the selection-dot gutter for
// every row; plain action menus pull their labels tight to the left edge
// (design doc §2.6 — no icon raggedness, uniform alignment per menu).
export inline bool PopupMenuHasCheckable(const std::vector<PopupMenuItem> &items)
{
	// Currently-checked rows count too: a menu already displaying selection
	// dots must keep the gutter for every row regardless of future toggles.
	for (const auto &item: items)
		if (item.checkable || item.checked) return true;
	return false;
}

export inline float PopupMenuLabelInsetDip(bool hasCheckable)
{
	return hasCheckable ? 36.f : 16.f;
}

static void FitPopupText(
	D2DContext &  d2d,
	std::wstring &text,
	float         maxWidth,
	FontWeight    weight)
{
	if (d2d.MeasureTextWidth(text, 12.5f, weight) <= maxWidth) return;
	size_t lo = 0, hi = text.size();
	while (lo < hi)
	{
		const size_t mid = (lo + hi + 1) / 2;
		if (d2d.MeasureTextWidth(text.substr(0, mid) + L"…", 12.5f, weight) <= maxWidth)
			lo  = mid;
		else hi = mid - 1;
	}
	if (lo > 0 && text[lo - 1] >= 0xD800 && text[lo - 1] <= 0xDBFF) --lo;
	text.resize(lo);
	text += L'…';
}

// Shared painter for the live window and the WIC fixture.
export inline void RenderPopupContents(
	UiContext &                       ui,
	float                             widthDip,
	const std::vector<PopupMenuItem> &items,
	int                               keyboardIndex     = -1,
	float                             scrollDip         = 0.f,
	float                             viewportHeightDip = 0.f)
{
	auto &     d2d  = ui.d2d;
	const Rect card = Rect::FromSize(
		widthDip,
		viewportHeightDip > 0.f
			? viewportHeightDip
			: static_cast<float>(PopupMenuHeightDip(items)));
	d2d.FillRoundRect(card, 14.f, Gnome::kSurfaceCardBg, 1.f);
	d2d.DrawRoundRect(card.Inset(0.5f), 13.5f, 0xFFFFFF, 0.10f, 1.f);
	// Rounded clip first: rows and separators can never poke through the
	// card's corner arc no matter how the geometry lines up. The inner
	// axis-aligned clip keeps the cheap rectangular text scissor.
	auto shape = d2d.PushRoundedClip(card, 14.f);
	auto clip = d2d.PushClip(card.Inset(4.f, static_cast<float>(kPopupPaddingDip)));
	const bool hasCheckable = PopupMenuHasCheckable(items);
	const float labelX = PopupMenuLabelInsetDip(hasCheckable);
	float y = kPopupPaddingDip - scrollDip;
	for (size_t i = 0; i < items.size(); ++i)
	{
		const auto &item = items[i];
		if (item.separator)
		{
			d2d.FillRect({12.f, y + 5.f, widthDip - 24.f, 1.f}, 0xFFFFFF, 0.12f);
			y += kPopupSeparatorHeightDip;
			continue;
		}
		const Rect row{4.f, y, widthDip - 8.f, static_cast<float>(kPopupItemHeightDip)};
		y += kPopupItemHeightDip;
		if (item.enabled && (ui.input.IsHovered(row) || static_cast<int>(i) ==
			keyboardIndex))
			d2d.FillRoundRect(
				row,
				9.f,
				0xFFFFFF,
				ui.input.IsPressed(row) ? 0.14f : 0.08f);
		if (item.checked) d2d.FillCircle(17.f, row.CenterY(), 3.f, Gnome::kFg, 0.95f);
		d2d.DrawLabel(
			{labelX, row.y, widthDip - labelX - 12.f, row.h},
			item.label,
			12.5f,
			item.danger ? 0xFF938B : Gnome::kFg,
			item.enabled ? 1.f : 0.36f,
			TextAlign::Left,
			FontWeight::Regular);
	}
}

export class PopupMenuWindow
{
public:
	bool Create(HINSTANCE hInstance, bool forceD2D10);

	void Destroy();

	HWND Handle() const
	{
		return hwnd_;
	}

	bool IsVisible() const
	{
		return visible_;
	}

	// Opens above the icon in screen pixels, flipping/clamping if necessary.
	void Show(std::vector<PopupMenuItem> items, int anchorXpx, int anchorYpx);

	// Opens at the cursor in screen pixels (context-menu semantics).
	void ShowAtCursor(std::vector<PopupMenuItem> items, int cursorXpx, int cursorYpx);

	void Hide();

	std::function<void(int)> onSelect;
	// Called when the window actually hides, after the closing animation.
	std::function<void()>    onClose;

private:
	static LRESULT CALLBACK StaticWndProc(
		HWND   hwnd,
		UINT   msg,
		WPARAM wParam,
		LPARAM lParam);

	LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

	float DpiScale() const;

	int MeasureWidthDip();

	void Present(RECT bounds);

	void UpdateMouseInput(LPARAM lParam);

	void RenderFrame();

	int ItemAt(float x, float y) const;

	void Select(int index);

	void MoveSelection(int direction);

	HWND       hwnd_{nullptr};
	D2DContext d2d_;
	Animator   anim_;
	FrameClock clock_;
	UiInput    input_;

	bool                       forceD2D10_{false};
	bool                       visible_{false};
	bool                       closing_{false};
	bool                       trackingMouse_{false};
	float                      widthDip_{kPopupMinWidthDip};
	float                      heightDip_{0.f};
	float                      scrollDip_{0.f};
	int                        keyboardIndex_{-1};
	std::vector<PopupMenuItem> items_;
};

// ---------------------------------------------------------------------------
// Tooltip — the little black label floating above a hovered dash icon.
// ---------------------------------------------------------------------------

export constexpr float kTooltipMaxWidthDip = 320.f;
export constexpr float kTooltipHeightDip   = 28.f;

// Ellipsis-truncate to `maxWidthDip` at 12.5px using the live text stack.
export inline std::wstring TruncateTooltipText(
	D2DContext &      d2d,
	std::wstring_view text,
	float             maxWidthDip)
{
	const std::wstring value{text};
	if (d2d.MeasureTextWidth(value, 12.5f, FontWeight::Medium) <= maxWidthDip)
		return value;
	// Binary-search the longest prefix that fits with an ellipsis.
	size_t lo = 0, hi = value.size();
	while (lo < hi)
	{
		const size_t mid = (lo + hi + 1) / 2;
		if (d2d.MeasureTextWidth(
			value.substr(0, mid) + L"…",
			12.5f,
			FontWeight::Medium) <= maxWidthDip)
			lo = mid;
		else
			hi = mid - 1;
	}
	return value.substr(0, lo) + L"…";
}

export inline void RenderTooltipContents(
	UiContext &       ui,
	float             widthDip,
	std::wstring_view text)
{
	auto &d2d  = ui.d2d;
	Rect  card = Rect::FromSize(widthDip, kTooltipHeightDip);
	d2d.FillRoundRect(card, card.h * 0.5f, 0x000000, 0.92f);
	d2d.DrawLabel(
		card,
		text,
		12.5f,
		Gnome::kFg,
		0.97f,
		TextAlign::Center,
		FontWeight::Medium);
}

export class TooltipWindow
{
public:
	bool Create(HINSTANCE hInstance, bool forceD2D10);

	void Destroy();

	HWND Handle() const
	{
		return hwnd_;
	}

	bool IsVisible() const
	{
		return visible_;
	}

	// Bottom-centre anchored at (centerXpx, bottomYpx) screen pixels.
	void Show(std::wstring_view text, int centerXpx, int bottomYpx);

	// Top-panel variant: identical bubble, but anchored at `topYpx` growing
	// DOWNWARD — the only sane placement for tooltips below the 32 DIP bar.
	void ShowBelow(std::wstring_view text, int centerXpx, int topYpx);

	void Hide();

private:
	static LRESULT CALLBACK StaticWndProc(
		HWND   hwnd,
		UINT   msg,
		WPARAM wParam,
		LPARAM lParam);

	LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

	float DpiScale() const;

	void RenderFrame();

	HWND       hwnd_{nullptr};
	D2DContext d2d_;
	Animator   anim_;
	FrameClock clock_;
	UiInput    input_;

	bool         forceD2D10_{false};
	bool         visible_{false};
	std::wstring text_;
	float        widthDip_{64.f};
};
module :private;

namespace
{
	void ForceForegroundPopup(HWND hwnd)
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

float PopupMenuWindow::DpiScale() const
{
	if (!hwnd_) return 1.f;
	UINT dpi = GetDpiForWindow(hwnd_);
	return static_cast<float>(dpi ? dpi : 96) / 96.f;
}

bool PopupMenuWindow::Create(HINSTANCE hInstance, bool forceD2D10)
{
	forceD2D10_ = forceD2D10;

	WNDCLASSEXW wc{sizeof(wc)};
	wc.style         = CS_HREDRAW | CS_VREDRAW;
	wc.lpfnWndProc   = StaticWndProc;
	wc.hInstance     = hInstance;
	wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
	wc.lpszClassName = L"UnderwayPopupMenuWnd";
	RegisterClassExW(&wc);

	// Transparent-surface recipe mirrored from the tooltip: the dcomp visual
	// (or the layered fallback under forceD2D10) composites per-pixel alpha,
	// so the self-drawn 14 DIP card radius IS the corner shape — no DWM
	// system rounding nested over it.
	DWORD exStyle = WS_EX_TOPMOST | WS_EX_TOOLWINDOW;
	exStyle       |= forceD2D10 ? WS_EX_LAYERED : WS_EX_NOREDIRECTIONBITMAP;

	hwnd_ = CreateWindowExW(
		exStyle,
		wc.lpszClassName,
		L"Underway Popup Menu",
		WS_POPUP,
		0,
		0,
		8,
		8,
		nullptr,
		nullptr,
		hInstance,
		this);
	return hwnd_ != nullptr;
}

void PopupMenuWindow::Destroy()
{
	if (hwnd_)
	{
		const bool wasVisible = visible_;
		visible_              = false;
		closing_              = false;
		input_                = {};
		KillTimer(hwnd_, 1);
		if (GetCapture() == hwnd_) ReleaseCapture();
		ShowWindow(hwnd_, SW_HIDE);
		if (wasVisible && onClose) onClose();
		DestroyWindow(hwnd_);
		hwnd_ = nullptr;
	}
}

// Shared measure/fit/present pipeline for both anchor modes; `computeBounds`
// picks the dash-centred or cursor-anchored placement function.
void PopupMenuWindow::Present(RECT bounds)
{
	widthDip_  = static_cast<float>(bounds.right - bounds.left);
	heightDip_ = static_cast<float>(bounds.bottom - bounds.top);
	if (widthDip_ <= 48.f || heightDip_ < 2 * kPopupPaddingDip + kPopupItemHeightDip)
		return;
	const float labelX = PopupMenuLabelInsetDip(PopupMenuHasCheckable(items_));
	for (auto &item: items_)
		FitPopupText(d2d_, item.label, widthDip_ - labelX - 12.f, FontWeight::Regular);

	const float scale = DpiScale();
	SetWindowPos(
		hwnd_,
		HWND_TOPMOST,
		static_cast<int>(bounds.left * scale + 0.5f),
		static_cast<int>(bounds.top * scale + 0.5f),
		static_cast<int>(widthDip_ * scale + 0.5f),
		static_cast<int>(heightDip_ * scale + 0.5f),
		SWP_NOACTIVATE);
	visible_ = true;
	ShowWindow(hwnd_, SW_SHOW);
	ForceForegroundPopup(hwnd_);
	if (GetForegroundWindow() == hwnd_) SetFocus(hwnd_);
	InvalidateRect(hwnd_, nullptr, FALSE);
}

int PopupMenuWindow::MeasureWidthDip()
{
	float maxText = 0.f;
	for (const auto &item: items_)
		maxText = (std::max)(maxText, d2d_.MeasureTextWidth(item.label, 12.5f));
	const float gutter = PopupMenuLabelInsetDip(PopupMenuHasCheckable(items_)) + 12.f;
	return (std::clamp)(
		static_cast<int>(maxText + gutter + 0.99f),
		kPopupMinWidthDip,
		kPopupMaxWidthDip);
}

void PopupMenuWindow::Show(std::vector<PopupMenuItem> items, int anchorXpx, int anchorYpx)
{
	if (!hwnd_ || items.empty()) return;
	const bool fresh       = !visible_;
	closing_               = false;
	BOOL animationsEnabled = TRUE;
	SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animationsEnabled, 0);
	anim_.SetAnimationsEnabled(animationsEnabled != FALSE);
	if (fresh) anim_.RestartTween(AnimId::Make("popup.open", 0), 0.f);
	items_         = std::move(items);
	input_         = {};
	keyboardIndex_ = -1;
	scrollDip_     = 0.f;

	const int   width  = MeasureWidthDip();
	const float scale  = DpiScale();
	const RECT  bounds = ComputePopupMenuWindowRect(
		anchorXpx / scale,
		anchorYpx / scale,
		width,
		PopupMenuHeightDip(items_),
		GetSystemMetrics(SM_CXSCREEN) / scale,
		GetSystemMetrics(SM_CYSCREEN) / scale);
	Present(bounds);
	if (visible_) SetTimer(hwnd_, 1, 16, nullptr);
}

void PopupMenuWindow::ShowAtCursor(
	std::vector<PopupMenuItem> items,
	int                        cursorXpx,
	int                        cursorYpx)
{
	if (!hwnd_ || items.empty()) return;
	const bool fresh       = !visible_;
	closing_               = false;
	BOOL animationsEnabled = TRUE;
	SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animationsEnabled, 0);
	anim_.SetAnimationsEnabled(animationsEnabled != FALSE);
	if (fresh) anim_.RestartTween(AnimId::Make("popup.open", 0), 0.f);
	items_         = std::move(items);
	input_         = {};
	keyboardIndex_ = -1;
	scrollDip_     = 0.f;

	const int   width  = MeasureWidthDip();
	const float scale  = DpiScale();
	const RECT  bounds = ComputeContextMenuWindowRect(
		cursorXpx / scale,
		cursorYpx / scale,
		width,
		PopupMenuHeightDip(items_),
		GetSystemMetrics(SM_CXSCREEN) / scale,
		GetSystemMetrics(SM_CYSCREEN) / scale);
	Present(bounds);
	if (visible_) SetTimer(hwnd_, 1, 16, nullptr);
}

void PopupMenuWindow::Hide()
{
	if (!hwnd_ || !visible_ || closing_) return;
	closing_ = true;
	input_   = {};
	if (GetCapture() == hwnd_) ReleaseCapture();
	SetTimer(hwnd_, 1, 16, nullptr);
	InvalidateRect(hwnd_, nullptr, FALSE);
}

int PopupMenuWindow::ItemAt(float x, float y) const
{
	if (x < 4.f || x >= widthDip_ - 4.f || y < kPopupPaddingDip || y >= heightDip_ -
		kPopupPaddingDip) return -1;
	float edge = kPopupPaddingDip - scrollDip_;
	for (size_t i = 0; i < items_.size(); ++i)
	{
		const auto &item = items_[i];
		edge += item.separator ? kPopupSeparatorHeightDip : kPopupItemHeightDip;
		if (y < edge) return !item.separator && item.enabled ? static_cast<int>(i) : -1;
	}
	return -1;
}

void PopupMenuWindow::Select(int index)
{
	if (index < 0 || index >= static_cast<int>(items_.size())) return;
	const auto &item = items_[index];
	if (item.separator || !item.enabled) return;
	if (onSelect) onSelect(item.id);
	Hide();
}

void PopupMenuWindow::MoveSelection(int direction)
{
	const int count = static_cast<int>(items_.size());
	if (count == 0) return;
	int index = keyboardIndex_ >= 0 ? keyboardIndex_ : direction > 0 ? count - 1 : 0;
	for (int i = 0; i < count; ++i)
	{
		index = (index + direction + count) % count;
		if (items_[index].enabled && !items_[index].separator)
		{
			keyboardIndex_ = index;
			float top      = kPopupPaddingDip;
			for (int j = 0; j < index; ++j)
				top += items_[j].separator
					       ? kPopupSeparatorHeightDip
					       : kPopupItemHeightDip;
			scrollDip_ = (std::clamp)(
				scrollDip_,
				top + kPopupItemHeightDip + kPopupPaddingDip - heightDip_,
				top - kPopupPaddingDip);
			scrollDip_ = (std::clamp)(
				scrollDip_,
				0.f,
				(std::max)(0.f, PopupMenuHeightDip(items_) - heightDip_));
			input_.mouseX = input_.mouseY = -1.f;
			InvalidateRect(hwnd_, nullptr, FALSE);
			return;
		}
	}
}

void PopupMenuWindow::RenderFrame()
{
	if (!hwnd_ || !visible_) return;
	anim_.BeginFrame(clock_.Tick());
	if (!d2d_.BeginFrame(hwnd_))
	{
		anim_.EndFrame();
		return;
	}
	d2d_.Clear(0, 0.f);
	UiContext   ui{d2d_, anim_, input_};
	const float openT = anim_.TweenFloat(
		AnimId::Make("popup.open", 0),
		closing_ ? 0.f : 1.f,
		0.12f,
		ease::OutCubic);
	if (openT < 0.999f)
	{
		auto opacity = d2d_.PushOpacity(openT);
		auto shift   = d2d_.PushTranslate(0.f, (1.f - openT) * -4.f);
		RenderPopupContents(
			ui,
			widthDip_,
			items_,
			keyboardIndex_,
			scrollDip_,
			heightDip_);
	}
	else
		RenderPopupContents(
			ui,
			widthDip_,
			items_,
			keyboardIndex_,
			scrollDip_,
			heightDip_);
	const UINT64 epoch = d2d_.epoch;
	d2d_.EndFrame();
	anim_.EndFrame();
	if (epoch != d2d_.epoch) InvalidateRect(hwnd_, nullptr, FALSE);
	if (closing_ && openT == 0.f)
	{
		closing_ = false;
		visible_ = false;
		KillTimer(hwnd_, 1);
		ShowWindow(hwnd_, SW_HIDE);
		if (onClose) onClose();
	}
	else if (anim_.HasActiveAnimations())
		SetTimer(hwnd_, 1, 16, nullptr);
	else
		KillTimer(hwnd_, 1);
}

void PopupMenuWindow::UpdateMouseInput(LPARAM lParam)
{
	const float scale = DpiScale();
	input_.mouseX     = static_cast<float>(GET_X_LPARAM(lParam)) / scale;
	input_.mouseY     = static_cast<float>(GET_Y_LPARAM(lParam)) / scale;
}

LRESULT CALLBACK PopupMenuWindow::StaticWndProc(
	HWND   hwnd,
	UINT   msg,
	WPARAM wParam,
	LPARAM lParam)
{
	if (msg == WM_NCCREATE)
	{
		auto *cs   = reinterpret_cast<const CREATESTRUCTW *>(lParam);
		auto *self = static_cast<PopupMenuWindow *>(cs->lpCreateParams);
		SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
		if (self) self->hwnd_ = hwnd;
	}
	auto *self = reinterpret_cast<PopupMenuWindow *>(GetWindowLongPtrW(
		hwnd,
		GWLP_USERDATA));
	if (self) return self->HandleMessage(hwnd, msg, wParam, lParam);
	return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT PopupMenuWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	if (closing_ && msg == WM_NCHITTEST) return HTTRANSPARENT;
	if (closing_ && (msg == WM_KEYDOWN || msg == WM_KEYUP || msg == WM_CHAR ||
		msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL || msg == WM_MOUSEMOVE ||
		msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP || msg == WM_LBUTTONDBLCLK ||
		msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP || msg == WM_RBUTTONDBLCLK ||
		msg == WM_MBUTTONDOWN || msg == WM_MBUTTONUP || msg == WM_MBUTTONDBLCLK))
		return 0;
	switch (msg)
	{
		case WM_CREATE:
		{
			// DONOTROUND: the surface is transparent and the card fill carries
			// its own radius. DWM rounding would clip at the fixed system radius
			// (~8px) and nest a second, mismatched corner curve over ours.
			const DWM_WINDOW_CORNER_PREFERENCE corners = DWMWCP_DONOTROUND;
			DwmSetWindowAttribute(
				hwnd,
				DWMWA_WINDOW_CORNER_PREFERENCE,
				&corners,
				sizeof(corners));
			if (FAILED(d2d_.InitIndependent(forceD2D10_, true))) return -1;
			// Adopt the real monitor DPI immediately: the device-independent
			// factories default to 96 and the first frame otherwise measures
			// text at the wrong scale (WM_DPICHANGED only fires on moves).
			d2d_.SetDpi(static_cast<float>(GetDpiForWindow(hwnd)));
		}
			return 0;

		case WM_ERASEBKGND:
			return 1;

		case WM_SIZE:
			d2d_.Resize(LOWORD(lParam), HIWORD(lParam));
			return 0;

		case WM_DPICHANGED:
			d2d_.SetDpi(static_cast<float>(HIWORD(wParam)));
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;

		case WM_ACTIVATE:
			if (LOWORD(wParam) == WA_INACTIVE && visible_)
				Hide();
			return 0;

		case WM_CANCELMODE:
			Hide();
			return 0;

		case WM_KEYDOWN:
			if (wParam == VK_ESCAPE)
			{
				Hide();
				return 0;
			}
			if (wParam == VK_UP || wParam == VK_DOWN)
			{
				MoveSelection(wParam == VK_UP ? -1 : 1);
				return 0;
			}
			if (wParam == VK_RETURN)
			{
				Select(keyboardIndex_);
				return 0;
			}

		case WM_MOUSEWHEEL:
			scrollDip_ = (std::clamp)(
				scrollDip_ - GET_WHEEL_DELTA_WPARAM(wParam) * (3.f * kPopupItemHeightDip /
					WHEEL_DELTA),
				0.f,
				(std::max)(0.f, PopupMenuHeightDip(items_) - heightDip_));
			keyboardIndex_ = -1;
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;

		case WM_MOUSEMOVE:
			UpdateMouseInput(lParam);
			keyboardIndex_ = -1;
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
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;

		case WM_LBUTTONDOWN:
			UpdateMouseInput(lParam);
			input_.pressX    = input_.mouseX;
			input_.pressY    = input_.mouseY;
			input_.mouseDown = true;
			SetCapture(hwnd);
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;

		case WM_LBUTTONUP:
			if (input_.mouseDown)
			{
				UpdateMouseInput(lParam);
				const int index   = ItemAt(input_.mouseX, input_.mouseY);
				const int pressed = ItemAt(input_.pressX, input_.pressY);
				input_.mouseDown  = false;
				if (GetCapture() == hwnd) ReleaseCapture();
				if (index >= 0 && index == pressed) Select(index);
			}
			return 0;

		case WM_CAPTURECHANGED:
			if (input_.mouseDown)
			{
				input_.mouseDown = false;
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;

		case WM_TIMER:
			if (wParam == 1) InvalidateRect(hwnd, nullptr, FALSE);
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


float TooltipWindow::DpiScale() const
{
	if (!hwnd_) return 1.f;
	UINT dpi = GetDpiForWindow(hwnd_);
	return static_cast<float>(dpi ? dpi : 96) / 96.f;
}

bool TooltipWindow::Create(HINSTANCE hInstance, bool forceD2D10)
{
	forceD2D10_ = forceD2D10;

	WNDCLASSEXW wc{sizeof(wc)};
	wc.style         = CS_HREDRAW | CS_VREDRAW;
	wc.lpfnWndProc   = StaticWndProc;
	wc.hInstance     = hInstance;
	wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
	wc.lpszClassName = L"UnderwayTooltipWnd";
	RegisterClassExW(&wc);

	DWORD exStyle = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE |
			WS_EX_TRANSPARENT;
	exStyle |= forceD2D10 ? WS_EX_LAYERED : WS_EX_NOREDIRECTIONBITMAP;

	hwnd_ = CreateWindowExW(
		exStyle,
		wc.lpszClassName,
		L"Underway Tooltip",
		WS_POPUP,
		0,
		0,
		8,
		8,
		nullptr,
		nullptr,
		hInstance,
		this);
	return hwnd_ != nullptr;
}

void TooltipWindow::Destroy()
{
	if (hwnd_)
	{
		DestroyWindow(hwnd_);
		hwnd_ = nullptr;
	}
}

void TooltipWindow::Show(std::wstring_view text, int centerXpx, int bottomYpx)
{
	if (!hwnd_ || text.empty()) return;
	text_     = TruncateTooltipText(d2d_, text, kTooltipMaxWidthDip - 24.f);
	widthDip_ = (std::min)(
		kTooltipMaxWidthDip,
		d2d_.MeasureTextWidth(text_, 12.5f, FontWeight::Medium) + 24.f);

	const float scale = DpiScale();
	const float bleed = 12.f;
	const int   w = static_cast<int>((widthDip_ + bleed * 2.f) * scale + 0.5f);
	const int   h = static_cast<int>((kTooltipHeightDip + bleed * 2.f) * scale + 0.5f);

	const int sw = GetSystemMetrics(SM_CXSCREEN);
	int       x  = centerXpx - w / 2;
	int       y  = bottomYpx - h;
	x            = (std::clamp)(x, 2, (std::max)(2, sw - w - 2));

	SetWindowPos(hwnd_, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
	d2d_.Resize(static_cast<UINT>((std::max)(1, w)), static_cast<UINT>((std::max)(1, h)));
	visible_ = true;
	ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
	InvalidateRect(hwnd_, nullptr, FALSE);
}

void TooltipWindow::ShowBelow(std::wstring_view text, int centerXpx, int topYpx)
{
	if (!hwnd_ || text.empty()) return;
	text_     = TruncateTooltipText(d2d_, text, kTooltipMaxWidthDip - 24.f);
	widthDip_ = (std::min)(
		kTooltipMaxWidthDip,
		d2d_.MeasureTextWidth(text_, 12.5f, FontWeight::Medium) + 24.f);

	const float scale = DpiScale();
	const float bleed = 12.f;
	const int   w = static_cast<int>((widthDip_ + bleed * 2.f) * scale + 0.5f);
	const int   h = static_cast<int>((kTooltipHeightDip + bleed * 2.f) * scale + 0.5f);

	const int sw = GetSystemMetrics(SM_CXSCREEN);
	const int sh = GetSystemMetrics(SM_CYSCREEN);
	int       x  = centerXpx - w / 2;
	int       y  = topYpx;
	x            = (std::clamp)(x, 2, (std::max)(2, sw - w - 2));
	y            = (std::clamp)(y, 2, (std::max)(2, sh - h - 2));

	SetWindowPos(hwnd_, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
	d2d_.Resize(static_cast<UINT>((std::max)(1, w)), static_cast<UINT>((std::max)(1, h)));
	visible_ = true;
	ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
	InvalidateRect(hwnd_, nullptr, FALSE);
}

void TooltipWindow::Hide()
{
	if (!hwnd_ || !visible_) return;
	visible_ = false;
	ShowWindow(hwnd_, SW_HIDE);
}

void TooltipWindow::RenderFrame()
{
	if (!hwnd_ || !visible_) return;

	const float dt = clock_.Tick();
	anim_.BeginFrame(dt);

	if (d2d_.BeginFrame(hwnd_))
	{
		d2d_.Clear(0, 0.f);
		auto      shift = d2d_.PushTranslate(12.f, 12.f);
		UiContext ui{d2d_, anim_, input_};
		RenderTooltipContents(ui, widthDip_, text_);

		UINT64 epoch = d2d_.epoch;
		d2d_.EndFrame();
		if (epoch != d2d_.epoch) InvalidateRect(hwnd_, nullptr, FALSE);
	}
	anim_.EndFrame();
}

LRESULT CALLBACK TooltipWindow::StaticWndProc(
	HWND   hwnd,
	UINT   msg,
	WPARAM wParam,
	LPARAM lParam)
{
	if (msg == WM_NCCREATE)
	{
		auto *cs   = reinterpret_cast<const CREATESTRUCTW *>(lParam);
		auto *self = static_cast<TooltipWindow *>(cs->lpCreateParams);
		SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
		if (self) self->hwnd_ = hwnd;
	}
	auto *self = reinterpret_cast<TooltipWindow *>(
		GetWindowLongPtrW(hwnd, GWLP_USERDATA));
	if (self) return self->HandleMessage(hwnd, msg, wParam, lParam);
	return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT TooltipWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	switch (msg)
	{
		case WM_CREATE:
			if (FAILED(d2d_.InitIndependent(forceD2D10_, true))) return -1;
			return 0;

		case WM_ERASEBKGND:
			return 1;

		case WM_MOUSEACTIVATE:
			return MA_NOACTIVATE;

		case WM_NCHITTEST:
			return HTTRANSPARENT;

		case WM_SIZE:
			d2d_.Resize(LOWORD(lParam), HIWORD(lParam));
			return 0;

		case WM_DPICHANGED:
			d2d_.SetDpi(static_cast<float>(HIWORD(wParam)));
			InvalidateRect(hwnd, nullptr, FALSE);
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
