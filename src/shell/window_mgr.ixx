module;
#include <Windows.h>
#include <dwmapi.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <unordered_map>
#include <vector>

export module shell.window_mgr;
import shell.catalog;
import shell.apps;

// ---------------------------------------------------------------------------
// shell.window_mgr — the Win+direction snapping engine and the show-desktop /
// minimize-all desktop shortcuts.
//
// Pure geometry/state-machine logic (SnapZone transitions, work-area slice
// math, DWM invisible-border compensation, zone classification) is fully
// unit-testable; the WindowManager executor is the thin Win32 shell around it.
// On the isolated desktop there is no explorer-provided snap infrastructure,
// so everything is hand-rolled against monitor work areas — which already
// exclude the 32 DIP #panel reservation through SPI_SETWORKAREA.
// ---------------------------------------------------------------------------

export enum class SnapZone
{
	Floating, LeftHalf, RightHalf,
	TopLeft, BottomLeft, TopRight, BottomRight,
	Maximized, Minimized
};

export enum class SnapDir { Left, Right, Up, Down };

// Invisible DWM resize borders, positive outward per edge. A borderless tool
// window reports all zeros.
export struct FramePadding
{
	int left{0}, top{0}, right{0}, bottom{0};
};

// Transition table for Win+arrow chords. Unlisted combinations hold the
// current zone — most notably Minimized, which is a terminal state here
// because a minimized window can never be the foreground snap target.
export inline SnapZone NextSnapZone(SnapZone current, SnapDir dir)
{
	switch (current)
	{
		case SnapZone::Floating:
			switch (dir)
			{
				case SnapDir::Left:
					return SnapZone::LeftHalf;
				case SnapDir::Right:
					return SnapZone::RightHalf;
				case SnapDir::Up:
					return SnapZone::Maximized;
				case SnapDir::Down:
					return SnapZone::Minimized;
			}
			break;
		case SnapZone::Maximized:
			switch (dir)
			{
				case SnapDir::Left:
					return SnapZone::LeftHalf;
				case SnapDir::Right:
					return SnapZone::RightHalf;
				case SnapDir::Down:
					return SnapZone::Floating;
				case SnapDir::Up:
					return SnapZone::Maximized;
			}
			break;
		case SnapZone::LeftHalf:
			switch (dir)
			{
				case SnapDir::Up:
					return SnapZone::TopLeft;
				case SnapDir::Down:
					return SnapZone::BottomLeft;
				case SnapDir::Right:
					return SnapZone::Floating;
				case SnapDir::Left:
					return SnapZone::LeftHalf;
			}
			break;
		case SnapZone::RightHalf:
			switch (dir)
			{
				case SnapDir::Up:
					return SnapZone::TopRight;
				case SnapDir::Down:
					return SnapZone::BottomRight;
				case SnapDir::Left:
					return SnapZone::Floating;
				case SnapDir::Right:
					return SnapZone::RightHalf;
			}
			break;
		case SnapZone::TopLeft:
			switch (dir)
			{
				case SnapDir::Up:
					return SnapZone::Maximized;
				case SnapDir::Down:
					return SnapZone::LeftHalf;
				case SnapDir::Right:
					return SnapZone::TopRight;
				case SnapDir::Left:
					return SnapZone::LeftHalf;
			}
			break;
		case SnapZone::BottomLeft:
			switch (dir)
			{
				case SnapDir::Up:
					return SnapZone::LeftHalf;
				case SnapDir::Down:
					return SnapZone::Minimized;
				case SnapDir::Right:
					return SnapZone::BottomRight;
				case SnapDir::Left:
					return SnapZone::LeftHalf;
			}
			break;
		case SnapZone::TopRight:
			switch (dir)
			{
				case SnapDir::Up:
					return SnapZone::Maximized;
				case SnapDir::Down:
					return SnapZone::RightHalf;
				case SnapDir::Left:
					return SnapZone::TopLeft;
				case SnapDir::Right:
					return SnapZone::RightHalf;
			}
			break;
		case SnapZone::BottomRight:
			switch (dir)
			{
				case SnapDir::Up:
					return SnapZone::RightHalf;
				case SnapDir::Down:
					return SnapZone::Minimized;
				case SnapDir::Left:
					return SnapZone::BottomLeft;
				case SnapDir::Right:
					return SnapZone::RightHalf;
			}
			break;
		default:
			break;
	}
	return current;
}

// The VISIBLE rect a zone occupies inside the monitor work area. Halves and
// quadrants share exact integer midlines so two snapped neighbours meet with
// zero gap and zero overlap. Floating/Minimized are positional no-ops and
// return the work area unchanged.
export inline RECT ComputeSnapVisibleRect(const RECT &rcWork, SnapZone zone)
{
	const LONG x  = rcWork.left, y = rcWork.top;
	const LONG w  = rcWork.right - rcWork.left;
	const LONG h  = rcWork.bottom - rcWork.top;
	const LONG hw = w / 2, hh = h / 2;
	switch (zone)
	{
		case SnapZone::LeftHalf:
			return RECT{x, y, x + hw, y + h};
		case SnapZone::RightHalf:
			return RECT{x + hw, y, x + w, y + h};
		case SnapZone::TopLeft:
			return RECT{x, y, x + hw, y + hh};
		case SnapZone::TopRight:
			return RECT{x + hw, y, x + w, y + hh};
		case SnapZone::BottomLeft:
			return RECT{x, y + hh, x + hw, y + h};
		case SnapZone::BottomRight:
			return RECT{x + hw, y + hh, x + w, y + h};
		default:
			return rcWork;
	}
}

// Grow a target VISIBLE rect by the window's invisible DWM borders so the
// user-visible edge lands exactly on the snap boundary — no translucent
// 7px sliver between two snapped windows.
export inline RECT CompensateInvisibleBorders(
	const RECT &        targetVisible,
	const FramePadding &pad)
{
	return RECT{
		targetVisible.left - pad.left,
		targetVisible.top - pad.top,
		targetVisible.right + pad.right,
		targetVisible.bottom + pad.bottom
	};
}

// Which zone does this visible frame rect currently occupy inside the given
// work area? zoomed/iconic win first (cheap and exact), then geometric
// matching with a generous tolerance for fractional-DPI rounding drift.
export inline SnapZone ClassifyWindowSnapZone(
	const RECT &visibleRect,
	const RECT &rcWork,
	bool        zoomed,
	bool        iconic,
	int         tolerancePx = 12)
{
	if (iconic) return SnapZone::Minimized;
	if (zoomed) return SnapZone::Maximized;

	const LONG x  = rcWork.left, y = rcWork.top;
	const LONG w  = rcWork.right - rcWork.left;
	const LONG h  = rcWork.bottom - rcWork.top;
	const LONG hw = w / 2, hh = h / 2;

	auto nearEdge = [&](LONG edge, LONG expected)
	{
		return std::llabs(
					static_cast<long long>(edge) - static_cast<long long>(expected)) <=
				tolerancePx;
	};
	auto matches = [&](const RECT &expected)
	{
		return nearEdge(visibleRect.left, expected.left) && nearEdge(
					visibleRect.top,
					expected.top)
				&& nearEdge(visibleRect.right, expected.right) && nearEdge(
					visibleRect.bottom,
					expected.bottom);
	};

	// Exact work-area coverage counts as maximized even when IsZoomed lies
	// (windows resized to exactly fill the work area by hand).
	if (matches(rcWork)) return SnapZone::Maximized;

	if (matches(RECT{x, y, x + hw, y + h})) return SnapZone::LeftHalf;
	if (matches(RECT{x + hw, y, x + w, y + h})) return SnapZone::RightHalf;
	if (matches(RECT{x, y, x + hw, y + hh})) return SnapZone::TopLeft;
	if (matches(RECT{x + hw, y, x + w, y + hh})) return SnapZone::TopRight;
	if (matches(RECT{x, y + hh, x + hw, y + h})) return SnapZone::BottomLeft;
	if (matches(RECT{x + hw, y + hh, x + w, y + h})) return SnapZone::BottomRight;
	return SnapZone::Floating;
}

// The Win32 executor. Every external call is failure-tolerant: UIPI-blocked
// targets, dying windows and cross-integrity boundaries silently no-op —
// never a crash, never a stuck modifier.
export class WindowManager
{
public:
	void SetNotifyChanged(std::function<void()> cb)
	{
		notifyChanged_ = std::move(cb);
	}

	void ApplySnap(HWND target, SnapDir dir)
	{
		if (!target || !IsWindow(target)) return;

		const LONG_PTR style = GetWindowLongPtrW(target, GWL_STYLE);

		MONITORINFO mi{sizeof(mi)};
		if (!GetMonitorInfoW(MonitorFromWindow(target, MONITOR_DEFAULTTONEAREST), &mi))
			return;
		const RECT rcWork = mi.rcWork;

		// Invisible-border compensation: the DWM extended frame bounds are the
		// visible frame; GetWindowRect additionally includes the transparent
		// resize grip band on the sides and bottom.
		RECT raw{};
		GetWindowRect(target, &raw);
		RECT         visible = raw;
		FramePadding pad{};
		if (SUCCEEDED(
			DwmGetWindowAttribute(
				target,
				DWMWA_EXTENDED_FRAME_BOUNDS,
				&visible,
				sizeof(visible))))
		{
			pad.left   = visible.left - raw.left;
			pad.top    = visible.top - raw.top;
			pad.right  = raw.right - visible.right;
			pad.bottom = raw.bottom - visible.bottom;
		}
		else
		{
			visible = raw;
		}

		const bool     zoomed  = IsZoomed(target) != FALSE;
		const SnapZone current = ClassifyWindowSnapZone(
			visible,
			rcWork,
			zoomed,
			IsIconic(target) != FALSE);
		const SnapZone next = NextSnapZone(current, dir);

		// Style gating: fixed-size dialogs must never be half-screen-snapped,
		// unmaximizable windows never zoom, unminimizable ones never collapse.
		const bool noResizeFrame = (style & WS_THICKFRAME) == 0;
		switch (next)
		{
			case SnapZone::Maximized:
				if ((style & WS_MAXIMIZEBOX) == 0) return;
				break;
			case SnapZone::Minimized:
				if ((style & WS_MINIMIZEBOX) == 0) return;
				break;
			case SnapZone::LeftHalf:
			case SnapZone::RightHalf:
			case SnapZone::TopLeft:
			case SnapZone::TopRight:
			case SnapZone::BottomLeft:
			case SnapZone::BottomRight:
				if (noResizeFrame) return;
				break;
			default:
				break;
		}

		switch (next)
		{
			case SnapZone::Maximized:
				ShowWindow(target, SW_MAXIMIZE);
				break;

			case SnapZone::Minimized:
				// The user's mental model resets on minimize: the restore
				// rect memory goes with it.
				savedFloatRects_.erase(target);
				ShowWindow(target, SW_MINIMIZE);
				break;

			case SnapZone::Floating:
			{
				if (zoomed)
				{
					ShowWindow(target, SW_RESTORE);
				}
				else
				{
					auto it = savedFloatRects_.find(target);
					if (it != savedFloatRects_.end())
					{
						const RECT saved = it->second;
						savedFloatRects_.erase(it);
						SetWindowPos(
							target,
							nullptr,
							saved.left,
							saved.top,
							saved.right - saved.left,
							saved.bottom - saved.top,
							SWP_NOZORDER | SWP_NOACTIVATE);
					}
				}
				break;
			}

			case SnapZone::LeftHalf:
			case SnapZone::RightHalf:
			case SnapZone::TopLeft:
			case SnapZone::TopRight:
			case SnapZone::BottomLeft:
			case SnapZone::BottomRight:
			{
				// Remember the floating rect the first time a window leaves
				// Floating so a later Win+Down/back-edge restores real geometry.
				if (current == SnapZone::Floating && savedFloatRects_.find(target) ==
					savedFloatRects_.end())
					savedFloatRects_[target] = raw;
				if (zoomed)
					ShowWindow(target, SW_RESTORE);
				const RECT targetVisible = ComputeSnapVisibleRect(rcWork, next);
				const RECT finalRc       = CompensateInvisibleBorders(targetVisible, pad);
				SetWindowPos(
					target,
					nullptr,
					finalRc.left,
					finalRc.top,
					finalRc.right - finalRc.left,
					finalRc.bottom - finalRc.top,
					SWP_NOZORDER | SWP_NOACTIVATE);
				break;
			}

			default:
				break;
		}

		if (notifyChanged_) notifyChanged_();
	}

	// Win+D: hide everything and remember the victims; press again with the
	// desktop bare to restore them in reverse order and reactivate what was
	// on top. One-directional while any window is visible — matching the OS.
	void ToggleShowDesktop(const std::vector<RunningWindowInfo> &running)
	{
		bool anyVisible = false;
		for (const auto &w: running)
		{
			if (!w.minimized && w.hwnd && IsWindow(w.hwnd))
			{
				anyVisible = true;
				break;
			}
		}

		if (anyVisible)
		{
			showDesktopMinimized_.clear();
			for (const auto &w: running)
			{
				if (!w.minimized && w.hwnd && IsWindow(w.hwnd))
				{
					showDesktopMinimized_.push_back(w.hwnd);
					ShowWindow(w.hwnd, SW_MINIMIZE);
				}
			}
		}
		else if (!showDesktopMinimized_.empty())
		{
			for (auto it = showDesktopMinimized_.rbegin(); it != showDesktopMinimized_.
			     rend(); ++it)
			{
				if (*it && IsWindow(*it))
					ShowWindow(*it, SW_RESTORE);
			}
			// The list was recorded front-to-back: after the reverse restore,
			// the original top window is foregrounded again.
			ActivateWindow(showDesktopMinimized_.front());
			showDesktopMinimized_.clear();
		}

		if (notifyChanged_) notifyChanged_();
	}

	// Win+M: one-way minimize of everything visible, no memory — the classic
	// MinimizeAll verb never restores.
	void MinimizeAll(const std::vector<RunningWindowInfo> &running)
	{
		for (const auto &w: running)
		{
			if (!w.minimized && w.hwnd && IsWindow(w.hwnd))
				ShowWindow(w.hwnd, SW_MINIMIZE);
		}
		if (notifyChanged_) notifyChanged_();
	}

private:
	std::unordered_map<HWND, RECT> savedFloatRects_;
	std::vector<HWND>              showDesktopMinimized_;
	std::function<void()>          notifyChanged_;
};
