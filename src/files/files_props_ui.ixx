module;
#include <Windows.h>
#include <d2d1.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <string>
#include <string_view>
#include <vector>

export module files.props_ui;
import shell.layout;
import shell.color;
import shell.d2d;
import shell.anim;
import shell.ui_core;
import files.model;
import files.props_model;

// ---------------------------------------------------------------------------
// files.props_ui — pixel-accurate Direct2D renderer for the M5 Properties
// window. Every rect comes from files.props_model::ComputePropsLayout; this
// module only measures text and paints. Palette and geometry follow the two
// locked SVG specs; zero interpuncts, zero web aesthetic, zero helper prose.
// ---------------------------------------------------------------------------

export inline unsigned TriPillFillColor(float pos)
{
	pos                    = (std::clamp)(pos, 0.f, 2.f);
	const unsigned stops[] = {0xA83C44, 0x464650, 0x26A269};
	const int      lo      = (std::min)(static_cast<int>(pos), 1);
	const float    t       = pos - static_cast<float>(lo);
	unsigned       result  = 0;
	for (int shift: {16, 8, 0})
	{
		const float a = static_cast<float>((stops[lo] >> shift) & 255);
		const float b = static_cast<float>((stops[lo + 1] >> shift) & 255);
		result        |= static_cast<unsigned>(std::round(a + (b - a) * t)) << shift;
	}
	return result;
}

namespace pui
{
	// Locked M5 palette (supersedes generic tokens wherever they differ).
	inline constexpr unsigned kSurface     = 0x222226;
	inline constexpr unsigned kHeaderBg    = 0x28282D;
	inline constexpr unsigned kBoxBg       = 0x2A2A30;
	inline constexpr unsigned kExpandedBg  = 0x242429;
	inline constexpr unsigned kCellBg      = 0x2B2B32;
	inline constexpr unsigned kPillBg      = 0x222228;
	inline constexpr unsigned kSwitcherBg  = 0x303036;
	inline constexpr unsigned kBtnBg       = 0x36363D;
	inline constexpr unsigned kComboBg     = 0x303036;
	inline constexpr unsigned kAccentBlue  = 0x3584E4;
	inline constexpr unsigned kAccentText  = 0x99C1F1;
	inline constexpr unsigned kLinkText    = 0x62A0EA;
	inline constexpr unsigned kDeny        = 0xA83C44;
	inline constexpr unsigned kNeutral     = 0x464650;
	inline constexpr unsigned kAllow       = 0x26A269;
	inline constexpr unsigned kLabelMuted  = 0x9A9996;
	inline constexpr unsigned kValueStrong = 0xFFFFFF;
	inline constexpr unsigned kValueNormal = 0xE4E4E8;
	inline constexpr unsigned kValueSoft   = 0xD4D4D8;
	inline constexpr unsigned kGlyphDim    = 0x6E6E76;
	inline constexpr unsigned kGlyphFaint  = 0x8A8A92;
	inline constexpr unsigned kActiveLabel = 0xF2F2F5;

	// --- glyph helpers ---------------------------------------------------------

	inline void DrawCross(
		D2DContext &d2d,
		float       cx,
		float       cy,
		float       arm,
		unsigned    rgb,
		float       alpha,
		float       stroke = 1.4f)
	{
		d2d.DrawLine(cx - arm, cy - arm, cx + arm, cy + arm, rgb, alpha, stroke);
		d2d.DrawLine(cx + arm, cy - arm, cx - arm, cy + arm, rgb, alpha, stroke);
	}

	inline void DrawCheck(
		D2DContext &d2d,
		float       cx,
		float       cy,
		float       size,
		unsigned    rgb,
		float       alpha,
		float       stroke = 1.5f)
	{
		// Spec checkmark: short arm down-right, long arm up-right.
		d2d.DrawLine(
			cx - size * 0.45f,
			cy + size * 0.02f,
			cx - size * 0.10f,
			cy + size * 0.36f,
			rgb,
			alpha,
			stroke);
		d2d.DrawLine(
			cx - size * 0.10f,
			cy + size * 0.36f,
			cx + size * 0.50f,
			cy - size * 0.32f,
			rgb,
			alpha,
			stroke);
	}

	// Spec geometry: collapsed rows show a DOWN chevron (endpoints up,
	// vertex down — points "898,220 902,224 906,220"); expanded rows flip
	// it vertex-up. The `up` flag names the vertex direction.
	inline void DrawChevron(
		D2DContext &d2d,
		float       cx,
		float       cy,
		bool        up,
		unsigned    rgb,
		float       alpha,
		float       stroke = 1.4f)
	{
		// up=true: vertex above the endpoints (∧); up=false: below (∨).
		const float endDy = up ? 3.f : -3.f;
		const float tipDy = -endDy;
		d2d.DrawLine(cx - 4.f, cy + endDy, cx, cy + tipDy, rgb, alpha, stroke);
		d2d.DrawLine(cx, cy + tipDy, cx + 4.f, cy + endDy, rgb, alpha, stroke);
	}

	// Right-pointing link chevron › (the Permissions row / spec glyph).
	inline void DrawChevronRight(
		D2DContext &d2d,
		float       cx,
		float       cy,
		unsigned    rgb,
		float       alpha,
		float       stroke = 1.4f)
	{
		d2d.DrawLine(cx - 2.5f, cy - 4.5f, cx + 2.5f, cy, rgb, alpha, stroke);
		d2d.DrawLine(cx + 2.5f, cy, cx - 2.5f, cy + 4.5f, rgb, alpha, stroke);
	}

	inline void DrawBackChevron(
		D2DContext &d2d,
		float       cx,
		float       cy,
		unsigned    rgb,
		float       alpha)
	{
		d2d.DrawLine(cx + 2.5f, cy - 4.5f, cx - 2.f, cy, rgb, alpha, 1.5f);
		d2d.DrawLine(cx - 2.f, cy, cx + 2.5f, cy + 4.5f, rgb, alpha, 1.5f);
	}

	inline void DrawPersonIcon(
		D2DContext &d2d,
		float       cx,
		float       cy,
		unsigned    rgb,
		float       alpha,
		bool        group)
	{
		// Head circle + shoulder arc, 1.3px strokes (spec language).
		d2d.DrawCircle(
			cx + (group ? -2.f : 0.f),
			cy - 4.f,
			group ? 2.9f : 3.2f,
			rgb,
			alpha,
			1.3f);
		const float hw    = group ? 5.5f : 6.f;
		// Shoulder arc approximated with a shallow polyline.
		const float baseY = cy + 4.5f;
		d2d.DrawLine(
			cx - hw + (group ? -2.f : 0.f),
			baseY,
			cx - hw * 0.5f + (group ? -2.f : 0.f),
			baseY - 2.6f,
			rgb,
			alpha,
			1.3f);
		d2d.DrawLine(
			cx - hw * 0.5f + (group ? -2.f : 0.f),
			baseY - 2.6f,
			cx + hw * 0.5f + (group ? -2.f : 0.f),
			baseY - 2.6f,
			rgb,
			alpha,
			1.3f);
		d2d.DrawLine(
			cx + hw * 0.5f + (group ? -2.f : 0.f),
			baseY - 2.6f,
			cx + hw + (group ? -2.f : 0.f),
			baseY,
			rgb,
			alpha,
			1.3f);
		if (group)
		{
			// Second smaller person offset right.
			d2d.DrawCircle(cx + 4.5f, cy - 3.4f, 2.1f, rgb, alpha, 1.2f);
			d2d.DrawLine(cx + 4.f, cy + 1.6f, cx + 7.6f, cy + 4.4f, rgb, alpha, 1.2f);
		}
	}

	inline void DrawCopyIcon(
		D2DContext &d2d,
		float       cx,
		float       cy,
		unsigned    rgb,
		float       alpha)
	{
		// Two overlapping rounded rectangles (spec copy glyph).
		const float s = 3.4f;
		d2d.DrawRoundRect(
			{cx - s - 1.2f, cy - s + 1.2f, 7.f, 8.f},
			1.5f,
			rgb,
			alpha,
			1.2f);
		d2d.DrawLine(cx - 1.6f, cy - 4.6f, cx + 3.4f, cy - 4.6f, rgb, alpha, 1.2f);
		d2d.DrawLine(cx + 3.4f, cy - 4.6f, cx + 3.4f, cy + 2.6f, rgb, alpha, 1.2f);
		d2d.DrawLine(cx + 3.4f, cy + 2.6f, cx + 1.6f, cy + 2.6f, rgb, alpha, 1.2f);
	}

	inline void DrawExternalLink(
		D2DContext &d2d,
		float       cx,
		float       cy,
		unsigned    rgb,
		float       alpha)
	{
		d2d.DrawLine(cx - 2.f, cy + 2.5f, cx + 3.5f, cy - 3.f, rgb, alpha, 1.3f);
		d2d.DrawLine(cx + 0.4f, cy - 3.5f, cx + 4.f, cy - 3.5f, rgb, alpha, 1.3f);
		d2d.DrawLine(cx + 4.f, cy - 3.5f, cx + 4.f, cy + 0.1f, rgb, alpha, 1.3f);
	}

	inline void DrawMagnifier(
		D2DContext &d2d,
		float       cx,
		float       cy,
		unsigned    rgb,
		float       alpha)
	{
		d2d.DrawCircle(cx, cy, 4.5f, rgb, alpha, 1.35f);
		d2d.DrawLine(cx + 3.3f, cy + 3.3f, cx + 6.5f, cy + 6.5f, rgb, alpha, 1.35f);
	}

	// Adwaita switch: 32×18 track, 14px knob. ON = accent fill + white knob
	// right; OFF = #48484C + soft knob left. Spec-exact geometry.
	inline void RenderSwitch(
		UiContext &      ui,
		Rect             track,
		bool             on,
		bool             enabled,
		bool             hovered,
		std::string_view key)
	{
		auto &         d2d        = ui.d2d;
		const unsigned trackRgb   = on ? kAccentBlue : 0x48484C;
		const float    alpha      = enabled ? 1.f : 0.45f;
		const float    trackAlpha = alpha * (hovered && enabled ? 1.f : 0.92f);
		const Color    target     = Color::FromHex(trackRgb);
		const Color    color      = ui.anim.TweenColor(
			AnimId::Make(key, 0),
			target,
			0.12f,
			ease::OutCubic);
		const float knobR = 7.f;
		const float pos   = ui.anim.TweenFloat(
			AnimId::Make(key, 1),
			on ? 1.f : 0.f,
			0.12f,
			ease::OutCubic);
		const float left  = track.x + 2.f + knobR;
		const float right = track.Right() - 2.f - knobR;
		const float cx    = pos == 0.f
			                    ? left
			                    : pos == 1.f
				                      ? right
				                      : left + (right - left) * pos;
		if (color == target) d2d.FillRoundRect(track, 9.f, trackRgb, trackAlpha);
		else d2d.FillRoundRect(track, 9.f, Paint{color.WithAlpha(trackAlpha)});
		d2d.FillCircle(cx, track.CenterY(), knobR, on ? 0xFFFFFF : 0xE4E4E8, alpha);
	}

	// Quiet pill button (Take / Change / Undo / Calculate…). `accent` paints
	// the 22% accent fill + light-blue text variant.
	inline void RenderPillButton(
		D2DContext &      d2d,
		Rect              r,
		std::wstring_view label,
		bool              accent,
		bool              enabled,
		bool              hovered,
		float             fontSize = 11.5f)
	{
		const unsigned fill      = accent ? kAccentBlue : kBtnBg;
		const float    fillAlpha = accent ? (hovered ? 0.30f : 0.22f) : 1.f;
		d2d.FillRoundRect(r, 6.f, fill, fillAlpha * (enabled ? 1.f : 0.5f));
		if (!accent && hovered && enabled)
			d2d.FillRoundRect(r, 6.f, 0xFFFFFF, 0.05f);
		const unsigned textRgb = accent ? kAccentText : kValueNormal;
		d2d.DrawLabel(
			r,
			label,
			fontSize,
			textRgb,
			enabled ? 1.f : 0.45f,
			TextAlign::Center,
			FontWeight::Medium);
	}

	// Slim overlay scrollbar inside a clipped region (4px thumb, white 18%).
	inline void RenderScrollbar(D2DContext &d2d, Rect clip, float contentH, float scroll)
	{
		if (contentH <= clip.h + 1.f) return;
		const float ratio  = clip.h / contentH;
		const float thumbH = (std::max)(22.f, clip.h * ratio);
		const float maxScr = contentH - clip.h;
		const float ty     = clip.y + 2.f + (maxScr > 0.f
			                                     ? (scroll / maxScr) * (clip.h - thumbH -
				                                     4.f)
			                                     : 0.f);
		d2d.FillRoundRect({clip.Right() - 5.f, ty, 3.f, thumbH}, 1.5f, 0xFFFFFF, 0.16f);
	}

	// One boxed-list row label+value pair. Values render right-aligned; the
	// row rect itself supplies the vertical band. `valueRightReserve` pulls
	// the value's right edge off furniture living at the row end (the
	// parent row's copy button) so text can never paint underneath it.
	inline void RenderLabelValueRow(
		D2DContext &      d2d,
		Rect              row,
		std::wstring_view label,
		std::wstring_view value,
		bool              strong,
		TextAlign         align             = TextAlign::Right,
		float             valueRightReserve = 0.f)
	{
		d2d.DrawLabel(
			{row.x + 16.f, row.y, 190.f, row.h},
			label,
			12.5f,
			kLabelMuted,
			1.f,
			TextAlign::Left,
			FontWeight::Regular);
		if (!value.empty())
			d2d.DrawLabel(
				{row.x + 120.f, row.y, row.w - 120.f - 12.f - valueRightReserve, row.h},
				value,
				12.5f,
				strong ? kValueStrong : kValueNormal,
				1.f,
				align,
				strong ? FontWeight::SemiBold : FontWeight::Regular);
	}

	inline void RenderDivider(D2DContext &d2d, float x, float rightX, float y)
	{
		d2d.FillRect({x + 16.f, y, rightX - x - 32.f, 1.f}, 0xFFFFFF, 0.06f);
	}

	// Tri-state [✕|○|✓] pill — spec cell internals.
	inline void RenderTriPill(D2DContext &d2d, Rect pill, float pos)
	{
		pos = (std::clamp)(pos, 0.f, 2.f);
		d2d.FillRoundRect(pill, 5.f, kPillBg, 1.f);
		d2d.DrawRoundRect(pill, 5.f, 0xFFFFFF, 0.07f, 1.f);
		d2d.FillRect({pill.x + 20.f, pill.y + 3.f, 1.f, pill.h - 6.f}, 0xFFFFFF, 0.06f);
		d2d.FillRect({pill.x + 40.f, pill.y + 3.f, 1.f, pill.h - 6.f}, 0xFFFFFF, 0.06f);
		const float centerWeight = 1.f - std::abs(pos - 1.f);
		d2d.FillRoundRect(
			{
				pill.x + pos * 20.f + 1.f,
				pill.y + 1.f,
				19.f - centerWeight,
				pill.h - 2.f
			},
			4.f - 0.5f * centerWeight,
			TriPillFillColor(pos),
			1.f);
		auto glyphColor = [](unsigned active, float t)
		{
			unsigned result = 0;
			for (int shift: {16, 8, 0})
			{
				const float a = static_cast<float>((kGlyphDim >> shift) & 255);
				const float b = static_cast<float>((active >> shift) & 255);
				result |= static_cast<unsigned>(std::round(a + (b - a) * t)) << shift;
			}
			return result;
		};
		const float a  = 1.f - (std::min)(std::abs(pos), 1.f);
		const float b  = 1.f - (std::min)(std::abs(pos - 1.f), 1.f);
		const float c  = 1.f - (std::min)(std::abs(pos - 2.f), 1.f);
		const float cy = pill.CenterY();
		DrawCross(
			d2d,
			pill.x + 10.f,
			cy,
			3.f,
			glyphColor(0xFFFFFF, a),
			1.f,
			a == 1.f ? 1.45f : a == 0.f ? 1.3f : 1.3f + 0.15f * a);
		d2d.DrawCircle(
			pill.x + 30.f,
			cy,
			3.2f,
			glyphColor(0xEAEAEF, b),
			1.f,
			b == 1.f ? 1.35f : b == 0.f ? 1.25f : 1.25f + 0.1f * b);
		DrawCheck(
			d2d,
			pill.x + 50.f,
			cy,
			7.f,
			glyphColor(0xFFFFFF, c),
			1.f,
			c == 1.f ? 1.5f : c == 0.f ? 1.35f : 1.35f + 0.15f * c);
	}
}

// Transient per-frame render state (carets, IME, scroll offsets) that does
// NOT belong to the persistent model.
export struct PropsRenderState
{
	float generalScroll{0.f};
	float accessScroll{0.f};
	float addScroll{0.f};
	float generalScrollTarget{0.f}, accessScrollTarget{0.f}, addScrollTarget{0.f};
	float generalScrollVel{0.f},    accessScrollVel{0.f},    addScrollVel{0.f};

	float (*expandT)(void *, size_t){nullptr};

	void *            expandCtx{nullptr};
	float             searchCaretTime{0.f};
	bool              searchFocused{false};
	std::wstring_view searchPreedit;
	size_t            searchCaret{0}; // caret offset inside the query, in chars
	float             spinPhase{0.f}; // 0..1 rotating busy arc
};

// --- page renderers -------------------------------------------------------------

namespace pui
{
	inline void RenderHeaderBand(D2DContext &d2d)
	{
		d2d.FillRect({0.f, 0.f, kPropsWinW, kPropsHeaderH}, kHeaderBg, 1.f);
		d2d.FillRect({0.f, kPropsHeaderH - 0.5f, kPropsWinW, 1.f}, 0xFFFFFF, 0.07f);
	}

	inline void RenderHeaderChrome(
		UiContext &            ui,
		const PropertiesModel &model,
		PropsPage              page,
		float                  switcherT)
	{
		auto &d2d = ui.d2d;

		if (page == PropsPage::AddPrincipal)
		{
			// ‹ back button + centered title + primary action.
			const bool hov = ui.input.IsHovered({14.f, 10.f, 28.f, 26.f});
			d2d.FillRoundRect(
				{14.f, 10.f, 28.f, 26.f},
				6.f,
				0xFFFFFF,
				hov ? 0.13f : 0.07f);
			DrawBackChevron(d2d, 28.f, 23.f, kValueNormal, 1.f);

			d2d.DrawLabel(
				{kPropsWinW * 0.5f - 110.f, 10.f, 220.f, 26.f},
				model.addMode == AddPrincipalMode::ChangeOwner
					? L"Change Owner"
					: L"Add User or Group",
				13.f,
				kValueStrong,
				1.f,
				TextAlign::Center,
				FontWeight::SemiBold);

			// Primary action disabled until the selection contract is met.
			size_t selected = 0;
			for (const auto &c: model.candidates) if (c.selected) ++selected;
			const bool enabled = model.addMode == AddPrincipalMode::ChangeOwner
				                     ? selected == 1
				                     : selected >= 1;
			const Rect actionRect{kPropsWinW - 42.f - 52.f, 10.f, 52.f, 26.f};
			const bool aHov = enabled && ui.input.IsHovered(actionRect);
			d2d.FillRoundRect(
				actionRect,
				6.f,
				kAccentBlue,
				enabled ? (aHov ? 1.f : 0.9f) : 0.35f);
			d2d.DrawLabel(
				actionRect,
				model.addMode == AddPrincipalMode::ChangeOwner ? L"Select" : L"Add",
				12.f,
				kValueStrong,
				enabled ? 1.f : 0.5f,
				TextAlign::Center,
				FontWeight::SemiBold);
		}
		else if (!model.isMulti)
		{
			// General / Access segmented switcher.
			const Rect sw{kPropsWinW * 0.5f - 80.f, 9.f, 160.f, 28.f};
			d2d.FillRoundRect(sw, 7.f, kSwitcherBg, 1.f);
			const bool generalActive = switcherT < 0.5f;
			const Rect active{sw.x + 2.f + switcherT * 80.f, 11.f, 78.f, 24.f};
			d2d.FillRoundRect(active, 5.5f, 0xFFFFFF, 0.11f);
			d2d.DrawLabel(
				{sw.x + 2.f, 9.f, 78.f, 28.f},
				L"General",
				12.f,
				generalActive ? kValueStrong : kLabelMuted,
				1.f,
				TextAlign::Center,
				generalActive ? FontWeight::SemiBold : FontWeight::Regular);
			d2d.DrawLabel(
				{sw.x + 82.f, 9.f, 78.f, 28.f},
				L"Access",
				12.f,
				!generalActive ? kValueStrong : kLabelMuted,
				1.f,
				TextAlign::Center,
				!generalActive ? FontWeight::SemiBold : FontWeight::Regular);
		}
		else
		{
			// Multi-selection: centered plain title, no switcher.
			d2d.DrawLabel(
				{kPropsWinW * 0.5f - 110.f, 10.f, 220.f, 26.f},
				L"Properties",
				13.f,
				kValueStrong,
				1.f,
				TextAlign::Center,
				FontWeight::SemiBold);
		}

		// Close circle.
		const bool cHov = ui.input.IsHovered({kPropsWinW - 35.f, 12.f, 22.f, 22.f});
		d2d.FillCircle(kPropsWinW - 24.f, 23.f, 11.f, 0xFFFFFF, cHov ? 0.16f : 0.08f);
		DrawCross(d2d, kPropsWinW - 24.f, 23.f, 3.5f, 0xFFFFFF, 0.88f, 1.5f);
	}

	inline std::wstring FormatPropsDateTimeUtc(uint64_t filetimeUtc)
	{
		if (!filetimeUtc) return {};
		FILETIME ft{
			static_cast<DWORD>(filetimeUtc & 0xFFFFFFFFu),
			static_cast<DWORD>(filetimeUtc >> 32)
		};
		FILETIME local{};
		if (!FileTimeToLocalFileTime(&ft, &local)) return {};
		SYSTEMTIME st{};
		if (!FileTimeToSystemTime(&local, &st)) return {};
		SYSTEMTIME now{};
		GetLocalTime(&now);
		wchar_t    buf[64]{};
		const bool sameDay = st.wYear == now.wYear && st.wMonth == now.wMonth && st.wDay
				== now.wDay;
		// Yesterday: compare day-of-year serials coarsely (month/day only —
		// year-boundary mornings read "2025-12-31" style, which is fine).
		bool yesterday = false;
		if (!sameDay && st.wYear == now.wYear)
		{
			auto dayOfYear = [](const SYSTEMTIME &t)
			{
				static const int kDays[] = {
					0,
					31,
					59,
					90,
					120,
					151,
					181,
					212,
					243,
					273,
					304,
					334
				};
				return kDays[t.wMonth - 1] + t.wDay;
			};
			yesterday = dayOfYear(now) - dayOfYear(st) == 1;
		}
		if (sameDay)
			swprintf_s(buf, L"Today %02u:%02u", st.wHour, st.wMinute);
		else if (yesterday)
			swprintf_s(buf, L"Yesterday %02u:%02u", st.wHour, st.wMinute);
		else
			swprintf_s(
				buf,
				L"%04u-%02u-%02u %02u:%02u",
				st.wYear,
				st.wMonth,
				st.wDay,
				st.wHour,
				st.wMinute);
		return buf;
	}

	// One boxed list: rounded surface + per-row contents + inset dividers.
	// Rows are contiguous; the box wraps exactly around them.
	inline void BeginBox(D2DContext &d2d, Rect box)
	{
		d2d.FillRoundRect(box, 10.f, kBoxBg, 1.f);
	}

	inline void RenderGeneralPage(
		UiContext &             ui,
		const PropertiesModel & model,
		const PropsLayout &     L,
		const PropsRenderState &rs)
	{
		auto &     d2d    = ui.d2d;
		const bool single = !model.isMulti;

		auto vpClip = d2d.PushClip(L.viewport);

		// --- hero ---
		if (model.isMulti)
		{
			// Overlapping generic icons: folder behind, document in front.
			d2d.DrawFileIcon(L.heroIcon.Offset(-5.f, 0.f), L"folder", true, 1.f);
			d2d.DrawFileIcon(L.heroIcon.Offset(5.f, 3.f), L"document", false, 1.f);
		}
		else
		{
			const std::wstring &target = model.targetPaths.empty()
				                             ? model.displayName
				                             : model.targetPaths[0];
			if (!d2d.DrawFileIcon(L.heroIcon, target, model.isDirectory, 1.f))
				d2d.DrawFileIcon(
					L.heroIcon,
					model.isDirectory ? L"folder" : L"document",
					model.isDirectory,
					1.f);
		}
		const std::wstring title = model.isMulti
			                           ? FormatPropsItemSubtitle(
				                           0,
				                           0,
				                           true,
				                           false,
				                           model.targetPaths.size())
			                           : model.displayName;
		d2d.DrawLabel(
			L.heroTitle,
			title,
			15.f,
			kValueStrong,
			1.f,
			TextAlign::Center,
			FontWeight::SemiBold);
		std::wstring subtitle;
		if (model.isMulti)
			subtitle = FormatPropsItemSubtitle(
				model.fileCount,
				model.folderCount,
				true,
				model.sizeScanning,
				0);
		else if (model.isDirectory)
			subtitle = FormatPropsItemSubtitle(
				model.fileCount,
				model.folderCount,
				true,
				model.sizeScanning,
				1);
		if (!subtitle.empty())
			d2d.DrawLabel(
				L.heroSubtitle,
				subtitle,
				12.f,
				kLabelMuted,
				1.f,
				TextAlign::Center,
				FontWeight::Regular);

		// --- boxed list 1: metadata rows ---
		struct RowV
		{
			Rect           r;
			const wchar_t *label;
			std::wstring   value;
			bool           strong;
		};
		std::vector<RowV> rows1;
		if (single) rows1.push_back({L.rowParent, L"Parent", model.parentPath, false});
		rows1.push_back(
			{
				L.rowSize,
				L"Size",
				model.sizeScanDone || model.logicalBytes
					? FormatFileSize(model.logicalBytes)
					: (model.sizeScanning ? L"…" : L""),
				true
			});
		rows1.push_back(
			{
				L.rowOnDisk,
				L"On disk",
				model.sizeScanDone || model.onDiskBytes
					? FormatFileSize(model.onDiskBytes)
					: (model.sizeScanning ? L"…" : L""),
				false
			});
		rows1.push_back(
			{L.rowModified, L"Modified", FormatPropsDateTimeUtc(model.mtimeUtc), false});
		rows1.push_back(
			{L.rowCreated, L"Created", FormatPropsDateTimeUtc(model.ctimeUtc), false});

		if (!rows1.empty())
		{
			Rect box = rows1.front().r;
			box.h    = rows1.back().r.Bottom() - box.y;
			if (model.isSingleFile)
			{
				// SHA-256 row shares the first box.
				box.h = L.rowSha256.Bottom() - box.y;
			}
			BeginBox(d2d, box);
			for (size_t i = 0; i < rows1.size(); ++i)
			{
				// The Parent row's copy button owns the row's right end —
				// reserve its footprint so long paths truncate before it.
				const float reserve = (single && rows1[i].label == std::wstring_view(
					                      L"Parent"))
					                      ? 34.f
					                      : 0.f;
				RenderLabelValueRow(
					d2d,
					rows1[i].r,
					rows1[i].label,
					rows1[i].value,
					rows1[i].strong,
					TextAlign::Right,
					reserve);
				const bool lastRow = !model.isSingleFile && i + 1 == rows1.size();
				if (!lastRow) RenderDivider(d2d, box.x, box.Right(), rows1[i].r.Bottom());
			}
			// Parent copy button.
			if (single)
			{
				const bool hov = ui.input.IsHovered(L.parentCopyBtn);
				d2d.FillCircle(
					L.parentCopyBtn.CenterX(),
					L.parentCopyBtn.CenterY(),
					10.5f,
					0xFFFFFF,
					hov ? 0.12f : 0.06f);
				DrawCopyIcon(
					d2d,
					L.parentCopyBtn.CenterX(),
					L.parentCopyBtn.CenterY(),
					0xB8B8BE,
					1.f);
			}
			// SHA-256 row.
			if (model.isSingleFile)
			{
				RenderDivider(d2d, box.x, box.Right(), rows1.back().r.Bottom());
				d2d.DrawLabel(
					{L.rowSha256.x + 16.f, L.rowSha256.y, 120.f, L.rowSha256.h},
					L"SHA-256",
					12.5f,
					kLabelMuted,
					1.f,
					TextAlign::Left,
					FontWeight::Regular);
				const Rect &action = L.sha256Action;
				switch (model.sha256State)
				{
					case Sha256State::Idle:
					{
						const bool hov = ui.input.IsHovered(action);
						RenderPillButton(
							d2d,
							action,
							L"Calculate",
							false,
							!model.aclBusy,
							hov);
						break;
					}
					case Sha256State::Computing:
					{
						wchar_t pct[24]{};
						swprintf_s(pct, L"%.0f%%", model.sha256Progress * 100.f);
						d2d.DrawLabel(
							{action.x - 40.f, L.rowSha256.y, 118.f, L.rowSha256.h},
							pct,
							12.5f,
							kValueSoft,
							1.f,
							TextAlign::Right,
							FontWeight::Regular);
						break;
					}
					case Sha256State::Ready:
					{
						const std::wstring shortHash = FormatShortSha256(model.sha256Hex);
						d2d.DrawLabel(
							{
								L.rowSha256.x + 100.f,
								L.rowSha256.y,
								action.x - 108.f,
								L.rowSha256.h
							},
							shortHash,
							12.f,
							kValueNormal,
							1.f,
							TextAlign::Right,
							FontWeight::Regular);
						const bool hov = ui.input.IsHovered(action);
						d2d.FillCircle(
							action.CenterX(),
							action.CenterY(),
							10.5f,
							0xFFFFFF,
							hov ? 0.12f : 0.06f);
						if (model.sha256JustCopied)
							DrawCheck(
								d2d,
								action.CenterX(),
								action.CenterY(),
								7.f,
								kAllow,
								1.f,
								1.5f);
						else
							DrawCopyIcon(
								d2d,
								action.CenterX(),
								action.CenterY(),
								0xB8B8BE,
								1.f);
						break;
					}
					case Sha256State::Error:
					{
						d2d.DrawLabel(
							{
								L.rowSha256.x + 100.f,
								L.rowSha256.y,
								action.x - 108.f,
								L.rowSha256.h
							},
							L"Failed",
							12.f,
							kLabelMuted,
							0.9f,
							TextAlign::Right,
							FontWeight::Regular);
						const bool hov = ui.input.IsHovered(action);
						RenderPillButton(d2d, action, L"Retry", false, true, hov);
						break;
					}
				}
			}
		}

		// --- boxed list 2: attributes (+owner echo) ---
		{
			float boxH = 38.f;
			if (single) boxH += 38.f;
			Rect box{L.rowAttributes.x, L.rowAttributes.y, L.rowAttributes.w, boxH};
			BeginBox(d2d, box);
			d2d.DrawLabel(
				{box.x + 16.f, box.y, 130.f, 38.f},
				L"Attributes",
				12.5f,
				kLabelMuted,
				1.f,
				TextAlign::Left,
				FontWeight::Regular);
			d2d.DrawLabel(
				{L.readOnlySwitch.x - 100.f, box.y, 96.f, 38.f},
				L"Read-only",
				11.5f,
				kValueSoft,
				1.f,
				TextAlign::Right,
				FontWeight::Regular);
			RenderSwitch(
				ui,
				L.readOnlySwitch,
				model.readOnly && !model.mixedReadOnly,
				!model.aclBusy,
				ui.input.IsHovered(L.readOnlySwitch),
				"props.sw.attr.ro");
			d2d.DrawLabel(
				{L.hiddenSwitch.x - 80.f, box.y, 76.f, 38.f},
				L"Hidden",
				11.5f,
				kValueSoft,
				1.f,
				TextAlign::Right,
				FontWeight::Regular);
			RenderSwitch(
				ui,
				L.hiddenSwitch,
				model.hidden && !model.mixedHidden,
				!model.aclBusy,
				ui.input.IsHovered(L.hiddenSwitch),
				"props.sw.attr.hidden");
			if (single)
			{
				RenderDivider(d2d, box.x, box.Right(), L.rowAttributes.Bottom());
				RenderLabelValueRow(d2d, L.rowOwner, L"Owner", model.ownerName, false);
			}
		}

		// --- action link row ---
		if (single)
		{
			BeginBox(d2d, L.rowPermissions);
			const bool hov = ui.input.IsHovered(L.rowPermissions);
			if (hov) d2d.FillRoundRect(L.rowPermissions, 10.f, 0xFFFFFF, 0.04f);
			d2d.DrawLabel(
				{
					L.rowPermissions.x + 16.f,
					L.rowPermissions.y,
					180.f,
					L.rowPermissions.h
				},
				L"Permissions",
				12.5f,
				kValueSoft,
				1.f,
				TextAlign::Left,
				FontWeight::Regular);
			// Right side: the merged summary of the user's own effective row,
			// else the generic hint — never fabricated rights.
			std::wstring summary;
			for (const auto &row: model.principals)
			{
				if (!summary.empty()) break;
				if (_wcsicmp(row.sidString.c_str(), model.ownerSid.c_str()) == 0)
					summary = SummarizePrincipalRights(row);
			}
			if (summary.empty()) summary = L"Read & Write";
			const Rect valueRect{
				L.rowPermissions.x + 170.f,
				L.rowPermissions.y,
				L.rowPermissions.w - 170.f - 34.f,
				L.rowPermissions.h
			};
			d2d.DrawLabel(
				valueRect,
				summary,
				12.f,
				kAccentText,
				1.f,
				TextAlign::Right,
				FontWeight::Regular);
			DrawChevronRight(
				d2d,
				L.rowPermissions.Right() - 20.f,
				L.rowPermissions.CenterY(),
				kGlyphFaint,
				1.f);
		}

		RenderScrollbar(d2d, L.viewport, L.generalContentH, rs.generalScroll);
	}

	inline void RenderAccessPage(
		UiContext &             ui,
		const PropertiesModel & model,
		const PropsLayout &     L,
		const PropsRenderState &rs)
	{
		auto &     d2d  = ui.d2d;
		const bool busy = model.aclBusy;

		// --- boxed list 1: ownership & inheritance (pinned) ---
		{
			Rect box{L.ownerRow.x, L.ownerRow.y, L.ownerRow.w, 108.f};
			BeginBox(d2d, box);
			d2d.DrawLabel(
				{box.x + 16.f, L.ownerRow.y, 100.f, 36.f},
				L"Owner",
				12.5f,
				kLabelMuted,
				1.f,
				TextAlign::Left,
				FontWeight::Regular);
			d2d.DrawLabel(
				{
					box.x + 116.f,
					L.ownerRow.y,
					L.takeBtn.x - box.x - 116.f - 8.f,
					36.f
				},
				model.ownerName,
				12.5f,
				kValueStrong,
				1.f,
				TextAlign::Right,
				FontWeight::Medium);
			RenderPillButton(
				d2d,
				L.takeBtn,
				L"Take",
				true,
				!busy,
				ui.input.IsHovered(L.takeBtn));
			RenderPillButton(
				d2d,
				L.changeBtn,
				L"Change",
				false,
				!busy,
				ui.input.IsHovered(L.changeBtn));
			RenderDivider(d2d, box.x, box.Right(), L.ownerRow.Bottom());

			d2d.DrawLabel(
				{box.x + 16.f, L.replaceOwnerRow.y, 300.f, 36.f},
				L"Replace owner on subcontainers",
				12.5f,
				kValueSoft,
				1.f,
				TextAlign::Left,
				FontWeight::Regular);
			RenderSwitch(
				ui,
				L.replaceOwnerSwitch,
				model.replaceOwnerOnSubcontainers,
				!busy,
				ui.input.IsHovered(L.replaceOwnerSwitch),
				"props.sw.replace");
			RenderDivider(d2d, box.x, box.Right(), L.replaceOwnerRow.Bottom());

			d2d.DrawLabel(
				{box.x + 16.f, L.inheritRow.y, 300.f, 36.f},
				L"Inherit from parent",
				12.5f,
				kValueSoft,
				1.f,
				TextAlign::Left,
				FontWeight::Regular);
			RenderSwitch(
				ui,
				L.inheritSwitch,
				model.inheritFromParent,
				!busy,
				ui.input.IsHovered(L.inheritSwitch),
				"props.sw.inherit");
		}

		// --- boxed list 2: principals (inner scroll) ---
		BeginBox(d2d, L.principalsBox);
		{
			auto clip = d2d.PushRoundedClip(L.principalsClip, 10.f);
			for (const auto &rl: L.principalRows)
			{
				const PrincipalAccessRow &row = model.principals[static_cast<size_t>(rl.
					index)];
				const float expand = ui.anim.TweenFloat(
					AnimId::MakeKey("props.expand", AnimId::HashWide(row.sidString)),
					row.expanded ? 1.f : 0.f,
					0.20f,
					ease::GnomeStandard);
				// Collapsed/expander header row.
				if (row.expanded)
					d2d.FillRect(
						{
							rl.header.x,
							rl.header.y,
							rl.header.w,
							rl.header.h + rl.expandedBox.h
						},
						kExpandedBg,
						1.f);
				const bool hov = ui.input.IsHovered(rl.header);
				if (hov && !row.expanded)
					d2d.FillRect(rl.header, 0xFFFFFF, 0.03f);

				d2d.DrawLabel(
					{rl.header.x + 16.f, rl.header.y, 240.f, rl.header.h},
					row.displayName,
					12.5f,
					row.expanded ? kValueStrong : kValueNormal,
					1.f,
					TextAlign::Left,
					row.expanded ? FontWeight::SemiBold : FontWeight::Medium);
				const std::wstring summary  = SummarizePrincipalRights(row);
				const float        summaryX = rl.chevron.x - 8.f - 220.f;
				d2d.DrawLabel(
					{summaryX, rl.header.y, 220.f, rl.header.h},
					summary,
					row.expanded ? 11.5f : 12.f,
					row.expanded ? kAccentText : kLabelMuted,
					1.f,
					TextAlign::Right,
					row.expanded ? FontWeight::Medium : FontWeight::Regular);
				if (expand == 0.f || expand == 1.f)
					DrawChevron(
						d2d,
						rl.chevron.CenterX(),
						rl.chevron.CenterY(),
						expand == 1.f,
						row.expanded ? kAccentText : kGlyphFaint,
						1.f);
				else
				{
					const float    cx = rl.chevron.CenterX(), cy = rl.chevron.CenterY();
					const float    dy = -3.f + 6.f * expand;
					const unsigned color = row.expanded ? kAccentText : kGlyphFaint;
					d2d.DrawLine(cx - 4.f, cy + dy, cx, cy - dy, color, 1.f, 1.4f);
					d2d.DrawLine(cx, cy - dy, cx + 4.f, cy + dy, color, 1.f, 1.4f);
				}

				// Divider under a collapsed row.
				if (!row.expanded)
					RenderDivider(
						d2d,
						rl.header.x,
						rl.header.Right(),
						rl.header.Bottom());
				if (expand > 0.001f)
				{
					auto renderExpanded = [&]()
					{
						// Expanded content: 2×3 tri-state grid + applies-to strip.
						for (size_t r = 0; r < kAclRightCount; ++r)
						{
							if (!rl.cellVisible[r]) continue;
							const auto &cell = rl.cells[r];
							d2d.FillRoundRect(cell.cell, 6.f, kCellBg, 1.f);
							const bool activeState = row.rights[r] != TriPerm::Unset;
							d2d.DrawLabel(
								{cell.cell.x + 10.f, cell.cell.y, 108.f, cell.cell.h},
								kAclRightNames[r],
								r == kAclListFolder ? 11.f : 11.5f,
								activeState ? kActiveLabel : 0xB8B8BE,
								1.f,
								TextAlign::Left,
								activeState ? FontWeight::Medium : FontWeight::Regular);
							const float target = row.rights[r] == TriPerm::Deny
								                     ? 0.f
								                     : row.rights[r] == TriPerm::Unset
									                       ? 1.f
									                       : 2.f;
							const float pos = ui.anim.TweenFloat(
								AnimId::MakeKey(
									"props.tri",
									AnimId::HashWide(row.sidString) + static_cast<
										uint64_t>(r)),
								target,
								0.12f,
								ease::OutCubic);
							RenderTriPill(d2d, cell.pill, pos);
						}
						if (model.isDirectory)
						{
							d2d.DrawLabel(
								{
									rl.expandedBox.x + 16.f,
									rl.appliesCombo.y - 4.f,
									170.f,
									30.f
								},
								L"Applies to",
								11.5f,
								kGlyphFaint,
								1.f,
								TextAlign::Left,
								FontWeight::Regular);
							d2d.FillRoundRect(rl.appliesCombo, 6.f, kComboBg, 1.f);
							d2d.DrawLabel(
								{
									rl.appliesCombo.x + 8.f,
									rl.appliesCombo.y,
									rl.appliesCombo.w - 28.f,
									rl.appliesCombo.h
								},
								kAclScopeNames[static_cast<size_t>(row.scope)],
								11.f,
								kValueNormal,
								1.f,
								TextAlign::Center,
								FontWeight::Regular);
							DrawChevron(
								d2d,
								rl.appliesCombo.Right() - 12.f,
								rl.appliesCombo.CenterY(),
								false,
								kGlyphFaint,
								1.f,
								1.3f);
							RenderDivider(
								d2d,
								rl.header.x,
								rl.header.Right(),
								rl.expandedBox.Bottom());
						}
					};
					if (expand < 0.999f)
					{
						auto clip    = d2d.PushRoundedClip(rl.expandedBox, 6.f);
						auto opacity = d2d.PushOpacity(expand);
						renderExpanded();
					}
					else renderExpanded();
				}
			}

			// "+ Add user or group…" closing row.
			const bool addHov = ui.input.IsHovered(L.addRow);
			if (addHov) d2d.FillRect(L.addRow, 0xFFFFFF, 0.03f);
			d2d.DrawLabel(
				{L.addRow.x + 16.f, L.addRow.y, 300.f, L.addRow.h},
				L"+ Add user or group…",
				12.5f,
				kLinkText,
				1.f,
				TextAlign::Left,
				FontWeight::Medium);

			RenderScrollbar(d2d, L.principalsClip, L.accessContentH, rs.accessScroll);
		}

		// --- pinned footer ---
		if (!model.aclErrorText.empty())
		{
			d2d.DrawLabel(
				{kPropsWinW * 0.5f - 180.f, L.footerBand.y + 4.f, 360.f, 24.f},
				model.aclErrorText,
				11.f,
				0xE5A50A,
				0.95f,
				TextAlign::Center,
				FontWeight::Regular);
		}
		if (model.lockoutConfirmPending)
		{
			// Inline confirmation strip — no modal scrim, per the locked spec.
			d2d.FillRoundRect(L.lockoutStrip, 8.f, 0x2E2A20, 1.f);
			d2d.DrawLabel(
				{L.lockoutStrip.x + 12.f, L.lockoutStrip.y, 210.f, L.lockoutStrip.h},
				L"Apply anyway? You may lose access.",
				11.5f,
				0xE5A50A,
				1.f,
				TextAlign::Left,
				FontWeight::Regular);
			RenderPillButton(
				d2d,
				L.lockoutYes,
				L"Apply",
				false,
				true,
				ui.input.IsHovered(L.lockoutYes));
			RenderPillButton(
				d2d,
				L.lockoutNo,
				L"Cancel",
				false,
				true,
				ui.input.IsHovered(L.lockoutNo));
		}
		else
		{
			const bool sysHov = ui.input.IsHovered(L.systemDialogBtn);
			d2d.FillRoundRect(L.systemDialogBtn, 6.f, kComboBg, 1.f);
			if (sysHov) d2d.FillRoundRect(L.systemDialogBtn, 6.f, 0xFFFFFF, 0.05f);
			d2d.DrawLabel(
				{
					L.systemDialogBtn.x + 11.f,
					L.systemDialogBtn.y,
					L.systemDialogBtn.w - 26.f,
					L.systemDialogBtn.h
				},
				L"System dialog",
				11.5f,
				0xB8B8BE,
				1.f,
				TextAlign::Left,
				FontWeight::Regular);
			DrawExternalLink(
				d2d,
				L.systemDialogBtn.Right() - 19.f,
				L.systemDialogBtn.CenterY(),
				kGlyphFaint,
				1.f);

			RenderPillButton(
				d2d,
				L.undoBtn,
				L"Undo",
				false,
				model.undoDepth > 0 && !busy,
				ui.input.IsHovered(L.undoBtn));
		}

		// Busy spinner over the principals box while a write is in flight.
		if (busy)
		{
			const float     cx     = L.principalsBox.CenterX();
			const float     cy     = L.principalsBox.CenterY();
			constexpr float kSweep = 4.71238898f;
			const float     start  = rs.spinPhase * 6.2831853f;
			for (int seg = 0; seg < 28; ++seg)
			{
				const float a0 = start + kSweep * (static_cast<float>(seg) / 28.f);
				const float a1 = start + kSweep * (static_cast<float>(seg + 1) / 28.f);
				d2d.DrawLine(
					cx + std::cos(a0) * 12.f,
					cy + std::sin(a0) * 12.f,
					cx + std::cos(a1) * 12.f,
					cy + std::sin(a1) * 12.f,
					kAccentBlue,
					0.9f,
					2.f);
			}
		}
	}

	inline void RenderAddPrincipalPage(
		UiContext &             ui,
		const PropertiesModel & model,
		const PropsLayout &     L,
		const PropsRenderState &rs)
	{
		auto &d2d = ui.d2d;

		// --- flat search entry: zero focus ring, zero glow (locked) ---
		d2d.FillRoundRect(L.searchEntry, 9.f, kBoxBg, 1.f);
		DrawMagnifier(
			d2d,
			L.searchEntry.x + 18.f,
			L.searchEntry.CenterY() - 0.5f,
			kGlyphFaint,
			1.f);

		constexpr float kFont = 12.5f;
		const float     textX = L.searchEntry.x + 36.f;
		const float     clipW = L.searchEntry.Right() - 12.f - textX;
		{
			auto clip = d2d.PushClip({textX, L.searchEntry.y, clipW, L.searchEntry.h});
			if (model.addQuery.empty() && rs.searchPreedit.empty())
			{
				d2d.DrawLabel(
					{textX, L.searchEntry.y, clipW, L.searchEntry.h},
					L"Filter users or groups…",
					kFont,
					0x7A7A84,
					1.f,
					TextAlign::Left,
					FontWeight::Regular);
			}
			else
			{
				const std::wstring_view committed = model.addQuery;
				const float committedW = d2d.MeasureTextWidth(committed, kFont);
				d2d.DrawLabel(
					{textX, L.searchEntry.y, clipW, L.searchEntry.h},
					committed,
					kFont,
					kValueStrong,
					1.f,
					TextAlign::Left,
					FontWeight::Regular);
				float preeditW = 0.f;
				if (!rs.searchPreedit.empty())
				{
					preeditW = d2d.MeasureTextWidth(rs.searchPreedit, kFont);
					d2d.DrawLabel(
						{
							textX + committedW,
							L.searchEntry.y,
							clipW - committedW,
							L.searchEntry.h
						},
						rs.searchPreedit,
						kFont,
						kValueStrong,
						0.92f,
						TextAlign::Left,
						FontWeight::Regular);
					d2d.FillRect(
						{textX + committedW, L.searchEntry.Bottom() - 8.f, preeditW, 1.f},
						kValueStrong,
						0.65f);
				}
				if (rs.searchFocused && static_cast<int>(rs.searchCaretTime * 2.f) % 2 ==
					0)
				{
					// Caret sits after the committed prefix up to the caret pos.
					const float caretW = d2d.MeasureTextWidth(
						committed.substr(0, (std::min)(rs.searchCaret, committed.size())),
						kFont);
					d2d.FillRect(
						{
							textX + caretW + preeditW + 1.f,
							L.searchEntry.y + 9.f,
							1.4f,
							16.f
						},
						kAccentBlue,
						1.f);
				}
			}
		}

		// --- candidate boxed list (inner scroll) ---
		BeginBox(d2d, L.candidateBox);
		{
			auto clip = d2d.PushRoundedClip(L.candidateClip, 10.f);
			if (model.filteredCandidates.empty())
			{
				d2d.DrawLabel(
					{L.candidateBox.x, L.candidateBox.y + 20.f, L.candidateBox.w, 24.f},
					model.principalLookupBusy
						? L"Searching…"
						: L"No matching users or groups",
					12.f,
					kLabelMuted,
					0.9f,
					TextAlign::Center,
					FontWeight::Regular);
			}
			for (size_t i = 0; i < L.candidateRows.size(); ++i)
			{
				const Rect &              row  = L.candidateRows[i];
				const PrincipalCandidate &cand =
						model.candidates[model.filteredCandidates[i]];
				const bool hov = ui.input.IsHovered(row);
				if (hov) d2d.FillRect(row, 0xFFFFFF, 0.03f);

				DrawPersonIcon(
					d2d,
					row.x + 26.f,
					row.CenterY() - 1.f,
					cand.selected ? 0xB8B8BE : kGlyphFaint,
					1.f,
					cand.isGroup);
				d2d.DrawLabel(
					{row.x + 60.f, row.y + 7.f, row.w - 120.f, 20.f},
					cand.name,
					12.5f,
					cand.selected ? kValueStrong : kValueNormal,
					1.f,
					TextAlign::Left,
					FontWeight::Medium);
				d2d.DrawLabel(
					{row.x + 60.f, row.y + 25.f, row.w - 120.f, 18.f},
					cand.subtitle,
					11.f,
					kGlyphFaint,
					1.f,
					TextAlign::Left,
					FontWeight::Regular);

				// Circular check indicator.
				const Rect &check = L.candidateChecks[i];
				if (cand.selected)
				{
					d2d.FillCircle(
						check.CenterX(),
						check.CenterY(),
						9.f,
						kAccentBlue,
						1.f);
					DrawCheck(
						d2d,
						check.CenterX(),
						check.CenterY(),
						8.f,
						0xFFFFFF,
						1.f,
						1.6f);
				}
				else
				{
					d2d.DrawCircle(
						check.CenterX(),
						check.CenterY(),
						9.f,
						0xFFFFFF,
						0.22f,
						1.3f);
				}
				if (i + 1 < L.candidateRows.size())
					RenderDivider(d2d, row.x, row.Right(), row.Bottom());
			}
			RenderScrollbar(d2d, L.candidateClip, L.addContentH, rs.addScroll);
		}

		// --- pinned initial permissions row ---
		if (L.initialPermRow.w > 0.f)
		{
			BeginBox(d2d, L.initialPermRow);
			d2d.DrawLabel(
				{
					L.initialPermRow.x + 16.f,
					L.initialPermRow.y,
					180.f,
					L.initialPermRow.h
				},
				L"Initial permissions",
				12.5f,
				kValueSoft,
				1.f,
				TextAlign::Left,
				FontWeight::Regular);
			const bool hov = ui.input.IsHovered(L.initialPermCombo);
			if (hov) d2d.FillRoundRect(L.initialPermCombo, 6.f, 0xFFFFFF, 0.05f);
			d2d.DrawLabel(
				{
					L.initialPermCombo.x,
					L.initialPermCombo.y,
					L.initialPermCombo.w - 18.f,
					L.initialPermCombo.h
				},
				kInitialPermNames[static_cast<size_t>(model.initialPerm)],
				12.f,
				kAccentText,
				1.f,
				TextAlign::Right,
				FontWeight::Regular);
			DrawChevron(
				d2d,
				L.initialPermCombo.Right() - 8.f,
				L.initialPermCombo.CenterY(),
				false,
				kGlyphFaint,
				1.f);
		}
	}
}

// Master frame entry: paints the whole 448×512 client for the active page.
export inline void RenderPropsFrame(
	UiContext &             ui,
	const PropertiesModel & model,
	PropsPage               page,
	const PropsRenderState &rs)
{
	auto &d2d = ui.d2d;
	d2d.Clear(pui::kSurface, 1.f);
	const float pg = ui.anim.TweenFloat(
		AnimId::Make("props.page", 0),
		static_cast<float>(static_cast<int>(page)),
		0.20f,
		ease::GnomeStandard);
	const float switcher = ui.anim.TweenFloat(
		AnimId::Make("props.switcher", 0),
		page == PropsPage::General ? 0.f : 1.f,
		0.16f,
		ease::OutCubic);
	const float enter = ui.anim.TweenFloat(
		AnimId::Make("props.enter", 0),
		1.f,
		0.14f,
		ease::OutCubic);
	const int   lo         = static_cast<int>(std::floor(pg));
	const float frac       = pg - static_cast<float>(lo);
	const bool  moving     = frac >= 0.001f && frac <= 0.999f;
	auto        renderPage = [&](PropsPage p)
	{
		const float scroll = p == PropsPage::General
			                     ? rs.generalScroll
			                     : p == PropsPage::Access
				                       ? rs.accessScroll
				                       : rs.addScroll;
		const PropsLayout L = ComputePropsLayout(
			model,
			p,
			scroll,
			rs.expandT,
			rs.expandCtx);
		switch (p)
		{
			case PropsPage::General:
				pui::RenderGeneralPage(ui, model, L, rs);
				break;
			case PropsPage::Access:
				pui::RenderAccessPage(ui, model, L, rs);
				break;
			case PropsPage::AddPrincipal:
				pui::RenderAddPrincipalPage(ui, model, L, rs);
				break;
		}
	};
	auto render = [&]()
	{
		if (moving)
		{
			{
				auto tr = d2d.PushTranslate(-frac * kPropsWinW, 0.f);
				renderPage(static_cast<PropsPage>(lo));
			}
			{
				auto tr = d2d.PushTranslate((1.f - frac) * kPropsWinW, 0.f);
				renderPage(static_cast<PropsPage>(lo + 1));
			}
		}
		else renderPage(static_cast<PropsPage>(frac > 0.999f ? lo + 1 : lo));
		pui::RenderHeaderBand(d2d);
		if (moving)
		{
			{
				auto opacity = d2d.PushOpacity(1.f - frac);
				pui::RenderHeaderChrome(ui, model, static_cast<PropsPage>(lo), switcher);
			}
			{
				auto opacity = d2d.PushOpacity(frac);
				pui::RenderHeaderChrome(
					ui,
					model,
					static_cast<PropsPage>(lo + 1),
					switcher);
			}
		}
		else pui::RenderHeaderChrome(
			ui,
			model,
			static_cast<PropsPage>(frac > 0.999f ? lo + 1 : lo),
			switcher);
	};
	if (enter < 0.999f)
	{
		auto opacity = d2d.PushOpacity(enter);
		auto tr      = d2d.PushTranslate(0.f, (1.f - enter) * 6.f);
		render();
	}
	else render();
}
