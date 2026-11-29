module;
#include <Windows.h>
#include <d2d1.h>
#include <algorithm>
#include <string_view>

export module shell.ui;
import shell.layout;
import shell.color;
import shell.d2d;
import shell.anim;

// Official GNOME 48 / Libadwaita Dark palette tokens
// Ref: libadwaita (_defaults.scss) & gnome-shell-sass (_colors.scss, _panel.scss, _dash.scss)
export namespace Gnome
{
	inline constexpr unsigned kPanelBg      = 0x000000; // #panel background-color
	inline constexpr unsigned kOverviewBg   = 0x222226; // --window_bg_color (GNOME 48)
	inline constexpr unsigned kViewBg       = 0x1D1D20; // --view_bg_color
	inline constexpr unsigned kDashBg       = 0x2E2E32; // .dash-background (~8% white over #222226)
	inline constexpr unsigned kEntryBg      = 0x323236; // .search-entry background-color
	inline constexpr unsigned kEntryHoverBg = 0x3A3A3F; // .search-entry:hover

	inline constexpr unsigned kAccent       = 0x3584E4; // GNOME Blue 3 (focus ring)
	inline constexpr unsigned kFg           = 0xFFFFFF; // primary foreground
	inline constexpr unsigned kFgMuted      = 0x9A9996; // secondary / placeholder text
}

export struct UiInput
{
	float mouseX{-1.f}, mouseY{-1.f};
	bool  mouseDown{}, clicked{};
	float pressX{-1.f}, pressY{-1.f};

	bool IsHovered(Rect rect) const { return rect.Contains(mouseX, mouseY); }
	bool IsPressed(Rect rect) const { return IsHovered(rect) && mouseDown && rect.Contains(pressX, pressY); }
	bool IsClicked(Rect rect) const { return IsHovered(rect) && clicked && rect.Contains(pressX, pressY); }
};

// Lightweight shared context threaded through every widget — animation
// registry access without repeating the parameter triple everywhere.
export struct UiContext
{
	D2DContext&    d2d;
	Animator&      anim;
	const UiInput& input;
};

// GNOME hover/press emphasis curve — quick fade, never bouncy for opacity.
static constexpr float kHoverFadeSeconds  = 0.13f;
static constexpr float kFocusFadeSeconds  = 0.16f;
static constexpr float kPillFadeSeconds   = 0.12f;

// Crisp monochrome symbolic search icon (GNOME symbolic icon language)
export void DrawSymbolicSearch(D2DContext& d2d, float cx, float cy, float size, unsigned rgb, float alpha)
{
	float r  = size * 0.32f;
	float gx = cx - size * 0.10f;
	float gy = cy - size * 0.10f;
	d2d.DrawCircle(gx, gy, r, rgb, alpha, 1.5f);
	d2d.DrawLine(gx + r * 0.72f, gy + r * 0.72f, cx + size * 0.36f, cy + size * 0.36f, rgb, alpha, 1.7f);
}

// Shared hover/press white-overlay alpha driven by the animation registry:
// pressed overrides hovered, everything else tweens smoothly in and out.
static float OverlayAlpha(UiContext& ui, AnimId id, bool hovered, bool pressed, float hoverAlpha, float pressAlpha)
{
	float target = pressed ? pressAlpha : hovered ? hoverAlpha : 0.f;
	return ui.anim.TweenFloat(id, target, kHoverFadeSeconds, ease::OutCubic);
}

// #panel .panel-button (pill hover fades in/out, transparent at rest)
export bool PanelTextPill(UiContext& ui, Rect rect, std::wstring_view text)
{
	bool hovered = ui.input.IsHovered(rect);
	bool pressed = ui.input.IsPressed(rect);
	float radius = rect.h * 0.5f;

	float overlay = OverlayAlpha(ui, AnimId::Make("panel.textpill", 0), hovered, pressed, 0.14f, 0.22f);
	if (overlay > 0.003f)
		ui.d2d.FillRoundRect(rect, radius, 0xFFFFFF, overlay);

	ui.d2d.DrawLabel(rect.Inset(10.f, 0.f), text, 13.f, Gnome::kFg, 0.96f, TextAlign::Center, FontWeight::SemiBold);
	return ui.input.IsClicked(rect);
}

// GNOME 45+ Activities Workspace Pill Indicator (left side of #panel).
// The active capsule springs horizontally and stretches as it slides.
export bool PanelActivitiesIndicator(UiContext& ui, Rect rect, int activeIndex = 0, int count = 4)
{
	bool hovered = ui.input.IsHovered(rect);
	bool pressed = ui.input.IsPressed(rect);
	float radius = rect.h * 0.5f;

	float overlay = OverlayAlpha(ui, AnimId::Make("panel.activities", 0), hovered, pressed, 0.14f, 0.22f);
	if (overlay > 0.003f)
		ui.d2d.FillRoundRect(rect, radius, 0xFFFFFF, overlay);

	constexpr float kPillW = 16.f;
	constexpr float kDotD  = 5.f;
	constexpr float kGap   = 5.f;
	float totalW = kPillW + static_cast<float>((std::max)(0, count - 1)) * (kDotD + kGap);
	float cy     = rect.CenterY();
	float baseX  = rect.CenterX() - totalW * 0.5f;

	// X slot of every index (dots are kDotD wide, the active pill kPillW).
	auto slotX = [&](int i) {
		float x = baseX;
		for (int j = 0; j < i; ++j)
			x += (j == activeIndex ? kPillW : kDotD) + kGap;
		return x;
	};

	// Active capsule slides with a spring in both position and width.
	float targetX = slotX(activeIndex);
	float pillX   = ui.anim.SpringFloat(AnimId::Make("panel.activities.pillx", 0), targetX, SpringParams::Smooth());
	float pillW   = ui.anim.SpringFloat(AnimId::Make("panel.activities.pillw", 0), kPillW, SpringParams::Smooth());

	// Render dots first, then the capsule on top of its slot.
	for (int i = 0; i < count; ++i)
	{
		if (i == activeIndex) continue;
		float dx = slotX(i);
		ui.d2d.FillCircle(dx + kDotD * 0.5f, cy, kDotD * 0.5f, Gnome::kFg, 0.42f);
	}
	ui.d2d.FillRoundRect({pillX, cy - 2.5f, pillW, 5.f}, 2.5f, Gnome::kFg, 0.96f);
	return ui.input.IsClicked(rect);
}

// Monochrome symbolic search button on #panel
export bool PanelSearchButton(UiContext& ui, Rect rect)
{
	bool hovered = ui.input.IsHovered(rect);
	bool pressed = ui.input.IsPressed(rect);
	float radius = rect.h * 0.5f;

	float overlay = OverlayAlpha(ui, AnimId::Make("panel.search", 0), hovered, pressed, 0.14f, 0.22f);
	if (overlay > 0.003f)
		ui.d2d.FillRoundRect(rect, radius, 0xFFFFFF, overlay);

	DrawSymbolicSearch(ui.d2d, rect.CenterX(), rect.CenterY(), 14.f, Gnome::kFg, 0.92f);
	return ui.input.IsClicked(rect);
}

// Monochrome symbolic power button on right side of #panel (no red square)
export bool PanelPowerButton(UiContext& ui, Rect rect)
{
	bool hovered = ui.input.IsHovered(rect);
	bool pressed = ui.input.IsPressed(rect);
	float radius = rect.h * 0.5f;

	float overlay = OverlayAlpha(ui, AnimId::Make("panel.power", 0), hovered, pressed, 0.14f, 0.22f);
	if (overlay > 0.003f)
		ui.d2d.FillRoundRect(rect, radius, 0xFFFFFF, overlay);

	ui.d2d.DrawPowerGlyph(rect.CenterX(), rect.CenterY(), 14.f, Gnome::kFg, 0.92f, 1.6f);
	return ui.input.IsClicked(rect);
}

export constexpr float kSearchEntryTextOffset = 40.f;

// .search-entry (pill input, elevation shadow, gradient surface, focus ring tween)
export void DrawGnomeSearchEntry(UiContext& ui, Rect rect,
	std::wstring_view query, std::wstring_view preedit, bool focused)
{
	auto& d2d     = ui.d2d;
	bool  hovered = ui.input.IsHovered(rect);
	float radius  = rect.h * 0.5f;

	// Focus ring intensity tweens; elevation shadow strength follows it.
	float focusT  = ui.anim.TweenFloat(AnimId::Make("search.focus", 0), focused ? 1.f : 0.f, kFocusFadeSeconds, ease::OutCubic);
	float shadowK = 0.6f + 0.4f * focusT;
	d2d.DrawElevation(rect, radius, Elevation::Subtle, shadowK);

	// Background: subtle vertical gradient brightened slightly on hover, the
	// tint itself animated through the color tween.
	Color base    = Color::Lerp(Color::FromHex(Gnome::kEntryBg), Color::FromHex(Gnome::kEntryHoverBg), hovered ? 1.f : 0.f);
	Color bgTween = ui.anim.TweenColor(AnimId::Make("search.bg", 0), base, kHoverFadeSeconds, ease::OutCubic);
	LinearGradient bg = LinearGradient::Vertical(bgTween.MulAlpha(1.f), bgTween.MulAlpha(1.f));
	// Slight top-bright sheen: same hue family, +-6% lightness.
	Color top    = bgTween;
	top.r = (std::min)(1.f, top.r * 1.07f);
	top.g = (std::min)(1.f, top.g * 1.07f);
	top.b = (std::min)(1.f, top.b * 1.07f);
	bg = LinearGradient::Vertical(top, bgTween);
	d2d.FillRoundRect(rect, radius, Paint{bg});

	if (focusT > 0.003f)
		d2d.DrawRoundRect(rect.Inset(1.f), radius - 1.f, Color::FromHex(Gnome::kAccent, focusT), 2.f);

	Rect inner   = rect.Inset(14.f, 0.f);
	Rect iconBox = inner.TakeLeft(18.f, 8.f);
	DrawSymbolicSearch(d2d, iconBox.CenterX(), iconBox.CenterY(), 15.f,
		focused ? Gnome::kFg : Gnome::kFgMuted, focused ? 0.92f : 0.85f);

	if (query.empty() && preedit.empty())
	{
		d2d.DrawLabel(inner, L"Type to search", 13.5f, Gnome::kFgMuted, 0.95f,
			TextAlign::Left, FontWeight::Regular);
	}
	else
	{
		d2d.DrawLabel(inner, query, 13.5f, Gnome::kFg, 0.96f,
			TextAlign::Left, FontWeight::Regular);
		float queryWidth = d2d.MeasureTextWidth(query, 13.5f);
		Rect composition = inner;
		composition.x += queryWidth;
		composition.w = (std::max)(0.f, composition.w - queryWidth);
		if (!preedit.empty() && composition.w > 0.f)
		{
			d2d.DrawLabel(composition, preedit, 13.5f, Gnome::kFg, 0.96f, TextAlign::Left, FontWeight::Regular);
			float width = (std::min)(composition.w, d2d.MeasureTextWidth(preedit, 13.5f));
			d2d.DrawLine(composition.x, composition.CenterY() + 9.f, composition.x + width, composition.CenterY() + 9.f, Gnome::kAccent, 1.f, 1.5f);
		}
	}
}

// .overview-tile in GNOME App Grid: hover/press background tween plus a
// springy micro-lift+scale on the icon. `appIndex` is the STABLE application
// identity (not the visible slot) so search filtering animates layout reflow.
export bool OverviewAppTile(UiContext& ui, Rect targetRect, int appIndex,
	std::wstring_view exePath, std::wstring_view label)
{
	auto& d2d = ui.d2d;

	// The tile rect itself springs towards its layout target, so filtering
	// the grid reflows tiles instead of teleporting them.
	Rect rect = ui.anim.SpringRect(AnimId::Make("grid.rect", appIndex), targetRect, SpringParams::Smooth());
	// Tiles narrower than a third of their target are effectively flying in —
	// hit-testing against them feels broken, so use the target for input.
	bool hovered = ui.input.IsHovered(targetRect);
	bool pressed = ui.input.IsPressed(targetRect);

	float overlay = OverlayAlpha(ui, AnimId::Make("tile.overlay", appIndex), hovered, pressed, 0.10f, 0.16f);
	if (overlay > 0.003f)
		d2d.FillRoundRect(rect, 24.f, 0xFFFFFF, overlay);

	Rect inner     = rect.Inset(10.f, 12.f);
	Rect iconSlot  = inner.TakeTop(68.f, 6.f);
	Rect labelRect = inner;
	Rect iconBox   = iconSlot.Center(64.f, 64.f);

	float scaleT = ui.anim.SpringFloat(AnimId::Make("tile.scale", appIndex),
		pressed ? 0.92f : hovered ? 1.06f : 1.f, SpringParams::Snappy());
	float liftT  = ui.anim.TweenFloat(AnimId::Make("tile.lift", appIndex), hovered && !pressed ? 1.f : 0.f, kHoverFadeSeconds, ease::OutCubic);
	{
		float cx = iconBox.CenterX(), cy = iconBox.CenterY();
		auto  xf = d2d.PushScale(scaleT, scaleT, cx, cy);
		auto  tl = d2d.PushTranslate(0.f, -2.5f * liftT);
		if (!d2d.DrawExeIcon(iconBox, exePath))
		{
			// Flat Adwaita monochrome fallback if an executable has no icon
			d2d.FillRoundRect(iconBox, 12.f, 0x38383E, 1.f);
			d2d.DrawLabel(iconBox, label.substr(0, 1), 22.f, Gnome::kFg, 0.88f,
				TextAlign::Center, FontWeight::SemiBold);
		}
	}

	d2d.DrawLabel(labelRect.Offset(0.f, 1.f), label, 13.f, 0x000000, 0.48f, TextAlign::Center, FontWeight::Medium);
	d2d.DrawLabel(labelRect, label, 13.f, Gnome::kFg, 0.96f, TextAlign::Center, FontWeight::Medium);
	return ui.input.IsClicked(targetRect);
}

// #dash .overview-tile: upstream gnome-shell resets the tile itself and draws
// the state fill on the NESTED .overview-icon — a snug tile hugging the icon
// with %tile padding (6px) and a 16px radius, not the full click-target rect.
// The fill is lighten(dash-bg, 7%/9%) per the flat button mixin, blended here
// over the dock surface so the tile reads as a solid state tint.
export bool DashAppIcon(UiContext& ui, Rect rect, int index,
	std::wstring_view exePath, std::wstring_view fallbackLabel, bool isRunning = false)
{
	auto& d2d     = ui.d2d;
	bool  hovered = ui.input.IsHovered(rect);
	bool  pressed = ui.input.IsPressed(rect);

	// Snug visual tile: icon (48) + %tile padding (6) on every side. Upstream
	// dash.js keeps icons at the 64px base size whenever height allows — the
	// 48 tier matches our 72px pill proportions.
	Rect iconBox = rect.Center(48.f, 48.f);
	Rect snug    = iconBox.Expand(6.f);

	// lighten() of the ~#353539 dock surface: hover +7% ≈ 0.085 white over,
	// active +9% ≈ 0.11 — alpha-modulated equivalents of the sass flat states.
	float overlay = OverlayAlpha(ui, AnimId::Make("dash.overlay", index), hovered, pressed, 0.085f, 0.11f);
	if (overlay > 0.003f)
		d2d.FillRoundRect(snug, 13.f, 0xFFFFFF, overlay);

	// Feedback is the tint; press keeps only a gentle squash, no positional
	// travel — upstream dash icons don't translate or magnify on hover.
	float scaleT = ui.anim.SpringFloat(AnimId::Make("dash.scale", index),
		pressed ? 0.95f : 1.f, SpringParams::Snappy());
	{
		float cx = iconBox.CenterX(), cy = iconBox.CenterY();
		auto  xf = d2d.PushScale(scaleT, scaleT, cx, cy);

		if (!d2d.DrawExeIcon(iconBox, exePath))
		{
			d2d.FillRoundRect(iconBox, 10.f, 0x3A3A40, 1.f);
			d2d.DrawLabel(iconBox, fallbackLabel.substr(0, 1), 18.f, Gnome::kFg, 0.90f,
				TextAlign::Center, FontWeight::SemiBold);
		}
	}

	// GNOME-style running indicator dot tucked along the bottom edge of the tile
	float runT = ui.anim.TweenFloat(AnimId::Make("dash.running", index), isRunning ? 1.f : 0.f, kPillFadeSeconds, ease::OutCubic);
	if (runT > 0.01f)
		d2d.FillCircle(rect.CenterX(), rect.Bottom() - 2.f, 2.2f * runT, Gnome::kFg, 0.92f * runT);

	return ui.input.IsClicked(rect);
}

// #dash rightmost symbolic button: same snug-tile treatment around the glyph.
export bool DashPowerButton(UiContext& ui, Rect rect)
{
	auto& d2d     = ui.d2d;
	bool  hovered = ui.input.IsHovered(rect);
	bool  pressed = ui.input.IsPressed(rect);

	// Snug radius scaled down from the 16px reference: at these dimensions a
	// full 16 reads as a squircle pill instead of a rounded tile.
	Rect snug = rect.Center(56.f, 56.f);

	float overlay = OverlayAlpha(ui, AnimId::Make("dash.power", 0), hovered, pressed, 0.085f, 0.11f);
	if (overlay > 0.003f)
		d2d.FillRoundRect(snug, 13.f, 0xFFFFFF, overlay);

	d2d.DrawPowerGlyph(rect.CenterX(), rect.CenterY(), 26.f, Gnome::kFg, 0.88f, 1.9f);
	return ui.input.IsClicked(rect);
}

// #dash container surface: dock elevation shadow, vertical gradient fill and
// a 1px top highlight drawn as a horizontal-fading line.
export void DrawDashSurface(UiContext& ui, Rect rect)
{
	auto& d2d = ui.d2d;

	d2d.DrawElevation(rect, 24.f, Elevation::Dock);

	Color top = Color::FromHex(0x36363B);
	Color bot = Color::FromHex(Gnome::kDashBg);
	d2d.FillRoundRect(rect, 24.f, Paint{LinearGradient::Vertical(top, bot)});

	// Hairline highlight across the upper edge, fading out towards the sides.
	LinearGradient hi{};
	hi.x0 = 0.f; hi.y0 = 0.f; hi.x1 = 1.f; hi.y1 = 0.f;
	hi.stops = {
		{0.0f,  Color::FromHex(0xFFFFFF, 0.00f)},
		{0.5f,  Color::FromHex(0xFFFFFF, 0.14f)},
		{1.0f,  Color::FromHex(0xFFFFFF, 0.00f)},
	};
	Rect line{rect.x + 20.f, rect.y + 0.5f, rect.w - 40.f, 1.f};
	d2d.FillRect(line, Paint{hi});
}

export constexpr float kSpotlightTextOffset = 52.f;

// Spotlight search header bar (large input row with bottom divider)
export void DrawSpotlightSearchBar(UiContext& ui, Rect rect,
	std::wstring_view query, std::wstring_view preedit)
{
	auto& d2d   = ui.d2d;
	Rect  inner = rect.Inset(12.f, 0.f);
	Rect  icon  = inner.TakeLeft(20.f, 12.f);
	DrawSymbolicSearch(d2d, icon.CenterX(), icon.CenterY(), 18.f, Gnome::kFg, 0.90f);

	constexpr float kFontSize = 16.5f;
	if (query.empty() && preedit.empty())
	{
		d2d.DrawLabel(inner, L"Search apps and windows...", kFontSize, Gnome::kFgMuted, 0.88f,
			TextAlign::Left, FontWeight::Regular);
	}
	else
	{
		d2d.DrawLabel(inner, query, kFontSize, Gnome::kFg, 0.98f,
			TextAlign::Left, FontWeight::Regular);
		float queryW = d2d.MeasureTextWidth(query, kFontSize);
		Rect  comp   = inner;
		comp.x += queryW;
		comp.w = (std::max)(0.f, comp.w - queryW);
		if (!preedit.empty() && comp.w > 0.f)
		{
			d2d.DrawLabel(comp, preedit, kFontSize, Gnome::kFg, 0.98f, TextAlign::Left, FontWeight::Regular);
			float pw = (std::min)(comp.w, d2d.MeasureTextWidth(preedit, kFontSize));
			d2d.DrawLine(comp.x, comp.CenterY() + 11.f, comp.x + pw, comp.CenterY() + 11.f, Gnome::kAccent, 1.f, 1.6f);
		}
	}

	Rect divider{rect.x + 6.f, rect.Bottom() - 1.f, (std::max)(0.f, rect.w - 12.f), 1.f};
	d2d.FillRect(divider, 0xFFFFFF, 0.08f);
}

// One row inside the Spotlight results list
export bool SpotlightResultRow(UiContext& ui, Rect rect, int rowIndex,
	std::wstring_view iconPath, int iconIndex, std::wstring_view fallbackExe,
	std::wstring_view title, std::wstring_view subtitle, std::wstring_view badge,
	bool selected, bool isRunning)
{
	auto& d2d     = ui.d2d;
	bool  hovered = ui.input.IsHovered(rect);
	bool  pressed = ui.input.IsPressed(rect);

	if (selected)
	{
		d2d.FillRoundRect(rect, 10.f, Gnome::kAccent, pressed ? 0.34f : 0.25f);
		d2d.DrawRoundRect(rect.Inset(0.5f), 9.5f, Gnome::kAccent, 0.55f, 1.f);
	}
	else
	{
		float overlay = OverlayAlpha(ui, AnimId::Make("spot.row", rowIndex), hovered, pressed, 0.08f, 0.14f);
		if (overlay > 0.003f)
			d2d.FillRoundRect(rect, 10.f, 0xFFFFFF, overlay);
	}

	Rect inner   = rect.Inset(10.f, 6.f);
	Rect iconBox = inner.TakeLeft(32.f, 12.f).Center(30.f, 30.f);
	if (!d2d.DrawExeIcon(iconBox, iconPath, 1.f, iconIndex))
	{
		if (fallbackExe == iconPath || fallbackExe.empty() || !d2d.DrawExeIcon(iconBox, fallbackExe, 1.f, 0))
		{
			d2d.FillRoundRect(iconBox, 7.f, 0x383840, 1.f);
			if (!title.empty())
			{
				d2d.DrawLabel(iconBox, title.substr(0, 1), 14.f, Gnome::kFg, 0.90f,
					TextAlign::Center, FontWeight::SemiBold);
			}
		}
	}

	if (isRunning)
		d2d.FillCircle(iconBox.Right() - 2.f, iconBox.Bottom() - 2.f, 3.5f, 0x57E389, 0.95f);

	if (!badge.empty())
	{
		Rect badgeRect = inner.TakeRight(82.f, 8.f);
		d2d.DrawLabel(badgeRect, badge, 11.5f,
			selected ? Gnome::kFg : Gnome::kFgMuted, selected ? 0.86f : 0.72f,
			TextAlign::Right, FontWeight::Medium);
	}

	if (subtitle.empty())
	{
		d2d.DrawLabel(inner, title, 14.f, Gnome::kFg, 0.96f, TextAlign::Left, FontWeight::Medium);
	}
	else
	{
		Rect titleRect = inner.TakeTop(20.f, 0.f);
		d2d.DrawLabel(titleRect, title, 13.8f, Gnome::kFg, 0.96f, TextAlign::Left, FontWeight::Medium);
		d2d.DrawLabel(inner, subtitle, 11.2f, Gnome::kFgMuted, 0.85f, TextAlign::Left, FontWeight::Regular);
	}

	return ui.input.IsClicked(rect);
}
