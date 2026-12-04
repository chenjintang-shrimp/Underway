module;
#include <Windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>
#include <algorithm>
#include <string>
#include <string_view>

export module files.m4_ui;
import shell.layout;
import shell.color;
import shell.d2d;
import shell.ui_core;
import files.layout;
import files.model;

// ---------------------------------------------------------------------------
// files.m4_ui — the M4 grid canvas kit: thumbnail tiles, the rubber-band
// marquee rectangle and the restrained drop-target highlight. Painter and
// hit-test share files.layout geometry — one source of truth, zero drift.
// Design red lines enforced HERE, permanently:
//   - no type labels ("PNG Image"), no resolution stickers, no badges;
//   - no advertising drop banners ("Copy 3 items to ...") — a quiet accent
//     frame is the whole answer;
//   - tiles carry at most two centered lines of filename, nothing else.
// ---------------------------------------------------------------------------

export struct GridTileStyle
{
	bool  selected{false};
	bool  dropHover{false}; // this folder tile is the current drop destination
	float hoverT{0.f};      // animated hover intensity [0,1]
	float pressT{0.f};      // pressed-in intensity [0,1]
	bool  cutDim{false};    // clipboard-cut half-alpha ghosting
	bool  paneDim{false};   // inactive split pane mutes the accent
};

namespace m4ui_detail
{
	// One cached wrapping text format for the two-line tile label. Segoe UI
	// centered, character-level trimming ellipsis — DirectWrite applies the
	// trimming to the last visible line when the layout height caps the box
	// at two lines. Device-independent, so a static instance is safe.
	inline IDWriteTextFormat *TileLabelFormat(D2DContext &d2d)
	{
		static Microsoft::WRL::ComPtr<IDWriteTextFormat> format;
		if (!format && d2d.dwFactory)
		{
			if (FAILED(
				d2d.dwFactory->CreateTextFormat(
					L"Segoe UI",
					nullptr,
					DWRITE_FONT_WEIGHT_NORMAL,
					DWRITE_FONT_STYLE_NORMAL,
					DWRITE_FONT_STRETCH_NORMAL,
					12.f,
					L"",
					&format)))
				return nullptr;
			format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
			format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
			format->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
			// The trimming sign is a plain IDWriteInlineObject produced by the
			// base factory — there is no IDWriteTrimming interface at all.
			Microsoft::WRL::ComPtr<IDWriteInlineObject> trimmingSign;
			if (SUCCEEDED(
				d2d.dwFactory->CreateEllipsisTrimmingSign(format.Get(), &trimmingSign)))
			{
				DWRITE_TRIMMING options{};
				options.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
				format->SetTrimming(&options, trimmingSign.Get());
			}
		}
		return format.Get();
	}
}

// One 114–156 x 122 DIP tile: rounded card state layers, the 64 DIP
// thumbnail stage (real bitmap aspect-fit inside, or the big shell icon on
// a faint tray), and the centered filename band. `bitmap` may be null — the
// icon path covers it, the decode never blocks the frame.
export inline void RenderGridTile(
	UiContext &          ui,
	Rect                 tile,
	const FileEntry &    entry,
	ID2D1Bitmap *        bitmap,
	const GridTileStyle &style)
{
	auto &      d2d          = ui.d2d;
	const float contentAlpha = style.cutDim ? 0.5f : 1.f;

	// --- card state layers (all rounded 10, all additive) ---
	// Hover rides the non-selected canvas; selection wins the fill but the
	// press still deepens it.
	if (style.selected)
	{
		const float dim = style.paneDim ? 0.72f : 1.f;
		d2d.FillRoundRect(tile, 10.f, Gnome::kAccent, 0.22f * dim);
		d2d.DrawRoundRect(tile, 10.f, Gnome::kAccent, 0.48f * dim, 1.f);
	}
	else if (style.hoverT > 0.001f || style.pressT > 0.001f)
	{
		const float a = 0.06f * style.hoverT + 0.05f * style.pressT;
		if (a > 0.001f) d2d.FillRoundRect(tile, 10.f, 0xFFFFFF, (std::min)(a, 0.14f));
	}
	if (style.dropHover)
	{
		d2d.FillRoundRect(tile, 10.f, Gnome::kAccent, 0.18f);
		d2d.DrawRoundRect(tile, 10.f, Gnome::kAccent, 0.80f, 1.5f);
	}

	// --- thumbnail stage ---
	const Rect stage = GridItemThumbRect(tile);
	if (bitmap)
	{
		const D2D1_SIZE_F px  = bitmap->GetSize();
		const Rect        fit = ComputeAspectFitRect(stage, px.width, px.height);
		{
			// Rounded 8 DIP clip keeps the pixels inside the card geometry.
			auto clip = d2d.PushRoundedClip({fit.x, fit.y, fit.w, fit.h}, 8.f);
			d2d.DrawBitmap(fit, bitmap, contentAlpha);
		}
	}
	else
	{
		// Icon tray: a faint 56 DIP rounded backing with the crisp 48 DIP
		// shell glyph centered — folders and plain files stay instant.
		const Rect tray{stage.CenterX() - 28.f, stage.CenterY() - 28.f, 56.f, 56.f};
		d2d.FillRoundRect(tray, 12.f, 0xFFFFFF, 0.04f * contentAlpha);
		const Rect icon{stage.CenterX() - 24.f, stage.CenterY() - 24.f, 48.f, 48.f};
		d2d.DrawFileIcon(icon, entry.fullPath, entry.isDirectory, contentAlpha);
	}

	// --- filename band: max two lines, centered, character-ellipsis ---
	const Rect labelRect = GridItemLabelRect(tile);
	if (IDWriteTextFormat *format = m4ui_detail::TileLabelFormat(d2d))
	{
		Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
		if (SUCCEEDED(
			d2d.dwFactory->CreateTextLayout(
				entry.name.data(),
				static_cast<UINT32>(entry.name.size()),
				format,
				labelRect.w,
				labelRect.h,
				&layout)))
		{
			Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush;
			const float                                  textAlpha = 0.92f * contentAlpha;
			if (SUCCEEDED(
				d2d.renderTarget->CreateSolidColorBrush(
					D2D1::ColorF(1.f, 1.f, 1.f, textAlpha),
					&brush)))
			{
				d2d.renderTarget->DrawTextLayout(
					{labelRect.x, labelRect.y},
					layout.Get(),
					brush.Get(),
					D2D1_DRAW_TEXT_OPTIONS_CLIP);
			}
		}
	}
}

// Rubber-band marquee: clipped to the pane viewport, the band is a 16%
// accent fill with a 65% accent hairline inset half a pixel for crisp
// edges. The rectangle arrives in window coordinates already.
export inline void RenderMarqueeBox(UiContext &ui, Rect viewport, Rect band)
{
	auto &d2d  = ui.d2d;
	auto  clip = d2d.PushClip(viewport);
	d2d.FillRect(band, Gnome::kAccent, 0.16f);
	d2d.DrawRoundRect(band.Inset(0.5f), 0.f, Gnome::kAccent, 0.65f, 1.f);
}

// The restrained drop-target frame: 5% accent mist + 55% accent 1.5px
// stroke over a sidebar row, a folder row or a whole pane. Nothing else —
// the system drag cursor already says copy or move.
export inline void RenderDropTargetHighlight(
	UiContext &ui,
	Rect       target,
	float      radius = 8.f)
{
	auto &d2d = ui.d2d;
	d2d.FillRoundRect(target, radius, Gnome::kAccent, 0.05f);
	d2d.DrawRoundRect(target, radius, Gnome::kAccent, 0.55f, 1.5f);
}
