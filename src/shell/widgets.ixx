module;
#include <Windows.h>
#include <d2d1.h>
#include <algorithm>
#include <string_view>

export module shell.ui;
import shell.layout;
import shell.d2d;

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

// Crisp monochrome symbolic search icon (GNOME symbolic icon language)
export void DrawSymbolicSearch(D2DContext& d2d, float cx, float cy, float size, unsigned rgb, float alpha)
{
	float r  = size * 0.32f;
	float gx = cx - size * 0.10f;
	float gy = cy - size * 0.10f;
	d2d.DrawCircle(gx, gy, r, rgb, alpha, 1.5f);
	d2d.DrawLine(gx + r * 0.72f, gy + r * 0.72f, cx + size * 0.36f, cy + size * 0.36f, rgb, alpha, 1.7f);
}

// #panel .panel-button (pill hover, transparent at rest)
export bool PanelTextPill(D2DContext& d2d, const UiInput& input, Rect rect, std::wstring_view text)
{
	bool hovered = input.IsHovered(rect);
	bool pressed = input.IsPressed(rect);
	float radius = rect.h * 0.5f;

	if (pressed)
		d2d.FillRoundRect(rect, radius, 0xFFFFFF, 0.22f);
	else if (hovered)
		d2d.FillRoundRect(rect, radius, 0xFFFFFF, 0.14f);

	d2d.DrawLabel(rect.Inset(10.f, 0.f), text, 13.f, Gnome::kFg, 0.96f, TextAlign::Center, FontWeight::SemiBold);
	return input.IsClicked(rect);
}

// GNOME 45+ Activities Workspace Pill Indicator (left side of #panel)
export bool PanelActivitiesIndicator(D2DContext& d2d, const UiInput& input, Rect rect, int activeIndex = 0, int count = 4)
{
	bool hovered = input.IsHovered(rect);
	bool pressed = input.IsPressed(rect);
	float radius = rect.h * 0.5f;

	if (pressed)
		d2d.FillRoundRect(rect, radius, 0xFFFFFF, 0.22f);
	else if (hovered)
		d2d.FillRoundRect(rect, radius, 0xFFFFFF, 0.14f);

	constexpr float kPillW = 16.f;
	constexpr float kDotD  = 5.f;
	constexpr float kGap   = 5.f;
	float totalW = kPillW + static_cast<float>((std::max)(0, count - 1)) * (kDotD + kGap);
	float cy     = rect.CenterY();
	float x      = rect.CenterX() - totalW * 0.5f;

	for (int i = 0; i < count; ++i)
	{
		if (i == activeIndex)
		{
			d2d.FillRoundRect({x, cy - 2.5f, kPillW, 5.f}, 2.5f, Gnome::kFg, 0.96f);
			x += kPillW + kGap;
		}
		else
		{
			d2d.FillCircle(x + kDotD * 0.5f, cy, kDotD * 0.5f, Gnome::kFg, 0.42f);
			x += kDotD + kGap;
		}
	}
	return input.IsClicked(rect);
}

// Monochrome symbolic power button on right side of #panel (no red square)
export bool PanelPowerButton(D2DContext& d2d, const UiInput& input, Rect rect)
{
	bool hovered = input.IsHovered(rect);
	bool pressed = input.IsPressed(rect);
	float radius = rect.h * 0.5f;

	if (pressed)
		d2d.FillRoundRect(rect, radius, 0xFFFFFF, 0.22f);
	else if (hovered)
		d2d.FillRoundRect(rect, radius, 0xFFFFFF, 0.14f);

	d2d.DrawPowerGlyph(rect.CenterX(), rect.CenterY(), 14.f, Gnome::kFg, 0.92f, 1.6f);
	return input.IsClicked(rect);
}

export constexpr float kSearchEntryTextOffset = 40.f;

// .search-entry (pill input, flat surface, Adwaita Blue focus border only when active)
export void DrawGnomeSearchEntry(D2DContext& d2d, const UiInput& input, Rect rect,
	std::wstring_view query, std::wstring_view preedit, bool focused)
{
	bool hovered = input.IsHovered(rect);
	float radius = rect.h * 0.5f;

	d2d.FillRoundRect(rect, radius, hovered ? Gnome::kEntryHoverBg : Gnome::kEntryBg, 1.f);
	if (focused)
		d2d.DrawRoundRect(rect.Inset(1.f), radius - 1.f, Gnome::kAccent, 1.f, 2.f);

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

// .overview-tile in GNOME App Grid: transparent at rest, subtle translucent rounded tile on hover
export bool OverviewAppTile(D2DContext& d2d, const UiInput& input, Rect rect,
	std::wstring_view exePath, std::wstring_view label)
{
	bool hovered = input.IsHovered(rect);
	bool pressed = input.IsPressed(rect);

	if (pressed)
		d2d.FillRoundRect(rect, 18.f, 0xFFFFFF, 0.16f);
	else if (hovered)
		d2d.FillRoundRect(rect, 18.f, 0xFFFFFF, 0.10f);

	Rect inner   = rect.Inset(10.f, 12.f);
	Rect iconBox = inner.TakeTop(68.f, 8.f).Center(54.f, 54.f);
	if (!d2d.DrawExeIcon(iconBox, exePath))
	{
		// Flat Adwaita monochrome fallback if an executable has no icon
		d2d.FillRoundRect(iconBox, 12.f, 0x38383E, 1.f);
		d2d.DrawLabel(iconBox, label.substr(0, 1), 22.f, Gnome::kFg, 0.88f,
			TextAlign::Center, FontWeight::SemiBold);
	}

	d2d.DrawLabel(inner.Offset(0.f, 1.f), label, 13.f, 0x000000, 0.48f, TextAlign::Center, FontWeight::Medium);
	d2d.DrawLabel(inner, label, 13.f, Gnome::kFg, 0.96f, TextAlign::Center, FontWeight::Medium);
	return input.IsClicked(rect);
}

// #dash .overview-tile for app icons (transparent rest, subtle hover, zero borders)
export bool DashAppIcon(D2DContext& d2d, const UiInput& input, Rect rect,
	std::wstring_view exePath, std::wstring_view fallbackLabel)
{
	bool hovered = input.IsHovered(rect);
	bool pressed = input.IsPressed(rect);

	if (pressed)
		d2d.FillRoundRect(rect, 14.f, 0xFFFFFF, 0.18f);
	else if (hovered)
		d2d.FillRoundRect(rect, 14.f, 0xFFFFFF, 0.11f);

	Rect iconBox = rect.Center(40.f, 40.f);
	if (!d2d.DrawExeIcon(iconBox, exePath))
	{
		d2d.FillRoundRect(iconBox, 10.f, 0x3A3A40, 1.f);
		d2d.DrawLabel(iconBox, fallbackLabel.substr(0, 1), 18.f, Gnome::kFg, 0.90f,
			TextAlign::Center, FontWeight::SemiBold);
	}
	return input.IsClicked(rect);
}

// #dash rightmost symbolic button (plain monochrome icon, zero colored box)
export bool DashPowerButton(D2DContext& d2d, const UiInput& input, Rect rect)
{
	bool hovered = input.IsHovered(rect);
	bool pressed = input.IsPressed(rect);

	if (pressed)
		d2d.FillRoundRect(rect, 14.f, 0xFFFFFF, 0.18f);
	else if (hovered)
		d2d.FillRoundRect(rect, 14.f, 0xFFFFFF, 0.11f);

	d2d.DrawPowerGlyph(rect.CenterX(), rect.CenterY(), 22.f, Gnome::kFg, 0.88f, 1.9f);
	return input.IsClicked(rect);
}
