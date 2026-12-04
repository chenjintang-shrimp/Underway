module;
#include <Windows.h>
#include <d2d1.h>
#include <algorithm>
#include <string_view>

export module shell.ui_core;
import shell.layout;
import shell.color;
import shell.d2d;
import shell.anim;

// ---------------------------------------------------------------------------
// shell.ui_core — system-free rendering foundation shared by every binary in
// the Underway family. Nothing here may depend on WASAPI/WMI/Win32 services:
// UnderwayFiles (and any future satellite) must be able to import this module
// without dragging the shell's system instrumentation chain along.
// ---------------------------------------------------------------------------

// Official GNOME 48 / Libadwaita Dark palette tokens
// Ref: libadwaita (_defaults.scss) & gnome-shell-sass (_colors.scss, _panel.scss, _dash.scss)
export namespace Gnome
{
	inline constexpr unsigned kPanelBg      = 0x000000; // #panel background-color
	inline constexpr unsigned kOverviewBg   = 0x222226; // --window_bg_color (GNOME 48)
	inline constexpr unsigned kViewBg       = 0x1D1D20; // --view_bg_color
	inline constexpr unsigned kDashBg       = 0x2E2E32;
	// .dash-background (~8% white over #222226)
	inline constexpr unsigned kEntryBg      = 0x323236; // .search-entry background-color
	inline constexpr unsigned kEntryHoverBg = 0x3A3A3F; // .search-entry:hover

	inline constexpr unsigned kPopoverBg = 0x36363A;
	// panel popover/menu surface ($bg_color dark)
	inline constexpr unsigned kAccent    = 0x3584E4; // GNOME Blue 3 (focus ring)
	inline constexpr unsigned kFg        = 0xFFFFFF; // primary foreground
	inline constexpr unsigned kFgMuted   = 0x9A9996; // secondary / placeholder text

	// Underway Files family tokens (docs/underway-files-design.md §3).
	inline constexpr unsigned kSidebarBg       = 0x252529;
	// Libadwaita NavigationSplitView sidebar
	inline constexpr unsigned kSidebarHeaderBg = 0x28282D; // sidebar header strip
	inline constexpr unsigned kTabBarBg        = 0x1F1F23; // compact tab bar
	inline constexpr unsigned kControlBg       = 0x303036; // capsule control rest
	inline constexpr unsigned kSurfaceCardBg   = 0x26262C; // popover/menu/card surface
	inline constexpr unsigned kDanger          = 0xF66151; // destructive red
	inline constexpr unsigned kWarning         = 0xE5A50A; // near-full amber
}

export struct UiInput
{
	float mouseX{-1.f}, mouseY{-1.f};
	bool  mouseDown{},  clicked{};
	float pressX{-1.f}, pressY{-1.f};

	bool IsHovered(Rect rect) const
	{
		return rect.Contains(mouseX, mouseY);
	}

	bool IsPressed(Rect rect) const
	{
		return IsHovered(rect) && mouseDown && rect.Contains(pressX, pressY);
	}

	bool IsClicked(Rect rect) const
	{
		return IsHovered(rect) && clicked && rect.Contains(pressX, pressY);
	}
};

// Lightweight shared context threaded through every widget — animation
// registry access without repeating the parameter triple everywhere.
export struct UiContext
{
	D2DContext &   d2d;
	Animator &     anim;
	const UiInput &input;
};

// GNOME hover/press emphasis curve — quick fade, never bouncy for opacity.
// Hover-in is asymmetric: the highlight must read as instant feedback under
// the cursor (slow-in reads as lag), while the fade-out may trail longer.
export constexpr float kHoverFadeSeconds    = 0.13f;
export constexpr float kHoverFadeInSeconds  = 0.065f;
export constexpr float kHoverFadeOutSeconds = 0.14f;
export constexpr float kFocusFadeSeconds    = 0.16f;
export constexpr float kPillFadeSeconds     = 0.12f;

// Crisp monochrome symbolic search icon (GNOME symbolic icon language)
export void DrawSymbolicSearch(
	D2DContext &d2d,
	float       cx,
	float       cy,
	float       size,
	unsigned    rgb,
	float       alpha)
{
	float r  = size * 0.32f;
	float gx = cx - size * 0.10f;
	float gy = cy - size * 0.10f;
	d2d.DrawCircle(gx, gy, r, rgb, alpha, 1.5f);
	d2d.DrawLine(
		gx + r * 0.72f,
		gy + r * 0.72f,
		cx + size * 0.36f,
		cy + size * 0.36f,
		rgb,
		alpha,
		1.7f);
}

// Shared hover/press white-overlay alpha driven by the animation registry:
// pressed overrides hovered, everything else tweens smoothly in and out.
// The fade-in is shorter than the fade-out — a highlight that lags the
// cursor reads as broken even at 130ms, a trailing fade-out reads as polish.
export inline float OverlayAlpha(
	UiContext &ui,
	AnimId     id,
	bool       hovered,
	bool       pressed,
	float      hoverAlpha,
	float      pressAlpha)
{
	float       target  = pressed ? pressAlpha : hovered ? hoverAlpha : 0.f;
	// Direction-aware duration: rising (feedback appearing) is fast,
	// falling (feedback trailing off) keeps the classic GNOME tail.
	const float current = ui.anim.TweenFloat(
		id,
		target,
		target > 0.f ? kHoverFadeInSeconds : kHoverFadeOutSeconds,
		ease::OutCubic);
	return current;
}
