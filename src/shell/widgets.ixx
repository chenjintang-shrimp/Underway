module;
#include <Windows.h>
#include <d2d1.h>
#include <algorithm>
#include <functional>
#include <string_view>

export module shell.ui;
import shell.layout;
import shell.color;
import shell.d2d;
import shell.anim;
export import shell.ui_core;
import shell.sys_status;

// #panel .panel-button (pill hover fades in/out, transparent at rest)
export bool PanelTextPill(UiContext &ui, Rect rect, std::wstring_view text)
{
	bool  hovered = ui.input.IsHovered(rect);
	bool  pressed = ui.input.IsPressed(rect);
	float radius  = rect.h * 0.5f;

	float overlay = OverlayAlpha(
		ui,
		AnimId::Make("panel.textpill", 0),
		hovered,
		pressed,
		0.14f,
		0.22f);
	if (overlay > 0.003f)
		ui.d2d.FillRoundRect(rect, radius, 0xFFFFFF, overlay);

	ui.d2d.DrawLabel(
		rect.Inset(10.f, 0.f),
		text,
		13.f,
		Gnome::kFg,
		0.96f,
		TextAlign::Center,
		FontWeight::SemiBold);
	return ui.input.IsClicked(rect);
}

// GNOME 45+ Activities Workspace Pill Indicator (left side of #panel).
// The active capsule springs horizontally and stretches as it slides.
export bool PanelActivitiesIndicator(
	UiContext &ui,
	Rect       rect,
	int        activeIndex = 0,
	int        count       = 4)
{
	bool  hovered = ui.input.IsHovered(rect);
	bool  pressed = ui.input.IsPressed(rect);
	float radius  = rect.h * 0.5f;

	float overlay = OverlayAlpha(
		ui,
		AnimId::Make("panel.activities", 0),
		hovered,
		pressed,
		0.14f,
		0.22f);
	if (overlay > 0.003f)
		ui.d2d.FillRoundRect(rect, radius, 0xFFFFFF, overlay);

	constexpr float kPillW = 16.f;
	constexpr float kDotD = 5.f;
	constexpr float kGap = 5.f;
	float totalW = kPillW + static_cast<float>((std::max)(0, count - 1)) * (kDotD + kGap);
	float cy = rect.CenterY();
	float baseX = rect.CenterX() - totalW * 0.5f;

	// X slot of every index (dots are kDotD wide, the active pill kPillW).
	auto slotX = [&](int i)
	{
		float x = baseX;
		for (int j = 0; j < i; ++j)
			x += (j == activeIndex ? kPillW : kDotD) + kGap;
		return x;
	};

	// Active capsule slides with a spring in both position and width.
	float targetX = slotX(activeIndex);
	float pillX   = ui.anim.SpringFloat(
		AnimId::Make("panel.activities.pillx", 0),
		targetX,
		SpringParams::Smooth());
	float pillW = ui.anim.SpringFloat(
		AnimId::Make("panel.activities.pillw", 0),
		kPillW,
		SpringParams::Smooth());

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
export bool PanelSearchButton(UiContext &ui, Rect rect)
{
	bool  hovered = ui.input.IsHovered(rect);
	bool  pressed = ui.input.IsPressed(rect);
	float radius  = rect.h * 0.5f;

	float overlay = OverlayAlpha(
		ui,
		AnimId::Make("panel.search", 0),
		hovered,
		pressed,
		0.14f,
		0.22f);
	if (overlay > 0.003f)
		ui.d2d.FillRoundRect(rect, radius, 0xFFFFFF, overlay);

	DrawSymbolicSearch(ui.d2d, rect.CenterX(), rect.CenterY(), 14.f, Gnome::kFg, 0.92f);
	return ui.input.IsClicked(rect);
}


// IME indicator pill (中 / EN) on the right of #panel — visually identical
// to PanelTextPill but identity-keyed so its hover animation never clashes.
// While its dropdown menu is open the pill wears the same persistent active
// wash the status capsule wears under Quick Settings.
export bool PanelImePill(
	UiContext &       ui,
	Rect              rect,
	std::wstring_view label,
	bool              menuOpen = false)
{
	bool  hovered = ui.input.IsHovered(rect);
	bool  pressed = ui.input.IsPressed(rect);
	float radius  = rect.h * 0.5f;

	float overlay = menuOpen
		                ? (hovered ? 0.30f : 0.26f)
		                : OverlayAlpha(
			                ui,
			                AnimId::Make("panel.ime", 0),
			                hovered,
			                pressed,
			                0.14f,
			                0.22f);
	if (overlay > 0.003f)
		ui.d2d.FillRoundRect(rect, radius, 0xFFFFFF, overlay);

	ui.d2d.DrawLabel(
		rect.Inset(6.f, 0.f),
		label,
		13.f,
		Gnome::kFg,
		0.96f,
		TextAlign::Center,
		FontWeight::SemiBold);
	return ui.input.IsClicked(rect);
}

// One inline tray icon on #panel: a 24×24 circular pill whose hover/press
// wash is keyed by the icon's identity hash, with the 16×16 icon bitmap
// centered. A null bitmap falls back to the muted dot glyph (icons whose
// rasterization failed upstream still answer clicks).
export bool PanelTrayIconButton(UiContext &ui, Rect rect, AnimId id, ID2D1Bitmap *bmp)
{
	bool  hovered = ui.input.IsHovered(rect);
	bool  pressed = ui.input.IsPressed(rect);
	float radius  = rect.h * 0.5f;

	float overlay = OverlayAlpha(ui, id, hovered, pressed, 0.14f, 0.22f);
	if (overlay > 0.003f)
		ui.d2d.FillRoundRect(rect, radius, 0xFFFFFF, overlay);

	if (bmp)
	{
		ui.d2d.DrawBitmap(
			Rect{rect.x + 4.f, rect.y + 4.f, rect.w - 8.f, rect.h - 8.f},
			bmp);
	}
	else
	{
		ui.d2d.FillRoundRect(
			Rect{rect.CenterX() - 5.f, rect.CenterY() - 5.f, 10.f, 10.f},
			5.f,
			Gnome::kFg,
			0.38f);
	}
	return ui.input.IsClicked(rect);
}

// The overflow chevron at the strip's left end: 8×5 DIP monochrome GNOME
// chevron — ⌄ collapsed, ⌃ while the popover is open — inside the same
// circular pill, with a persistent active wash while open.
export bool PanelTrayOverflowButton(UiContext &ui, Rect rect, bool open)
{
	bool  hovered = ui.input.IsHovered(rect);
	bool  pressed = ui.input.IsPressed(rect);
	float radius  = rect.h * 0.5f;

	float overlay = open
		                ? (hovered ? 0.30f : 0.24f)
		                : OverlayAlpha(
			                ui,
			                AnimId::Make("panel.trayoverflow", 0),
			                hovered,
			                pressed,
			                0.14f,
			                0.22f);
	if (overlay > 0.003f)
		ui.d2d.FillRoundRect(rect, radius, 0xFFFFFF, overlay);

	// Crisp 8×5 chevron: two strokes meeting at the centre vertex.
	const float cx  = rect.CenterX();
	const float cy  = rect.CenterY();
	const float hw  = 4.f;  // half width
	const float hh  = 2.5f; // half height
	const float ink = 0.92f;
	if (!open)
	{
		// ⌄ — vertex at the bottom centre.
		ui.d2d.DrawLine(cx - hw, cy - hh, cx, cy + hh, Gnome::kFg, ink, 1.5f);
		ui.d2d.DrawLine(cx + hw, cy - hh, cx, cy + hh, Gnome::kFg, ink, 1.5f);
	}
	else
	{
		// ⌃ — vertex at the top centre.
		ui.d2d.DrawLine(cx - hw, cy + hh, cx, cy - hh, Gnome::kFg, ink, 1.5f);
		ui.d2d.DrawLine(cx + hw, cy + hh, cx, cy - hh, Gnome::kFg, ink, 1.5f);
	}
	return ui.input.IsClicked(rect);
}

// The single aggregated system-status capsule on #panel (GNOME 48 language):
// network + volume + battery, no standalone power button. Low-battery states
// tint the whole battery run amber/red.
export bool PanelSystemStatusPill(
	UiContext &                 ui,
	Rect                        rect,
	const SystemStatusSnapshot &s,
	bool                        qsOpen)
{
	bool  hovered = ui.input.IsHovered(rect);
	bool  pressed = ui.input.IsPressed(rect);
	float radius  = rect.h * 0.5f;

	float overlay = qsOpen
		                ? (hovered ? 0.30f : 0.26f)
		                : OverlayAlpha(
			                ui,
			                AnimId::Make("panel.status", 0),
			                hovered,
			                pressed,
			                0.17f,
			                0.26f);
	if (overlay > 0.003f)
		ui.d2d.FillRoundRect(rect, radius, 0xFFFFFF, overlay);

	const float cy  = rect.CenterY();
	const float pad = 10.f;
	float       x   = rect.x + pad;

	// 1. network glyph
	constexpr float kIconSize = 14.f;
	if (s.networkKind == NetworkKind::Wifi)
	{
		ui.d2d.DrawSymbolicWifi(
			x + 7.f,
			cy,
			kIconSize,
			WifiSignalBars(s.wifiSignal),
			false,
			Gnome::kFg,
			0.92f);
	}
	else if (s.networkKind == NetworkKind::Ethernet)
	{
		ui.d2d.DrawSymbolicEthernet(x + 7.f, cy, kIconSize, Gnome::kFg, 0.92f);
	}
	else
	{
		ui.d2d.DrawSymbolicWifi(x + 7.f, cy, kIconSize, 0, true, Gnome::kFg, 0.62f);
	}
	x += 14.f + 6.f;

	// 2. volume glyph
	ui.d2d.DrawSymbolicVolume(
		x + 7.f,
		cy,
		kIconSize,
		VolumeIconTier(s.volume, s.muted),
		Gnome::kFg,
		0.92f);
	x += 14.f + 6.f;

	// 3. battery glyph + percentage (only on battery-powered machines)
	if (s.hasBattery)
	{
		const int      severity = BatterySeverity(s.batteryPercent, s.charging);
		const unsigned ink      = severity == 2
			                          ? 0xE01B24
			                          : severity == 1
				                            ? 0xE5A50A
				                            : Gnome::kFg;
		ui.d2d.DrawSymbolicBattery(
			x + 9.f,
			cy,
			16.f,
			s.batteryPercent,
			s.charging,
			ink,
			0.92f);
		x += 20.f;
		wchar_t pct[8]{};
		swprintf_s(pct, L"%d%%", s.batteryPercent);
		ui.d2d.DrawLabel(
			Rect{x, rect.y, 34.f, rect.h},
			pct,
			11.5f,
			ink,
			0.92f,
			TextAlign::Left,
			FontWeight::Medium);
	}
	return ui.input.IsClicked(rect);
}

// GNOME 51.1 `_slider.scss` quick-settings slider: 4px groove at fg 10%,
// accent fill segment, upstream 16px handle (darken(fg, 9%) at rest, pure
// white hovered/dragged). Inset by the handle radius so 0% and 100% stay
// flush inside the bounds.
export constexpr float kGnomeSliderKnobRadius = 8.f;

export void GnomeSlider(UiContext &ui, Rect rect, AnimId id, float value01, bool dragging)
{
	const float trackH = 4.f;
	const float cy     = rect.CenterY();
	const float inset  = (std::min)(kGnomeSliderKnobRadius, rect.w * 0.5f);
	Rect        track{
		rect.x + inset,
		cy - trackH * 0.5f,
		(std::max)(0.f, rect.w - 2.f * inset),
		trackH
	};

	const float v     = (std::clamp)(value01, 0.f, 1.f);
	const float knobX = track.x + track.w * v;

	ui.d2d.FillRoundRect(track, trackH * 0.5f, 0xFFFFFF, 0.10f);
	if (knobX > track.x + 1.f)
		ui.d2d.FillRoundRect(
			Rect{track.x, track.y, knobX - track.x, trackH},
			trackH * 0.5f,
			Gnome::kAccent,
			1.f);

	const bool hovered = ui.input.IsHovered(rect);
	ui.d2d.FillCircle(knobX, cy + 1.f, kGnomeSliderKnobRadius, 0x000000, 0.20f);
	ui.d2d.FillCircle(
		knobX,
		cy,
		kGnomeSliderKnobRadius,
		(hovered || dragging) ? 0xFFFFFF : 0xE8E8E8,
		1.f);
}

// Hit-x → slider value mapping shared by every slider owner window.
export float SliderValueFromX(Rect trackRect, float xDip)
{
	const float usableW = trackRect.w - 2.f * kGnomeSliderKnobRadius;
	if (usableW <= 0.f) return 0.f;
	return (std::clamp)(
		(xDip - (trackRect.x + kGnomeSliderKnobRadius)) / usableW,
		0.f,
		1.f);
}

// GNOME 51.1 quick-toggle tile: a fully circular pill — solid accent when
// checked, the 9%-fg-mix grey wash otherwise, bare symbolic icon at the
// left, 11pt-bold title + 9pt caption vertically centered as a pair.
export bool GnomeQuickToggleTile(
	UiContext &                      ui,
	Rect                             rect,
	AnimId                           id,
	std::wstring_view                title,
	std::wstring_view                subtitle,
	bool                             active,
	const std::function<void(Rect)> &paintIcon,
	bool                             hasMenu = true)
{
	bool hovered = ui.input.IsHovered(rect);
	bool pressed = ui.input.IsPressed(rect);

	// $forced_circular_radius — the tile is a pill, radius exactly half its
	// height. The body color is the upstream mix(fg 9%, bg #36363a) = #48484C
	// inactive, solid accent checked.
	const float radius = rect.h * 0.5f;
	const float cy     = rect.CenterY();
	ui.d2d.FillRoundRect(rect, radius, active ? Gnome::kAccent : 0x48484C, 1.f);

	// quick-toggle-has-menu is TWO abutting segments, not one pill with a
	// divider line: the arrow button is square on the junction side, pill-
	// rounded on the outer side, and wears its own lighter shade — checked
	// st-mix(accent, fg, 85%) ≈ #5396E8, inactive lighten(bg, 8%) ≈ #4A4A4E.
	// The clip flattens the junction side; the pill radius carries the outer.
	constexpr float kArrowZoneW = 34.f;
	const float     sepX = hasMenu ? rect.x + rect.w - kArrowZoneW : rect.x + rect.w;
	if (hasMenu)
	{
		Rect zone{sepX, rect.y, kArrowZoneW, rect.h};
		auto clip = ui.d2d.PushClip(zone, true);
		ui.d2d.FillRoundRect(rect, radius, active ? 0x5396E8 : 0x4A4A4E, 1.f);
	}

	// Upstream state deltas over the base: hover lightens 4%, active 9% of
	// the button background — expressed as small white veils over both parts.
	float overlay = OverlayAlpha(
		ui,
		AnimId::MakeKey("qtile.overlay", id.value),
		hovered,
		pressed,
		active ? 0.044f : 0.028f,
		active ? 0.064f : 0.060f);
	if (overlay > 0.003f)
		ui.d2d.FillRoundRect(rect, radius, 0xFFFFFF, overlay);

	if (hasMenu)
	{
		// The junction between the two segments: upstream's checked separator
		// is st-mix(accent-fg, accent, 30%) — 30% WHITE + 70% ACCENT, a dark
		// blue #173E6C band spanning the full tile height; inactive fg 25%.
		// It reads as the two segments standing apart, never a light line.
		if (active)
			ui.d2d.DrawLine(sepX, rect.y, sepX, rect.y + rect.h, 0x173E6C, 1.f, 1.f);
		else
			ui.d2d.DrawLine(sepX, rect.y, sepX, rect.y + rect.h, 0xFFFFFF, 0.25f, 1.f);
		// go-next chevron: two 45° strokes, ~7×10px.
		const float acx = sepX + kArrowZoneW * 0.5f - 1.f;
		const float aw  = 3.4f, ah = 4.6f;
		ui.d2d.DrawLine(
			acx - aw,
			cy - ah,
			acx + aw,
			cy,
			0xFFFFFF,
			active ? 0.92f : 0.80f,
			1.5f);
		ui.d2d.DrawLine(
			acx - aw,
			cy + ah,
			acx + aw,
			cy,
			0xFFFFFF,
			active ? 0.92f : 0.80f,
			1.5f);
	}

	// 16px symbolic icon, 15px left padding (2.5× base), 9px icon/text gap.
	const float iconCx = rect.x + 15.f + 8.f;
	paintIcon(Rect{iconCx - 9.f, rect.CenterY() - 9.f, 18.f, 18.f});

	// Text pair: %heading 11pt bold title + %caption 9pt, centered as a block
	// with a 1px gap; the run ends before the arrow zone or the right edge.
	const float textX = rect.x + 15.f + 16.f + 9.f;
	const float textW = (std::max)(
		0.f,
		(hasMenu ? sepX - 6.f : rect.x + rect.w - 12.f) - textX);
	const float blockH = subtitle.empty() ? 18.f : (18.f + 1.f + 15.f);
	Rect        titleRect{textX, rect.CenterY() - blockH * 0.5f, textW, 18.f};
	ui.d2d.DrawLabel(
		titleRect,
		title,
		13.5f,
		0xFFFFFF,
		active ? 0.98f : 0.94f,
		TextAlign::Left,
		FontWeight::Bold);
	if (!subtitle.empty())
	{
		Rect subRect{textX, titleRect.y + titleRect.h + 1.f, textW, 15.f};
		ui.d2d.DrawLabel(
			subRect,
			subtitle,
			11.f,
			active ? 0xFFFFFF : Gnome::kFgMuted,
			active ? 0.85f : 0.85f,
			TextAlign::Left,
			FontWeight::Regular);
	}
	return ui.input.IsClicked(rect);
}

export constexpr float kSearchEntryTextOffset = 40.f;

// .search-entry (pill input, elevation shadow, gradient surface, focus ring tween)
export void DrawGnomeSearchEntry(
	UiContext &       ui,
	Rect              rect,
	std::wstring_view query,
	std::wstring_view preedit,
	bool              focused)
{
	auto &d2d     = ui.d2d;
	bool  hovered = ui.input.IsHovered(rect);
	float radius  = rect.h * 0.5f;

	// Focus ring intensity tweens; elevation shadow strength follows it.
	float focusT = ui.anim.TweenFloat(
		AnimId::Make("search.focus", 0),
		focused ? 1.f : 0.f,
		kFocusFadeSeconds,
		ease::OutCubic);
	float shadowK = 0.6f + 0.4f * focusT;
	d2d.DrawElevation(rect, radius, Elevation::Subtle, shadowK);

	// Background: subtle vertical gradient brightened slightly on hover, the
	// tint itself animated through the color tween.
	Color base = Color::Lerp(
		Color::FromHex(Gnome::kEntryBg),
		Color::FromHex(Gnome::kEntryHoverBg),
		hovered ? 1.f : 0.f);
	Color bgTween = ui.anim.TweenColor(
		AnimId::Make("search.bg", 0),
		base,
		kHoverFadeSeconds,
		ease::OutCubic);
	LinearGradient bg = LinearGradient::Vertical(
		bgTween.MulAlpha(1.f),
		bgTween.MulAlpha(1.f));
	// Slight top-bright sheen: same hue family, +-6% lightness.
	Color top = bgTween;
	top.r     = (std::min)(1.f, top.r * 1.07f);
	top.g     = (std::min)(1.f, top.g * 1.07f);
	top.b     = (std::min)(1.f, top.b * 1.07f);
	bg        = LinearGradient::Vertical(top, bgTween);
	d2d.FillRoundRect(rect, radius, Paint{bg});

	if (focusT > 0.003f)
		d2d.DrawRoundRect(
			rect.Inset(1.f),
			radius - 1.f,
			Color::FromHex(Gnome::kAccent, focusT),
			2.f);

	Rect inner   = rect.Inset(14.f, 0.f);
	Rect iconBox = inner.TakeLeft(18.f, 8.f);
	DrawSymbolicSearch(
		d2d,
		iconBox.CenterX(),
		iconBox.CenterY(),
		15.f,
		focused ? Gnome::kFg : Gnome::kFgMuted,
		focused ? 0.92f : 0.85f);

	if (query.empty() && preedit.empty())
	{
		d2d.DrawLabel(
			inner,
			L"Type to search",
			13.5f,
			Gnome::kFgMuted,
			0.95f,
			TextAlign::Left,
			FontWeight::Regular);
	}
	else
	{
		d2d.DrawLabel(
			inner,
			query,
			13.5f,
			Gnome::kFg,
			0.96f,
			TextAlign::Left,
			FontWeight::Regular);
		float queryWidth  = d2d.MeasureTextWidth(query, 13.5f);
		Rect  composition = inner;
		composition.x     += queryWidth;
		composition.w     = (std::max)(0.f, composition.w - queryWidth);
		if (!preedit.empty() && composition.w > 0.f)
		{
			d2d.DrawLabel(
				composition,
				preedit,
				13.5f,
				Gnome::kFg,
				0.96f,
				TextAlign::Left,
				FontWeight::Regular);
			float width = (std::min)(composition.w, d2d.MeasureTextWidth(preedit, 13.5f));
			d2d.DrawLine(
				composition.x,
				composition.CenterY() + 9.f,
				composition.x + width,
				composition.CenterY() + 9.f,
				Gnome::kAccent,
				1.f,
				1.5f);
		}
	}
}

// .overview-tile in GNOME App Grid: hover/press background tween plus a
// springy micro-lift+scale on the icon. `appIndex` is the STABLE application
// identity (not the visible slot) so search filtering animates layout reflow.
export bool OverviewAppTile(
	UiContext &       ui,
	Rect              targetRect,
	int               appIndex,
	std::wstring_view exePath,
	std::wstring_view label)
{
	auto &d2d = ui.d2d;

	// The tile rect itself springs towards its layout target, so filtering
	// the grid reflows tiles instead of teleporting them.
	Rect rect = ui.anim.SpringRect(
		AnimId::Make("grid.rect", appIndex),
		targetRect,
		SpringParams::Smooth());
	// Tiles narrower than a third of their target are effectively flying in —
	// hit-testing against them feels broken, so use the target for input.
	bool hovered = ui.input.IsHovered(targetRect);
	bool pressed = ui.input.IsPressed(targetRect);

	float overlay = OverlayAlpha(
		ui,
		AnimId::Make("tile.overlay", appIndex),
		hovered,
		pressed,
		0.10f,
		0.16f);
	if (overlay > 0.003f)
		d2d.FillRoundRect(rect, 24.f, 0xFFFFFF, overlay);

	Rect inner     = rect.Inset(10.f, 12.f);
	Rect iconSlot  = inner.TakeTop(68.f, 6.f);
	Rect labelRect = inner;
	Rect iconBox   = iconSlot.Center(64.f, 64.f);

	float scaleT = ui.anim.SpringFloat(
		AnimId::Make("tile.scale", appIndex),
		pressed ? 0.92f : hovered ? 1.06f : 1.f,
		SpringParams::Snappy());
	float liftT = ui.anim.TweenFloat(
		AnimId::Make("tile.lift", appIndex),
		hovered && !pressed ? 1.f : 0.f,
		kHoverFadeSeconds,
		ease::OutCubic);
	{
		float cx = iconBox.CenterX(), cy = iconBox.CenterY();
		auto  xf = d2d.PushScale(scaleT, scaleT, cx, cy);
		auto  tl = d2d.PushTranslate(0.f, -2.5f * liftT);
		if (!d2d.DrawExeIcon(iconBox, exePath))
		{
			// Flat Adwaita monochrome fallback if an executable has no icon
			d2d.FillRoundRect(iconBox, 12.f, 0x38383E, 1.f);
			d2d.DrawLabel(
				iconBox,
				label.substr(0, 1),
				22.f,
				Gnome::kFg,
				0.88f,
				TextAlign::Center,
				FontWeight::SemiBold);
		}
	}

	d2d.DrawLabel(
		labelRect.Offset(0.f, 1.f),
		label,
		13.f,
		0x000000,
		0.48f,
		TextAlign::Center,
		FontWeight::Medium);
	d2d.DrawLabel(
		labelRect,
		label,
		13.f,
		Gnome::kFg,
		0.96f,
		TextAlign::Center,
		FontWeight::Medium);
	return ui.input.IsClicked(targetRect);
}

// #dash .overview-tile: upstream gnome-shell resets the tile itself and draws
// the state fill on the NESTED .overview-icon — a snug tile hugging the icon
// with %tile padding (6px) and a 16px radius, not the full click-target rect.
// The fill is lighten(dash-bg, 7%/9%) per the flat button mixin, blended here
// over the dock surface so the tile reads as a solid state tint.
export bool DashAppIcon(
	UiContext &       ui,
	Rect              drawRect,
	Rect              targetRect,
	uint64_t          animKey,
	std::wstring_view iconPath,
	int               iconIndex,
	std::wstring_view fallbackLabel,
	bool              isRunning,
	bool              isFocused,
	float             appearT)
{
	auto &d2d     = ui.d2d;
	// Hit-testing follows the TARGET rect (OverviewAppTile pattern): an icon
	// must stay clickable even while it is still flying towards its slot.
	bool  hovered = ui.input.IsHovered(targetRect);
	bool  pressed = ui.input.IsPressed(targetRect);

	// Snug visual tile: icon (48) + %tile padding (6) on every side. Upstream
	// dash.js keeps icons at the 64px base size whenever height allows — the
	// 48 tier matches our 72px pill proportions.
	Rect iconBox = drawRect.Center(48.f, 48.f);
	Rect snug    = iconBox.Expand(6.f);

	// lighten() of the ~#353539 dock surface: hover +7% ≈ 0.085 white over,
	// active +9% ≈ 0.11 — alpha-modulated equivalents of the sass flat states.
	float overlay = OverlayAlpha(
		ui,
		AnimId::MakeKey("dash.overlay", animKey),
		hovered,
		pressed,
		0.085f,
		0.11f);
	if (overlay > 0.003f)
		d2d.FillRoundRect(snug, 13.f, 0xFFFFFF, overlay);

	// Feedback is the tint; press keeps only a gentle squash, no positional
	// travel — upstream dash icons don't translate or magnify on hover.
	float scaleT = ui.anim.SpringFloat(
		AnimId::MakeKey("dash.scale", animKey),
		pressed ? 0.95f : 1.f,
		SpringParams::Snappy());
	if (appearT < 0.995f)
		scaleT *= 0.72f + 0.28f * appearT;
	{
		float cx   = iconBox.CenterX(), cy = iconBox.CenterY();
		auto  xf   = d2d.PushScale(scaleT, scaleT, cx, cy);
		// Entrance opacity rides in a layer only while actually fading in —
		// the settled fast path never pays the compositing cost.
		auto  fade = appearT < 0.995f ? d2d.PushOpacity(appearT) : ScopedOpacity();

		if (!d2d.DrawExeIcon(iconBox, iconPath, 1.f, iconIndex))
		{
			d2d.FillRoundRect(iconBox, 10.f, 0x3A3A40, 1.f);
			d2d.DrawLabel(
				iconBox,
				fallbackLabel.substr(0, 1),
				18.f,
				Gnome::kFg,
				0.90f,
				TextAlign::Center,
				FontWeight::SemiBold);
		}
	}

	// GNOME-style running indicator tucked into the 8 DIP band between the
	// tile's bottom edge and the pill's bottom edge: a 4.4 DIP dot that
	// springs into a 12×3.6 DIP pill while the app owns the foreground. The
	// vertical centre sits 4 DIP below the tile so it never crowds the icon —
	// anchoring it at the tile's bottom edge (like the legacy 2.2px dot) read
	// as overlapping the glyph once the taller 3.6 DIP pill grew upwards.
	float runT = ui.anim.TweenFloat(
		AnimId::MakeKey("dash.running", animKey),
		isRunning ? 1.f : 0.f,
		kPillFadeSeconds,
		ease::OutCubic);
	float focusW = ui.anim.SpringFloat(
		AnimId::MakeKey("dash.focusw", animKey),
		isFocused ? 12.f : 4.4f,
		SpringParams::Snappy());
	if (runT > 0.01f)
	{
		const float cx = drawRect.CenterX();
		const float cy = drawRect.Bottom() + 4.f;
		const float h  = 3.6f * runT;
		Rect        dot{cx - focusW * 0.5f, cy - h * 0.5f, focusW, h};
		d2d.FillRoundRect(dot, 1.8f, Gnome::kFg, 0.92f * runT);
	}

	return ui.input.IsClicked(targetRect);
}

// #dash container surface: dock elevation shadow, vertical gradient fill and
// a 1px top highlight drawn as a horizontal-fading line.
export void DrawDashSurface(UiContext &ui, Rect rect)
{
	auto &d2d = ui.d2d;

	d2d.DrawElevation(rect, 24.f, Elevation::Dock);

	Color top = Color::FromHex(0x36363B);
	Color bot = Color::FromHex(Gnome::kDashBg);
	d2d.FillRoundRect(rect, 24.f, Paint{LinearGradient::Vertical(top, bot)});

	// Hairline highlight across the upper edge, fading out towards the sides.
	LinearGradient hi{};
	hi.x0    = 0.f;
	hi.y0    = 0.f;
	hi.x1    = 1.f;
	hi.y1    = 0.f;
	hi.stops = {
		{0.0f, Color::FromHex(0xFFFFFF, 0.00f)},
		{0.5f, Color::FromHex(0xFFFFFF, 0.14f)},
		{1.0f, Color::FromHex(0xFFFFFF, 0.00f)},
	};
	Rect line{rect.x + 20.f, rect.y + 0.5f, rect.w - 40.f, 1.f};
	d2d.FillRect(line, Paint{hi});
}

// Spotlight geometry tokens (GNOME Shell 51.1 tokens adapted to the floating card)
export constexpr float kSpotlightEntryHeight = 44.f; // capsule search entry
export constexpr float kSpotlightEntryRadius = 22.f; // forced circular (999px capsule)
export constexpr float kSpotlightRowRadius   = 16.f; // base_border_radius x 2
export constexpr float kSpotlightTextOffset  = 58.f;
// text x origin inside entry (pad+inset+glass+gap)
export constexpr float kSpotlightClearWidth  = 36.f; // trailing clear-button hit zone

// Width of the text region inside the spotlight capsule entry: the full
// entry minus the horizontal inset (16x2), the leading glass slot (16+14)
// and the trailing clear zone while typing (kSpotlightClearWidth-4).
export float SpotlightEntryTextWidth(float entryWidth)
{
	return (std::max)(0.f, entryWidth - 32.f - 30.f - (kSpotlightClearWidth - 4.f));
}

// Horizontal scroll offset that keeps the caret-end of a long query visible.
// Shared verbatim by the renderer (clipping shift) and the IME anchor math.
export float SpotlightEntryScrollX(
	D2DContext &      d2d,
	std::wstring_view query,
	std::wstring_view preedit,
	float             innerWidth)
{
	constexpr float kFontSize = 16.f;
	const float     queryW    = d2d.MeasureTextWidth(query, kFontSize);
	const float     preeditW  = d2d.MeasureTextWidth(preedit, kFontSize);
	return (std::max)(0.f, queryW + preeditW + 4.f - innerWidth);
}

// GNOME .search-entry: capsule shell, symbolic glass leading, trailing clear
// button while typing, blinking-free caret (system caret on Win32 is
// application-drawn here). Returns true when the clear button was clicked.
export bool DrawSpotlightSearchBar(
	UiContext &       ui,
	Rect              rect,
	std::wstring_view query,
	std::wstring_view preedit)
{
	auto &d2d    = ui.d2d;
	bool  typing = !query.empty() || !preedit.empty();
	float radius = rect.h * 0.5f;

	// Capsule shell: entry background with a hairline system border, hover
	// lightens one step exactly like %system_entry in gnome-shell-sass.
	bool  hovered = ui.input.IsHovered(rect);
	float hoverT  = ui.anim.TweenFloat(
		AnimId::Make("spot.entry", 0),
		hovered ? 1.f : 0.f,
		kHoverFadeSeconds,
		ease::OutCubic);
	unsigned bg = hovered || hoverT > 0.5f ? Gnome::kEntryHoverBg : Gnome::kEntryBg;
	d2d.FillRoundRect(rect, radius, bg, 1.f);
	if (!hovered && hoverT > 0.003f && hoverT < 0.997f)
	{
		// mid-transition: composite both shades for a smooth crossfade
		d2d.FillRoundRect(rect, radius, Gnome::kEntryBg, 1.f - hoverT);
	}
	d2d.DrawRoundRect(rect.Inset(0.5f), radius - 0.5f, 0xFFFFFF, 0.10f, 1.f);

	Rect inner = rect.Inset(16.f, 0.f);
	Rect icon  = inner.TakeLeft(16.f, 14.f);
	DrawSymbolicSearch(d2d, icon.CenterX(), icon.CenterY(), 16.f, Gnome::kFgMuted, 0.95f);

	// Trailing clear button (GNOME text-fields: embedded action, visible while typing)
	bool clearClicked = false;
	if (typing)
	{
		Rect clearZone{
			rect.Right() - kSpotlightClearWidth,
			rect.y,
			kSpotlightClearWidth,
			rect.h
		};
		Rect  clearBtn = clearZone.Center(24.f, 24.f);
		bool  chov     = ui.input.IsHovered(clearBtn);
		bool  cpress   = ui.input.IsPressed(clearBtn);
		float coverlay = OverlayAlpha(
			ui,
			AnimId::Make("spot.clear", 0),
			chov,
			cpress,
			0.10f,
			0.18f);
		if (coverlay > 0.003f)
			d2d.FillCircle(
				clearBtn.CenterX(),
				clearBtn.CenterY(),
				12.f,
				0xFFFFFF,
				coverlay);
		// symbolic x: two 2px strokes aligned to pixel grid
		float cx       = clearBtn.CenterX(), cy = clearBtn.CenterY(), a = 3.6f;
		float inkAlpha = chov ? 0.95f : 0.70f;
		d2d.DrawLine(cx - a, cy - a, cx + a, cy + a, Gnome::kFg, inkAlpha, 1.8f);
		d2d.DrawLine(cx - a, cy + a, cx + a, cy - a, Gnome::kFg, inkAlpha, 1.8f);
		clearClicked = ui.input.IsClicked(clearZone);
		inner.w      = (std::max)(0.f, inner.w - (kSpotlightClearWidth - 4.f));
	}

	constexpr float kFontSize = 16.f;
	float           textY     = rect.CenterY();
	if (!typing)
	{
		d2d.DrawLabel(
			inner,
			L"Type to search",
			kFontSize,
			Gnome::kFgMuted,
			0.90f,
			TextAlign::Left,
			FontWeight::Regular);
	}
	else
	{
		// Long paths/queries scroll horizontally: the clip keeps ink inside
		// the capsule text region, the translate chases the caret end. The
		// scroll formula is shared verbatim with the IME anchor math.
		const float scrollX   = SpotlightEntryScrollX(d2d, query, preedit, inner.w);
		auto        clip      = d2d.PushClip(inner, false);
		auto        translate = scrollX > 0.f
			                        ? d2d.PushTranslate(-scrollX, 0.f)
			                        : ScopedTransform();

		d2d.DrawLabel(
			inner,
			query,
			kFontSize,
			Gnome::kFg,
			0.98f,
			TextAlign::Left,
			FontWeight::Regular);
		float queryW = d2d.MeasureTextWidth(query, kFontSize);
		Rect  comp   = inner;
		comp.x       += queryW;
		comp.w       = (std::max)(0.f, comp.w - queryW);
		if (!preedit.empty() && comp.w > 0.f)
		{
			d2d.DrawLabel(
				comp,
				preedit,
				kFontSize,
				Gnome::kFg,
				0.98f,
				TextAlign::Left,
				FontWeight::Regular);
			float pw = (std::min)(
				comp.w + scrollX,
				d2d.MeasureTextWidth(preedit, kFontSize));
			d2d.DrawLine(
				comp.x,
				textY + 11.f,
				comp.x + pw,
				textY + 11.f,
				Gnome::kAccent,
				1.f,
				1.5f);
		}
		else if (preedit.empty())
		{
			// caret right after the committed text (composition caret is
			// positioned by the IME itself through IMR_QUERYCHARPOSITION)
			float caretX = inner.x + queryW + 1.f;
			d2d.FillRect({caretX, textY - 10.f, 1.5f, 20.f}, Gnome::kFg, 0.92f);
		}
	}
	return clearClicked;
}

// One row inside the Spotlight results list. GNOME flat tile language:
// rest transparent, selected/hover as restrained white overlay lightening the
// surface below (same semantics as lighten(7%/9%) on opaque system panels),
// 16px row radius — never the accent-blue selection frame.
export bool SpotlightResultRow(
	UiContext &       ui,
	Rect              rect,
	int               rowIndex,
	std::wstring_view iconPath,
	int               iconIndex,
	std::wstring_view fallbackExe,
	std::wstring_view title,
	std::wstring_view subtitle,
	std::wstring_view badge,
	bool              selected,
	bool              isRunning,
	bool              useShellFileIcon = false,
	bool              isDirectory      = false)
{
	auto &d2d     = ui.d2d;
	bool  hovered = ui.input.IsHovered(rect);
	bool  pressed = ui.input.IsPressed(rect);

	// Single emphasis curve: selection, hover and press merge into one target
	// so keyboard navigation and pointer motion crossfade smoothly.
	float target = 0.f;
	if (pressed) target = 0.13f;
	else if (selected) target = 0.09f;
	else if (hovered) target = 0.05f;
	float overlay = ui.anim.TweenFloat(
		AnimId::Make("spot.row", rowIndex),
		target,
		kHoverFadeSeconds,
		ease::OutCubic);
	if (overlay > 0.003f)
		d2d.FillRoundRect(rect, kSpotlightRowRadius, 0xFFFFFF, overlay);

	Rect inner     = rect.Inset(12.f, 6.f);
	Rect iconBox   = inner.TakeLeft(32.f, 14.f).Center(32.f, 32.f);
	bool iconDrawn = false;
	if (useShellFileIcon)
		iconDrawn = d2d.DrawFileIcon(iconBox, fallbackExe, isDirectory);
	if (!iconDrawn && !d2d.DrawExeIcon(iconBox, iconPath, 1.f, iconIndex))
	{
		if (fallbackExe == iconPath || fallbackExe.empty() || !d2d.DrawExeIcon(
			iconBox,
			fallbackExe,
			1.f,
			0))
		{
			d2d.FillRoundRect(iconBox, 8.f, 0x38383B, 1.f);
			if (!title.empty())
			{
				d2d.DrawLabel(
					iconBox,
					title.substr(0, 1),
					14.f,
					Gnome::kFg,
					0.90f,
					TextAlign::Center,
					FontWeight::SemiBold);
			}
		}
	}

	// GNOME running dot: 5x5 symbolic marker tucked at the icon corner.
	if (isRunning)
		d2d.FillCircle(
			iconBox.Right() - 2.5f,
			iconBox.Bottom() - 2.5f,
			2.5f,
			0x57E389,
			0.95f);

	if (!badge.empty())
	{
		Rect badgeRect = inner.TakeRight(90.f, 10.f);
		d2d.DrawLabel(
			badgeRect,
			badge,
			11.f,
			Gnome::kFgMuted,
			selected ? 0.88f : 0.68f,
			TextAlign::Right,
			FontWeight::Medium);
	}

	if (subtitle.empty())
	{
		d2d.DrawLabel(
			inner,
			title,
			14.f,
			Gnome::kFg,
			0.96f,
			TextAlign::Left,
			FontWeight::Medium);
	}
	else
	{
		Rect titleRect = inner.TakeTop(19.f, 1.f);
		d2d.DrawLabel(
			titleRect,
			title,
			13.8f,
			Gnome::kFg,
			0.96f,
			TextAlign::Left,
			FontWeight::Medium);
		d2d.DrawLabel(
			inner,
			subtitle,
			11.2f,
			Gnome::kFgMuted,
			0.82f,
			TextAlign::Left,
			FontWeight::Regular);
	}

	return ui.input.IsClicked(rect);
}
