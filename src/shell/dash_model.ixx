module;
#include <Windows.h>
#include <cwctype>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

export module shell.dash_model;

import shell.catalog;

// ---------------------------------------------------------------------------
// shell.dash_model — pure presentation logic of the hybrid #dash taskbar.
//
// Windows are attributed to pinned entries or grouped into dynamic slots by
// executable identity; the model owns stable ordering, screen-width capping
// and revision-based change detection. It touches no D2D, no HWND management
// and no animation state, so the whole contract is unit-testable offline.
// ---------------------------------------------------------------------------

// Same algorithm as AnimId::HashWide — duplicated here (with a distinct name)
// so this module carries no dependency on shell.anim and clang modules never
// see two same-named free functions across modules.
export constexpr uint64_t DashHashWide(std::wstring_view text)
{
	uint64_t h = 14695981039346656037ull;
	for (wchar_t c: text)
	{
		h ^= static_cast<uint16_t>(c);
		h *= 1099511628211ull;
	}
	return h;
}

export inline bool EqualsPathCI(std::wstring_view a, std::wstring_view b)
{
	if (a.size() != b.size()) return false;
	for (size_t i = 0; i < a.size(); ++i)
	{
		if (std::towlower(a[i]) != std::towlower(b[i])) return false;
	}
	return true;
}

export inline bool TitleContainsCI(std::wstring_view haystack, std::wstring_view needle)
{
	if (needle.empty() || haystack.size() < needle.size()) return false;
	for (size_t i = 0; i + needle.size() <= haystack.size(); ++i)
	{
		bool match = true;
		for (size_t j = 0; j < needle.size(); ++j)
		{
			if (std::towlower(haystack[i + j]) != std::towlower(needle[j]))
			{
				match = false;
				break;
			}
		}
		if (match) return true;
	}
	return false;
}

export inline std::wstring_view FileNameView(std::wstring_view path)
{
	const size_t pos = path.find_last_of(L"\\/");
	return pos == std::wstring_view::npos ? path : path.substr(pos + 1);
}

export inline bool FileNameEqualsCI(std::wstring_view path, std::wstring_view name)
{
	return EqualsPathCI(FileNameView(path), name);
}

export inline std::wstring ToLowerCI(std::wstring_view text)
{
	std::wstring out(text);
	for (auto &ch: out)
		ch = static_cast<wchar_t>(std::towlower(ch));
	return out;
}

// ---------------------------------------------------------------------------
// Layout tokens (the single source of truth, shared by window + renderer).
// ---------------------------------------------------------------------------

export constexpr float kDashTile       = 56.f;
export constexpr float kDashGap        = 8.f;
export constexpr float kDashPadX       = 12.f;
export constexpr float kDashSepSlotW   = 18.f;
export constexpr float kDashPillHeight = 72.f;
// Transparent margin around the pill inside the window, per side. Must cover
// the FULL Elevation::Dock ambient blur reach — sigma = blurRadius/2 = 14 and
// the nine-slice patch truncates at 3σ+1 ≈ 43 DIP, plus 1 DIP spread: 44 DIP
// on the sides and top. Anything smaller hard-clips the gaussian tail at the
// window edge and reads as a sharp rectangular rim instead of a soft shadow.
// The bottom is equally sized even though it lands off-screen: the visible
// 12 DIP strip then shows a naturally fading tail instead of a cut edge.
export constexpr float kDashShadowPad  = 48.f;
// Resting gap between the pill's bottom edge and the screen bottom.
export constexpr float kDashRestingGap = 12.f;

export constexpr bool DashShouldRender(size_t pinnedCount, size_t dynamicCount)
{
	return pinnedCount != 0 || dynamicCount != 0;
}

export inline std::wstring DashTooltipText(std::wstring_view appName, size_t windowCount)
{
	std::wstring text{appName};
	if (windowCount > 1) text += L" (" + std::to_wstring(windowCount) + L")";
	return text;
}

export inline float DashPillWidthDip(size_t pinnedCount, size_t dynamicCount)
{
	const float pinnedW = pinnedCount == 0
		                      ? 0.f
		                      : pinnedCount * kDashTile + (pinnedCount - 1) * kDashGap;
	const float dynamicW = dynamicCount == 0
		                       ? 0.f
		                       : dynamicCount * kDashTile + (dynamicCount - 1) * kDashGap;
	const float sep = (pinnedCount > 0 && dynamicCount > 0) ? kDashSepSlotW : 0.f;
	return kDashPadX * 2.f + pinnedW + sep + dynamicW;
}

// Screen-width guard: solve for the maximum dynamic slot count whose pill
// still fits inside the screen with the shadow margin plus a 32 DIP safety
// cushion on each side. 0 means not even one dynamic slot fits.
export inline size_t DashMaxDynamicSlots(float screenWidthDip, size_t pinnedCount)
{
	const float maxPillW = screenWidthDip - 2.f * kDashShadowPad - 32.f;
	size_t      n        = 0;
	while (DashPillWidthDip(pinnedCount, n + 1) <= maxPillW)
		++n;
	return n;
}

// Horizontal offset of a slot centre relative to the pill centre (DIP, in the
// unsprung target layout). The separator slot (width kDashSepSlotW) is centred
// between the two groups. The pill is always centred on its window, so the
// pill centre IS the canvas centre in every width state — resizing the window
// never shifts slot targets by a pixel.
export inline float DashSlotCenterRelX(
	bool   dynamic,
	size_t indexInGroup,
	size_t pinnedCount,
	size_t dynamicCount)
{
	const float pinnedW = pinnedCount == 0
		                      ? 0.f
		                      : pinnedCount * kDashTile + (pinnedCount - 1) * kDashGap;
	const float sep    = (pinnedCount > 0 && dynamicCount > 0) ? kDashSepSlotW : 0.f;
	float       center = 0.f;
	if (!dynamic)
	{
		center = kDashPadX + indexInGroup * (kDashTile + kDashGap) + kDashTile * 0.5f;
	}
	else
	{
		center = kDashPadX + pinnedW + sep + indexInGroup * (kDashTile + kDashGap) +
				kDashTile * 0.5f;
	}
	return center - DashPillWidthDip(pinnedCount, dynamicCount) * 0.5f;
}

// Inverse of DashSlotCenterRelX: which slot (if any) owns the horizontal
// offset xRel from the pill centre, given a pill y-centre test. Indices are
// positive for pinned slots (index+1) and negative for dynamic slots
// (-(index+1)); 0 means padding/separator — dead space. Shared by the dash
// hit-test, tooltip hover and context-menu lookup.
export inline int DashSlotIndexAtRelX(float xRel, size_t pinnedCount, size_t dynamicCount)
{
	for (size_t i = 0; i < pinnedCount; ++i)
	{
		const float c = DashSlotCenterRelX(false, i, pinnedCount, dynamicCount);
		if (xRel >= c - kDashTile * 0.5f && xRel < c + kDashTile * 0.5f)
			return static_cast<int>(i) + 1;
	}
	for (size_t i = 0; i < dynamicCount; ++i)
	{
		const float c = DashSlotCenterRelX(true, i, pinnedCount, dynamicCount);
		if (xRel >= c - kDashTile * 0.5f && xRel < c + kDashTile * 0.5f)
			return -(static_cast<int>(i) + 1);
	}
	return 0;
}

// Base attribution score of a window for a pinned entry: exact path 100 /
// same filename 80 / console-hosted PowerShell (title-matched) 70 / the
// Terminal-fell-back-to-cmd entry matching non-PowerShell console windows 70 /
// otherwise 0. The active/minimized +10/+5 bonuses are NOT part of this —
// they only break ties between several windows of the SAME pinned entry and
// stay per-window additive in the caller.
export inline int ScoreWindowForPinned(
	std::wstring_view winExePath,
	std::wstring_view winTitle,
	std::wstring_view pinnedExePath,
	bool              useConhost,
	bool              useBestTerminal)
{
	int base = 0;
	if (EqualsPathCI(winExePath, pinnedExePath))
	{
		base = 100;
	}
	else if (!pinnedExePath.empty() &&
		EqualsPathCI(FileNameView(winExePath), FileNameView(pinnedExePath)))
	{
		// Same binary launched through a different path spelling or a
		// 32/64-bit System32 redirection variant.
		base = 80;
	}
	else if (useConhost &&
		(FileNameEqualsCI(winExePath, L"conhost.exe") || FileNameEqualsCI(
			winExePath,
			L"powershell.exe")) &&
		TitleContainsCI(winTitle, L"powershell"))
	{
		// Console-hosted PowerShell: the window process is conhost.exe,
		// so the title carries the only reliable identity.
		base = 70;
	}
	else if (useBestTerminal &&
		FileNameEqualsCI(pinnedExePath, L"cmd.exe") &&
		(FileNameEqualsCI(winExePath, L"conhost.exe") || FileNameEqualsCI(
			winExePath,
			L"cmd.exe")) &&
		!TitleContainsCI(winTitle, L"powershell"))
	{
		// The Terminal entry fell back to plain cmd.exe: match console
		// windows that are NOT PowerShell so the two never cross-wire.
		base = 70;
	}
	return base;
}

// ---------------------------------------------------------------------------
// Snapshot data. Vector order of `windows` IS the Z order (top to bottom),
// mirroring the EnumWindows enumeration order of the input.
// ---------------------------------------------------------------------------

export struct DashWindowRef
{
	HWND         hwnd{nullptr};
	bool         active{false};
	bool         minimized{false};
	std::wstring title;
};

export struct DashPinnedSlot
{
	size_t index{0};
	// aligns with catalog.DashItems() subscript; render metadata is looked up by it

	uint64_t                   animKey{0}; // DashHashWide(item.id)
	bool                       running{false};
	bool                       focused{false}; // any window active
	std::vector<DashWindowRef> windows;
};

export struct DashDynamicSlot
{
	std::wstring key; // grouping key (see DashModel::Sync)
	uint64_t animKey{0}; // DashHashWide(key)
	std::wstring title;
	// display name: catalog hit title, else exe filename (window title when path empty)
	std::wstring exePath; // window process path (may be empty)
	std::wstring iconPath;
	// catalog hit iconPath (may be empty → renderer falls back to exePath)
	int iconIndex{0};
	bool focused{false};
	bool launchable{false}; // exePath non-empty and filename not applicationframehost.exe
	std::vector<DashWindowRef> windows;
};

export struct DashSnapshot
{
	std::vector<DashPinnedSlot>  pinned;
	std::vector<DashDynamicSlot> dynamic;
};

// Click activation policy for a slot's window list. `windows` is Z-ordered
// (top first). No active window: first non-minimized wins, falling back to the
// first when everything is minimized. Active present with more than one
// window: the TAIL (bottom of the Z order) is picked so repeated clicks cycle
// through the whole ring. A single active window re-picks itself. Empty input
// yields nullptr.
export inline HWND PickActivationWindow(const std::vector<DashWindowRef> &windows)
{
	if (windows.empty()) return nullptr;

	bool anyActive = false;
	for (const auto &w: windows)
	{
		if (w.active)
		{
			anyActive = true;
			break;
		}
	}

	if (!anyActive)
	{
		for (const auto &w: windows)
		{
			if (!w.minimized) return w.hwnd;
		}
		return windows.front().hwnd;
	}

	if (windows.size() > 1)
		return windows.back().hwnd;

	for (const auto &w: windows)
	{
		if (w.active) return w.hwnd;
	}
	return windows.front().hwnd;
}

export class DashModel
{
public:
	// Recompute the snapshot and return the monotonically increasing
	// revision; the revision only advances when any rendered dimension
	// actually changed. screenWidthDip is the logical (96-DPI) screen width —
	// converting is the caller's job.
	uint64_t Sync(
		const std::vector<AppItem> &          dashItems,
		const std::vector<AppItem> &          allItems,
		const std::vector<RunningWindowInfo> &windows,
		float                                 screenWidthDip);

	const DashSnapshot &Snapshot() const
	{
		return snapshot_;
	}

	uint64_t Revision() const
	{
		return revision_;
	}

	// Keys of dynamic groups that appeared (visible) in the latest Sync —
	// consumed on read so the window can seed their entrance animation once.
	std::vector<std::wstring> ConsumeNewDynamicKeys()
	{
		std::vector<std::wstring> out = std::move(pendingNewKeys_);
		pendingNewKeys_.clear();
		return out;
	}

private:
	DashSnapshot              snapshot_;
	std::vector<std::wstring> dynamicOrder_; // stable insertion order of group keys
	std::vector<std::wstring> pendingNewKeys_;
	uint64_t                  revision_{0};


	static std::wstring KeyForWindow(const RunningWindowInfo &w)
	{
		if (FileNameEqualsCI(w.exePath, L"applicationframehost.exe"))
		{
			// UWP apps are hosted inside one shared frame process — the
			// window title is the only per-app identity available.
			if (!w.title.empty())
				return L"uwp:" + ToLowerCI(w.title);
			return L"hwnd:" + std::to_wstring(reinterpret_cast<uintptr_t>(w.hwnd));
		}
		if (!w.exePath.empty())
			return L"exe:" + ToLowerCI(w.exePath);
		return L"hwnd:" + std::to_wstring(reinterpret_cast<uintptr_t>(w.hwnd));
	}
};

module :private;

uint64_t DashModel::Sync(
	const std::vector<AppItem> &          dashItems,
	const std::vector<AppItem> &          allItems,
	const std::vector<RunningWindowInfo> &windows,
	float                                 screenWidthDip)
{
	DashSnapshot next{};
	next.pinned.resize(dashItems.size());

	// 1. Attribute windows to pinned entries by strict highest base score;
	//    earliest pinned slot wins ties. Scored windows never reach the
	//    dynamic area.
	std::vector<bool> claimed(windows.size(), false);
	for (size_t wi = 0; wi < windows.size(); ++wi)
	{
		const auto &w          = windows[wi];
		int         bestScore  = 0;
		size_t      bestPinned = static_cast<size_t>(-1);
		for (size_t pi = 0; pi < dashItems.size(); ++pi)
		{
			const auto &item = dashItems[pi];
			const int   base = ScoreWindowForPinned(
				w.exePath,
				w.title,
				item.exePath,
				item.useConhost,
				item.useBestTerminal);
			if (base > bestScore)
			{
				bestScore  = base;
				bestPinned = pi;
			}
		}
		if (bestPinned == static_cast<size_t>(-1)) continue;

		claimed[wi]          = true;
		DashPinnedSlot &slot = next.pinned[bestPinned];
		slot.windows.push_back(DashWindowRef{w.hwnd, w.active, w.minimized, w.title});
	}

	for (size_t pi = 0; pi < dashItems.size(); ++pi)
	{
		DashPinnedSlot &slot = next.pinned[pi];
		slot.index           = pi;
		slot.animKey         = DashHashWide(dashItems[pi].id);
		slot.running         = !slot.windows.empty();
		for (const auto &wr: slot.windows)
		{
			if (wr.active) slot.focused = true;
		}
	}

	// 2. Group the unclaimed windows into dynamic slots by identity key.
	struct GroupAccum
	{
		std::vector<DashWindowRef> windows;
		bool                       focused{false};
	};
	std::vector<std::pair<std::wstring, GroupAccum> > groups;
	for (size_t wi = 0; wi < windows.size(); ++wi)
	{
		if (claimed[wi]) continue;
		const auto &       w   = windows[wi];
		const std::wstring key = KeyForWindow(w);

		GroupAccum *g = nullptr;
		for (auto &[k, acc]: groups)
		{
			if (k == key)
			{
				g = &acc;
				break;
			}
		}
		if (!g)
		{
			groups.push_back({key, GroupAccum{}});
			g = &groups.back().second;
		}
		g->windows.push_back(DashWindowRef{w.hwnd, w.active, w.minimized, w.title});
		if (w.active) g->focused = true;
	}

	// 3+4. Stable order: drop keys with no remaining window, append new keys
	//      at the end; focus changes never reorder.
	std::vector<std::wstring> newOrder;
	std::vector<bool>         orderAlive(dynamicOrder_.size(), false);
	for (const auto &key: dynamicOrder_)
	{
		bool alive = false;
		for (const auto &[k, acc]: groups)
		{
			if (k == key)
			{
				alive = true;
				break;
			}
		}
		if (alive) newOrder.push_back(key);
	}
	for (const auto &[k, acc]: groups)
	{
		bool known = false;
		for (const auto &key: newOrder)
		{
			if (key == k)
			{
				known = true;
				break;
			}
		}
		if (!known) newOrder.push_back(k);
	}

	// 5. Screen-width cap; a truncated ACTIVE group replaces the last
	//    visible slot so the foreground app is always reachable.
	const size_t              cap = DashMaxDynamicSlots(screenWidthDip, dashItems.size());
	std::vector<std::wstring> visibleKeys;
	std::vector<std::wstring> overflowKeys;
	for (size_t i = 0; i < newOrder.size(); ++i)
	{
		if (visibleKeys.size() < cap)
			visibleKeys.push_back(newOrder[i]);
		else
			overflowKeys.push_back(newOrder[i]);
	}
	if (!overflowKeys.empty() && !visibleKeys.empty())
	{
		auto findGroup = [&](const std::wstring &key) -> const GroupAccum *
		{
			for (const auto &[k, acc]: groups)
			{
				if (k == key) return &acc;
			}
			return nullptr;
		};
		for (const auto &key: overflowKeys)
		{
			const GroupAccum *g = findGroup(key);
			if (g && g->focused)
			{
				visibleKeys.back() = key;
				break;
			}
		}
	}

	// 3 (cont.) Metadata lookup per group: catalog hit wins, otherwise the
	//         exe filename (or the window title when even the path is empty).
	for (const auto &key: visibleKeys)
	{
		const GroupAccum *g = nullptr;
		for (const auto &[k, acc]: groups)
		{
			if (k == key)
			{
				g = &acc;
				break;
			}
		}
		if (!g) continue;

		DashDynamicSlot slot{};
		slot.key     = key;
		slot.animKey = DashHashWide(key);
		slot.focused = g->focused;
		slot.windows = g->windows;

		// The process path is uniform across a non-hwnd group; take it from
		// the first window. hwnd-fallback groups keep whatever they have.
		for (size_t wi = 0; wi < windows.size(); ++wi)
		{
			if (claimed[wi]) continue;
			if (KeyForWindow(windows[wi]) != key) continue;
			slot.exePath = windows[wi].exePath;
			break;
		}

		const AppItem *hit = nullptr;
		if (!slot.exePath.empty())
		{
			for (const auto &item: allItems)
			{
				if (!item.exePath.empty() && EqualsPathCI(item.exePath, slot.exePath))
				{
					hit = &item;
					break;
				}
			}
		}
		if (hit)
		{
			slot.title     = hit->title;
			slot.iconPath  = hit->iconPath;
			slot.iconIndex = hit->iconIndex;
		}
		else
		{
			slot.iconPath.clear();
			slot.iconIndex = 0;
			if (!slot.exePath.empty())
				slot.title = std::wstring(FileNameView(slot.exePath));
			else
			{
				for (size_t wi = 0; wi < windows.size(); ++wi)
				{
					if (claimed[wi]) continue;
					if (KeyForWindow(windows[wi]) != key) continue;
					slot.title = windows[wi].title;
					break;
				}
			}
		}
		slot.launchable = !slot.exePath.empty() &&
				!FileNameEqualsCI(slot.exePath, L"applicationframehost.exe");

		next.dynamic.push_back(std::move(slot));
	}

	// 6. A change to pinned identity/order, running state or grouping advances
	//    the revision. Window titles alone update the snapshot for menus but
	//    do not trigger an icon repaint.
	bool changed = false;
	if (!changed && snapshot_.pinned.size() == next.pinned.size())
	{
		for (size_t pi = 0; pi < next.pinned.size(); ++pi)
		{
			const auto &a = snapshot_.pinned[pi];
			const auto &b = next.pinned[pi];
			if (a.animKey != b.animKey || a.running != b.running || a.focused != b.
				focused)
			{
				changed = true;
				break;
			}
			if (a.windows.size() != b.windows.size())
			{
				changed = true;
				break;
			}
			for (size_t i = 0; i < a.windows.size(); ++i)
			{
				if (a.windows[i].hwnd != b.windows[i].hwnd)
				{
					changed = true;
					break;
				}
			}
			if (changed) break;
		}
	}
	else
	{
		changed = true;
	}
	if (!changed)
	{
		if (snapshot_.dynamic.size() != next.dynamic.size())
		{
			changed = true;
		}
		else
		{
			for (size_t di = 0; di < next.dynamic.size(); ++di)
			{
				const auto &a = snapshot_.dynamic[di];
				const auto &b = next.dynamic[di];
				if (a.key != b.key || a.focused != b.focused || a.exePath != b.exePath)
				{
					changed = true;
					break;
				}
				if (a.windows.size() != b.windows.size())
				{
					changed = true;
					break;
				}
				for (size_t i = 0; i < a.windows.size(); ++i)
				{
					if (a.windows[i].hwnd != b.windows[i].hwnd)
					{
						changed = true;
						break;
					}
				}
				if (changed) break;
			}
		}
	}
	if (changed) ++revision_;

	// 7. Record newly visible keys (present in the visible order but absent
	//    from the previous dynamic order) for entrance seeding.
	pendingNewKeys_.clear();
	for (const auto &key: visibleKeys)
	{
		bool existed = false;
		for (const auto &old: dynamicOrder_)
		{
			if (old == key)
			{
				existed = true;
				break;
			}
		}
		if (!existed) pendingNewKeys_.push_back(key);
	}

	dynamicOrder_ = newOrder;
	snapshot_     = std::move(next);
	return revision_;
}
