module;
#include <Windows.h>
#include <algorithm>
#include <cmath>
#include <cwctype>
#include <cstdio>
#include <cstdint>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

export module files.model;

// ---------------------------------------------------------------------------
// files.model — pure navigation/list/tab/bookmark logic for UnderwayFiles.
// SYSTEMTIME/FILETIME appear as VALUE TYPES ONLY (no runtime Win32 calls):
// everything here is string, arithmetic and container math so the unit tests
// can pin every behavior without a window, a disk or a GPU.
// Geometry reference: docs/underway-files-design.md + the M1 plan.
// ---------------------------------------------------------------------------

// --- entries, sorting and formatting -----------------------------------------

export struct FileEntry
{
	std::wstring name;
	std::wstring fullPath;
	uint64_t     size{0};
	FILETIME     mtimeUtc{};
	bool         isDirectory{false};
	bool         isHidden{false};
};

export enum class SortColumn { Name, Size, Modified };

export struct SortSpec
{
	SortColumn column{SortColumn::Name};
	bool       ascending{true};
};

// Case-insensitive natural ordering: embedded digit runs compare numerically
// ("file2" < "file10"), letters case-insensitively. Digit runs that are
// numerically equal but carry different zero padding only break the tie when
// everything else compares equal (fewer zeros first); the final tiebreak is
// the case-sensitive ordinal so the strict-weak ordering never degenerates
// for names differing only by case or padding.
export inline int CompareNaturalCI(std::wstring_view a, std::wstring_view b)
{
	size_t ia       = 0, ib = 0;
	int    zerosTie = 0;
	while (ia < a.size() && ib < b.size())
	{
		const wchar_t ca = a[ia], cb = b[ib];
		if (std::iswdigit(ca) && std::iswdigit(cb))
		{
			size_t ea = ia, eb = ib;
			while (ea < a.size() && std::iswdigit(a[ea])) ++ea;
			while (eb < b.size() && std::iswdigit(b[eb])) ++eb;
			size_t sa = ia, sb = ib;
			while (sa < ea && a[sa] == L'0') ++sa;
			while (sb < eb && b[sb] == L'0') ++sb;
			const size_t digitsA = ea - sa, digitsB = eb - sb;
			if (digitsA != digitsB) return digitsA < digitsB ? -1 : 1;
			for (size_t k = 0; k < digitsA; ++k)
				if (a[sa + k] != b[sb + k]) return a[sa + k] < b[sb + k] ? -1 : 1;
			// Numerically equal: remember the padding difference for the end.
			if (zerosTie == 0)
			{
				const size_t zerosA = sa - ia, zerosB = sb - ib;
				if (zerosA != zerosB) zerosTie = zerosA < zerosB ? -1 : 1;
			}
			ia = ea;
			ib = eb;
			continue;
		}
		const wchar_t la = static_cast<wchar_t>(std::towlower(ca));
		const wchar_t lb = static_cast<wchar_t>(std::towlower(cb));
		if (la != lb) return la < lb ? -1 : 1;
		++ia;
		++ib;
	}
	if (ia < a.size()) return 1;
	if (ib < b.size()) return -1;
	if (zerosTie != 0) return zerosTie;
	// Case-insensitively identical: deterministic case-sensitive tiebreak.
	const int ord = a.compare(b);
	return ord < 0 ? -1 : ord > 0 ? 1 : 0;
}

inline uint64_t FileTimeTicks(const FILETIME &ft)
{
	return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

// Raw column comparison without any Name fallback.
inline int CompareColumnValue(const FileEntry &a, const FileEntry &b, SortColumn column)
{
	switch (column)
	{
		case SortColumn::Size:
			if (a.size != b.size) return a.size < b.size ? -1 : 1;
			return 0;
		case SortColumn::Modified:
		{
			const uint64_t ta = FileTimeTicks(a.mtimeUtc);
			const uint64_t tb = FileTimeTicks(b.mtimeUtc);
			if (ta != tb) return ta < tb ? -1 : 1;
			return 0;
		}
		case SortColumn::Name:
		default:
			return CompareNaturalCI(a.name, b.name);
	}
}

// In-place sort: folders ALWAYS pinned above files regardless of direction.
// The direction applies to the column component only; the Name tiebreak is
// ALWAYS ascending so a descending column never degrades into reverse chaos.
// stable_sort keeps fully-identical rows in original order (deterministic
// even for NTFS case-duplicate names).
export inline void SortFileEntries(std::vector<FileEntry> &entries, const SortSpec &spec)
{
	std::stable_sort(
		entries.begin(),
		entries.end(),
		[&](const FileEntry &a, const FileEntry &b)
		{
			if (a.isDirectory != b.isDirectory) return a.isDirectory;
			int cmp = CompareColumnValue(a, b, spec.column);
			if (!spec.ascending) cmp = -cmp;
			if (cmp != 0) return cmp < 0;
			if (spec.column != SortColumn::Name)
				return CompareNaturalCI(a.name, b.name) < 0;
			return false;
		});
}

// Human byte sizes, 1024-based. Locked formatting rules (test-pinned):
//   bytes (B unit)     → integer, no decimals ("0 B", "512 B")
//   < 100 of the unit  → one decimal ("4.2 KB", "18.4 MB")
//   >= 100 of the unit → integer ("642 MB")
//   GB and above       → two decimals ("1.25 GB")
export inline std::wstring FormatFileSize(uint64_t bytes)
{
	static constexpr const wchar_t *kUnits[] = {L"B", L"KB", L"MB", L"GB", L"TB", L"PB"};
	double                          value    = static_cast<double>(bytes);
	size_t                          unit     = 0;
	while (value >= 1024.0 && unit + 1 < std::size(kUnits))
	{
		value /= 1024.0;
		++unit;
	}
	wchar_t buf[64]{};
	if (unit == 0)
		swprintf_s(buf, L"%u B", static_cast<unsigned>(bytes));
	else if (unit >= 3)
		swprintf_s(buf, L"%.2f %ls", value, kUnits[unit]);
	else if (value < 100.0)
		swprintf_s(buf, L"%.1f %ls", value, kUnits[unit]);
	else
		swprintf_s(buf, L"%.0f %ls", value, kUnits[unit]);
	return buf;
}

// Local-time rendering of a modification stamp relative to `now`:
//   same day      → "Today HH:MM"
//   previous day  → "Yesterday HH:MM"
//   same year     → "Nov 28 14:20"  (abbreviated English month, 24h)
//   other year    → "YYYY-MM-DD"
// Both arguments are LOCAL times; conversion happens once at the call site.
export inline std::wstring FormatModifiedTime(
	const SYSTEMTIME &stampLocal,
	const SYSTEMTIME &nowLocal)
{
	static constexpr const wchar_t *kMonths[] = {
		L"Jan",
		L"Feb",
		L"Mar",
		L"Apr",
		L"May",
		L"Jun",
		L"Jul",
		L"Aug",
		L"Sep",
		L"Oct",
		L"Nov",
		L"Dec"
	};

	// Day serial good enough for equality and ±1 comparisons (proleptic
	// Gregorian, March-based month ordering — the constant offset cancels).
	auto dayNumber = [](const SYSTEMTIME &t) -> int
	{
		int y = t.wYear, m = t.wMonth, d = t.wDay;
		if (m <= 2)
		{
			--y;
			m += 12;
		}
		return 365 * y + y / 4 - y / 100 + y / 400 + (153 * (m - 3) + 2) / 5 + d;
	};

	wchar_t   buf[64]{};
	const int stampDay = dayNumber(stampLocal);
	const int nowDay   = dayNumber(nowLocal);
	if (stampDay == nowDay)
	{
		swprintf_s(buf, L"Today %02u:%02u", stampLocal.wHour, stampLocal.wMinute);
	}
	else if (stampDay == nowDay - 1)
	{
		swprintf_s(buf, L"Yesterday %02u:%02u", stampLocal.wHour, stampLocal.wMinute);
	}
	else if (stampLocal.wYear == nowLocal.wYear)
	{
		const unsigned month = (std::clamp)(
			static_cast<unsigned>(stampLocal.wMonth),
			1u,
			12u);
		swprintf_s(
			buf,
			L"%ls %u %02u:%02u",
			kMonths[month - 1],
			stampLocal.wDay,
			stampLocal.wHour,
			stampLocal.wMinute);
	}
	else
	{
		swprintf_s(
			buf,
			L"%04u-%02u-%02u",
			stampLocal.wYear,
			stampLocal.wMonth,
			stampLocal.wDay);
	}
	return buf;
}

// --- paths, breadcrumbs and titles --------------------------------------------

export struct BreadcrumbSegment
{
	std::wstring label;    // display text ("D:", "src", "share")
	std::wstring fullPath; // cumulative path this segment navigates to
	bool         isRoot{false};
};

inline std::wstring TrimTrailingSeparators(std::wstring_view path)
{
	std::wstring p(path);
	while (p.size() > 1 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
	for (auto &ch: p)
		if (ch == L'/') ch = L'\\';
	return p;
}

// Splits a normalized Windows path into cumulative breadcrumb segments.
// "D:\a\b" → [D:, a, b]; trailing separators are tolerated; a bare drive
// root yields exactly one segment whose target keeps the backslash ("D:\").
// UNC "\\server\share" is a SINGLE root segment labelled "share" (deeper
// components split normally); "\\server" alone yields one literal segment.
export inline std::vector<BreadcrumbSegment> SplitPathBreadcrumbs(std::wstring_view path)
{
	std::vector<BreadcrumbSegment> out;
	const std::wstring             p = TrimTrailingSeparators(path);
	if (p.empty()) return out;

	if (p.size() >= 2 && p[0] == L'\\' && p[1] == L'\\')
	{
		// UNC: \\server\share[\sub...]
		const size_t serverEnd = p.find(L'\\', 2);
		if (serverEnd == std::wstring::npos)
		{
			out.push_back({p, p, true});
			return out;
		}
		const size_t       shareEnd = p.find(L'\\', serverEnd + 1);
		const std::wstring root     = shareEnd == std::wstring::npos
			                              ? p
			                              : p.substr(0, shareEnd);
		const std::wstring server = p.substr(2, serverEnd - 2);
		const std::wstring share  = shareEnd == std::wstring::npos
			                            ? p.substr(serverEnd + 1)
			                            : p.substr(
				                            serverEnd + 1,
				                            shareEnd - serverEnd - 1);
		const std::wstring label = share.empty() ? server : share;
		out.push_back({label, root, true});
		if (shareEnd != std::wstring::npos)
		{
			size_t pos = shareEnd + 1;
			while (pos < p.size())
			{
				const size_t       next   = p.find(L'\\', pos);
				const size_t       segEnd = next == std::wstring::npos ? p.size() : next;
				const std::wstring part   = p.substr(pos, segEnd - pos);
				if (!part.empty())
					out.push_back({part, p.substr(0, segEnd), false});
				if (next == std::wstring::npos) break;
				pos = next + 1;
			}
		}
		return out;
	}

	// Drive-letter path: "D:" or "D:\...".
	if (p.size() >= 2 && std::iswalpha(p[0]) && p[1] == L':')
	{
		const bool hasRootSlash = p.size() > 2 && p[2] == L'\\';
		out.push_back(
			{
				p.substr(0, 2),
				hasRootSlash ? p.substr(0, 3) : p.substr(0, 2) + L"\\",
				true
			});
		size_t pos = hasRootSlash ? 3 : 2;
		while (pos < p.size())
		{
			const size_t       next   = p.find(L'\\', pos);
			const size_t       segEnd = next == std::wstring::npos ? p.size() : next;
			const std::wstring part   = p.substr(pos, segEnd - pos);
			if (!part.empty())
				out.push_back({part, p.substr(0, segEnd), false});
			if (next == std::wstring::npos) break;
			pos = next + 1;
		}
		return out;
	}

	// Relative or unusual input: a single literal segment.
	out.push_back({p, p, false});
	return out;
}

// Parent of a normalized path; "" when already at a root (drive root or UNC
// share root). The drive-root parent keeps its backslash ("D:\a" → "D:\").
// Never throws, never touches the disk.
export inline std::wstring ParentDirectoryPath(std::wstring_view path)
{
	const std::wstring p = TrimTrailingSeparators(path);
	if (p.size() <= 2) return {}; // "D:" or shorter
	if (p.size() >= 2 && p[0] == L'\\' && p[1] == L'\\')
	{
		// UNC share root (\\server\share) has no navigable parent.
		const size_t serverEnd = p.find(L'\\', 2);
		if (serverEnd == std::wstring::npos) return {};
		if (p.find(L'\\', serverEnd + 1) == std::wstring::npos) return {};
	}
	const size_t sep = p.find_last_of(L'\\');
	if (sep == std::wstring::npos || sep == 0) return {};
	// "D:\a" keeps the root backslash ("D:\"); everything deeper drops it.
	const size_t cut = (sep == 2 && p[1] == L':') ? 3 : sep;
	return p.substr(0, cut);
}

// Whitespace-tokenised filter match: every token must be a case-insensitive
// substring of `name` (multi-keyword AND). An empty query always matches.
export inline bool MatchesFilterTokensCI(
	std::wstring_view name,
	std::wstring_view filterQuery)
{
	auto containsCI = [](std::wstring_view haystack, std::wstring_view needle)
	{
		if (needle.size() > haystack.size()) return false;
		for (size_t i = 0; i + needle.size() <= haystack.size(); ++i)
		{
			bool match = true;
			for (size_t j = 0; j < needle.size(); ++j)
				if (std::towlower(haystack[i + j]) != std::towlower(needle[j]))
				{
					match = false;
					break;
				}
			if (match) return true;
		}
		return false;
	};
	size_t pos      = 0;
	bool   sawToken = false;
	while (pos < filterQuery.size())
	{
		while (pos < filterQuery.size() && std::iswspace(filterQuery[pos])) ++pos;
		size_t end = pos;
		while (end < filterQuery.size() && !std::iswspace(filterQuery[end])) ++end;
		if (end <= pos) break;
		sawToken = true;
		if (!containsCI(name, filterQuery.substr(pos, end - pos))) return false;
		pos = end;
	}
	(void) sawToken; // no tokens at all = empty query = universal match
	return true;
}

// Parent directory of `itemFullPath` expressed relative to `rootDir`
// (case-insensitive prefix comparison, trailing separators stripped first).
// A direct child of the root yields an empty string; deeper nesting yields
// e.g. L"src\\files". Empty when the item does not live under the root.
export inline std::wstring RelativeSubpathDisplay(
	std::wstring_view rootDir,
	std::wstring_view itemFullPath)
{
	std::wstring root = TrimTrailingSeparators(rootDir);
	std::wstring full = TrimTrailingSeparators(itemFullPath);
	if (root.empty() || full.empty()) return {};

	const size_t sep = full.find_last_of(L'\\');
	if (sep == std::wstring_view::npos) return {};
	std::wstring parent = full.substr(0, sep);

	auto equalsCI = [](std::wstring_view a, std::wstring_view b)
	{
		if (a.size() != b.size()) return false;
		for (size_t i = 0; i < a.size(); ++i)
			if (std::towlower(a[i]) != std::towlower(b[i])) return false;
		return true;
	};
	auto startsWithCI = [](std::wstring_view text, std::wstring_view prefix)
	{
		if (prefix.size() > text.size()) return false;
		for (size_t i = 0; i < prefix.size(); ++i)
			if (std::towlower(text[i]) != std::towlower(prefix[i])) return false;
		return true;
	};

	if (equalsCI(parent, root)) return {}; // direct child: nothing to annotate
	if (!startsWithCI(parent, root)) return {};
	if (parent.size() <= root.size() || parent[root.size()] != L'\\') return {};
	return parent.substr(root.size() + 1);
}

// M4 view modes: every tab remembers its own canvas independently.
export enum class ViewMode { List, Grid };

// Tab titles carry ONLY the leaf name (or the drive root itself) — never the
// parent chain (design doc §2.5).
export inline std::wstring TabTitleForPath(std::wstring_view path)
{
	const auto segs = SplitPathBreadcrumbs(path);
	if (segs.empty()) return std::wstring(path);
	return segs.back().label;
}

// --- tabs and navigation history -----------------------------------------------

export struct TabState
{
	int                       id{0};
	uint64_t                  generation{0};
	std::vector<std::wstring> history;
	size_t                    historyCursor{0};
	std::wstring              currentPath;
	std::vector<FileEntry>    entries; // raw listing, unfiltered
	std::vector<FileEntry>    view;    // hidden-filtered + sorted projection
	SortSpec                  sort{};
	ViewMode                  viewMode{ViewMode::List};
	float                     scrollDip{0.f};
	float                     scrollTarget{0.f};
	float                     scrollVel{0.f};
	int                       selectedIndex{-1};
	// M2 multi-selection: parallel to `view` — entry i is selected when the
	// mask bit is set. The mask migrates across view rebuilds by fullPath so
	// a re-sort or a reload never silently drops the user's selection; an
	// empty mask means "legacy single-selection" (selectedIndex alone).
	std::vector<bool>         selectedMask;
	int                       selectionAnchor{-1}; // fixed end of a shift-range selection
	bool                      loading{false};
	std::wstring              errorText;

	// M3: per-tab type-to-filter & scoped recursive search.
	std::wstring           filterText;
	// Whether the filter capsule owns the keyboard. Typing raises it; any
	// list interaction (arrow navigation, enter, clicks) drops it so the
	// keys return to the list — while the FILTER ITSELF stays applied.
	// Space therefore opens Quick Look on the selection instead of typing
	// a space into the capsule.
	bool                   filterEditing{false};
	bool                   searchActive{false};
	std::wstring           searchQuery;
	std::wstring           searchRoot;   // currentPath snapshot when search began
	uint64_t               searchGen{0}; // generation paired with DirectorySearchWorker
	bool                   searching{false};
	std::vector<FileEntry> searchResults;
};

export struct TabManager
{
	std::vector<TabState> tabs;
	int                   activeIndex{0};
	int                   nextId{1};

	// Opens a fresh tab (clonePath empty = caller fills it) and makes it
	// active, browser-style. Returns the new tab's index.
	int NewTab(std::wstring clonePath = {})
	{
		TabState tab{};
		tab.id = nextId++;
		if (!clonePath.empty())
		{
			tab.history.push_back(clonePath);
			tab.currentPath = clonePath;
		}
		tabs.push_back(std::move(tab));
		activeIndex = static_cast<int>(tabs.size()) - 1;
		return activeIndex;
	}

	// Removes the tab at `index`, moving activation to the tab that slides
	// into the vacated slot (or the last one). Returns true when NO tab
	// remains — the caller must close the window.
	bool CloseTab(int index)
	{
		if (index < 0 || index >= static_cast<int>(tabs.size())) return tabs.empty();
		tabs.erase(tabs.begin() + index);
		if (tabs.empty()) return true;
		if (index < activeIndex) --activeIndex;
		activeIndex = (std::clamp)(activeIndex, 0, static_cast<int>(tabs.size()) - 1);
		return false;
	}

	void SwitchTo(int index)
	{
		if (index >= 0 && index < static_cast<int>(tabs.size())) activeIndex = index;
	}

	// +/-1 cyclic activation used by Ctrl+Tab / Ctrl+Shift+Tab.
	void CycleTab(int direction)
	{
		if (tabs.empty()) return;
		const int count = static_cast<int>(tabs.size());
		activeIndex     = (activeIndex + direction + count) % count;
	}

	TabState *Active()
	{
		return tabs.empty() ? nullptr : &tabs[static_cast<size_t>(activeIndex)];
	}

	const TabState *Active() const
	{
		return tabs.empty() ? nullptr : &tabs[static_cast<size_t>(activeIndex)];
	}

	// Pushes a new location onto the active tab, truncating the forward
	// branch. Navigating to the CURRENT path performs an in-place refresh
	// (generation bump) instead of growing duplicate history.
	void Navigate(std::wstring path)
	{
		TabState *tab = Active();
		if (!tab) return;
		if (!tab->history.empty() && tab->history[tab->historyCursor] == path)
		{
			tab->currentPath = std::move(path);
			++tab->generation;
			return;
		}
		if (tab->historyCursor + 1 < tab->history.size())
			tab->history.erase(
				tab->history.begin() + static_cast<long long>(tab->historyCursor) + 1,
				tab->history.end());
		tab->history.push_back(path);
		tab->historyCursor = tab->history.size() - 1;
		tab->currentPath   = std::move(path);
		++tab->generation;
	}

	bool CanGoBack() const
	{
		const TabState *tab = Active();
		return tab && !tab->history.empty() && tab->historyCursor > 0;
	}

	bool CanGoForward() const
	{
		const TabState *tab = Active();
		return tab && tab->historyCursor + 1 < tab->history.size();
	}

	bool GoBack()
	{
		TabState *tab = Active();
		if (!tab || !CanGoBack()) return false;
		--tab->historyCursor;
		tab->currentPath = tab->history[tab->historyCursor];
		++tab->generation;
		return true;
	}

	bool GoForward()
	{
		TabState *tab = Active();
		if (!tab || !CanGoForward()) return false;
		++tab->historyCursor;
		tab->currentPath = tab->history[tab->historyCursor];
		++tab->generation;
		return true;
	}

	// The compact 32 DIP strip appears only with 2+ tabs (design doc §3).
	bool ShouldShowTabBar() const
	{
		return tabs.size() > 1;
	}
};

// --- dual-pane workspace (M3) ---------------------------------------------------
//
// Two independent TabManagers (left/right) with a globally unique tab id
// sequence across both — the DirectoryLoader/DirectorySearchWorker parking
// slots key on tabId, so a collision would cross-wire results. In
// single-pane mode only panes[0] exists and every accessor resolves to it.
export struct PaneWorkspace
{
	TabManager panes[2];
	bool       splitEnabled{false};
	int        activePane{0};
	float      splitRatio{0.5f};
	int        nextTabId{1}; // globally unique across panes

	TabManager &ActiveTabs()
	{
		return panes[splitEnabled ? activePane : 0];
	}

	const TabManager &ActiveTabs() const
	{
		return panes[splitEnabled ? activePane : 0];
	}

	TabState *ActiveTab()
	{
		return ActiveTabs().Active();
	}

	const TabState *ActiveTab() const
	{
		return ActiveTabs().Active();
	}

	// Opens a tab in `pane`, re-writing its id from the GLOBAL sequence so
	// no two tabs across the panes ever share an id. TabManager::nextId is
	// not used under PaneWorkspace.
	int NewTabIn(int pane, std::wstring path = {})
	{
		const int index            = panes[pane].NewTab(std::move(path));
		panes[pane].tabs.back().id = nextTabId++;
		return index;
	}

	// First call splits: the right pane clones the left's current location
	// (empty string when there is nothing to clone) — true means the caller
	// must kick off a load for that fresh right-pane tab. Second call
	// collapses back: the ACTIVE pane's tabs survive in panes[0], the other
	// pane's are discarded.
	bool ToggleSplit()
	{
		if (!splitEnabled)
		{
			splitEnabled = true;
			activePane   = (std::clamp)(activePane, 0, 1);
			if (panes[1].tabs.empty())
			{
				std::wstring clonePath;
				if (TabState *cur = panes[0].Active())
					clonePath = cur->currentPath;
				NewTabIn(1, clonePath);
				return true; // fresh tab needs its initial load
			}
			return false;
		}
		const int keep = (std::clamp)(activePane, 0, 1);
		if (keep == 1)
			panes[0] = std::move(panes[1]);
		panes[1]        = TabManager{};
		panes[1].nextId = nextTabId;
		splitEnabled    = false;
		activePane      = 0;
		return false;
	}

	void FocusPane(int pane)
	{
		if (splitEnabled && pane >= 0 && pane <= 1) activePane = pane;
	}

	void SwapFocus()
	{
		if (splitEnabled) activePane = 1 - activePane;
	}

	// Closes one tab. Returns true only when the WHOLE window should close
	// (single-pane mode closing its last tab). In split mode an emptied pane
	// collapses the split and merges the surviving pane into panes[0].
	bool CloseTabIn(int pane, int index)
	{
		const bool empty = panes[pane].CloseTab(index);
		if (!empty) return false;
		if (!splitEnabled) return true; // last tab of the only pane: close window

		const int survivor = 1 - pane;
		if (survivor == 1)
			panes[0] = std::move(panes[1]);
		panes[1]        = TabManager{};
		panes[1].nextId = nextTabId;
		splitEnabled    = false;
		activePane      = 0;
		return false;
	}
};

// --- bookmarks -----------------------------------------------------------------

export struct BookmarkRecord
{
	std::wstring label;
	std::wstring path;
};

// One physical config line: either a bookmark or a verbatim passthrough
// (comments/blank lines survive a save-load round-trip untouched).
export struct BookmarkLine
{
	BookmarkRecord record;
	std::wstring   raw;
	bool           isBookmark{false};
};

export inline std::vector<BookmarkLine> ParseBookmarksConfig(std::wstring_view text)
{
	std::vector<BookmarkLine> out;
	size_t                    pos = 0;
	// pos < size: a trailing newline terminates the last record instead of
	// spawning a phantom empty line — serialize/parse stays a fixpoint.
	while (pos < text.size())
	{
		const size_t      eol  = text.find(L'\n', pos);
		std::wstring_view line = text.substr(
			pos,
			(eol == std::wstring_view::npos ? text.size() : eol) - pos);
		if (!line.empty() && line.back() == L'\r') line.remove_suffix(1);

		BookmarkLine entry{};
		const size_t first = line.find_first_not_of(L" \t");
		if (first == std::wstring_view::npos || line[first] == L'#')
		{
			entry.raw = line;
		}
		else
		{
			const size_t sep = line.find(L'|');
			if (sep == std::wstring_view::npos || sep == 0)
			{
				entry.raw = line;
			}
			else
			{
				entry.record.label = line.substr(0, sep);
				entry.record.path  = line.substr(sep + 1);
				entry.isBookmark   = !entry.record.path.empty();
				if (!entry.isBookmark) entry.raw = line;
			}
		}
		out.push_back(std::move(entry));
		if (eol == std::wstring_view::npos) break;
		pos = eol + 1;
	}
	return out;
}

export inline std::wstring SerializeBookmarksConfig(
	const std::vector<BookmarkLine> &lines)
{
	std::wstring out;
	for (const auto &entry: lines)
	{
		if (entry.isBookmark)
		{
			out += entry.record.label;
			out += L'|';
			out += entry.record.path;
		}
		else
		{
			out += entry.raw;
		}
		out += L'\n';
	}
	return out;
}

inline bool EqualsPathNoCaseCI(std::wstring_view a, std::wstring_view b)
{
	if (a.size() != b.size()) return false;
	for (size_t i = 0; i < a.size(); ++i)
		if (std::towlower(a[i]) != std::towlower(b[i])) return false;
	return true;
}

export inline bool BookmarkContains(
	const std::vector<BookmarkLine> &lines,
	std::wstring_view                path)
{
	for (const auto &entry: lines)
		if (entry.isBookmark && EqualsPathNoCaseCI(entry.record.path, path)) return true;
	return false;
}

// Appends (or refreshes the label of) a bookmark, de-duplicated against
// existing paths case-insensitively. True when the set actually changed.
export inline bool BookmarkAdd(
	std::vector<BookmarkLine> &lines,
	std::wstring               label,
	std::wstring               path)
{
	for (auto &entry: lines)
	{
		if (entry.isBookmark && EqualsPathNoCaseCI(entry.record.path, path))
		{
			if (entry.record.label == label) return false;
			entry.record.label = std::move(label);
			return true;
		}
	}
	BookmarkLine entry{};
	entry.isBookmark   = true;
	entry.record.label = std::move(label);
	entry.record.path  = std::move(path);
	lines.push_back(std::move(entry));
	return true;
}

export inline bool BookmarkRemove(
	std::vector<BookmarkLine> &lines,
	std::wstring_view          path)
{
	for (size_t i = 0; i < lines.size(); ++i)
	{
		if (lines[i].isBookmark && EqualsPathNoCaseCI(lines[i].record.path, path))
		{
			lines.erase(lines.begin() + static_cast<long long>(i));
			return true;
		}
	}
	return false;
}

// --- drives --------------------------------------------------------------------

export struct DriveInfo
{
	std::wstring rootPath; // "C:\\"
	std::wstring label;    // volume label (may be empty)
	uint64_t     totalBytes{0};
	uint64_t     freeBytes{0};
};

export inline float DriveUsageRatio(const DriveInfo &drive)
{
	if (drive.totalBytes == 0) return 0.f;
	const double used = static_cast<double>(drive.totalBytes - (std::min)(
		drive.totalBytes,
		drive.freeBytes));
	return static_cast<float>(used / static_cast<double>(drive.totalBytes));
}

// Amber capacity bar cutoff (design doc §3 warning colour).
export inline bool IsDriveNearFull(float ratio)
{
	return ratio >= 0.85f;
}

// --- virtual scrolling -----------------------------------------------------------

export struct VisibleRowRange
{
	size_t begin{0};
	size_t end{0};
};

// Visible rows plus one row of scroll buffer above and below, in row indices.
export inline VisibleRowRange ComputeVisibleRowRange(
	float  scrollDip,
	float  viewportH,
	float  rowH,
	size_t count)
{
	if (rowH <= 0.f || count == 0) return {};
	const long long n     = static_cast<long long>(count);
	const long long first = static_cast<long long>(scrollDip / rowH) - 1;
	// ceil(): a bottom edge exactly ON a row boundary does not touch the row
	// below it, but a fractional cut does — ceil covers both, plus one row
	// of scroll buffer as the exclusive end.
	const long long last  = static_cast<long long>(std::ceil(
		(scrollDip + viewportH) / rowH)) + 1;
	const long long begin = (std::clamp)(first, 0ll, n);
	const long long end   = (std::clamp)(last, 0ll, n);
	return {static_cast<size_t>(begin), static_cast<size_t>(end)};
}

export inline float ClampScrollOffset(
	float  scrollDip,
	float  viewportH,
	float  rowH,
	size_t count)
{
	const float contentH  = rowH * static_cast<float>(count);
	const float maxScroll = (std::max)(0.f, contentH - viewportH);
	return (std::clamp)(scrollDip, 0.f, maxScroll);
}

// Minimal scroll adjustment that brings `rowIndex` fully into view.
export inline float EnsureRowVisibleScroll(
	float  scrollDip,
	size_t rowIndex,
	float  viewportH,
	float  rowH)
{
	const float top    = static_cast<float>(rowIndex) * rowH;
	const float bottom = top + rowH;
	if (top < scrollDip) return top;
	if (bottom > scrollDip + viewportH) return bottom - viewportH;
	return scrollDip;
}

// Generic scroll clamp against a precomputed content height — the grid
// canvas knows its total height from GridMetrics, no row pitch involved.
export inline float ClampScrollExtent(
	float scrollDip,
	float viewportH,
	float contentHeight)
{
	const float maxScroll = (std::max)(0.f, contentHeight - viewportH);
	return (std::clamp)(scrollDip, 0.f, maxScroll);
}

// --- M4 grid keyboard navigation --------------------------------------------------

// Flat-index grid navigation: Left/Right step one cell, Up/Down jump one
// full row, PageUp/PageDown jump one visible page of rows, Home/End pin the
// extremes. Movement CLAMPS at the edges (never wraps, never modulo-cycles)
// so the focus cell always tracks the spatial direction honestly; a PageUp
// near the top lands on row 0 of the same column, not on a wrapped tail.
// An invalid current index (-1) starts every key at the first item.
export inline int ComputeGridNextFocusIndex(
	int current,
	int columns,
	int itemCount,
	int vkKey,
	int visibleGridRows)
{
	if (columns <= 0 || itemCount <= 0) return -1;
	const int last = itemCount - 1;
	if (current < 0 || current >= itemCount) current = 0;
	const int pageStep = (std::max)(1, visibleGridRows) * columns;
	switch (vkKey)
	{
		case VK_LEFT:
			return (std::max)(0, current - 1);
		case VK_RIGHT:
			return (std::min)(last, current + 1);
		case VK_UP:
			return (std::max)(0, current - columns);
		case VK_DOWN:
			return (std::min)(last, current + columns);
		case VK_PRIOR:
			return (std::max)(0, current - pageStep);
		case VK_NEXT:
			return (std::min)(last, current + pageStep);
		case VK_HOME:
			return 0;
		case VK_END:
			return last;
		default:
			return current;
	}
}

// --- M4 OLE drag & drop rules (pure — the Win32 effect bits never appear here) -----

export enum class DropOpKind { None, Copy, Move };

// Local volume-root comparison (drive letters case-insensitively, UNC
// "\\server\share" roots): the same cheap heuristic files_transfer_model
// applies, reimplemented locally so the navigation layer never imports the
// transfer layer. The OLE backend re-verifies nothing — this decides only
// which DEFAULT effect a drag advertises.
inline bool PathsShareVolumeRoot(std::wstring_view a, std::wstring_view b)
{
	const std::wstring na     = TrimTrailingSeparators(a);
	const std::wstring nb     = TrimTrailingSeparators(b);
	const bool         aDrive = na.size() >= 2 && std::iswalpha(na[0]) && na[1] == L':';
	const bool         bDrive = nb.size() >= 2 && std::iswalpha(nb[0]) && nb[1] == L':';
	if (aDrive && bDrive)
		return std::towlower(na[0]) == std::towlower(nb[0]);
	if (!aDrive && !bDrive && na.size() >= 2 && na[0] == L'\\' && na[1] == L'\\' &&
		nb.size() >= 2 && nb[0] == L'\\' && nb[1] == L'\\')
	{
		auto uncRoot = [](const std::wstring &p) -> std::wstring
		{
			const size_t serverEnd = p.find(L'\\', 2);
			if (serverEnd == std::wstring::npos) return p;
			const size_t shareEnd = p.find(L'\\', serverEnd + 1);
			return shareEnd == std::wstring::npos ? p : p.substr(0, shareEnd);
		};
		const std::wstring ra = uncRoot(na);
		const std::wstring rb = uncRoot(nb);
		return EqualsPathNoCaseCI(ra, rb);
	}
	return false;
}

// Windows shell drop semantics: same volume defaults to MOVE, crossing a
// volume boundary defaults to COPY; Ctrl forces copy, Shift forces move.
// Ctrl+Shift would mean "create link" in Explorer — unsupported here, so it
// reports None (the caller shows the unavailable cursor instead of lying).
// hasAllowedCopy/hasAllowedMove are the capability bits the drop source
// advertised; a forced or default op the source never offered degrades to
// the other allowed op, and None when neither is possible.
export inline DropOpKind ComputeDefaultDropOp(
	std::wstring_view firstSourcePath,
	std::wstring_view targetDir,
	bool              ctrlHeld,
	bool              shiftHeld,
	bool              hasAllowedCopy,
	bool              hasAllowedMove)
{
	DropOpKind wanted{DropOpKind::None};
	if (ctrlHeld && shiftHeld)
		return DropOpKind::None;
	if (ctrlHeld) wanted = DropOpKind::Copy;
	else if (shiftHeld) wanted = DropOpKind::Move;
	else
		wanted = PathsShareVolumeRoot(firstSourcePath, targetDir)
			         ? DropOpKind::Move
			         : DropOpKind::Copy;

	if (wanted == DropOpKind::Copy && hasAllowedCopy) return DropOpKind::Copy;
	if (wanted == DropOpKind::Move && hasAllowedMove) return DropOpKind::Move;
	// The preferred op is not on the table: fall back to whichever effect
	// the source actually allows (never invent a capability).
	if (hasAllowedCopy) return DropOpKind::Copy;
	if (hasAllowedMove) return DropOpKind::Move;
	return DropOpKind::None;
}

// Case-insensitive "candidate IS ancestor or lives inside it" test with a
// boundary-strict prefix: "D:\src" must never swallow "D:\src2". Trailing
// separators are normalized away on both sides first.
export inline bool IsDescendantOrSamePathCI(
	std::wstring_view ancestor,
	std::wstring_view candidate)
{
	const std::wstring a = TrimTrailingSeparators(ancestor);
	const std::wstring c = TrimTrailingSeparators(candidate);
	if (a.empty() || c.empty()) return false;
	if (EqualsPathNoCaseCI(a, c)) return true;
	return c.size() > a.size() && c[a.size()] == L'\\' &&
			EqualsPathNoCaseCI(c.substr(0, a.size()), a);
}

// Drop-destination validation, all pure string math:
//   - empty targets never accept;
//   - no item may drop into itself or one of its own descendants (the
//     infinite-growth trap);
//   - dropping into the SAME parent directory is rejected as a no-op
//     unless the caller explicitly allows same-parent copies (Ctrl-drag
//     duplicate-in-place).
export inline bool IsValidDropDestination(
	const std::vector<std::wstring> &sourcePaths,
	std::wstring_view                destDir,
	bool                             allowSameParentCopy = false)
{
	if (destDir.empty() || sourcePaths.empty()) return false;
	const std::wstring dest = TrimTrailingSeparators(destDir);
	for (const auto &srcRaw: sourcePaths)
	{
		const std::wstring src = TrimTrailingSeparators(srcRaw);
		if (src.empty()) return false;
		if (IsDescendantOrSamePathCI(src, dest)) return false;
		if (!allowSameParentCopy && EqualsPathNoCaseCI(ParentDirectoryPath(src), dest))
			return false;
	}
	return true;
}

// --- multi-selection (M2) -------------------------------------------------------
//
// The mask is parallel to `view`: bit i mirrors whether view row i belongs to
// the selection. `selectedIndex` stays the KEYBOARD FOCUS row (and the primary
// row for single-target actions); `selectionAnchor` is the fixed end of a
// shift-range. An empty mask means the legacy single-selection path — the
// helpers below materialise it on first contact so every mutation is uniform.

// Recomputes the mask from a set of fullPaths the caller wants kept selected,
// matching rows case-insensitively by path. Rows whose path vanished from the
// view simply drop out of the selection — a reload is never an error.
export inline void MigrateSelectionByPaths(
	TabState &                       tab,
	const std::vector<std::wstring> &keepPaths)
{
	tab.selectedMask.assign(tab.view.size(), false);
	if (keepPaths.empty())
	{
		tab.selectionAnchor = -1;
		return;
	}
	for (size_t i = 0; i < tab.view.size(); ++i)
		for (const auto &keep: keepPaths)
			if (EqualsPathNoCaseCI(tab.view[i].fullPath, keep))
			{
				tab.selectedMask[i] = true;
				break;
			}
}

// Current selection as a set of paths (used to survive a view rebuild).
export inline std::vector<std::wstring> SelectedPaths(const TabState &tab)
{
	std::vector<std::wstring> out;
	if (!tab.selectedMask.empty())
	{
		const size_t rows = (std::min)(tab.selectedMask.size(), tab.view.size());
		for (size_t i = 0; i < rows; ++i)
			if (tab.selectedMask[i]) out.push_back(tab.view[i].fullPath);
		return out;
	}
	if (tab.selectedIndex >= 0 && tab.selectedIndex < static_cast<int>(tab.view.size()))
		out.push_back(tab.view[static_cast<size_t>(tab.selectedIndex)].fullPath);
	return out;
}

// Materializes the mask (legacy single-select state becomes bit-selected).
inline void EnsureMaskMaterialized(TabState &tab)
{
	if (!tab.selectedMask.empty()) return;
	tab.selectedMask.assign(tab.view.size(), false);
	if (tab.selectedIndex >= 0 && tab.selectedIndex < static_cast<int>(tab.view.size()))
		tab.selectedMask[static_cast<size_t>(tab.selectedIndex)] = true;
}

// Plain click / plain arrow key: exactly one row selected, anchor resets.
export inline void SelectSingleRow(TabState &tab, int row)
{
	tab.selectedMask.assign(tab.view.size(), false);
	if (row >= 0 && row < static_cast<int>(tab.view.size()))
		tab.selectedMask[static_cast<size_t>(row)] = true;
	tab.selectedIndex   = row;
	tab.selectionAnchor = row;
}

// Ctrl+click: flip one bit without disturbing the rest of the selection.
export inline void ToggleSelectRow(TabState &tab, int row)
{
	if (row < 0 || row >= static_cast<int>(tab.view.size())) return;
	EnsureMaskMaterialized(tab);
	tab.selectedMask[static_cast<size_t>(row)] = !tab.selectedMask[static_cast<size_t>(
		row)];
	tab.selectedIndex   = row;
	tab.selectionAnchor = row;
}

// Shift+click / shift+arrow: the range anchor..row becomes the whole
// selection, the anchor itself never moves. Degenerate anchors fall back
// through the focus row and finally to single selection.
export inline void SelectRangeTo(TabState &tab, int row)
{
	if (row < 0 || row >= static_cast<int>(tab.view.size())) return;
	int anchor = tab.selectionAnchor;
	if (anchor < 0 || anchor >= static_cast<int>(tab.view.size()))
		anchor = tab.selectedIndex;
	if (anchor < 0 || anchor >= static_cast<int>(tab.view.size()))
	{
		SelectSingleRow(tab, row);
		return;
	}
	EnsureMaskMaterialized(tab);
	std::fill(tab.selectedMask.begin(), tab.selectedMask.end(), false);
	const size_t lo = static_cast<size_t>((std::min)(anchor, row));
	const size_t hi = static_cast<size_t>((std::max)(anchor, row));
	for (size_t i = lo; i <= hi; ++i)
		tab.selectedMask[i] = true;
	tab.selectedIndex = row; // focus follows, anchor stays put
}

export inline void SelectAllRows(TabState &tab)
{
	tab.selectedMask.assign(tab.view.size(), true);
	if (!tab.view.empty())
	{
		if (tab.selectedIndex < 0) tab.selectedIndex = 0;
		if (tab.selectionAnchor < 0) tab.selectionAnchor = 0;
	}
}

export inline void ClearRowSelection(TabState &tab)
{
	tab.selectedMask.clear();
	tab.selectedIndex   = -1;
	tab.selectionAnchor = -1;
}

// --- M4 rubber-band marquee selection ----------------------------------------------

// Applies one marquee frame to the selection. `baselineMask` is the
// selection snapshot taken when the drag STARTED (empty vector = nothing
// was selected); `hitMask` is the set of rows the rubber band currently
// intersects. The modifier semantics mirror Explorer's rubber band:
//   plain drag → the hit set REPLACES the selection entirely
//   Ctrl       → symmetric difference with the baseline (covered items flip)
//   Shift      → union with the baseline (covered items accumulate)
// selectedIndex follows the LAST hit row (the spatial end of the sweep) and
// selectionAnchor the FIRST — shift-clicking afterwards extends from where
// the band started, matching list-mode muscle memory.
export inline void ApplyMarqueeSelection(
	TabState &               tab,
	const std::vector<bool> &hitMask,
	const std::vector<bool> &baselineMask,
	bool                     ctrlHeld,
	bool                     shiftHeld)
{
	const size_t rows = (std::min)(hitMask.size(), tab.view.size());
	EnsureMaskMaterialized(tab);
	for (size_t i = 0; i < rows; ++i)
	{
		const bool base   = i < baselineMask.size() ? baselineMask[i] : false;
		const bool hit    = hitMask[i];
		bool       result = hit;
		if (ctrlHeld) result = base != hit;
		else if (shiftHeld) result = base || hit;
		tab.selectedMask[i] = result;
	}
	int firstHit = -1, lastHit = -1;
	for (size_t i = 0; i < rows; ++i)
		if (hitMask[i])
		{
			if (firstHit < 0) firstHit = static_cast<int>(i);
			lastHit = static_cast<int>(i);
		}
	tab.selectedIndex   = lastHit;
	tab.selectionAnchor = firstHit;
}

// True when `row` currently belongs to the selection (mask-aware, legacy
// fallback included). Right-click uses this to preserve a multi-selection
// when the menu opens inside it.
export inline bool IsRowSelected(const TabState &tab, int row)
{
	if (row < 0 || row >= static_cast<int>(tab.view.size())) return false;
	if (!tab.selectedMask.empty())
		return static_cast<size_t>(row) < tab.selectedMask.size() &&
				tab.selectedMask[static_cast<size_t>(row)];
	return tab.selectedIndex == row;
}

// Number of selected rows. Empty mask falls back to the legacy single-row
// interpretation so pre-M2 call sites keep meaning exactly what they meant.
export inline int SelectedRowCount(const TabState &tab)
{
	if (!tab.selectedMask.empty())
	{
		int          count = 0;
		const size_t rows  = (std::min)(tab.selectedMask.size(), tab.view.size());
		for (size_t i = 0; i < rows; ++i)
			if (tab.selectedMask[i]) ++count;
		return count;
	}
	return (tab.selectedIndex >= 0 && tab.selectedIndex < static_cast<int>(tab.view.
		       size()))
		       ? 1
		       : 0;
}

// Combined byte size of the selected FILES; directories contribute nothing
// (their recursive cost is unknown without a scan — the pill never lies).
export inline uint64_t SelectedTotalBytes(const TabState &tab)
{
	uint64_t total = 0;
	if (!tab.selectedMask.empty())
	{
		const size_t rows = (std::min)(tab.selectedMask.size(), tab.view.size());
		for (size_t i = 0; i < rows; ++i)
			if (tab.selectedMask[i] && !tab.view[i].isDirectory)
				total += tab.view[i].size;
		return total;
	}
	if (tab.selectedIndex >= 0 && tab.selectedIndex < static_cast<int>(tab.view.size()))
	{
		const auto &entry = tab.view[static_cast<size_t>(tab.selectedIndex)];
		if (!entry.isDirectory) total = entry.size;
	}
	return total;
}

// --- context menu model -----------------------------------------------------------

export enum FilesMenuId : int
{
	kFilesOpen = 1,
	kFilesOpenNewTab,
	kFilesOpenTerminal,
	kFilesCopyPath,
	kFilesPinSidebar,
	kFilesUnpinSidebar,
	kFilesRefresh,
	kFilesToggleHidden,
	// M2 write operations (appended — existing values never move).
	kFilesCut,
	kFilesCopy,
	kFilesPaste,
	kFilesRename,
	kFilesNewFolder,
	kFilesMoveTrash,
	kFilesDeletePermanent,
	// M3: reveal a search hit in its own folder (appended — existing values never move).
	kFilesRevealInFolder,
	// M5: Alt+Enter properties window (appended — existing values never move).
	kFilesProperties,
};

export enum class FilesMenuTarget
{
	FolderRow,
	FileRow,
	EmptyArea,
	SidebarBookmark,
};

export struct FilesMenuItem
{
	int          id{0};
	std::wstring label;
	bool         separator{false};
	bool         checked{false};
	bool         checkable{false};
	bool         danger{false}; // destructive rows render in the warning red
};

// M2 menu contract (docs/underway-files-design.md anti-patterns still hold:
// zero disabled placeholders — Paste exists only when the clipboard actually
// carries files). Rows right-clicked INSIDE a multi-selection collapse to the
// bulk-action menu: the user already said what they mean by selecting.
export inline std::vector<FilesMenuItem> BuildFilesContextMenuItems(
	FilesMenuTarget target,
	bool            isBookmarked,
	bool            showHidden,
	bool            hasClipboardFiles = false,
	int             selectedCount     = 0,
	bool            inSearchResult    = false)
{
	std::vector<FilesMenuItem> items;
	auto                       sep = [&]
	{
		items.push_back({0, {}, true});
	};
	const bool multi = selectedCount >= 2 &&
			(target == FilesMenuTarget::FolderRow || target == FilesMenuTarget::FileRow);
	// M3: a single-target menu opened on a recursive-search hit offers to
	// leave the search view and land on the hit inside its real folder.
	const bool reveal = inSearchResult && !multi &&
			(target == FilesMenuTarget::FolderRow || target == FilesMenuTarget::FileRow);
	switch (target)
	{
		case FilesMenuTarget::FolderRow:
		case FilesMenuTarget::FileRow:
			if (multi)
			{
				// Bulk menu: every verb applies to the whole selection.
				items.push_back({kFilesCut, L"Cut"});
				items.push_back({kFilesCopy, L"Copy"});
				items.push_back({kFilesCopyPath, L"Copy Path"});
				sep();
				items.push_back(
					{kFilesMoveTrash, L"Move to Trash", false, false, false, true});
				sep();
				items.push_back({kFilesProperties, L"Properties"});
				break;
			}
			if (target == FilesMenuTarget::FolderRow)
			{
				items.push_back({kFilesOpen, L"Open"});
				if (reveal)
					items.push_back({kFilesRevealInFolder, L"Open Containing Folder"});
				items.push_back({kFilesOpenNewTab, L"Open in New Tab"});
				items.push_back({kFilesOpenTerminal, L"Open in Terminal"});
				sep();
				items.push_back({kFilesCut, L"Cut"});
				items.push_back({kFilesCopy, L"Copy"});
				if (hasClipboardFiles)
					items.push_back({kFilesPaste, L"Paste"});
				sep();
				items.push_back({kFilesCopyPath, L"Copy Path"});
				items.push_back({kFilesRename, L"Rename…"});
				if (isBookmarked)
					items.push_back({kFilesUnpinSidebar, L"Unpin from Sidebar"});
				else
					items.push_back({kFilesPinSidebar, L"Pin to Sidebar"});
				sep();
				items.push_back(
					{kFilesMoveTrash, L"Move to Trash", false, false, false, true});
				sep();
				items.push_back({kFilesProperties, L"Properties"});
			}
			else
			{
				items.push_back({kFilesOpen, L"Open"});
				if (reveal)
					items.push_back({kFilesRevealInFolder, L"Open Containing Folder"});
				items.push_back({kFilesOpenTerminal, L"Open in Terminal"});
				sep();
				items.push_back({kFilesCut, L"Cut"});
				items.push_back({kFilesCopy, L"Copy"});
				sep();
				items.push_back({kFilesCopyPath, L"Copy Path"});
				items.push_back({kFilesRename, L"Rename…"});
				sep();
				items.push_back(
					{kFilesMoveTrash, L"Move to Trash", false, false, false, true});
				sep();
				items.push_back({kFilesProperties, L"Properties"});
			}
			break;
		case FilesMenuTarget::EmptyArea:
			items.push_back({kFilesNewFolder, L"New Folder"});
			if (hasClipboardFiles)
				items.push_back({kFilesPaste, L"Paste"});
			sep();
			items.push_back({kFilesOpenTerminal, L"Open in Terminal"});
			items.push_back({kFilesCopyPath, L"Copy Path"});
			items.push_back({kFilesRefresh, L"Refresh"});
			sep();
			items.push_back(
				{kFilesToggleHidden, L"Show Hidden Files", false, showHidden, true});
			sep();
			items.push_back({kFilesProperties, L"Properties"});
			break;
		case FilesMenuTarget::SidebarBookmark:
			items.push_back({kFilesOpen, L"Open"});
			items.push_back({kFilesOpenNewTab, L"Open in New Tab"});
			sep();
			items.push_back({kFilesUnpinSidebar, L"Unpin from Sidebar"});
			break;
	}
	return items;
}
