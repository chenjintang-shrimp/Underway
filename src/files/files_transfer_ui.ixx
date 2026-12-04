module;
#include <algorithm>
#include <cmath>
#include <cwchar>
#include <string>
#include <vector>

export module files.transfer_ui;
import shell.layout;
import shell.color;
import shell.d2d;
import shell.anim;
import shell.ui_core;
import files.layout;
import files.model;
import files.transfer_model;

// ---------------------------------------------------------------------------
// files.transfer_ui — the M2 overlay rendering kit for UnderwayFiles: the
// on-demand header progress ring, the non-blocking transfer queue popover,
// the inline rename editor, the centered dark confirm card and the
// multi-selection summary pill. Pure painting + hit geometry over UiContext;
// hit-tests and painters share ONE row-metric table so they can never drift.
// Red line: zero marketing words anywhere — only real information.
// ---------------------------------------------------------------------------

export constexpr float kTransferRowActiveH        = 62.f;
export constexpr float kTransferRowQueuedH        = 36.f;
export constexpr float kTransferRowConflictExtraH = 48.f;

// Header ring button: a 16 DIP progress ring centred in the 30x28 slot.
// The arc sweeps clockwise from 12 o'clock in the accent blue, amber while
// any task waits on a conflict decision; an idle-but-populated queue shows
// the full ring so the user sees at a glance there is something behind it.
export inline void RenderTransferRingButton(
	UiContext &                   ui,
	Rect                          btn,
	const AggregateTransferState &agg,
	bool                          popoverOpen,
	float                         spinPhase)
{
	auto &d2d = ui.d2d;

	const bool hovered = ui.input.IsHovered(btn);
	const bool pressed = ui.input.IsPressed(btn);
	float      overlay = OverlayAlpha(
		ui,
		AnimId::Make("files.transferbtn", 0),
		hovered,
		pressed,
		0.08f,
		0.14f);
	if (popoverOpen) overlay = (std::max)(overlay, 0.10f);
	if (overlay > 0.003f)
		d2d.FillRoundRect(btn, 7.f, 0xFFFFFF, overlay);

	const float     cx      = btn.CenterX();
	const float     cy      = btn.CenterY();
	constexpr float kRadius = 8.f;
	const unsigned  arcRgb  = agg.hasConflict ? Gnome::kWarning : Gnome::kAccent;

	// Track ring: faint 2 DIP circle.
	for (int seg = 0; seg < 32; ++seg)
	{
		const float a0 = static_cast<float>(seg) / 32.f * 6.2831853f;
		const float a1 = a0 + 0.14f;
		d2d.DrawLine(
			cx + std::cos(a0) * kRadius,
			cy + std::sin(a0) * kRadius,
			cx + std::cos(a1) * kRadius,
			cy + std::sin(a1) * kRadius,
			0xFFFFFF,
			0.20f,
			2.f);
	}

	float fraction = agg.hasActive ? agg.overallProgress : 1.f;
	if (!agg.hasActive && !agg.hasAny) fraction = 0.f;
	fraction = (std::clamp)(fraction, 0.f, 1.f);

	// Scanning tasks have no byte total yet: spin the arc end instead.
	if (agg.hasActive && fraction <= 0.001f)
		fraction = 0.25f;

	const float   sweep = fraction * 6.2831853f;
	const float   start = -1.5707963f + spinPhase * 6.2831853f;
	constexpr int kSegs = 48;
	for (int seg = 0; seg < kSegs; ++seg)
	{
		const float f0 = static_cast<float>(seg) / static_cast<float>(kSegs);
		const float f1 = static_cast<float>(seg + 1) / static_cast<float>(kSegs);
		if (f0 * sweep >= sweep) break;
		const float a0 = start + f0 * sweep;
		const float a1 = start + (std::min)(f1 * sweep, sweep);
		d2d.DrawLine(
			cx + std::cos(a0) * kRadius,
			cy + std::sin(a0) * kRadius,
			cx + std::cos(a1) * kRadius,
			cy + std::sin(a1) * kRadius,
			arcRgb,
			0.95f,
			2.f);
	}
	// Centre dot in the same hue family, signalling "this is alive".
	d2d.FillCircle(cx, cy, 2.2f, arcRgb, agg.hasActive ? 0.95f : 0.55f);
}

// --- transfer queue popover ------------------------------------------------------
//
// Row metrics are THE geometry contract: measurement, painting and hit-testing
// all consume these exact offsets. Changing them here moves all three at once.

namespace transfer_row_geom
{
	constexpr float kPadX      = 12.f; // card inner horizontal padding
	constexpr float kPadY      = 8.f;  // card top/bottom padding
	constexpr float kTitleY    = 7.f;  // title baseline slot inside an active row
	constexpr float kTitleH    = 18.f;
	constexpr float kSubY      = 26.f; // destination/speed line
	constexpr float kSubH      = 16.f;
	constexpr float kBarY      = 48.f; // 2 DIP progress strip
	constexpr float kBtnSize   = 22.f;
	constexpr float kBtnGap    = 6.f;
	constexpr float kConflictY = 60.f; // conflict strip top inside a conflict row
	constexpr float kChipH     = 22.f;
	constexpr float kChipPadX  = 9.f;
	constexpr float kChipGap   = 6.f;
}

// Vertical size one task occupies inside the popover.
export inline float MeasureTransferTaskRowHeight(const TransferTaskSnapshot &task)
{
	float h = task.status == TransferStatus::Queued
		          ? kTransferRowQueuedH
		          : kTransferRowActiveH;
	if (task.status == TransferStatus::WaitingConflict)
		h += kTransferRowConflictExtraH;
	return h;
}

export inline float MeasureTransferPopoverContent(
	const std::vector<TransferTaskSnapshot> &tasks)
{
	float h = transfer_row_geom::kPadY * 2.f;
	for (const auto &task: tasks)
		h += MeasureTransferTaskRowHeight(task);
	if (tasks.empty()) h += 40.f; // "no transfers" placeholder band
	return h;
}

export struct TransferPopoverHit
{
	enum class Kind
	{
		None, PauseResume, Cancel, Dismiss,
		ConflictOverwrite, ConflictSkip, ConflictKeepBoth, ConflictApplyAll
	};

	Kind     kind{Kind::None};
	uint64_t taskId{0};
};

// Row rectangles inside the popover for one task (both painter and hit-test).
export struct TransferRowRects
{
	Rect row;
	Rect pauseBtn;
	Rect cancelBtn;
	Rect conflictReplace;
	Rect conflictSkip;
	Rect conflictKeepBoth;
	Rect applyAllBox;
	Rect applyAllLabel;
};

// Row hit-zone geometry is exported: the popup renderer and the main-window
// hit test MUST agree pixel-for-pixel, so both consume this one computation.
export inline TransferRowRects ComputeTransferRowRects(
	Rect                        pop,
	float                       rowTop,
	const TransferTaskSnapshot &task)
{
	using namespace transfer_row_geom;
	TransferRowRects out{};
	const float      rowH = MeasureTransferTaskRowHeight(task);
	out.row = {pop.x, rowTop, pop.w, rowH};
	const float btnY = rowTop + (kTransferRowActiveH - kBtnSize) * 0.5f;
	out.cancelBtn = {pop.Right() - kPadX - kBtnSize, btnY, kBtnSize, kBtnSize};
	out.pauseBtn = {out.cancelBtn.x - kBtnGap - kBtnSize, btnY, kBtnSize, kBtnSize};

	if (task.status == TransferStatus::WaitingConflict)
	{
		float       x     = pop.x + kPadX;
		const float chipY = rowTop + kConflictY + 14.f;
		auto        chip  = [&](float w)
		{
			Rect r{x, chipY, w, kChipH};
			x += w + kChipGap;
			return r;
		};
		out.conflictReplace  = chip(64.f);
		out.conflictSkip     = chip(44.f);
		out.conflictKeepBoth = chip(76.f);
		out.applyAllBox      = {x + 6.f, chipY + 4.f, 14.f, 14.f};
		out.applyAllLabel    = {x + 24.f, chipY, 90.f, kChipH};
	}
	return out;
}

// Tiny hand-drawn glyphs for the row control buttons — strokes in the
// Adwaita symbolic language, no icon fonts, no emoji.
inline void DrawPauseGlyph(D2DContext &d2d, float cx, float cy, unsigned rgb, float alpha)
{
	d2d.DrawLine(cx - 2.5f, cy - 4.f, cx - 2.5f, cy + 4.f, rgb, alpha, 1.6f);
	d2d.DrawLine(cx + 2.5f, cy - 4.f, cx + 2.5f, cy + 4.f, rgb, alpha, 1.6f);
}

inline void DrawResumeGlyph(
	D2DContext &d2d,
	float       cx,
	float       cy,
	unsigned    rgb,
	float       alpha)
{
	d2d.DrawLine(cx - 2.5f, cy - 4.5f, cx + 4.f, cy, rgb, alpha, 1.6f);
	d2d.DrawLine(cx + 4.f, cy, cx - 2.5f, cy + 4.5f, rgb, alpha, 1.6f);
	d2d.DrawLine(cx - 2.5f, cy - 4.5f, cx - 2.5f, cy + 4.5f, rgb, alpha, 1.6f);
}

inline void DrawCancelGlyph(
	D2DContext &d2d,
	float       cx,
	float       cy,
	unsigned    rgb,
	float       alpha)
{
	d2d.DrawLine(cx - 3.5f, cy - 3.5f, cx + 3.5f, cy + 3.5f, rgb, alpha, 1.5f);
	d2d.DrawLine(cx + 3.5f, cy - 3.5f, cx - 3.5f, cy + 3.5f, rgb, alpha, 1.5f);
}

// The queue popover surface. animT is the open tween position [0,1]: opacity
// plus a 4 DIP downward settle, GNOME popover-style.
export inline void RenderTransferPopover(
	UiContext &                              ui,
	Rect                                     pop,
	const std::vector<TransferTaskSnapshot> &tasks,
	float                                    animT,
	const std::vector<uint64_t> &            applyAllMarked)
{
	auto &d2d = ui.d2d;
	using namespace transfer_row_geom;

	// The GNOME popover elevation: key + ambient shadows, then the surface.
	d2d.DrawElevation(pop, 12.f, Elevation::Popover, animT);
	auto        fade   = d2d.PushOpacity((std::clamp)(animT, 0.f, 1.f));
	const float drop   = (1.f - (std::clamp)(animT, 0.f, 1.f)) * 4.f;
	auto        settle = d2d.PushTranslate(0.f, -drop);

	d2d.FillRoundRect(pop, 12.f, Gnome::kSurfaceCardBg, 1.f);
	d2d.DrawRoundRect(pop.Inset(0.5f), 11.5f, 0xFFFFFF, 0.12f, 1.f);
	auto shape = d2d.PushRoundedClip(pop, 12.f);
	auto clip  = d2d.PushClip(pop.Inset(1.f));

	if (tasks.empty())
	{
		d2d.DrawLabel(
			{pop.x, pop.y + kPadY, pop.w, 40.f},
			L"No active transfers",
			12.5f,
			Gnome::kFgMuted,
			0.9f,
			TextAlign::Center,
			FontWeight::Regular);
		return;
	}

	float rowTop = pop.y + kPadY;
	for (size_t ti = 0; ti < tasks.size(); ++ti)
	{
		const auto &           task = tasks[ti];
		const TransferRowRects rr   = ComputeTransferRowRects(pop, rowTop, task);
		const float            rowH = rr.row.h;

		const bool terminal = task.status == TransferStatus::Completed ||
				task.status == TransferStatus::Canceled || task.status ==
				TransferStatus::Failed;
		const unsigned titleRgb = task.status == TransferStatus::Failed
			                          ? 0xFF938B
			                          : terminal
				                            ? Gnome::kFgMuted
				                            : Gnome::kFg;
		const float titleAlpha = terminal ? 0.85f : 1.f;

		if (task.status == TransferStatus::Queued)
		{
			// Queued rows are a single muted line — no bar, no controls but
			// the cancel button (you can withdraw before it starts).
			const Rect lineRect{
				pop.x + kPadX,
				rowTop,
				pop.w - kPadX * 2.f - kBtnSize - kBtnGap,
				rowH
			};
			d2d.DrawLabel(
				lineRect,
				task.headline + L" — queued",
				12.5f,
				Gnome::kFgMuted,
				0.85f,
				TextAlign::Left,
				FontWeight::Regular);
		}
		else
		{
			const Rect titleRect{
				pop.x + kPadX,
				rowTop + kTitleY,
				pop.w - kPadX * 2.f - (terminal
					                       ? kBtnSize + kBtnGap
					                       : 2.f * kBtnSize + 2.f * kBtnGap) - 6.f,
				kTitleH
			};
			d2d.DrawLabel(
				titleRect,
				task.headline,
				12.5f,
				titleRgb,
				titleAlpha,
				TextAlign::Left,
				FontWeight::SemiBold);

			// Sub line: the destination plus either the live rate, the paused
			// marker, or the terminal error text. Real information only.
			std::wstring sub = L"To " + task.destinationDir;
			if (task.status == TransferStatus::Failed && !task.errorText.empty())
				sub = task.errorText;
			else if (task.status == TransferStatus::Paused)
				sub += L" — paused";
			else if (task.bytesPerSec > 0.5 && !terminal)
				sub += L" — " + FormatTransferSpeed(task.bytesPerSec);
			const Rect subRect{
				pop.x + kPadX,
				rowTop + kSubY,
				pop.w - kPadX * 2.f - 8.f,
				kSubH
			};
			d2d.DrawLabel(
				subRect,
				sub,
				11.5f,
				task.status == TransferStatus::Failed ? 0xFF938B : Gnome::kFgMuted,
				task.status == TransferStatus::Failed ? 0.95f : 0.85f,
				TextAlign::Left,
				FontWeight::Regular);

			if (!terminal)
			{
				// 2 DIP progress strip.
				const Rect track{pop.x + kPadX, rowTop + kBarY, pop.w - kPadX * 2.f, 2.f};
				d2d.FillRoundRect(track, 1.f, 0xFFFFFF, 0.09f);
				const float fraction = task.totalBytes > 0
					                       ? (std::clamp)(
						                       static_cast<float>(task.doneBytes) /
						                       static_cast<float>(task.totalBytes),
						                       0.f,
						                       1.f)
					                       : 0.f;
				if (fraction > 0.002f)
				{
					Rect fill = track;
					fill.w    = (std::max)(3.f, track.w * fraction);
					d2d.FillRoundRect(
						fill,
						1.f,
						task.status == TransferStatus::WaitingConflict
							? Gnome::kWarning
							: Gnome::kAccent,
						0.9f);
				}
			}
		}

		// Row buttons: pause/resume ONLY for rows the engine can actually
		// pause (Running/Paused) — queued rows cancel out of line, scanning
		// rows can't freeze mid-walk. Terminal rows dismiss.
		if (terminal)
		{
			const bool hov = ui.input.IsHovered(rr.cancelBtn);
			if (hov) d2d.FillCircle(
				rr.cancelBtn.CenterX(),
				rr.cancelBtn.CenterY(),
				11.f,
				0xFFFFFF,
				0.10f);
			DrawCancelGlyph(
				d2d,
				rr.cancelBtn.CenterX(),
				rr.cancelBtn.CenterY(),
				Gnome::kFgMuted,
				0.85f);
		}
		else if (task.status != TransferStatus::Scanning)
		{
			// Conflict-waiting rows are already frozen on the user's answer —
			// a pause button there would do literally nothing.
			const bool canPause = task.status == TransferStatus::Running ||
					task.status == TransferStatus::Paused;
			const bool cancelHov = ui.input.IsHovered(rr.cancelBtn);
			if (canPause)
			{
				const bool pauseHov = ui.input.IsHovered(rr.pauseBtn);
				if (pauseHov) d2d.FillCircle(
					rr.pauseBtn.CenterX(),
					rr.pauseBtn.CenterY(),
					11.f,
					0xFFFFFF,
					0.10f);
				if (task.status == TransferStatus::Paused)
					DrawResumeGlyph(
						d2d,
						rr.pauseBtn.CenterX(),
						rr.pauseBtn.CenterY(),
						Gnome::kFg,
						0.9f);
				else
					DrawPauseGlyph(
						d2d,
						rr.pauseBtn.CenterX(),
						rr.pauseBtn.CenterY(),
						Gnome::kFg,
						0.9f);
			}
			if (cancelHov) d2d.FillCircle(
				rr.cancelBtn.CenterX(),
				rr.cancelBtn.CenterY(),
				11.f,
				0xFFFFFF,
				0.10f);
			DrawCancelGlyph(
				d2d,
				rr.cancelBtn.CenterX(),
				rr.cancelBtn.CenterY(),
				Gnome::kFgMuted,
				0.9f);
		}

		// Inline conflict strip: the question, three choice capsules and the
		// apply-to-all checkbox. It only unfolds on the waiting task.
		if (task.status == TransferStatus::WaitingConflict)
		{
			const Rect qRect{
				pop.x + kPadX,
				rowTop + kConflictY,
				pop.w - kPadX * 2.f,
				16.f
			};
			d2d.DrawLabel(
				qRect,
				L"\"" + task.conflictTargetName + L"\" already exists",
				11.5f,
				Gnome::kWarning,
				0.95f,
				TextAlign::Left,
				FontWeight::Regular);

			struct Chip
			{
				Rect           rect;
				const wchar_t *label;
			};
			for (const Chip &chip: {
				     Chip{rr.conflictReplace, L"Replace"},
				     Chip{rr.conflictSkip, L"Skip"},
				     Chip{rr.conflictKeepBoth, L"Keep Both"}
			     })
			{
				const bool hov = ui.input.IsHovered(chip.rect);
				d2d.FillRoundRect(
					chip.rect,
					chip.rect.h * 0.5f,
					0xFFFFFF,
					hov ? 0.14f : 0.09f);
				d2d.DrawLabel(
					chip.rect,
					chip.label,
					11.5f,
					Gnome::kFg,
					0.95f,
					TextAlign::Center,
					FontWeight::Medium);
			}

			// Apply-to-all checkbox + caption.
			bool marked = false;
			for (const uint64_t id: applyAllMarked)
				if (id == task.id)
				{
					marked = true;
					break;
				}
			d2d.DrawRoundRect(rr.applyAllBox, 3.5f, 0xFFFFFF, marked ? 0.0f : 0.5f, 1.f);
			if (marked)
			{
				d2d.FillRoundRect(rr.applyAllBox, 3.5f, Gnome::kAccent, 0.9f);
				const float cx = rr.applyAllBox.CenterX();
				const float cy = rr.applyAllBox.CenterY();
				d2d.DrawLine(cx - 3.5f, cy, cx - 0.5f, cy + 3.f, 0xFFFFFF, 1.f, 1.5f);
				d2d.DrawLine(
					cx - 0.5f,
					cy + 3.f,
					cx + 4.f,
					cy - 3.f,
					0xFFFFFF,
					1.f,
					1.5f);
			}
			d2d.DrawLabel(
				rr.applyAllLabel,
				L"Apply to all",
				11.5f,
				Gnome::kFgMuted,
				0.85f,
				TextAlign::Left,
				FontWeight::Regular);
		}

		// Hairline between tasks, inset so it never reads as a full divider.
		if (ti + 1 < tasks.size())
		{
			d2d.FillRect(
				{pop.x + kPadX, rowTop + rowH, pop.w - kPadX * 2.f, 1.f},
				0xFFFFFF,
				0.07f);
		}
		rowTop += rowH;
	}
}

// Hit geometry: exact same row metric feed as the painter — one source of
// truth, zero drift (the breadcrumb lesson).
export inline TransferPopoverHit HitTestTransferPopover(
	Rect                                     pop,
	const std::vector<TransferTaskSnapshot> &tasks,
	float                                    x,
	float                                    y)
{
	TransferPopoverHit hit{};
	if (!pop.Contains(x, y)) return hit;

	float rowTop = pop.y + transfer_row_geom::kPadY;
	for (const auto &task: tasks)
	{
		const TransferRowRects rr = ComputeTransferRowRects(pop, rowTop, task);
		if (!rr.row.Contains(x, y))
		{
			rowTop += rr.row.h;
			continue;
		}
		hit.taskId          = task.id;
		const bool terminal = task.status == TransferStatus::Completed ||
				task.status == TransferStatus::Canceled || task.status ==
				TransferStatus::Failed;

		if (terminal)
		{
			if (rr.cancelBtn.Contains(x, y)) hit.kind = TransferPopoverHit::Kind::Dismiss;
			return hit;
		}
		if (task.status != TransferStatus::Scanning)
		{
			if (rr.cancelBtn.Contains(x, y))
			{
				hit.kind = TransferPopoverHit::Kind::Cancel;
				return hit;
			}
			// Pause exists exactly where the painter draws it: running and
			// paused rows only (queued can't pause, conflict rows are frozen).
			if ((task.status == TransferStatus::Running || task.status ==
					TransferStatus::Paused) &&
				rr.pauseBtn.Contains(x, y))
			{
				hit.kind = TransferPopoverHit::Kind::PauseResume;
				return hit;
			}
		}
		if (task.status == TransferStatus::WaitingConflict)
		{
			if (rr.conflictReplace.Contains(x, y)) hit.kind =
					TransferPopoverHit::Kind::ConflictOverwrite;
			else if (rr.conflictSkip.Contains(x, y)) hit.kind =
					TransferPopoverHit::Kind::ConflictSkip;
			else if (rr.conflictKeepBoth.Contains(x, y)) hit.kind =
					TransferPopoverHit::Kind::ConflictKeepBoth;
			else if (rr.applyAllBox.Contains(x, y) || rr.applyAllLabel.Contains(x, y))
				hit.kind = TransferPopoverHit::Kind::ConflictApplyAll;
		}
		return hit;
	}
	return hit;
}

// --- inline rename editor ---------------------------------------------------------

export struct InlineRenameState
{
	bool         active{false};
	std::wstring fullPath; // the item being renamed
	bool         isDirectory{false};
	int          rowIndex{-1}; // view row the editor floats over
	std::wstring text;         // the new leaf name being typed (no path)
	size_t       cursor{0};    // UTF-16 code-unit index
	size_t       selStart{0}, selEnd{0};
	float        scrollX{0.f};
	std::wstring errorText; // validation failure shown inline, red frame
};

// The floating box geometry — exported so IME anchoring computes against the
// EXACT rectangle the painter uses (single geometry source).
export inline Rect ComputeInlineRenameBoxRect(Rect rowRect)
{
	return {
		rowRect.x + 40.f,
		rowRect.y + (rowRect.h - 28.f) * 0.5f,
		(std::max)(120.f, rowRect.w - 44.f),
		28.f
	};
}

// The floating rename box: same dark field + accent focus ring language as
// the path edit bar (one surface family), initial stem pre-selection in
// 40% accent, a 1 DIP caret, and a red frame plus error caption when the
// typed name is invalid. Caret blink is caller-driven (500 ms square wave).
export inline void RenderInlineRenameBox(
	UiContext &              ui,
	Rect                     rowRect,
	const InlineRenameState &st,
	float                    caretBlinkT)
{
	auto &d2d = ui.d2d;

	// The box floats slightly wider than the text zone of the row so the
	// focus ring never bites the row capsule's own rounding.
	const Rect box     = ComputeInlineRenameBoxRect(rowRect);
	const bool invalid = !st.errorText.empty();
	d2d.FillRoundRect(box, 8.f, 0x1E1E24, 1.f);
	d2d.DrawRoundRect(
		box.Inset(0.6f),
		7.5f,
		invalid ? 0xFF938B : Gnome::kAccent,
		0.95f,
		1.5f);

	constexpr float kFont = 13.f;
	auto            clip  = d2d.PushClip(box.Inset(8.f, 0.f));
	const float     textX = box.x + 8.f - st.scrollX;
	const Rect      textRect{textX, box.y, box.w, box.h};

	// Selection highlight first (behind the glyphs).
	const size_t lo = (std::min)(st.selStart, st.selEnd);
	const size_t hi = (std::max)(st.selStart, st.selEnd);
	if (hi > lo)
	{
		const float x0 = textX + d2d.MeasureTextWidth(
			st.text.substr(0, lo),
			kFont,
			FontWeight::Regular);
		const float x1 = textX + d2d.MeasureTextWidth(
			st.text.substr(0, hi),
			kFont,
			FontWeight::Regular);
		d2d.FillRect({x0, box.y + 5.f, x1 - x0, box.h - 10.f}, Gnome::kAccent, 0.40f);
	}

	d2d.DrawLabel(
		textRect,
		st.text,
		kFont,
		Gnome::kFg,
		0.96f,
		TextAlign::Left,
		FontWeight::Regular);

	// Caret: solid 1 DIP accent line on a 500 ms square wave, hidden while a
	// selection is live (the highlight IS the cursor affordance).
	if (hi == lo && caretBlinkT >= 0.f)
	{
		const int phase = static_cast<int>(caretBlinkT * 2.f) % 2;
		if (phase == 0)
		{
			const float caretX = textX + d2d.MeasureTextWidth(
				st.text.substr(0, st.cursor),
				kFont,
				FontWeight::Regular);
			d2d.FillRect({caretX, box.y + 6.f, 1.f, box.h - 12.f}, Gnome::kAccent, 1.f);
		}
	}

	// Validation caption rides the bottom edge of the row — inline, never a
	// dialog. The frame already switched to the warning red.
	if (invalid)
	{
		const Rect errRect{box.x + 2.f, rowRect.Bottom() - 13.f, rowRect.w - 8.f, 12.f};
		d2d.DrawLabel(
			errRect,
			st.errorText,
			10.f,
			0xFF938B,
			0.95f,
			TextAlign::Left,
			FontWeight::Regular);
	}
}

// --- centered dark confirm card --------------------------------------------------

export struct ConfirmDialogState
{
	bool         active{false};
	std::wstring title;            // "Permanently delete 3 items?"
	std::wstring body;             // one-line explanation
	std::wstring confirmLabel;     // "Delete" / "Close Anyway"
	std::wstring cancelLabel;      // "Cancel" / "Keep Open"
	int          confirmAction{0}; // dispatcher-defined verb id
};

// Button rectangles shared by the painter and the hit-test (single geometry
// source). Cancel left of confirm, both bottom-right inside the card.
inline std::pair<Rect, Rect> ComputeConfirmButtons(Rect card)
{
	constexpr float kBtnH = 30.f;
	constexpr float kPad  = 14.f;
	constexpr float kGap  = 8.f;
	const float     y     = card.Bottom() - kPad - kBtnH;
	const Rect      confirm{card.Right() - kPad - 108.f, y, 108.f, kBtnH};
	const Rect      cancel{confirm.x - kGap - 84.f, y, 84.f, kBtnH};
	return {cancel, confirm};
}

// Modal scrim + card. The destructive confirm button is THE one place in M2
// allowed a filled red; cancel stays a quiet capsule.
export inline void RenderConfirmDialog(
	UiContext &               ui,
	const ConfirmDialogState &st,
	float                     windowW,
	float                     windowH,
	Rect                      card)
{
	auto &d2d = ui.d2d;
	d2d.FillRect(Rect::FromSize(windowW, windowH), 0x000000, 0.40f);

	d2d.DrawElevation(card, 12.f, Elevation::Popover);
	d2d.FillRoundRect(card, 12.f, Gnome::kSurfaceCardBg, 1.f);
	d2d.DrawRoundRect(card.Inset(0.5f), 11.5f, 0xFFFFFF, 0.12f, 1.f);

	d2d.DrawLabel(
		{card.x + 18.f, card.y + 16.f, card.w - 36.f, 22.f},
		st.title,
		13.5f,
		Gnome::kFg,
		1.f,
		TextAlign::Left,
		FontWeight::SemiBold);
	d2d.DrawLabel(
		{card.x + 18.f, card.y + 40.f, card.w - 36.f, 20.f},
		st.body,
		12.f,
		Gnome::kFgMuted,
		0.9f,
		TextAlign::Left,
		FontWeight::Regular);

	const auto [cancelBtn, confirmBtn] = ComputeConfirmButtons(card);
	const bool cancelHov               = ui.input.IsHovered(cancelBtn);
	const bool confirmHov              = ui.input.IsHovered(confirmBtn);
	d2d.FillRoundRect(cancelBtn, cancelBtn.h * 0.5f, 0xFFFFFF, cancelHov ? 0.14f : 0.09f);
	d2d.DrawLabel(
		cancelBtn,
		st.cancelLabel,
		12.5f,
		Gnome::kFg,
		0.95f,
		TextAlign::Center,
		FontWeight::Medium);
	d2d.FillRoundRect(
		confirmBtn,
		confirmBtn.h * 0.5f,
		0xE01B24,
		confirmHov ? 1.f : 0.88f);
	d2d.DrawLabel(
		confirmBtn,
		st.confirmLabel,
		12.5f,
		0xFFFFFF,
		0.98f,
		TextAlign::Center,
		FontWeight::SemiBold);
}

// 0 = miss, 1 = cancel, 2 = confirm.
export inline int HitTestConfirmDialog(Rect card, float x, float y)
{
	const auto [cancelBtn, confirmBtn] = ComputeConfirmButtons(card);
	if (confirmBtn.Contains(x, y)) return 2;
	if (cancelBtn.Contains(x, y)) return 1;
	return 0;
}

// --- multi-selection summary pill -------------------------------------------------

// The pill text: the model's own byte formatter keeps the capsule and the
// Size column in perfect agreement (one implementation, never two).
inline std::wstring MultiSelectPillText(int count, uint64_t totalBytes)
{
	std::wstring text = std::to_wstring(count) + L" items selected";
	if (totalBytes > 0)
		text += L" (" + FormatFileSize(totalBytes) + L')';
	return text;
}

// Bottom-right capsule, rendered ONLY by callers that already know count >= 2
// (the single-selection silence is a design red line).
export inline void RenderMultiSelectPill(
	UiContext &ui,
	Rect       pill,
	int        count,
	uint64_t   totalBytes)
{
	auto &d2d = ui.d2d;
	d2d.FillRoundRect(pill, pill.h * 0.5f, Gnome::kSurfaceCardBg, 0.97f);
	d2d.DrawRoundRect(pill.Inset(0.5f), (pill.h - 1.f) * 0.5f, 0xFFFFFF, 0.14f, 1.f);
	d2d.DrawLabel(
		pill,
		MultiSelectPillText(count, totalBytes),
		12.5f,
		Gnome::kFg,
		0.95f,
		TextAlign::Center,
		FontWeight::Medium);
}

// Width probe for the pill: the layout computes the rectangle before paint.
export inline float MeasureMultiSelectPillContent(
	D2DContext &d2d,
	int         count,
	uint64_t    totalBytes)
{
	return d2d.MeasureTextWidth(
		MultiSelectPillText(count, totalBytes),
		12.5f,
		FontWeight::Medium);
}
