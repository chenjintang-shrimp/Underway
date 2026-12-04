module;
#include <Windows.h>
#include <d2d1.h>
#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>
#include <vector>

export module files.m3_ui;
import shell.layout;
import shell.color;
import shell.d2d;
import shell.anim;
import shell.ui_core;
import files.layout;
import files.model;
import files.preview;

// ---------------------------------------------------------------------------
// files.m3_ui — the M3 efficiency overlay kit: the type-to-filter floating
// pill, the in-place breadcrumb search bar, the Quick Look preview card and
// the dual-pane path strips. Painters and hit-tests share ONE geometry
// source per widget (the transfer_ui lesson); nothing here says the names of
// shortcuts or marketing copy — design red lines apply.
// ---------------------------------------------------------------------------

namespace m3ui_detail
{
	// Segmented-arc spinner in the transfer ring's lineage: a 270° accent
	// arc rotating with `phase` ([0,1) = one revolution).
	inline void DrawSpinnerArc(
		D2DContext &d2d,
		float       cx,
		float       cy,
		float       radius,
		float       phase,
		unsigned    rgb,
		float       alpha,
		float       stroke)
	{
		constexpr float kSweep = 4.71238898f; // 270 degrees in radians
		const float     start  = phase * 6.2831853f;
		constexpr int   kSegs  = 36;
		for (int seg = 0; seg < kSegs; ++seg)
		{
			const float a0 = start + kSweep * (static_cast<float>(seg) / kSegs);
			const float a1 = start + kSweep * (static_cast<float>(seg + 1) / kSegs);
			d2d.DrawLine(
				cx + std::cos(a0) * radius,
				cy + std::sin(a0) * radius,
				cx + std::cos(a1) * radius,
				cy + std::sin(a1) * radius,
				rgb,
				alpha,
				stroke);
		}
	}

	// Spec-exact magnifier (docs/underway-files-spec.svg FLOAT 2): the ring
	// is a circle stroked 1.5 DIP, the handle a round-cap segment angled 45°.
	inline void DrawMagnifier(
		D2DContext &d2d,
		float       cx,
		float       cy,
		unsigned    rgb,
		float       alpha)
	{
		d2d.DrawCircle(cx, cy, 4.8f, rgb, alpha, 1.5f);
		d2d.DrawLine(cx + 3.8f, cy + 3.8f, cx + 7.f, cy + 7.f, rgb, alpha, 1.5f);
	}

	// Small round-cap cross glyph centred on (cx, cy), arm half-length 3 DIP.
	inline void DrawCrossGlyph(
		D2DContext &d2d,
		float       cx,
		float       cy,
		unsigned    rgb,
		float       alpha,
		float       arm = 3.f)
	{
		d2d.DrawLine(cx - arm, cy - arm, cx + arm, cy + arm, rgb, alpha, 1.3f);
		d2d.DrawLine(cx + arm, cy - arm, cx - arm, cy + arm, rgb, alpha, 1.3f);
	}
}

// --- type-to-filter floating pill --------------------------------------------
//
// ComputeFilterPillClearRect and the QuickLook hit test live in
// files.layout — hit geometry is pure DIP math and the unit tests must
// pin it without pulling the D2D import chain into the test target.

// Spec: docs/underway-files-spec.svg FLOAT 2. Shadow +2/+2, body #2A2A30
// with a 60% accent focus ring, hand-drawn magnifier, committed text plus
// the IME preedit underlined, the accent caret at the end, and the × clear
// button hugging the right edge. `caretTime` drives the 500ms square wave.
export inline void RenderFilterPill(
	UiContext &       ui,
	Rect              pill,
	std::wstring_view text,
	std::wstring_view preedit,
	bool              caretVisible,
	float             caretTime)
{
	auto &d2d = ui.d2d;

	// Elevation: offset shadow first, the surface always above it.
	d2d.FillRoundRect(pill.Offset(2.f, 2.f), pill.h * 0.5f, 0x000000, 0.28f);
	d2d.FillRoundRect(pill, pill.h * 0.5f, 0x2A2A30, 1.f);
	d2d.DrawRoundRect(pill, pill.h * 0.5f, Gnome::kAccent, 0.60f, 1.2f);

	m3ui_detail::DrawMagnifier(d2d, pill.x + 18.f, pill.y + pill.h * 0.5f, 0x99C1F1, 1.f);

	constexpr float kFont  = 13.f;
	constexpr float kTextX = 34.f;
	auto            clip   = d2d.PushClip(
		{
			pill.x + kTextX,
			pill.y,
			(std::max)(0.f, pill.Right() - 34.f - pill.x - kTextX),
			pill.h
		});

	const float textW    = d2d.MeasureTextWidth(text, kFont);
	const float preeditW = preedit.empty() ? 0.f : d2d.MeasureTextWidth(preedit, kFont);
	const Rect  textRect{pill.x + kTextX, pill.y, pill.w - kTextX - 34.f, pill.h};
	d2d.DrawLabel(
		textRect,
		text,
		kFont,
		Gnome::kFg,
		1.f,
		TextAlign::Left,
		FontWeight::Regular);
	if (!preedit.empty())
	{
		const Rect preeditRect{
			pill.x + kTextX + textW,
			pill.y,
			(std::max)(0.f, textRect.w - textW),
			pill.h
		};
		d2d.DrawLabel(
			preeditRect,
			preedit,
			kFont,
			Gnome::kFg,
			0.92f,
			TextAlign::Left,
			FontWeight::Regular);
		// IME preedit underline: a 1 DIP hairline hugging the text baseline.
		d2d.FillRect(
			{preeditRect.x, pill.y + pill.h - 8.f, preeditW, 1.f},
			Gnome::kFg,
			0.65f);
	}

	// Accent caret at the very end of the input, 500ms square wave.
	if (caretVisible && static_cast<int>(caretTime * 2.f) % 2 == 0)
	{
		const float caretX = pill.x + kTextX + textW + preeditW + 1.f;
		d2d.FillRect({caretX, pill.y + 9.5f, 1.5f, 15.f}, Gnome::kAccent, 1.f);
	}

	// Clear button: quiet circle with a round-cap cross.
	const Rect clearRect = ComputeFilterPillClearRect(pill);
	const bool hov       = ui.input.IsHovered(clearRect);
	d2d.FillCircle(
		pill.Right() - 17.f,
		pill.y + pill.h * 0.5f,
		9.f,
		0xFFFFFF,
		hov ? 0.14f : 0.07f);
	m3ui_detail::DrawCrossGlyph(
		d2d,
		pill.Right() - 17.f,
		pill.y + pill.h * 0.5f,
		0xB8B8BE,
		1.f);
}

// --- in-place breadcrumb search bar -------------------------------------------

// The × clear button's hit rect inside the search bar.
export inline Rect ComputeSearchBarClearRect(Rect bar)
{
	const float cx = bar.Right() - 17.f;
	const float cy = bar.CenterY();
	return {cx - 13.f, cy - 13.f, 26.f, 26.f};
}

// Reuses the breadcrumb bar rectangle: the dark field language plus the
// accent focus ring, the magnifier on the left, horizontally scrolled text
// clipped inside, the IME preedit underlined, the accent caret at the end,
// a spinning arc while a scan is alive, and the × clear button.
export inline void RenderSearchBar(
	UiContext &       ui,
	Rect              bar,
	std::wstring_view text,
	std::wstring_view preedit,
	bool              searching,
	float             spinPhase,
	float             caretTime)
{
	auto &d2d = ui.d2d;

	d2d.FillRoundRect(bar, 9.f, Gnome::kControlBg, 1.f);
	d2d.DrawRoundRect(bar, 9.f, Gnome::kAccent, 1.f, 1.4f);

	m3ui_detail::DrawMagnifier(d2d, bar.x + 17.f, bar.CenterY(), 0x99C1F1, 0.95f);

	constexpr float kFont    = 12.5f;
	constexpr float kTextX   = 32.f;
	const float     rightPad = 34.f;
	const float     clipW    = (std::max)(0.f, bar.w - kTextX - rightPad);
	auto            clip     = d2d.PushClip({bar.x + kTextX, bar.y, clipW, bar.h});

	const float textW    = d2d.MeasureTextWidth(text, kFont);
	const float preeditW = preedit.empty() ? 0.f : d2d.MeasureTextWidth(preedit, kFont);
	// Scroll horizontally so the caret (always at the end) stays visible.
	const float overflow = (std::max)(0.f, textW + preeditW + 4.f - clipW);
	const float textX    = bar.x + kTextX - overflow;

	const Rect textRect{textX, bar.y, clipW + overflow, bar.h};
	d2d.DrawLabel(
		textRect,
		text,
		kFont,
		Gnome::kFg,
		1.f,
		TextAlign::Left,
		FontWeight::Regular);
	if (!preedit.empty())
	{
		const Rect preeditRect{textX + textW, bar.y, preeditW + 4.f, bar.h};
		d2d.DrawLabel(
			preeditRect,
			preedit,
			kFont,
			Gnome::kFg,
			0.92f,
			TextAlign::Left,
			FontWeight::Regular);
		d2d.FillRect(
			{textX + textW, bar.Bottom() - 7.f, preeditW, 1.f},
			Gnome::kFg,
			0.65f);
	}
	if (static_cast<int>(caretTime * 2.f) % 2 == 0)
	{
		const float caretX = textX + textW + preeditW + 1.f;
		d2d.FillRect({caretX, bar.y + 8.f, 1.5f, bar.h - 16.f}, Gnome::kAccent, 1.f);
	}

	// Scanning spinner: a thin rotating arc right before the clear button.
	if (searching)
	{
		m3ui_detail::DrawSpinnerArc(
			d2d,
			bar.Right() - 38.f,
			bar.CenterY(),
			6.f,
			spinPhase,
			Gnome::kAccent,
			0.9f,
			1.4f);
	}

	const Rect clearRect = ComputeSearchBarClearRect(bar);
	const bool hov       = ui.input.IsHovered(clearRect);
	d2d.FillCircle(bar.Right() - 17.f, bar.CenterY(), 8.f, 0xFFFFFF, hov ? 0.14f : 0.07f);
	m3ui_detail::DrawCrossGlyph(
		d2d,
		bar.Right() - 17.f,
		bar.CenterY(),
		0xB8B8BE,
		1.f,
		2.6f);
}

// --- Quick Look preview overlay --------------------------------------------------

// Centred dark card over a dimmed backdrop (docs/underway-files-spec.svg
// FLOAT 3). The stage renders per PreviewKind —
// bitmaps contain-fitted, text with a gutter of line numbers, folders and
// binaries as summary cards, errors as plain captions. Real information
// only in the subtitle; never a single marketing word.
// Mirrors ComputeQuickLookLayout's card-relative geometry during a morph.
inline QuickLookLayout QuickLookLayoutForCard(Rect card)
{
	QuickLookLayout ql{};
	ql.card     = card;
	ql.header   = {card.x + 20.f, card.y + 14.f, (std::max)(0.f, card.w - 120.f), 40.f};
	ql.closeBtn = {card.Right() - 24.f - 12.f, card.y + 28.f - 12.f, 24.f, 24.f};
	ql.openBtn  = {card.Right() - 54.f - 12.f, card.y + 28.f - 12.f, 24.f, 24.f};
	ql.stage    = {
		card.x + 20.f,
		card.y + 62.f,
		(std::max)(0.f, card.w - 40.f),
		(std::max)(0.f, card.h - 90.f)
	};
	const float midY = ql.stage.CenterY();
	ql.prevBtn       = {ql.stage.x + 20.f - 13.f, midY - 13.f, 26.f, 26.f};
	ql.nextBtn       = {ql.stage.Right() - 20.f - 13.f, midY - 13.f, 26.f, 26.f};
	return ql;
}

export inline void RenderQuickLookOverlay(
	UiContext &            ui,
	const QuickLookLayout &finalLayout,
	float                  windowW,
	float                  windowH,
	const PreviewData &    data,
	ID2D1Bitmap *          bitmap,
	float                  textScrollY,
	float                  spinPhase,
	float                  appearT,
	Rect                   morphRect,
	bool                   useMorph)
{
	auto &                d2d = ui.d2d;
	const float           t = (std::clamp)(appearT, 0.f, 1.f);
	const QuickLookLayout ql = useMorph ? QuickLookLayoutForCard(morphRect) : finalLayout;

	// Dim the whole window behind the card.
	d2d.FillRect(Rect::FromSize(windowW, windowH), 0x000000, 0.45f * t);

	auto        fade  = d2d.PushOpacity(t);
	const float scale = useMorph ? 1.f : 0.97f + 0.03f * t;
	auto        zoom  = d2d.PushScale(scale, scale, ql.card.CenterX(), ql.card.CenterY());

	// Shadow then card surface.
	d2d.FillRoundRect(ql.card.Offset(4.f, 4.f), 14.f, 0x000000, 0.32f);
	d2d.FillRoundRect(ql.card, 14.f, 0x222226, 1.f);
	d2d.DrawRoundRect(ql.card, 14.f, 0xFFFFFF, 0.12f, 1.f);

	// Header: semibold title, muted real-information subtitle.
	const Rect titleRect{ql.header.x, ql.header.y, ql.header.w, 20.f};
	d2d.DrawLabel(
		titleRect,
		data.fileName,
		13.f,
		Gnome::kFg,
		1.f,
		TextAlign::Left,
		FontWeight::SemiBold);
	const std::wstring subtitle = FormatPreviewSubtitle(data);
	if (!subtitle.empty())
	{
		const Rect subRect{ql.header.x, ql.header.y + 21.f, ql.header.w, 16.f};
		d2d.DrawLabel(
			subRect,
			subtitle,
			11.f,
			Gnome::kFgMuted,
			0.95f,
			TextAlign::Left,
			FontWeight::Regular);
	}

	// Corner buttons: quiet circles with hand-drawn glyphs.
	{
		const bool openHov = ui.input.IsHovered(ql.openBtn);
		d2d.FillCircle(
			ql.openBtn.CenterX(),
			ql.openBtn.CenterY(),
			12.f,
			0xFFFFFF,
			openHov ? 0.14f : 0.07f);
		const float ox = ql.openBtn.CenterX();
		const float oy = ql.openBtn.CenterY();
		// Open-externally arrow: a diagonal stroke plus the corner hook.
		d2d.DrawLine(ox - 4.f, oy + 4.f, ox + 4.f, oy - 4.f, 0xD8D8DC, 1.f, 1.4f);
		d2d.DrawLine(ox - 1.f, oy - 4.f, ox + 4.f, oy - 4.f, 0xD8D8DC, 1.f, 1.4f);
		d2d.DrawLine(ox + 4.f, oy - 4.f, ox + 4.f, oy + 1.f, 0xD8D8DC, 1.f, 1.4f);
	}
	{
		const bool closeHov = ui.input.IsHovered(ql.closeBtn);
		d2d.FillCircle(
			ql.closeBtn.CenterX(),
			ql.closeBtn.CenterY(),
			12.f,
			0xFFFFFF,
			closeHov ? 0.16f : 0.09f);
		d2d.DrawLine(
			ql.closeBtn.CenterX() - 3.5f,
			ql.closeBtn.CenterY() - 3.5f,
			ql.closeBtn.CenterX() + 3.5f,
			ql.closeBtn.CenterY() + 3.5f,
			0xFFFFFF,
			1.f,
			1.5f);
		d2d.DrawLine(
			ql.closeBtn.CenterX() + 3.5f,
			ql.closeBtn.CenterY() - 3.5f,
			ql.closeBtn.CenterX() - 3.5f,
			ql.closeBtn.CenterY() + 3.5f,
			0xFFFFFF,
			1.f,
			1.5f);
	}

	// Preview stage.
	d2d.FillRoundRect(ql.stage, 8.f, 0x18181C, 1.f);
	{
		auto stageClip = d2d.PushRoundedClip(ql.stage, 8.f);
		switch (data.kind)
		{
			case PreviewKind::Loading:
			case PreviewKind::None:
				m3ui_detail::DrawSpinnerArc(
					d2d,
					ql.stage.CenterX(),
					ql.stage.CenterY(),
					14.f,
					spinPhase,
					Gnome::kAccent,
					0.9f,
					2.f);
				break;

			case PreviewKind::Image:
			case PreviewKind::Svg:
			{
				if (bitmap)
				{
					const D2D1_SIZE_F bmpSize = bitmap->GetSize();
					const Rect        fit     = ComputeAspectFitRect(
						ql.stage.Inset(8.f),
						bmpSize.width,
						bmpSize.height);
					d2d.DrawBitmap(fit, bitmap, 1.f);
				}
				else
				{
					m3ui_detail::DrawSpinnerArc(
						d2d,
						ql.stage.CenterX(),
						ql.stage.CenterY(),
						14.f,
						spinPhase,
						Gnome::kAccent,
						0.9f,
						2.f);
				}
				break;
			}

			case PreviewKind::Text:
			{
				constexpr float kGutterW = 44.f;
				constexpr float kLineH   = 17.f;
				constexpr float kFont    = 11.5f;
				// Line-number gutter with its own hairline divider.
				d2d.FillRect(
					{ql.stage.x, ql.stage.y, kGutterW, ql.stage.h},
					0xFFFFFF,
					0.03f);
				d2d.FillRect(
					{ql.stage.x + kGutterW, ql.stage.y, 1.f, ql.stage.h},
					0xFFFFFF,
					0.07f);

				const float firstLineF = textScrollY / kLineH;
				const size_t firstLine = static_cast<size_t>((std::max)(0.f, firstLineF));
				const float yOffset = ql.stage.y + 8.f - textScrollY + static_cast<float>(
					firstLine) * kLineH;
				const size_t visible = static_cast<size_t>(ql.stage.h / kLineH) + 2;
				for (size_t i = firstLine; i < data.textLines.size() && i < firstLine +
				     visible; ++i)
				{
					const float lineY = yOffset + static_cast<float>(i - firstLine) *
							kLineH;
					if (lineY > ql.stage.Bottom()) break;
					d2d.DrawLabel(
						{ql.stage.x + 4.f, lineY, kGutterW - 8.f, kLineH},
						std::to_wstring(i + 1),
						kFont - 1.5f,
						Gnome::kFgMuted,
						0.5f,
						TextAlign::Right,
						FontWeight::Regular);
					d2d.DrawLabelMono(
						{
							ql.stage.x + kGutterW + 8.f,
							lineY,
							ql.stage.w - kGutterW - 16.f,
							kLineH
						},
						data.textLines[i],
						kFont,
						0xD4D4D8,
						0.95f,
						TextAlign::Left);
				}

				// Slim scrollbar mirroring the file list language.
				const float contentH = static_cast<float>(data.textLines.size()) * kLineH
						+ 16.f;
				if (contentH > ql.stage.h)
				{
					const float ratio  = ql.stage.h / contentH;
					const float thumbH = (std::max)(24.f, ql.stage.h * ratio);
					const float maxScr = contentH - ql.stage.h;
					const float thumbY = ql.stage.y +
					(maxScr > 0.f
						 ? (textScrollY / maxScr) * (ql.stage.h - thumbH)
						 : 0.f);
					d2d.FillRoundRect(
						{ql.stage.Right() - 5.f, thumbY, 3.f, thumbH},
						1.5f,
						0xFFFFFF,
						0.22f);
				}
				break;
			}

			case PreviewKind::Folder:
			case PreviewKind::Binary:
			{
				// Summary card: the real shell icon, the name and the
				// information line — nothing else.
				const float cx = ql.stage.CenterX();
				const float cy = ql.stage.CenterY() - 10.f;
				const Rect  iconRect{cx - 24.f, cy - 50.f, 48.f, 48.f};
				d2d.DrawFileIcon(
					iconRect,
					data.fullPath,
					data.kind == PreviewKind::Folder);
				d2d.DrawLabel(
					{ql.stage.x + 16.f, cy + 8.f, ql.stage.w - 32.f, 18.f},
					data.fileName,
					12.5f,
					Gnome::kFg,
					0.95f,
					TextAlign::Center,
					FontWeight::Medium);
				if (!subtitle.empty())
				{
					d2d.DrawLabel(
						{ql.stage.x + 16.f, cy + 28.f, ql.stage.w - 32.f, 16.f},
						subtitle,
						11.f,
						Gnome::kFgMuted,
						0.9f,
						TextAlign::Center,
						FontWeight::Regular);
				}
				break;
			}

			case PreviewKind::Error:
				d2d.DrawLabel(
					{
						ql.stage.x + 20.f,
						ql.stage.CenterY() - 9.f,
						ql.stage.w - 40.f,
						18.f
					},
					data.errorText.empty()
						? L"Unable to preview this item"
						: data.errorText,
					12.f,
					Gnome::kFgMuted,
					0.9f,
					TextAlign::Center,
					FontWeight::Regular);
				break;
		}
	}
	d2d.DrawRoundRect(ql.stage.Inset(0.5f), 7.5f, 0xFFFFFF, 0.08f, 1.f);

	// Edge navigation buttons: dark translucent circles with chevrons.
	auto chevron = [&](Rect btn, bool right)
	{
		const bool hov = ui.input.IsHovered(btn);
		d2d.FillCircle(btn.CenterX(), btn.CenterY(), 13.f, 0x000000, hov ? 0.62f : 0.42f);
		const float cx = btn.CenterX();
		const float cy = btn.CenterY();
		const float dx = right ? 2.f : -2.f;
		d2d.DrawLine(cx - dx, cy - 5.f, cx + dx, cy, 0xFFFFFF, 0.88f, 1.6f);
		d2d.DrawLine(cx + dx, cy, cx - dx, cy + 5.f, 0xFFFFFF, 0.88f, 1.6f);
	};
	chevron(ql.prevBtn, false);
	chevron(ql.nextBtn, true);
}

// --- dual-pane path strip ------------------------------------------------------

// The 28 DIP pane header: a 2 DIP accent line marks the active pane, the
// leaf directory name renders semibold when focused and muted otherwise.
// Parent chains never appear — the tab strip already carries full context.
export inline void RenderPaneHeader(
	UiContext &       ui,
	Rect              paneHeader,
	std::wstring_view currentPath,
	bool              active)
{
	auto &d2d = ui.d2d;
	if (active)
		d2d.FillRect(
			{paneHeader.x, paneHeader.y, paneHeader.w, 2.f},
			Gnome::kAccent,
			0.95f);

	const std::wstring leaf = TabTitleForPath(currentPath);
	const Rect         textRect{
		paneHeader.x + 10.f,
		paneHeader.y,
		(std::max)(0.f, paneHeader.w - 20.f),
		paneHeader.h
	};
	d2d.DrawLabel(
		textRect,
		leaf,
		13.f,
		active ? Gnome::kFg : 0x8A8A92u,
		active ? 1.f : 0.9f,
		TextAlign::Left,
		active ? FontWeight::SemiBold : FontWeight::Regular);

	// Hairline separating the strip from whatever sits below it.
	d2d.FillRect(
		{paneHeader.x, paneHeader.Bottom() - 1.f, paneHeader.w, 1.f},
		0xFFFFFF,
		0.05f);
}
