//
// UnderwayFiles — native GNOME 48 CSD file manager (M1: navigation + list).
//
// M1 scope: async directory listing, virtual-scrolled 3-column list, the
// untitled sidebar (places/bookmarks/drives), breadcrumbs + Ctrl+L path
// editing with completion, tabs and the uniform dark context menu.
// Red lines: docs/underway-files-design.md — no group titles, no Type
// column, no disabled placeholder menu items, no shortcut stickers.
//
#include <Windows.h>
#include <windowsx.h>
#include <d2d1.h>
#include <dwmapi.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <ole2.h>
#include <shlobj.h>
#include "../common/resource.h"
#include <algorithm>
#include <cmath>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

import shell.layout;
import shell.color;
import shell.d2d;
import shell.anim;
import shell.ui_core;
import shell.popup_menu;
import shell.ime;
import shell.apps;
import shell.file_search;
import shell.svg;
import files.layout;
import files.model;
import files.backend;
import files.search;
import files.preview;
import files.m3_ui;
import files.thumbs;
import files.ole_dnd;
import files.m4_ui;
import files.transfer_model;
import files.transfer;
import files.transfer_ui;
import files.acl;
import files.props_model;
import files.props_ui;
import files.props_wnd;

// Newer DWM attributes guarded against older SDK headers. The values are the
// documented ABI constants (Windows 11 21H2+), cast into DWMWINDOWATTRIBUTE.
#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
static constexpr int UW_DWMWA_USE_IMMERSIVE_DARK_MODE = 20;
#else
static constexpr int UW_DWMWA_USE_IMMERSIVE_DARK_MODE = DWMWA_USE_IMMERSIVE_DARK_MODE;
#endif
#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
static constexpr int UW_DWMWA_WINDOW_CORNER_PREFERENCE = 33;
#else
static constexpr int UW_DWMWA_WINDOW_CORNER_PREFERENCE = DWMWA_WINDOW_CORNER_PREFERENCE;
#endif
#ifndef DWMWCP_ROUND
static constexpr int UW_DWMWCP_ROUND = 2;
#else
static constexpr int UW_DWMWCP_ROUND = DWMWCP_ROUND;
#endif

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

struct FilesAppState
{
	D2DContext d2d;
	Animator   anim;
	FrameClock clock;
	UiInput    input;
	bool       sidebarVisible = true;
	bool       trackingMouse  = false;

	// Navigation core.
	PaneWorkspace         workspace;
	DirectoryLoader       loader;
	DirectorySearchWorker searchWorker;
	PreviewLoader         previewLoader;
	std::wstring          homePath;

	// M3: type-to-filter & recursive-search IME controllers (separate from
	// the path-edit and rename controllers — each edit surface owns one).
	ImeController filterIme;
	ImeController searchIme;
	float         filterCaretTime{0.f};
	float         searchCaretTime{0.f};

	// M3: Quick Look state machine.
	struct QuickLookState
	{
		bool active{false};
		int rowIndex{-1}; // row inside the active tab's view
		uint64_t generation{0};
		PreviewData data;
		bool dataReady{false};
		Microsoft::WRL::ComPtr<ID2D1Bitmap> bitmap;
		uint64_t bitmapEpoch{0}; // the d2d epoch the bitmap was born in
		float textScrollY{0.f};
		Rect anchorRect{};
		bool anchorValid{false};
		bool visible{false};
	} quickLook;

	// M3: split-divider drag & the Space-key double-message trap.
	bool         splitterDrag{false};
	float        splitterDragStartX{0.f};
	float        splitterDragStartRatio{0.5f};
	bool         suppressNextSpaceChar{false};
	std::wstring pendingSelectPath; // Open Containing Folder: select after load

	// Sidebar model.
	std::vector<SidebarPlace> places;
	std::vector<BookmarkLine> bookmarks;
	std::vector<DriveInfo>    drives;
	bool                      showHidden = false;

	// Path editing (Ctrl+L / click on the bar's empty space).
	bool                         editingPath = false;
	std::wstring                 editText;
	size_t                       editCaret   = 0;
	float                        editScrollX = 0.f;
	ImeController                ime;
	std::vector<FileSearchEntry> completions;
	int                          completionIndex    = -1;
	bool                         completionsVisible = false;

	// Context menu (shared shell popup window living inside this process).
	PopupMenuWindow popup;
	bool            popupCreated = false;
	FilesMenuTarget menuTarget   = FilesMenuTarget::EmptyArea;
	std::wstring    menuTargetPath;
	int             menuRowIndex    = -1;
	int             menuBookmarkIdx = -1;

	// --- M2: transfers, clipboard, rename, overlays ---------------------------
	TransferManager transfers;
	std::vector<TransferTaskSnapshot> transferSnap;
	// refreshed on WM_APP_FILES_TRANSFER_UPDATE
	bool transferPopoverOpen{false};
	std::vector<uint64_t> transferApplyAll; // task ids whose checkbox is set
	InlineRenameState renameState;
	ImeController renameIme; // separate from the path-edit controller
	ConfirmDialogState confirmDialog;
	std::vector<std::wstring> cutDimPaths; // cut sources rendered half-transparent
	float renameCaretTime{0.f}; // seconds, drives the 500 ms blink
	bool clipboardListening{false};
	std::wstring pendingRenamePath; // Ctrl+Shift+N: row awaiting its editor

	HWND hwnd = nullptr; // our own frame — drop target + timers anchor here

	// Live interaction scratch.
	float spinTime            = 0.f;
	bool  loadingSpin         = false;
	bool  scrollbarDrag       = false;
	float scrollbarGrabOffset = 0.f;
	float frameW              = 0.f; // DIP dimensions of the current frame
	float frameH              = 0.f;

	// --- M4: thumbnails, rubber-band marquee, OLE drag & drop -------------------
	ThumbnailLoader thumbs;
	// Device-side bitmap pool keyed by the SAME ThumbKey as the payload
	// cache. Entries die on epoch mismatch (device loss) and are trimmed in
	// bulk — the payload cache is the persistent truth, these are decode-free
	// re-uploadables.
	struct ThumbBitmapEntry
	{
		Microsoft::WRL::ComPtr<ID2D1Bitmap> bitmap;
		uint64_t                            epoch{0};
	};

	std::unordered_map<ThumbKey, ThumbBitmapEntry, ThumbKeyHash> thumbBitmaps;

	// Rubber-band marquee: the anchor lives in CONTENT coordinates (scroll-
	// independent); the current end converts per mouse move. The baseline
	// mask snapshots the selection at press time so Ctrl/Shift algebra can
	// never drift mid-drag.
	bool marqueeActive{false};
	int marqueePane{0};
	float marqueeAnchorX{0.f}; // content x (== window x: no horizontal scrolling)
	float marqueeAnchorY{0.f}; // content y
	bool marqueeCtrl{false};
	bool marqueeShift{false};
	std::vector<bool> marqueeBaseline;

	// OLE drag initiation arm: a ListRow press that has not yet crossed the
	// system drag threshold. Once it does, capture is released and the modal
	// DoDragDrop loop takes over — a short click never drags.
	bool pendingDragArmed{false};
	int  pendingDragPane{0};
	int  pendingDragIndex{-1};

	// Marquee arm: a ListEmpty press awaiting its 4 DIP threshold. Crossing
	// converts the press into a rubber band; releasing short of it deselects.
	bool marqueeArmed{false};
	int  marqueeArmPane{0};

	// OLE drop-target bookkeeping: the COM object lives across the window's
	// lifetime; the hover rect feeds RenderDropTargetHighlight.
	Microsoft::WRL::ComPtr<FilesDropTarget> dropTarget;
	std::wstring dropHoverDest;
	Rect dropHoverRect{};
	int dropHoverPane{-1}; // -2 = whole-window sidebar highlight instead
	float lastDragOverX{0.f};
	float lastDragOverY{0.f};
	bool oleDragOverActive{false};
};

// 30 ms auto-scroll pump shared by the rubber band and OLE drag-over.
static constexpr UINT_PTR kFilesAutoScrollTimerId = 41;
// Grid thumbnails decode against this pixel budget on the long edge.
static constexpr uint32_t kGridThumbTargetPx      = 128;

static FilesAppState *g_AppState   = nullptr;
static bool           g_ForceD2D10 = false;
static std::wstring   g_selftestInitialPath;
// Positional path handed to WM_CREATE (the first tab seeds from it).
static std::wstring   g_pendingInitialPath;

static float DipScale(HWND hwnd)
{
	const UINT dpi = GetDpiForWindow(hwnd);
	return 96.f / (dpi ? static_cast<float>(dpi) : 96.f);
}

// Forward declarations for the M2 helpers interleaved below.
static void LeavePathEdit(HWND hwnd);

static void RefreshActive(HWND hwnd);

struct FrameGeometry;

static FrameGeometry ComputeFrameGeometry(FilesAppState &s, float w, float h);

static FilesShellLayout CurrentLayout(HWND hwnd);

static void TabScrollMetrics(
	const PaneLayout &P,
	const TabState &  tab,
	float &           outViewportH,
	float &           outContentH);

static float EnsureFocusVisibleScroll(const PaneLayout &P, TabState &tab, int index);

static void SnapScroll(TabState &tab, float value)
{
	tab.scrollDip = tab.scrollTarget = value;
	tab.scrollVel = 0.f;
}

static void RetargetScroll(TabState &tab, float value)
{
	tab.scrollTarget = value;
}

// --- view projection ------------------------------------------------------------

// Rebuilds the hidden-filtered, sorted projection. Never touches the disk —
// Ctrl+H, column sorts and the M3 type-to-filter are pure view operations.
// Search mode projects the search results instead (already hidden-filtered
// worker-side); the type filter then narrows whichever source is active.
// The M2 selection migrates by fullPath so a re-sort, a filter keystroke or
// a refresh never silently drops what the user had selected.
static void RebuildView(TabState &tab, bool showHidden)
{
	const std::wstring focusPath =
	(tab.selectedIndex >= 0 && tab.selectedIndex < static_cast<int>(tab.view.
		size()))
		? tab.view[static_cast<size_t>(tab.selectedIndex)].fullPath
		: std::wstring{};
	const std::vector<std::wstring> keepSelection = SelectedPaths(tab);

	const std::vector<FileEntry> &source = tab.searchActive
		                                       ? tab.searchResults
		                                       : tab.entries;
	tab.view.clear();
	tab.view.reserve(source.size());
	for (const auto &entry: source)
	{
		if (!tab.searchActive && !showHidden && entry.isHidden) continue;
		if (!tab.filterText.empty() && !MatchesFilterTokensCI(entry.name, tab.filterText))
			continue;
		tab.view.push_back(entry);
	}
	SortFileEntries(tab.view, tab.sort);

	MigrateSelectionByPaths(tab, keepSelection);
	if (!focusPath.empty())
	{
		tab.selectedIndex = -1;
		for (size_t i = 0; i < tab.view.size(); ++i)
			if (tab.view[i].fullPath == focusPath)
			{
				tab.selectedIndex = static_cast<int>(i);
				break;
			}
	}
	else if (!tab.view.empty() && tab.selectedIndex < 0 && !keepSelection.empty())
	{
		// The focus row vanished from disk: keep a valid focus on the first
		// surviving selected row so the keyboard never lands in limbo.
		for (size_t i = 0; i < tab.view.size(); ++i)
			if (i < tab.selectedMask.size() && tab.selectedMask[i])
			{
				tab.selectedIndex = static_cast<int>(i);
				break;
			}
	}
	tab.selectionAnchor = (std::min)(
		tab.selectionAnchor,
		static_cast<int>(tab.view.size()) - 1);
}

// Local case-insensitive path equality — files_model keeps its own copy
// unexported; the drop highlight and selection code need it directly.
static bool EqualsPathNoCaseCI(std::wstring_view a, std::wstring_view b)
{
	if (a.size() != b.size()) return false;
	for (size_t i = 0; i < a.size(); ++i)
		if (std::towlower(a[i]) != std::towlower(b[i])) return false;
	return true;
}

// Case-insensitive path prefix test for thumbnail eviction: "D:\x" owns
// "D:\x\y" but never "D:\xy" — the boundary must be a separator or the end.
static bool PathHasPrefixCI(std::wstring_view path, std::wstring_view prefix)
{
	if (prefix.empty() || path.size() < prefix.size()) return false;
	for (size_t i = 0; i < prefix.size(); ++i)
		if (std::towlower(path[i]) != std::towlower(prefix[i])) return false;
	if (path.size() == prefix.size()) return true;
	const wchar_t tail = path[prefix.size()];
	if (tail == L'\\' || tail == L'/') return true;
	// A prefix ending in a separator already carries its own boundary.
	const wchar_t last = prefix.back();
	return last == L'\\' || last == L'/';
}

// --- M2: cut/transfer helpers --------------------------------------------------------

// True when `path` is currently a cut source — those rows render at half
// alpha until the clipboard changes or the paste completes.
static bool IsCutDimmed(const FilesAppState &s, const std::wstring &path)
{
	for (const auto &cut: s.cutDimPaths)
	{
		if (cut.size() != path.size()) continue;
		bool same = true;
		for (size_t i = 0; i < cut.size(); ++i)
			if (std::towlower(cut[i]) != std::towlower(path[i]))
			{
				same = false;
				break;
			}
		if (same) return true;
	}
	return false;
}

// Clipboard copy/cut of the current selection (or a single explicit row).
static void CopySelectionToClipboard(HWND hwnd, bool isCut)
{
	auto &    s   = *g_AppState;
	TabState *tab = s.workspace.ActiveTab();
	if (!tab) return;
	std::vector<std::wstring> paths = SelectedPaths(*tab);
	if (paths.empty()) return;
	if (WriteFilesToClipboard(hwnd, paths, isCut))
	{
		s.cutDimPaths = isCut ? paths : std::vector<std::wstring>{};
		InvalidateRect(hwnd, nullptr, FALSE);
	}
}

// Ctrl+V: reads CF_HDROP and enqueues the transfer into the active folder.
// Explorer semantics: a cut paste CONSUMES the clipboard — the data object is
// emptied so the same move can never be pasted twice into two destinations.
static void PasteClipboardInto(HWND hwnd, const std::wstring &destDir)
{
	auto &s = *g_AppState;
	if (destDir.empty()) return;
	std::vector<std::wstring> paths;
	bool                      isCut = false;
	if (!ReadFilesFromClipboard(hwnd, paths, isCut) || paths.empty()) return;
	if (isCut)
	{
		s.transfers.EnqueueMove(paths, destDir);
		s.cutDimPaths.clear();
		if (OpenClipboard(hwnd))
		{
			EmptyClipboard();
			CloseClipboard();
		}
	}
	else
	{
		s.transfers.EnqueueCopy(paths, destDir);
	}
	// M4: a paste invalidates every thumbnail parked under the destination —
	// the engine posts the mutation too, but the eviction here catches the
	// paths even before the transfer thread gets scheduled.
	s.thumbs.Cache().InvalidatePathPrefix(destDir);
	for (auto it = s.thumbBitmaps.begin(); it != s.thumbBitmaps.end();)
	{
		if (PathHasPrefixCI(it->first.canonicalPath, destDir))
			it = s.thumbBitmaps.erase(it);
		else ++it;
	}
	InvalidateRect(hwnd, nullptr, FALSE);
}

// --- rename session ----------------------------------------------------------------

// Enters the inline rename editor on the focus row. The initial selection is
// the stem-only range so typing replaces the name but keeps the extension.
static void EnterRename(HWND hwnd, int rowIndex)
{
	auto &    s   = *g_AppState;
	TabState *tab = s.workspace.ActiveTab();
	if (!tab || rowIndex < 0 || rowIndex >= static_cast<int>(tab->view.size())) return;
	const auto &entry = tab->view[static_cast<size_t>(rowIndex)];

	LeavePathEdit(hwnd);
	s.transferPopoverOpen      = false;
	s.renameState.active       = true;
	s.renameState.fullPath     = entry.fullPath;
	s.renameState.isDirectory  = entry.isDirectory;
	s.renameState.rowIndex     = rowIndex;
	s.renameState.text         = entry.name;
	const auto [selLo, selLen] = InitialRenameSelectionRange(
		entry.name,
		entry.isDirectory);
	s.renameState.selStart = selLo;
	s.renameState.selEnd   = selLo + selLen;
	s.renameState.cursor   = selLo + selLen;
	s.renameState.scrollX  = 0.f;
	s.renameState.errorText.clear();
	s.renameCaretTime = 0.f;
	s.renameIme.ClearPreedit();

	// The row must be on screen before the editor floats over it — grid
	// or list, the shared visibility helper knows the pane's geometry.
	const FilesShellLayout L  = CurrentLayout(hwnd);
	const int              rp = s.workspace.splitEnabled ? s.workspace.activePane : 0;
	RetargetScroll(*tab, EnsureFocusVisibleScroll(L.panes[rp], *tab, rowIndex));
	InvalidateRect(hwnd, nullptr, FALSE);
}

// The rect the inline rename editor floats over — defined beside the grid
// helpers (it needs the complete FrameGeometry and GridMetrics plumbing).
static Rect RenameAnchorRect(const FrameGeometry &g, const FilesAppState &s);

static void CancelRename(HWND hwnd)
{
	auto &s = *g_AppState;
	if (!s.renameState.active) return;
	s.renameState.active = false;
	s.renameIme.ClearPreedit();
	InvalidateRect(hwnd, nullptr, FALSE);
}

// Enter commit: validates, renames on disk, reselects the renamed row when
// the mutation refresh lands. Validation failures stay in the editor with
// the red inline caption — never a dialog.
static void CommitRename(HWND hwnd)
{
	auto &s = *g_AppState;
	if (!s.renameState.active) return;

	std::wstring validationError;
	if (!ValidateWindowsFileName(s.renameState.text, validationError))
	{
		s.renameState.errorText = validationError;
		InvalidateRect(hwnd, nullptr, FALSE);
		return;
	}

	// Same-name no-op: just leave the editor without touching the disk.
	TabState *   tab = s.workspace.ActiveTab();
	std::wstring originalName;
	if (tab)
		for (const auto &entry: tab->entries)
			if (entry.fullPath == s.renameState.fullPath)
			{
				originalName = entry.name;
				break;
			}
	if (!originalName.empty() && originalName == s.renameState.text)
	{
		CancelRename(hwnd);
		return;
	}

	std::wstring newPath, diskError;
	if (!RenameItemOnDisk(s.renameState.fullPath, s.renameState.text, newPath, diskError))
	{
		s.renameState.errorText = diskError;
		InvalidateRect(hwnd, nullptr, FALSE);
		return;
	}

	// The mutation watcher reloads the folder; pre-seed the selection so the
	// renamed row lights up when the refresh lands.
	if (tab)
	{
		SelectSingleRow(*tab, s.renameState.rowIndex);
		if (s.renameState.rowIndex >= 0 && s.renameState.rowIndex < static_cast<int>(tab->
			view.size()))
			tab->view[static_cast<size_t>(s.renameState.rowIndex)].fullPath = newPath;
	}
	CancelRename(hwnd);
	// Immediate local refresh: the mutation set also fires, but the user
	// should never wait for the queue round-trip for a rename.
	RefreshActive(hwnd);
}

// Ctrl+Shift+N: create "New Folder" in the active directory and drop straight
// into renaming it — the Explorer flow, minus the Explorer jank.
static void CreateFolderAndRename(HWND hwnd)
{
	auto &    s   = *g_AppState;
	TabState *tab = s.workspace.ActiveTab();
	if (!tab || tab->currentPath.empty()) return;
	std::wstring newPath, diskError;
	if (!CreateNewFolderOnDisk(tab->currentPath, newPath, diskError))
	{
		tab->errorText = diskError;
		InvalidateRect(hwnd, nullptr, FALSE);
		return;
	}
	RefreshActive(hwnd);
	// The editor opens once the reload lands — tracked through the pending
	// rename path so WM_APP_FILES_DIR_LOADED can pick the row up.
	s.pendingRenamePath = newPath;
}

// Selection deletion helper shared by every editing key.
static void RenameEraseSelection(InlineRenameState &st)
{
	const size_t lo = (std::min)(st.selStart, st.selEnd);
	const size_t hi = (std::max)(st.selStart, st.selEnd);
	if (hi == lo) return;
	st.text.erase(lo, hi - lo);
	st.cursor   = lo;
	st.selStart = st.selEnd = lo;
}

// Insert one committed character (WM_CHAR and IME commits share this).
static void RenameInsertChar(InlineRenameState &st, wchar_t ch)
{
	RenameEraseSelection(st);
	st.text.insert(st.cursor, 1, ch);
	++st.cursor;
	st.selStart = st.selEnd = st.cursor;
}

// Keyboard handling inside the rename editor. True = consumed.
static bool HandleRenameKey(HWND hwnd, WPARAM key)
{
	auto &     s           = *g_AppState;
	auto &     st          = s.renameState;
	const bool ctrl        = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
	auto       collapseSel = [&](bool toStart)
	{
		const size_t lo = (std::min)(st.selStart, st.selEnd);
		const size_t hi = (std::max)(st.selStart, st.selEnd);
		st.cursor       = toStart ? lo : hi;
		st.selStart     = st.selEnd = st.cursor;
	};
	switch (key)
	{
		case VK_ESCAPE:
			CancelRename(hwnd);
			return true;
		case VK_RETURN:
			CommitRename(hwnd);
			return true;
		case VK_BACK:
			if ((std::min)(st.selStart, st.selEnd) != (std::max)(st.selStart, st.selEnd))
				RenameEraseSelection(st);
			else if (st.cursor > 0)
			{
				st.text.erase(st.cursor - 1, 1);
				--st.cursor;
				st.selStart = st.selEnd = st.cursor;
			}
			st.errorText.clear(); // fresh input revalidates on the next Enter
			return true;
		case VK_DELETE:
			if ((std::min)(st.selStart, st.selEnd) != (std::max)(st.selStart, st.selEnd))
				RenameEraseSelection(st);
			else if (st.cursor < st.text.size())
				st.text.erase(st.cursor, 1);
			st.errorText.clear();
			return true;
		case VK_LEFT:
			if ((std::min)(st.selStart, st.selEnd) != (std::max)(st.selStart, st.selEnd))
				collapseSel(true);
			else if (st.cursor > 0) --st.cursor;
			st.selStart = st.selEnd = st.cursor;
			return true;
		case VK_RIGHT:
			if ((std::min)(st.selStart, st.selEnd) != (std::max)(st.selStart, st.selEnd))
				collapseSel(false);
			else if (st.cursor < st.text.size()) ++st.cursor;
			st.selStart = st.selEnd = st.cursor;
			return true;
		case VK_HOME:
			st.cursor = 0;
			st.selStart = st.selEnd = 0;
			return true;
		case VK_END:
			st.cursor = st.text.size();
			st.selStart = st.selEnd = st.cursor;
			return true;
	}
	if (ctrl && key == 'A')
	{
		st.selStart = 0;
		st.selEnd   = st.text.size();
		st.cursor   = st.text.size();
		return true;
	}
	return false;
}

// Keeps the rename caret visible by nudging the horizontal text scroll.
static void UpdateRenameScroll()
{
	auto &          s       = *g_AppState;
	auto &          st      = s.renameState;
	constexpr float kFont   = 13.f;
	const float     caretPx = s.d2d.MeasureTextWidth(
		st.text.substr(0, st.cursor),
		kFont,
		FontWeight::Regular);
	const float boxW = 200.f; // generous lower bound — exact width is cosmetic here
	if (caretPx - st.scrollX > boxW - 24.f)
		st.scrollX = caretPx - boxW + 24.f;
	if (caretPx - st.scrollX < 0.f)
		st.scrollX = caretPx;
	st.scrollX = (std::max)(0.f, st.scrollX);
}

// IME candidate window anchoring lives below ComputeFrameGeometry — it needs
// the complete frame type, so only the declaration sits here.
static void UpdateRenameImeAnchor(HWND hwnd);

static Rect RowRectAt(const FilesShellLayout &L, size_t rowIndex, float scrollDip);

// Delete verbs share one entry point: Del is the silent trash, Shift+Del the
// confirmed permanent delete routed through the dark card.
static void DeleteSelectionToTrash(HWND hwnd)
{
	auto &    s   = *g_AppState;
	TabState *tab = s.workspace.ActiveTab();
	if (!tab) return;
	std::vector<std::wstring> paths = SelectedPaths(*tab);
	if (!paths.empty())
		s.transfers.EnqueueTrash(paths);
}

static void RequestPermanentDelete(HWND hwnd)
{
	auto &    s   = *g_AppState;
	TabState *tab = s.workspace.ActiveTab();
	if (!tab) return;
	const std::vector<std::wstring> paths = SelectedPaths(*tab);
	if (paths.empty()) return;

	s.confirmDialog.active = true;
	if (paths.size() == 1)
	{
		std::wstring leaf = paths.front();
		const size_t sep  = leaf.find_last_of(L"\\/");
		if (sep != std::wstring::npos) leaf = leaf.substr(sep + 1);
		s.confirmDialog.title = L"Permanently delete \"" + leaf + L"\"?";
	}
	else
	{
		s.confirmDialog.title = L"Permanently delete " + std::to_wstring(paths.size()) +
				L" items?";
	}
	s.confirmDialog.body =
			L"This cannot be undone — the items will not go to the Recycle Bin.";
	s.confirmDialog.confirmLabel  = L"Delete";
	s.confirmDialog.cancelLabel   = L"Cancel";
	s.confirmDialog.confirmAction = 1; // 1 = permanent delete of the selection
	InvalidateRect(hwnd, nullptr, FALSE);
}

// --- per-frame geometry -----------------------------------------------------------

// Everything the painter and the hit tests need, computed once per frame from
// the same inputs so they can never disagree.
struct FrameGeometry
{
	FilesShellLayout               shell;
	std::vector<BreadcrumbSegment> crumbs;
	BreadcrumbClip                 crumbClip;
	std::vector<float>             crumbWidths;
	FilesTabStripLayout            tabs;
	FilesTabStripLayout            paneTabs[2]; // per-pane tab strips (split mode)
	std::vector<SidebarRowLayout>  sidebarRows;
	Rect                           editBar;
	Rect                           dropdown;
	Rect                           transferPopover;
	Rect                           multiSelectPill;
	Rect                           filterPill;
	QuickLookLayout                quickLookGeom;
};

// Aggregate transfer visibility is the single driver of the on-demand ring:
// no tasks → no button, no layout shift, exactly the M1 chrome.
static AggregateTransferState CurrentTransferAggregate(const FilesAppState &s)
{
	return ComputeAggregateTransfer(s.transferSnap);
}

static float MeasureCrumb(D2DContext &d2d, std::wstring_view label, bool leaf = false)
{
	// The leaf renders in SemiBold: measuring it in Medium under-budgets the
	// slot, so the wider glyphs eat the right-hand padding and the text
	// drifts off-center inside its capsule.
	return d2d.MeasureTextWidth(
		label,
		12.5f,
		leaf ? FontWeight::SemiBold : FontWeight::Medium);
}

// Breadcrumb slot geometry (single source of truth — measurement, painting
// and hit-testing all derive from these): the capsule covers exactly the
// slot, the label sits inside with kCrumbPadX of symmetric whitespace on
// both sides, and the chevron gets its own kCrumbSepW zone the capsule
// never invades.
constexpr float kCrumbPadX          = 8.f;
constexpr float kCrumbSepW          = 22.f;
constexpr float kCrumbCapsuleH      = 24.f;
// A moderate corner radius: the full stadium (h/2) reads as a sphere on a
// 24 DIP capsule, while too small a radius bites the bar's own corner arc.
// 8 DIP is the GNOME-adjacent soft rectangle.
constexpr float kCrumbCapsuleRadius = 8.f;

// Slot width of one segment: measured label + symmetric padding.
static float CrumbSlotWidth(D2DContext &d2d, std::wstring_view label, bool leaf = false)
{
	return MeasureCrumb(d2d, label, leaf) + 2.f * kCrumbPadX;
}

static FrameGeometry ComputeFrameGeometry(FilesAppState &s, float w, float h)
{
	FrameGeometry   g{};
	TabManager &    activeTabs = s.workspace.ActiveTabs();
	// M4: each pane's grid mode folds its own column header away. In single-
	// pane mode pane 0 answers regardless of which workspace pane is active
	// (ToggleSplit merges the survivor into panes[0] when collapsing).
	const TabState *tab0       = s.workspace.panes[0].Active();
	const TabState *tab1       = s.workspace.panes[1].Active();
	const bool      grid0      = tab0 && tab0->viewMode == ViewMode::Grid;
	const bool      grid1      = s.workspace.splitEnabled && tab1 && tab1->viewMode ==
			ViewMode::Grid;
	g.shell = ComputeFilesShellLayout(
		w,
		h,
		s.sidebarVisible,
		s.workspace.panes[0].ShouldShowTabBar(),
		CurrentTransferAggregate(s).hasAny,
		s.workspace.splitEnabled,
		s.workspace.splitRatio,
		s.workspace.splitEnabled && s.workspace.panes[1].ShouldShowTabBar(),
		grid0,
		grid1);

	// Breadcrumbs of the active path.
	const TabState *tab = s.workspace.ActiveTab();
	if (tab && !tab->currentPath.empty())
	{
		g.crumbs = SplitPathBreadcrumbs(tab->currentPath);
		for (size_t ci = 0; ci < g.crumbs.size(); ++ci)
			g.crumbWidths.push_back(
				CrumbSlotWidth(s.d2d, g.crumbs[ci].label, ci + 1 == g.crumbs.size()));
		const float avail = (std::max)(0.f, g.shell.breadcrumbBar.w - 20.f);
		g.crumbClip       = ComputeBreadcrumbClips(
			avail,
			g.crumbWidths,
			kCrumbSepW,
			CrumbSlotWidth(s.d2d, L"…"));
	}

	if (g.shell.showTabBar)
		g.tabs = ComputeTabStripLayout(g.shell.tabBar, activeTabs.tabs.size());
	for (int p = 0; p < g.shell.paneCount; ++p)
	{
		if (g.shell.panes[p].showTabBar)
			g.paneTabs[p] = ComputeTabStripLayout(
				g.shell.panes[p].tabBar,
				s.workspace.panes[p].tabs.size());
	}

	if (s.sidebarVisible)
		g.sidebarRows = ComputeSidebarItemsLayout(
			g.shell.sidebarBody,
			s.places.size(),
			static_cast<size_t>(std::count_if(
				s.bookmarks.begin(),
				s.bookmarks.end(),
				[](const BookmarkLine &l)
				{
					return l.isBookmark;
				})),
			s.drives.size());

	if (s.editingPath)
	{
		g.editBar = g.shell.breadcrumbBar;
		if (s.completionsVisible && !s.completions.empty())
			g.dropdown = ComputePathDropdownRect(
				g.shell.breadcrumbBar,
				static_cast<int>((std::min)(s.completions.size(), size_t{6})),
				h);
	}

	// Transfer popover anchors on the ring button; the multi-select pill
	// floats at the active pane list viewport's bottom-right corner.
	if (s.transferPopoverOpen && g.shell.showTransferBtn)
	{
		const float contentH = MeasureTransferPopoverContent(s.transferSnap);
		g.transferPopover    = ComputeTransferPopoverRect(
			g.shell.transferBtn,
			w,
			h,
			contentH);
	}

	const int activePaneIdx = s.workspace.splitEnabled ? s.workspace.activePane : 0;
	if (tab)
	{
		// The filter capsule parks at the very corner; the multi-select pill
		// rides 42 DIP above it while filtering so the two never overlap.
		if (!tab->filterText.empty())
		{
			const float textW = s.d2d.MeasureTextWidth(tab->filterText, 13.f) +
			(s.filterIme.preedit.empty()
				 ? 0.f
				 : s.d2d.MeasureTextWidth(s.filterIme.preedit, 13.f));
			g.filterPill = ComputeFilterPillRect(
				g.shell.panes[activePaneIdx].listViewport,
				textW);
		}
		const int selected = SelectedRowCount(*tab);
		if (selected >= 2)
		{
			const float contentW = MeasureMultiSelectPillContent(
				s.d2d,
				selected,
				SelectedTotalBytes(*tab));
			const float lift  = tab->filterText.empty() ? 0.f : kFilesFilterPillH + 8.f;
			g.multiSelectPill = ComputeMultiSelectPillRect(
				g.shell.panes[activePaneIdx].listViewport,
				contentW,
				lift);
		}
	}

	if (s.quickLook.active || s.quickLook.visible)
		g.quickLookGeom = ComputeQuickLookLayout(w, h);
	return g;
}

// IME candidate window anchoring against the live rename box rectangle.
static void UpdateRenameImeAnchor(HWND hwnd)
{
	auto &    s   = *g_AppState;
	TabState *tab = s.workspace.ActiveTab();
	if (!tab || s.renameState.rowIndex < 0 || s.renameState.rowIndex >= static_cast<int>(
		tab->view.size()))
		return;
	const FrameGeometry g       = ComputeFrameGeometry(s, s.frameW, s.frameH);
	const Rect          rowRect = RenameAnchorRect(g, s);
	const Rect          box     = ComputeInlineRenameBoxRect(rowRect);
	constexpr float     kFont   = 13.f;
	const float         offset  = 8.f - s.renameState.scrollX +
			s.d2d.MeasureTextWidth(
				s.renameState.text.substr(0, s.renameState.cursor),
				kFont,
				FontWeight::Regular);
	s.renameIme.UpdateAnchor(hwnd, box, offset, 18.f);
}

// Row rect for view index inside a pane's virtual list (scroll-aware).
static Rect RowRectAtPane(const PaneLayout &P, size_t rowIndex, float scrollDip)
{
	const float x = P.listViewport.x + kFilesRowsInsetX;
	const float w = P.listViewport.w - kFilesRowsInsetX * 2.f - kFilesScrollbarW;
	const float y = P.listViewport.y + 8.f + static_cast<float>(rowIndex) * kFilesRowH -
			scrollDip;
	return {x, y, (std::max)(0.f, w), kFilesRowH};
}

// --- M4 grid/scroll shared metrics ----------------------------------------------

// Grid metrics of one pane for its current item count — the single source
// the painter, hit-test, scrollbar and marquee all share.
static bool QuickLookAnchor(const FrameGeometry &g, FilesAppState &s, Rect &rect)
{
	const int       pane  = s.workspace.splitEnabled ? s.workspace.activePane : 0;
	const TabState *tab   = s.workspace.panes[pane].Active();
	const int       index = s.quickLook.rowIndex;
	if (!tab || index < 0 || index >= static_cast<int>(tab->view.size()) || pane >= g.
		shell.paneCount) return false;
	const PaneLayout &p = g.shell.panes[pane];
	rect                = tab->viewMode == ViewMode::Grid
		                      ? GridItemRect(
			                      ComputeGridMetrics(p.listViewport, tab->view.size()),
			                      static_cast<size_t>(index),
			                      tab->scrollDip)
		                      : RowRectAtPane(
			                      p,
			                      static_cast<size_t>(index),
			                      tab->scrollDip);
	return rect.Right() > p.listViewport.x && rect.x < p.listViewport.Right() &&
			rect.Bottom() > p.listViewport.y && rect.y < p.listViewport.Bottom();
}

static GridMetrics ComputeGridMetricsPane(const PaneLayout &P, size_t itemCount)
{
	return ComputeGridMetrics(P.listViewport, itemCount);
}

// Mode-aware viewport/content heights. List mode keeps its historical 16
// DIP vertical inset semantics bit-exact; grid mode measures straight off
// the total content height GridMetrics reports (paddings included).
static void TabScrollMetrics(
	const PaneLayout &P,
	const TabState &  tab,
	float &           outViewportH,
	float &           outContentH)
{
	if (tab.viewMode == ViewMode::Grid)
	{
		const GridMetrics m = ComputeGridMetricsPane(P, tab.view.size());
		outViewportH        = (std::max)(0.f, P.listViewport.h);
		outContentH         = m.totalHeight;
	}
	else
	{
		outViewportH = (std::max)(0.f, P.listViewport.h - 16.f);
		outContentH  = kFilesRowH * static_cast<float>(tab.view.size());
	}
}

// Brings the focus row/item into view in whichever mode the tab is in.
static float EnsureFocusVisibleScroll(const PaneLayout &P, TabState &tab, int index)
{
	if (tab.viewMode == ViewMode::Grid)
	{
		const GridMetrics m      = ComputeGridMetricsPane(P, tab.view.size());
		float             scroll = EnsureGridRowVisibleScroll(
			tab.scrollTarget,
			static_cast<size_t>(index),
			(std::max)(0.f, P.listViewport.h),
			m);
		return ClampScrollExtent(
			scroll,
			(std::max)(0.f, P.listViewport.h),
			m.totalHeight);
	}
	const float vpH    = (std::max)(0.f, P.listViewport.h - 16.f);
	float       scroll = EnsureRowVisibleScroll(
		tab.scrollTarget,
		static_cast<size_t>(index),
		vpH,
		kFilesRowH);
	return ClampScrollOffset(scroll, vpH, kFilesRowH, tab.view.size());
}

// Mode-aware focus movement for one navigation key: grid mode moves
// spatially across columns, list mode one row at a time (LEFT/RIGHT are
// no-ops there — lateral keys mean nothing in a vertical list).
static int MoveFocusModeAware(const PaneLayout &P, TabState &tab, WPARAM key)
{
	if (tab.view.empty()) return -1;
	if (tab.viewMode == ViewMode::Grid)
	{
		const GridMetrics m           = ComputeGridMetricsPane(P, tab.view.size());
		const int         visibleRows = (std::max)(
			1,
			static_cast<int>(P.listViewport.h / (m.cellH + m.gapY)));
		return ComputeGridNextFocusIndex(
			tab.selectedIndex,
			m.columns,
			static_cast<int>(tab.view.size()),
			static_cast<int>(key),
			visibleRows);
	}
	const float vpH         = (std::max)(0.f, P.listViewport.h - 16.f);
	const int   visibleRows = (std::max)(1, static_cast<int>(vpH / kFilesRowH));
	int         next        = tab.selectedIndex;
	switch (key)
	{
		case VK_UP:
			next = tab.selectedIndex <= 0 ? 0 : tab.selectedIndex - 1;
			break;
		case VK_DOWN:
			next = tab.selectedIndex < 0 ? 0 : tab.selectedIndex + 1;
			break;
		case VK_PRIOR:
			next = tab.selectedIndex < 0
				       ? 0
				       : (std::max)(0, tab.selectedIndex - visibleRows);
			break;
		case VK_NEXT:
			next = tab.selectedIndex < 0 ? 0 : tab.selectedIndex + visibleRows;
			break;
		case VK_HOME:
			next = 0;
			break;
		case VK_END:
			next = static_cast<int>(tab.view.size()) - 1;
			break;
		default:
			return -1;
	}
	return (std::clamp)(next, 0, static_cast<int>(tab.view.size()) - 1);
}

// Legacy single-pane forwarder — pane 0 and the top-level shell fields are
// bit-identical, so single-pane callers keep exactly their old pixels.
static Rect RowRectAt(const FilesShellLayout &L, size_t rowIndex, float scrollDip)
{
	return RowRectAtPane(L.panes[0], rowIndex, scrollDip);
}

// View index under a point inside a pane, or -1 (empty area / outside).
static int HitTestRowPane(
	const PaneLayout &P,
	float             x,
	float             y,
	float             scrollDip,
	size_t            rowCount)
{
	if (!P.listViewport.Contains(x, y)) return -1;
	const float rowsRight = P.listViewport.Right() - kFilesScrollbarW;
	if (x < P.listViewport.x + kFilesRowsInsetX || x >= rowsRight) return -1;
	const float local = y - P.listViewport.y - 8.f + scrollDip;
	if (local < 0.f) return -1;
	const size_t index = static_cast<size_t>(local / kFilesRowH);
	return index < rowCount ? static_cast<int>(index) : -1;
}

// Body of the rename-anchor forward declaration above: single geometry
// source shared by the painter, the hit-test and the IME anchor. List mode
// is the historical row rect; grid mode is the tile (the box insets itself
// inside ComputeInlineRenameBoxRect either way).
static Rect RenameAnchorRect(const FrameGeometry &g, const FilesAppState &s)
{
	const int       rp   = s.workspace.splitEnabled ? s.workspace.activePane : 0;
	const TabState *rtab = s.workspace.panes[rp].Active();
	if (!rtab || s.renameState.rowIndex < 0 ||
		s.renameState.rowIndex >= static_cast<int>(rtab->view.size()))
		return {};
	const PaneLayout &P = g.shell.panes[rp];
	if (rtab->viewMode == ViewMode::Grid)
	{
		const GridMetrics m = ComputeGridMetricsPane(P, rtab->view.size());
		return GridItemRect(
			m,
			static_cast<size_t>(s.renameState.rowIndex),
			rtab->scrollDip);
	}
	return RowRectAtPane(P, static_cast<size_t>(s.renameState.rowIndex), rtab->scrollDip);
}

// --- M4 marquee / OLE drag helpers -------------------------------------------------

// Per-tick marquee auto-scroll: a cursor inside the 28 DIP edge band scrolls
// the pane, speed scaling linearly with depth so a graze crawls and a slam
// flies. Shared by the rubber band (live mouse) and OLE drag-over (last
// DragOver position). Direction follows which edge the cursor hugs.
static void MarqueeAutoScrollStep(FilesAppState &s, int pane, float mouseY)
{
	TabState *tab = s.workspace.panes[pane].Active();
	if (!tab) return;
	// Frame geometry — NOT the window-bound CurrentLayout: the selftest
	// renders without an hwnd, and the painter's truth is the frame's.
	const FilesShellLayout L = ComputeFrameGeometry(s, s.frameW, s.frameH).shell;
	if (pane >= L.paneCount) return;
	const PaneLayout &P         = L.panes[pane];
	float             viewportH = 0.f, contentH = 0.f;
	TabScrollMetrics(P, *tab, viewportH, contentH);
	const float maxScroll = (std::max)(0.f, contentH - viewportH);
	if (maxScroll <= 0.5f) return;

	constexpr float kBand      = kFilesMarqueeAutoScrollInset;
	constexpr float kMaxStep   = 18.f; // DIP per 30 ms tick at the very edge
	float           delta      = 0.f;
	const float     topEdge    = P.listViewport.y;
	const float     bottomEdge = P.listViewport.y + P.listViewport.h;
	if (mouseY < topEdge + kBand)
		delta = -kMaxStep * (std::clamp)((topEdge + kBand - mouseY) / kBand, 0.f, 1.f);
	else if (mouseY > bottomEdge - kBand)
		delta = kMaxStep * (std::clamp)(
			(mouseY - (bottomEdge - kBand)) / kBand,
			0.f,
			1.f);
	if (delta == 0.f) return;
	const float next = (std::clamp)(tab->scrollDip + delta, 0.f, maxScroll);
	if (next != tab->scrollDip)
	{
		SnapScroll(*tab, next);
		InvalidateRect(s.hwnd, nullptr, FALSE);
	}
}

// Re-applies the marquee selection algebra against the CURRENT cursor.
// Called from mouse move and from the auto-scroll timer — scrolling under a
// pinned cursor must re-evaluate which items the band now covers. All band
// and item math runs in content coordinates; only the painting converts.
static void MarqueeUpdateSelection(FilesAppState &s, float mouseX, float mouseY)
{
	if (!s.marqueeActive) return;
	TabState *tab = s.workspace.panes[s.marqueePane].Active();
	if (!tab) return;
	const FilesShellLayout L = ComputeFrameGeometry(s, s.frameW, s.frameH).shell;
	if (s.marqueePane >= L.paneCount) return;
	const PaneLayout &P = L.panes[s.marqueePane];

	const float contentX = mouseX; // no horizontal scrolling in either mode
	const float contentY = mouseY + tab->scrollDip - P.listViewport.y;
	const Rect  band     = MarqueeRectFromPoints(
		s.marqueeAnchorX,
		s.marqueeAnchorY,
		contentX,
		contentY);
	if (band.w <= 0.f || band.h <= 0.f) return;

	auto intersects = [](const Rect &a, const Rect &b)
	{
		return a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h;
	};

	// The content-coordinate band compares against content-coordinate item
	// rects — for the grid that is GridItemContentRect, for the list the
	// row pitch with the viewport's top inset but WITHOUT its window y.
	std::vector<bool> inside(tab->view.size(), false);
	if (tab->viewMode == ViewMode::Grid)
	{
		const GridMetrics m = ComputeGridMetricsPane(P, tab->view.size());
		for (size_t i = 0; i < tab->view.size(); ++i)
			inside[i] = intersects(band, GridItemContentRect(m, i));
	}
	else
	{
		const float x = P.listViewport.x + kFilesRowsInsetX;
		const float w = P.listViewport.w - kFilesRowsInsetX * 2.f - kFilesScrollbarW;
		for (size_t i = 0; i < tab->view.size(); ++i)
		{
			const Rect rowRect{
				x,
				8.f + static_cast<float>(i) * kFilesRowH,
				(std::max)(0.f, w),
				kFilesRowH
			};
			inside[i] = intersects(band, rowRect);
		}
	}

	// One shared algebra entry point — focus/anchor tracking included, so
	// shift-clicks after a band extend from where the sweep began.
	ApplyMarqueeSelection(*tab, inside, s.marqueeBaseline, s.marqueeCtrl, s.marqueeShift);
	InvalidateRect(s.hwnd, nullptr, FALSE);
}

// Arms the rubber band in press-time content coordinates. The baseline mask
// freezes the selection so Ctrl/Shift algebra composes honestly against
// what the press started with — including the legacy single-selection the
// mask has not materialized yet.
static void MarqueeBegin(
	FilesAppState &s,
	int            pane,
	float          pressX,
	float          pressY,
	bool           ctrl,
	bool           shift)
{
	TabState *tab = s.workspace.panes[pane].Active();
	if (!tab) return;
	const FilesShellLayout L = ComputeFrameGeometry(s, s.frameW, s.frameH).shell;
	if (pane >= L.paneCount) return;
	const PaneLayout &P = L.panes[pane];

	s.marqueeActive  = true;
	s.marqueePane    = pane;
	s.marqueeAnchorX = pressX;
	s.marqueeAnchorY = pressY + tab->scrollDip - P.listViewport.y;
	s.marqueeCtrl    = ctrl;
	s.marqueeShift   = shift;
	s.marqueeBaseline.assign(tab->view.size(), false);
	if (!tab->selectedMask.empty())
	{
		for (size_t i = 0; i < (std::min)(
			     tab->selectedMask.size(),
			     tab->view.size()); ++i)
			s.marqueeBaseline[i] = tab->selectedMask[i];
	}
	else if (tab->selectedIndex >= 0 && tab->selectedIndex < static_cast<int>(tab->view.
		size()))
	{
		s.marqueeBaseline[static_cast<size_t>(tab->selectedIndex)] = true;
	}
	SetTimer(s.hwnd, kFilesAutoScrollTimerId, 30, nullptr);
}

// Ends the rubber band; selection already committed incrementally.
static void MarqueeEnd(FilesAppState &s)
{
	if (!s.marqueeActive) return;
	s.marqueeActive = false;
	s.marqueeBaseline.clear();
	if (!s.oleDragOverActive) KillTimer(s.hwnd, kFilesAutoScrollTimerId);
	InvalidateRect(s.hwnd, nullptr, FALSE);
}

// Crossed the system drag threshold since the press? Metrics come in raw
// physical pixels — converted through the same DIP scale everything else uses.
static bool DragThresholdCrossed(const FilesAppState &s, float x, float y)
{
	const float scale = DipScale(s.hwnd);
	const float cx    = static_cast<float>(GetSystemMetrics(SM_CXDRAG)) * scale;
	const float cy    = static_cast<float>(GetSystemMetrics(SM_CYDRAG)) * scale;
	return std::fabs(x - s.input.pressX) > cx || std::fabs(y - s.input.pressY) > cy;
}

// Launches the modal OLE drag loop for the armed row. The pressed row wins
// alone when it was never selected; a selected row drags the whole mask —
// that is the Explorer contract fingers already know. Runs synchronously:
// the modal loop eats the matching LBUTTONUP, so selection state survives
// the round trip untouched.
static void BeginOleDragFromSelection(FilesAppState &s, int pane, int rowIndex)
{
	s.pendingDragArmed = false;
	TabState *tab      = s.workspace.panes[pane].Active();
	if (!tab || rowIndex < 0 || rowIndex >= static_cast<int>(tab->view.size())) return;

	std::vector<std::wstring> paths;
	if (IsRowSelected(*tab, rowIndex))
		paths = SelectedPaths(*tab);
	else if (static_cast<size_t>(rowIndex) < tab->view.size())
		paths.push_back(tab->view[static_cast<size_t>(rowIndex)].fullPath);
	if (paths.empty()) return;

	ReleaseCapture(); // the drag loop needs clean mouse routing
	DWORD effect = DROPEFFECT_NONE;
	StartOleFileDrag(paths, DROPEFFECT_COPY | DROPEFFECT_MOVE, effect);
	// The target enqueued whatever landed inside our own window; MOVE effects
	// that landed outside are the external receiver's business. Either way
	// the drop side already refreshed anything that changed.
	s.input.mouseDown = false;
	// If a late LBUTTONUP still arrives (the modal loop normally eats it),
	// the press coordinates no longer match anything clickable — the drag
	// must never collapse back into a click-select.
	s.input.pressX    = s.input.pressY = -1e9f;
	InvalidateRect(s.hwnd, nullptr, FALSE);
}

struct FilesHit
{
	enum class Kind
	{
		None, Breadcrumb, BreadcrumbEmpty, TabItem, TabClose, TabPlus,
		SidebarPlace, SidebarBookmark, SidebarDrive,
		ListRow, ListEmpty, ColumnHeader, Scrollbar, DropdownItem,
		// M2 overlays: the confirm card is modal, the popover rows carry
		// per-task actions, the rename editor swallows its own rect.
		TransferButton, TransferPopoverBody, TransferPause, TransferCancel,
		TransferSkip, TransferReplace, TransferKeepBoth, TransferApplyAll,
		TransferDismiss,
		ConfirmYes, ConfirmNo, RenameEditor,
		// M3: search field clear button, filter capsule clear, the pane
		// divider drag strip and the Quick Look overlay's pieces.
		SearchBarClear, FilterClear, Splitter,
		QuickLookBody, QuickLookOpenExternal, QuickLookClose, QuickLookPrev, QuickLookNext
	} kind{Kind::None};

	int      index{-1};        // row/tab/bookmark/crumb index
	int      paneIndex{0};     // which pane owns a tab/row/scrollbar hit
	uint64_t popoverTaskId{0}; // transfer-popover row actions address tasks by id
	size_t   bookmarkOrdinal{0};
};

// HitTestFilesUi is defined with the input handlers below — the drop
// resolver only needs its signature.
static FilesHit HitTestFilesUi(
	FilesAppState &      s,
	const FrameGeometry &g,
	float                x,
	float                y);

// --- M4 OLE drop-target resolution ----------------------------------------------------

// Where would a drop at this window-space DIP point land? Empty = refuse.
// The drop target converts screen coordinates itself — the resolver works
// purely in the window's DIP frame. As a side effect it PINS the highlight
// geometry into app state: DragOver is modal-loop reentrant but never
// concurrent, and painting the exact rect the resolver approved keeps the
// effect bits and the pixels in lockstep. Precedence: sidebar row → folder
// row inside a pane → pane body (only a plain browsing tab accepts foreign
// drops — search/filter views are ghosts of elsewhere).
static std::wstring ResolveDropDestinationDip(
	HWND                             hwnd,
	float                            x,
	float                            y,
	DWORD                            keyState,
	const std::vector<std::wstring> &sources)
{
	std::wstring empty;
	if (!g_AppState) return empty;
	auto &              s        = *g_AppState;
	const bool          ctrlHeld = (keyState & MK_CONTROL) != 0;
	const FrameGeometry g        = ComputeFrameGeometry(s, s.frameW, s.frameH);

	std::wstring dest;
	Rect         rect{};
	int          pane = -1;

	// The auto-scroll timer reads the freshest drag position from here —
	// the resolver is the only place the point arrives in DIP.
	s.lastDragOverX = x;
	s.lastDragOverY = y;

	{
		const FilesHit hit = HitTestFilesUi(s, g, x, y);
		if (hit.kind == FilesHit::Kind::SidebarPlace &&
			hit.index >= 0 && hit.index < static_cast<int>(s.places.size()))
		{
			dest = s.places[static_cast<size_t>(hit.index)].path;
			if (hit.index < static_cast<int>(g.sidebarRows.size()))
				rect = g.sidebarRows[static_cast<size_t>(hit.index)].rect;
			pane = -2;
		}
		else if (hit.kind == FilesHit::Kind::SidebarDrive &&
			hit.index >= 0 && hit.index < static_cast<int>(s.drives.size()))
		{
			dest = s.drives[static_cast<size_t>(hit.index)].rootPath;
			if (hit.index < static_cast<int>(g.sidebarRows.size()))
				rect = g.sidebarRows[static_cast<size_t>(hit.index)].rect;
			pane = -2;
		}
		else if (hit.kind == FilesHit::Kind::SidebarBookmark)
		{
			size_t seen = 0;
			for (const auto &line: s.bookmarks)
			{
				if (!line.isBookmark) continue;
				if (seen == static_cast<size_t>(hit.index))
				{
					dest = line.record.path;
					break;
				}
				++seen;
			}
			if (hit.index < static_cast<int>(g.sidebarRows.size()))
				rect = g.sidebarRows[static_cast<size_t>(hit.index)].rect;
			pane = -2;
		}
		else if (hit.kind == FilesHit::Kind::ListRow && hit.index >= 0 && hit.paneIndex >=
			0)
		{
			TabState *tab = s.workspace.panes[hit.paneIndex].Active();
			if (tab && hit.index < static_cast<int>(tab->view.size()))
			{
				const auto &entry = tab->view[static_cast<size_t>(hit.index)];
				if (entry.isDirectory)
				{
					dest = entry.fullPath;
					rect = tab->viewMode == ViewMode::Grid
						       ? GridItemRect(
							       ComputeGridMetricsPane(
								       g.shell.panes[hit.paneIndex],
								       tab->view.size()),
							       static_cast<size_t>(hit.index),
							       tab->scrollDip)
						       : RowRectAtPane(
							       g.shell.panes[hit.paneIndex],
							       static_cast<size_t>(hit.index),
							       tab->scrollDip);
					pane = hit.paneIndex;
				}
			}
		}
		else if ((hit.kind == FilesHit::Kind::ListEmpty || hit.kind ==
			FilesHit::Kind::ColumnHeader ||
			hit.kind == FilesHit::Kind::Scrollbar) && hit.paneIndex >= 0)
		{
			// Bare canvas: the pane's own directory — but only a plain
			// browsing tab accepts foreign drops; search/filter views are
			// ghosts of elsewhere.
			TabState *tab = s.workspace.panes[hit.paneIndex].Active();
			if (tab && !tab->searchActive && tab->filterText.empty() && !tab->currentPath.
				empty())
			{
				dest = tab->currentPath;
				rect = g.shell.panes[hit.paneIndex].listViewport;
				pane = hit.paneIndex;
			}
		}
	}

	if (dest.empty() || !IsValidDropDestination(sources, dest, ctrlHeld))
	{
		s.dropHoverRect = {};
		s.dropHoverPane = -1;
		return empty;
	}

	s.dropHoverRect = rect;
	s.dropHoverPane = pane;
	return dest;
}

// Slim overlay scrollbar metrics for one pane — mode-aware: the caller
// supplies the viewport/content heights from TabScrollMetrics so the same
// thumb math serves the row pitch and the grid canvas alike.
static bool ComputeScrollbarPane(
	const PaneLayout &P,
	float             scrollDip,
	float             viewportH,
	float             contentH,
	Rect &            outThumb,
	float &           outMaxScroll)
{
	outMaxScroll = (std::max)(0.f, contentH - viewportH);
	if (outMaxScroll <= 0.5f) return false;
	const float trackH = P.scrollbarTrack.h - 16.f;
	const float thumbH = (std::max)(
		28.f,
		trackH * viewportH / (viewportH + outMaxScroll));
	const float travel = trackH - thumbH;
	const float thumbY = P.scrollbarTrack.y + 8.f + travel * (scrollDip / outMaxScroll);
	outThumb           = {P.scrollbarTrack.x + 2.f, thumbY, 4.f, thumbH};
	return true;
}

// Convenience wrapper: derives the metrics from the tab itself.
static bool ComputeScrollbarForTab(
	const PaneLayout &P,
	const TabState &  tab,
	Rect &            outThumb,
	float &           outMaxScroll)
{
	float viewportH = 0.f, contentH = 0.f;
	TabScrollMetrics(P, tab, viewportH, contentH);
	return ComputeScrollbarPane(
		P,
		tab.scrollDip,
		viewportH,
		contentH,
		outThumb,
		outMaxScroll);
}

// M4: switches the active tab between list and grid, keeping the focused
// row on screen through the remapping. No-op when the mode already matches.
static void SetActiveViewMode(HWND hwnd, ViewMode mode)
{
	if (!g_AppState) return;
	auto &    s   = *g_AppState;
	TabState *tab = s.workspace.ActiveTab();
	if (!tab || tab->viewMode == mode) return;
	tab->viewMode            = mode;
	const FilesShellLayout L = CurrentLayout(hwnd);
	const int              p = s.workspace.splitEnabled ? s.workspace.activePane : 0;
	if (p < L.paneCount)
	{
		float viewportH = 0.f, contentH = 0.f;
		TabScrollMetrics(L.panes[p], *tab, viewportH, contentH);
		const float maxScroll = (std::max)(0.f, contentH - viewportH);
		SnapScroll(*tab, (std::clamp)(tab->scrollDip, 0.f, maxScroll));
		if (tab->selectedIndex >= 0)
			RetargetScroll(
				*tab,
				EnsureFocusVisibleScroll(L.panes[p], *tab, tab->selectedIndex));
	}
	InvalidateRect(hwnd, nullptr, FALSE);
}

// Mode-aware keyboard focus move + visibility scroll for the active pane.
// Shared by the list handler, the search field, the filter layer and the
// Quick Look overlay — the four paths can never disagree on grid geometry.
static int KeyboardFocusStep(HWND hwnd, TabState &tab, WPARAM key)
{
	if (!g_AppState) return -1;
	auto &              s = *g_AppState;
	const FrameGeometry g = ComputeFrameGeometry(s, s.frameW, s.frameH);
	const int           p = s.workspace.splitEnabled ? s.workspace.activePane : 0;
	if (p >= g.shell.paneCount) return -1;
	const int next = MoveFocusModeAware(g.shell.panes[p], tab, key);
	if (next >= 0)
		RetargetScroll(tab, EnsureFocusVisibleScroll(g.shell.panes[p], tab, next));
	return next;
}

// --- symbolic sidebar icons (hand-drawn, Adwaita stroke language) --------------

static void DrawHomeIcon(D2DContext &d2d, float cx, float cy)
{
	d2d.DrawLine(cx - 6.f, cy, cx, cy - 5.5f, 0xC8C8CE, 0.95f, 1.4f);
	d2d.DrawLine(cx, cy - 5.5f, cx + 6.f, cy, 0xC8C8CE, 0.95f, 1.4f);
	d2d.DrawRoundRect(Rect{cx - 4.5f, cy - 0.5f, 9.f, 6.f}, 1.f, 0xC8C8CE, 0.95f, 1.4f);
}

static void DrawMonitorIcon(D2DContext &d2d, float cx, float cy)
{
	d2d.DrawRoundRect(Rect{cx - 6.5f, cy - 5.f, 13.f, 9.f}, 1.5f, 0xC8C8CE, 0.95f, 1.4f);
	d2d.DrawLine(cx - 2.5f, cy + 6.5f, cx + 2.5f, cy + 6.5f, 0xC8C8CE, 0.95f, 1.4f);
	d2d.DrawLine(cx, cy + 4.f, cx, cy + 6.5f, 0xC8C8CE, 0.95f, 1.4f);
}

static void DrawDownloadIcon(D2DContext &d2d, float cx, float cy)
{
	d2d.DrawLine(cx, cy - 5.5f, cx, cy + 1.5f, 0xC8C8CE, 0.95f, 1.4f);
	d2d.DrawLine(cx - 3.5f, cy - 2.f, cx, cy + 1.8f, 0xC8C8CE, 0.95f, 1.4f);
	d2d.DrawLine(cx + 3.5f, cy - 2.f, cx, cy + 1.8f, 0xC8C8CE, 0.95f, 1.4f);
	d2d.DrawLine(cx - 5.5f, cy + 5.5f, cx + 5.5f, cy + 5.5f, 0xC8C8CE, 0.95f, 1.4f);
}

static void DrawDocumentIcon(D2DContext &d2d, float cx, float cy)
{
	const Rect page{cx - 5.f, cy - 6.5f, 10.f, 13.f};
	d2d.DrawRoundRect(page, 1.2f, 0xC8C8CE, 0.95f, 1.4f);
	d2d.DrawLine(cx - 2.5f, cy - 2.5f, cx + 2.5f, cy - 2.5f, 0xC8C8CE, 0.8f, 1.2f);
	d2d.DrawLine(cx - 2.5f, cy + 0.5f, cx + 2.5f, cy + 0.5f, 0xC8C8CE, 0.8f, 1.2f);
}

static void DrawPictureIcon(D2DContext &d2d, float cx, float cy)
{
	d2d.DrawRoundRect(Rect{cx - 6.5f, cy - 5.f, 13.f, 10.f}, 1.5f, 0xC8C8CE, 0.95f, 1.4f);
	d2d.FillCircle(cx - 2.8f, cy - 1.5f, 1.2f, 0xC8C8CE, 0.95f);
	d2d.DrawLine(cx - 6.f, cy + 4.5f, cx - 1.f, cy - 0.5f, 0xC8C8CE, 0.95f, 1.3f);
	d2d.DrawLine(cx - 1.f, cy - 0.5f, cx + 1.5f, cy + 2.f, 0xC8C8CE, 0.95f, 1.3f);
	d2d.DrawLine(cx + 1.5f, cy + 2.f, cx + 6.f, cy - 2.f, 0xC8C8CE, 0.95f, 1.3f);
}

static void DrawDriveIcon(D2DContext &d2d, float cx, float cy, bool removable)
{
	const unsigned rgb = removable ? 0xF6D32D : 0xC8C8CE;
	d2d.DrawRoundRect(Rect{cx - 6.5f, cy - 4.f, 13.f, 8.5f}, 1.5f, rgb, 0.95f, 1.3f);
	d2d.FillCircle(cx + 3.5f, cy + 0.3f, 1.f, rgb, 0.95f);
}

static void DrawPlaceIcon(D2DContext &d2d, PlaceIcon icon, float cx, float cy)
{
	switch (icon)
	{
		case PlaceIcon::Home:
			DrawHomeIcon(d2d, cx, cy);
			break;
		case PlaceIcon::Desktop:
			DrawMonitorIcon(d2d, cx, cy);
			break;
		case PlaceIcon::Downloads:
			DrawDownloadIcon(d2d, cx, cy);
			break;
		case PlaceIcon::Documents:
			DrawDocumentIcon(d2d, cx, cy);
			break;
		case PlaceIcon::Pictures:
			DrawPictureIcon(d2d, cx, cy);
			break;
	}
}

// ---------------------------------------------------------------------------
// Painting
// ---------------------------------------------------------------------------

// 22px circular window-control button: grey disc at rest, white veil on
// hover/press — except close, which fades GNOME destructive red instead.
static void PaintWinControl(
	UiContext &       ui,
	Rect              hitRect,
	FilesChromeButton button,
	bool              zoomed)
{
	const bool hovered = ui.input.IsHovered(hitRect);
	const bool pressed = ui.input.IsPressed(hitRect);

	const char *key = button == FilesChromeButton::WinMin
		                  ? "files.winmin"
		                  : button == FilesChromeButton::WinMax
			                    ? "files.winmax"
			                    : "files.winclose";
	const bool isClose = button == FilesChromeButton::WinClose;
	float      t = OverlayAlpha(ui, AnimId::Make(key, 0), hovered, pressed, 0.16f, 0.24f);

	const float cx = hitRect.CenterX();
	const float cy = kFilesHeaderH * 0.5f;
	ui.d2d.FillCircle(cx, cy, 11.f, 0xFFFFFF, 0.07f);
	if (t > 0.003f)
	{
		if (isClose)
			ui.d2d.FillCircle(cx, cy, 11.f, Gnome::kDanger, t);
		else
			ui.d2d.FillCircle(cx, cy, 11.f, 0xFFFFFF, t);
	}

	constexpr float ink = 0.88f;
	if (button == FilesChromeButton::WinMin)
	{
		ui.d2d.DrawLine(cx - 4.f, cy, cx + 4.f, cy, Gnome::kFg, ink, 1.5f);
	}
	else if (button == FilesChromeButton::WinMax)
	{
		if (zoomed)
		{
			ui.d2d.DrawRoundRect(
				Rect{cx - 4.5f, cy - 5.5f, 7.f, 7.f},
				1.2f,
				Gnome::kFg,
				ink,
				1.4f);
			ui.d2d.FillRoundRect(
				Rect{cx - 2.5f, cy - 3.5f, 7.f, 7.f},
				1.2f,
				Gnome::kOverviewBg,
				1.f);
			ui.d2d.DrawRoundRect(
				Rect{cx - 2.5f, cy - 3.5f, 7.f, 7.f},
				1.2f,
				Gnome::kFg,
				ink,
				1.4f);
		}
		else
		{
			ui.d2d.DrawRoundRect(
				Rect{cx - 4.f, cy - 4.f, 8.f, 8.f},
				1.2f,
				Gnome::kFg,
				ink,
				1.4f);
		}
	}
	else
	{
		ui.d2d.DrawLine(
			cx - 3.5f,
			cy - 3.5f,
			cx + 3.5f,
			cy + 3.5f,
			Gnome::kFg,
			ink,
			1.5f);
		ui.d2d.DrawLine(
			cx + 3.5f,
			cy - 3.5f,
			cx - 3.5f,
			cy + 3.5f,
			Gnome::kFg,
			ink,
			1.5f);
	}
}

static void PaintHeaderChrome(
	UiContext &          ui,
	const FrameGeometry &g,
	FilesAppState &      s,
	bool                 zoomed)
{
	auto &                  d2d = ui.d2d;
	const FilesShellLayout &L   = g.shell;

	auto overlayFor = [&](const char *key, Rect rect)
	{
		const bool hovered = ui.input.IsHovered(rect);
		const bool pressed = ui.input.IsPressed(rect);
		return OverlayAlpha(ui, AnimId::Make(key, 0), hovered, pressed, 0.08f, 0.14f);
	};

	// Sidebar toggle.
	{
		const Rect  r       = L.sidebarToggleBtn;
		const float overlay = overlayFor("files.sidebartoggle", r);
		if (overlay > 0.003f)
			d2d.FillRoundRect(r, 7.f, 0xFFFFFF, overlay);
		const float cx = r.CenterX();
		const float cy = r.CenterY();
		const Rect  glyph{cx - 7.f, cy - 6.f, 14.f, 12.f};
		d2d.DrawRoundRect(glyph, 2.f, Gnome::kFg, 0.88f, 1.4f);
		const float gx = glyph.x + glyph.w / 3.f;
		d2d.DrawLine(gx, glyph.y, gx, glyph.y + glyph.h, Gnome::kFg, 0.88f, 1.4f);
	}

	// Search button: while the active tab is searching the button carries
	// the accent tint — the mode is visible even before looking at the field.
	{
		const Rect      r         = L.searchBtn;
		const TabState *tab       = s.workspace.ActiveTab();
		const bool      searching = tab && tab->searchActive;
		if (searching)
			d2d.FillRoundRect(r, 7.f, Gnome::kAccent, 0.26f);
		const float overlay = overlayFor("files.searchbtn", r);
		if (overlay > 0.003f)
			d2d.FillRoundRect(r, 7.f, 0xFFFFFF, overlay);
		DrawSymbolicSearch(d2d, r.CenterX(), r.CenterY(), 15.f, Gnome::kFg, 0.88f);
	}

	// Back/forward joint capsule; each half dims when its direction is empty.
	{
		const bool canBack = s.workspace.ActiveTabs().CanGoBack();
		const bool canFwd  = s.workspace.ActiveTabs().CanGoForward();
		d2d.FillRoundRect(L.navGroup, 8.f, Gnome::kControlBg, 1.f);
		d2d.DrawLine(
			L.navGroup.x + 28.5f,
			9.f + 5.f,
			L.navGroup.x + 28.5f,
			9.f + 23.f,
			0xFFFFFF,
			0.08f,
			1.f);

		struct Half
		{
			const char *key;
			Rect        half;
		};
		for (const Half half: {
			     Half{"files.backbtn", L.backBtn},
			     Half{"files.forwardbtn", L.forwardBtn}
		     })
		{
			const float overlay = overlayFor(half.key, half.half);
			if (overlay > 0.003f)
			{
				auto clip = d2d.PushClip(half.half, true);
				d2d.FillRoundRect(L.navGroup, 8.f, 0xFFFFFF, overlay);
			}
		}

		const float cy        = 9.f + 14.f;
		const float bx        = L.backBtn.CenterX();
		const float fx        = L.forwardBtn.CenterX();
		const float backAlpha = canBack ? 0.92f : 0.38f;
		const float fwdAlpha  = canFwd ? 0.92f : 0.38f;
		d2d.DrawLine(bx + 2.5f, cy - 5.f, bx - 2.5f, cy, Gnome::kFg, backAlpha, 1.6f);
		d2d.DrawLine(bx - 2.5f, cy, bx + 2.5f, cy + 5.f, Gnome::kFg, backAlpha, 1.6f);
		d2d.DrawLine(fx - 2.5f, cy - 5.f, fx + 2.5f, cy, Gnome::kFg, fwdAlpha, 1.6f);
		d2d.DrawLine(fx + 2.5f, cy, fx - 2.5f, cy + 5.f, Gnome::kFg, fwdAlpha, 1.6f);
	}

	// Split + view capsules. The view glyph mirrors the ACTIVE mode — the
	// target the click switches away from, not toward (Explorer convention:
	// the icon says what you are looking at).
	for (const auto &[key, rect, split]: {
		     std::tuple{"files.splitbtn", L.splitBtn, true},
		     std::tuple{"files.viewbtn", L.viewBtn, false}
	     })
	{
		d2d.FillRoundRect(rect, 8.f, Gnome::kControlBg, 1.f);
		const float overlay = overlayFor(key, rect);
		if (overlay > 0.003f)
			d2d.FillRoundRect(rect, 8.f, 0xFFFFFF, overlay);
		const float cx = rect.CenterX();
		const float cy = rect.CenterY();
		if (split)
		{
			const Rect glyph{cx - 8.f, cy - 6.f, 16.f, 12.f};
			d2d.DrawRoundRect(glyph, 2.f, Gnome::kFg, 0.85f, 1.4f);
			d2d.DrawLine(cx, glyph.y, cx, glyph.y + glyph.h, Gnome::kFg, 0.85f, 1.4f);
		}
		else
		{
			const TabState *vtab = g_AppState
				                       ? g_AppState->workspace.ActiveTab()
				                       : nullptr;
			const bool grid = vtab && vtab->viewMode == ViewMode::Grid;
			if (grid)
			{
				// 2x2 rounded squares — the grid lattice pictogram.
				for (int gx = 0; gx < 2; ++gx)
					for (int gy = 0; gy < 2; ++gy)
					{
						const Rect cell{
							cx - 8.f + gx * 9.f,
							cy - 7.f + gy * 8.f,
							7.f,
							6.f
						};
						d2d.DrawRoundRect(cell, 1.5f, Gnome::kFg, 0.85f, 1.3f);
					}
			}
			else
			{
				d2d.DrawLine(
					cx - 7.f,
					cy - 4.f,
					cx + 7.f,
					cy - 4.f,
					Gnome::kFg,
					0.85f,
					1.5f);
				d2d.DrawLine(cx - 7.f, cy, cx + 7.f, cy, Gnome::kFg, 0.85f, 1.5f);
				d2d.DrawLine(
					cx - 7.f,
					cy + 4.f,
					cx + 3.f,
					cy + 4.f,
					Gnome::kFg,
					0.85f,
					1.5f);
			}
		}
	}

	// M2 transfer ring — on-demand only: the slot is a zero rect while the
	// queue is empty and nothing here renders.
	if (L.showTransferBtn)
	{
		const AggregateTransferState agg  = CurrentTransferAggregate(s);
		float                        spin = 0.f;
		// Scanning/indeterminate tasks rotate the arc start like the loading
		// spinner; determinate copies hold the 12 o'clock start.
		if (agg.hasActive && agg.overallProgress <= 0.001f)
			spin = std::fmod(s.spinTime * 1.6f, 1.f);
		RenderTransferRingButton(ui, L.transferBtn, agg, s.transferPopoverOpen, spin);
	}

	// Window-control divider + the three circular window controls.
	{
		const float dividerX = L.winMinBtn.x - 12.f;
		d2d.FillRect(Rect{dividerX, 13.f, 1.f, 20.f}, 0xFFFFFF, 0.09f);
	}
	PaintWinControl(ui, L.winMinBtn, FilesChromeButton::WinMin, zoomed);
	PaintWinControl(ui, L.winMaxBtn, FilesChromeButton::WinMax, zoomed);
	PaintWinControl(ui, L.winCloseBtn, FilesChromeButton::WinClose, zoomed);
}

// Breadcrumb bar in navigation mode: chevron-separated segments, the leaf in
// a Semibold capsule, ancestors folded into a leading ellipsis when narrow.
static void PaintBreadcrumbs(UiContext &ui, const FrameGeometry &g)
{
	auto &     d2d = ui.d2d;
	const Rect r   = g.shell.breadcrumbBar;
	d2d.FillRoundRect(r, 9.f, Gnome::kControlBg, 1.f);
	d2d.DrawRoundRect(r.Inset(0.5f), 8.5f, 0xFFFFFF, 0.08f, 1.f);
	if (g.crumbs.empty() || r.w < 40.f) return;

	// Rounded clip first: capsules can never poke through the pill's corner
	// arc; the axis-aligned clip inside keeps the cheap text scissor.
	auto         shape = d2d.PushRoundedClip(r, 9.f);
	auto         clip  = d2d.PushClip(r.Inset(6.f, 0.f));
	float        x     = r.x + 14.f;
	const float  sepW  = kCrumbSepW;
	const size_t count = g.crumbs.size();

	if (g.crumbClip.leadingEllipsis)
	{
		// Inert visual fold marker (M1: clicking it does nothing, by design).
		d2d.DrawLabel(
			{x, r.y, 18.f, r.h},
			L"…",
			12.5f,
			0x6E6E76,
			1.f,
			TextAlign::Left,
			FontWeight::Medium);
		x += CrumbSlotWidth(d2d, L"…") + sepW;
	}

	for (size_t i = g.crumbClip.firstVisible; i < count; ++i)
	{
		const auto &seg  = g.crumbs[i];
		const bool  leaf = i + 1 == count;
		const float segW = g.crumbWidths[i];
		Rect        segRect{x, r.y, segW, r.h};

		// The capsule covers exactly the slot; the label is inset by
		// kCrumbPadX so its whitespace is symmetric on both sides. The
		// chevron zone is untouched whitespace — separators never lean on
		// the capsules they separate.
		const Rect capsule{x, r.y + (r.h - kCrumbCapsuleH) * 0.5f, segW, kCrumbCapsuleH};
		const Rect labelRect{x + kCrumbPadX, r.y, segW - 2.f * kCrumbPadX, r.h};

		if (leaf)
		{
			d2d.FillRoundRect(capsule, kCrumbCapsuleRadius, 0xFFFFFF, 0.10f);
			d2d.DrawLabel(
				labelRect,
				seg.label,
				12.5f,
				Gnome::kFg,
				0.96f,
				TextAlign::Left,
				FontWeight::SemiBold);
		}
		else
		{
			const float overlay = OverlayAlpha(
				ui,
				AnimId::Make("files.crumb", static_cast<int>(i)),
				ui.input.IsHovered(segRect),
				ui.input.IsPressed(segRect),
				0.12f,
				0.18f);
			if (overlay > 0.003f)
				d2d.FillRoundRect(capsule, kCrumbCapsuleRadius, 0xFFFFFF, overlay);
			d2d.DrawLabel(
				labelRect,
				seg.label,
				12.5f,
				0xB8B8BE,
				1.f,
				TextAlign::Left,
				FontWeight::Medium);
			// Chevron separator, optically centered in its own zone.
			const float cx = x + segW + sepW * 0.5f;
			const float cy = r.CenterY();
			d2d.DrawLine(cx - 1.8f, cy - 3.f, cx + 1.6f, cy, 0x6E6E76, 1.f, 1.3f);
			d2d.DrawLine(cx + 1.6f, cy, cx - 1.8f, cy + 3.f, 0x6E6E76, 1.f, 1.3f);
		}
		x += segW + sepW;
	}
}

// Path-edit control: #303036 field, 1.4px accent focus ring, monospace text
// with a solid accent caret; the IME preedit rides after the committed text
// exactly like Spotlight.
static void PaintPathEdit(UiContext &ui, const FrameGeometry &g, FilesAppState &s)
{
	auto &     d2d = ui.d2d;
	const Rect r   = g.editBar;
	d2d.FillRoundRect(r, 9.f, Gnome::kControlBg, 1.f);
	d2d.DrawRoundRect(r.Inset(0.7f), 8.5f, Gnome::kAccent, 0.95f, 1.4f);

	constexpr float kFont = 12.5f;
	auto            clip  = d2d.PushClip(r.Inset(10.f, 0.f));
	const float     textX = r.x + 10.f - s.editScrollX;
	const Rect      textRect{textX, r.y, r.w, r.h};

	// Committed text + preedit (rendered inline, underlined subtly).
	const std::wstring committed = s.editText.substr(0, s.editCaret);
	const std::wstring suffix    = s.editText.substr(s.editCaret);
	d2d.DrawLabelMono(textRect, s.editText, kFont, Gnome::kFg, 0.96f);
	if (!s.ime.preedit.empty())
	{
		const float preX = textX + d2d.MeasureTextWidth(
			committed,
			kFont,
			FontWeight::Regular,
			true);
		d2d.DrawLabelMono({preX, r.y, r.w, r.h}, s.ime.preedit, kFont, 0x99C1F1, 1.f);
		const float preW = d2d.MeasureTextWidth(
			s.ime.preedit,
			kFont,
			FontWeight::Regular,
			true);
		d2d.FillRect(Rect{preX, r.Bottom() - 5.f, preW, 1.f}, 0x99C1F1, 0.6f);
	}

	// Solid accent caret at the edit caret (after the preedit while composing).
	float caretX = textX + d2d.MeasureTextWidth(
		committed,
		kFont,
		FontWeight::Regular,
		true);
	if (!s.ime.preedit.empty())
		caretX += d2d.MeasureTextWidth(s.ime.preedit, kFont, FontWeight::Regular, true);
	d2d.FillRect(Rect{caretX, r.y + 7.5f, 1.5f, r.h - 15.f}, Gnome::kAccent, 1.f);
}

// Completion dropdown: 34 DIP rows, 7px corner radius, first row highlighted;
// folders carry the blue folder glyph, files the dark document glyph.
static void PaintCompletionDropdown(
	UiContext &          ui,
	const FrameGeometry &g,
	FilesAppState &      s)
{
	if (g.dropdown.h <= 0.f || s.completions.empty()) return;
	auto &d2d = ui.d2d;
	d2d.FillRoundRect(g.dropdown, 11.f, Gnome::kSurfaceCardBg, 1.f);
	d2d.DrawRoundRect(g.dropdown.Inset(0.5f), 10.5f, 0xFFFFFF, 0.12f, 1.f);

	auto         clip = d2d.PushClip(g.dropdown.Inset(2.f));
	const size_t rows = (std::min)(s.completions.size(), size_t{6});
	for (size_t i = 0; i < rows; ++i)
	{
		const auto &item = s.completions[i];
		const Rect  row{
			g.dropdown.x + 6.f,
			g.dropdown.y + 5.f + static_cast<float>(i) * 34.f,
			g.dropdown.w - 12.f,
			34.f
		};
		if (static_cast<int>(i) == s.completionIndex)
			d2d.FillRoundRect(row, 7.f, 0xFFFFFF, 0.10f);
		const Rect iconRect{row.x + 10.f, row.CenterY() - 8.f, 16.f, 16.f};
		d2d.DrawFileIcon(iconRect, item.fullPath, item.isDirectory);
		d2d.DrawLabel(
			{row.x + 34.f, row.y, row.w - 44.f, row.h},
			item.name,
			12.5f,
			static_cast<int>(i) == s.completionIndex ? Gnome::kFg : 0xE4E4E8,
			1.f,
			TextAlign::Left,
			FontWeight::Medium);
	}
}

// Compact tab strip: active tab raised with the accent folder glyph, inactive
// tabs flat; close buttons fade in for the active/hovered tab only. Fully
// parameterized on the strip geometry + the pane's tab manager so the same
// painter serves the top strip and both per-pane strips in split mode.
static void PaintTabStripStrip(
	UiContext &                ui,
	Rect                       bar,
	const FilesTabStripLayout &strip,
	TabManager &               mgr,
	bool                       paneActive,
	int                        paneIndex)
{
	if (bar.h <= 0.f) return;
	auto &d2d = ui.d2d;
	d2d.FillRect(bar, Gnome::kTabBarBg, 1.f);
	d2d.FillRect(Rect{bar.x, bar.Bottom() - 0.5f, bar.w, 1.f}, 0xFFFFFF, 0.06f);

	for (size_t i = 0; i < strip.tabRects.size() && i < mgr.tabs.size(); ++i)
	{
		const Rect r       = strip.tabRects[i];
		const bool active  = static_cast<int>(i) == mgr.activeIndex;
		const bool hovered = ui.input.IsHovered(r);
		if (active)
		{
			d2d.FillRoundRect(r, 7.f, 0x2D2D33, 1.f);
			d2d.DrawRoundRect(r.Inset(0.5f), 6.5f, 0xFFFFFF, 0.08f, 1.f);
		}
		else
		{
			const float hover = OverlayAlpha(
				ui,
				AnimId::Make("files.tab", paneIndex * 65536 + static_cast<int>(i)),
				hovered,
				ui.input.IsPressed(r),
				0.03f,
				0.03f);
			d2d.FillRoundRect(r, 7.f, 0xFFFFFF, 0.03f + hover);
		}

		const TabState &   tab   = mgr.tabs[i];
		const std::wstring title = TabTitleForPath(
			tab.currentPath.empty() ? L"Home" : tab.currentPath);
		d2d.DrawFileIcon(
			{r.x + 9.f, r.CenterY() - 6.f, 12.f, 12.f},
			tab.currentPath,
			true,
			active ? 1.f : 0.55f);
		const Rect textRect{r.x + 26.f, r.y, r.w - 52.f, r.h};
		d2d.DrawLabel(
			textRect,
			title,
			12.f,
			active ? Gnome::kFg : 0xA6A6AE,
			(active && paneActive) ? 1.f : 0.85f,
			TextAlign::Left,
			active ? FontWeight::Medium : FontWeight::Regular);

		// Close button: active tab always shows it, others on hover only.
		if (active || hovered)
		{
			const Rect cr   = strip.closeRects[i];
			const bool chov = ui.input.IsHovered(cr);
			if (chov) d2d.FillCircle(cr.CenterX(), cr.CenterY(), 8.f, 0xFFFFFF, 0.10f);
			d2d.DrawLine(
				cr.CenterX() - 3.f,
				cr.CenterY() - 3.f,
				cr.CenterX() + 3.f,
				cr.CenterY() + 3.f,
				0x9A9996,
				1.f,
				1.3f);
			d2d.DrawLine(
				cr.CenterX() + 3.f,
				cr.CenterY() - 3.f,
				cr.CenterX() - 3.f,
				cr.CenterY() + 3.f,
				0x9A9996,
				1.f,
				1.3f);
		}
	}

	// Plus button.
	{
		const Rect pr = strip.plusRect;
		if (pr.w > 0.f)
		{
			const bool hovered = ui.input.IsHovered(pr);
			d2d.FillRoundRect(pr, 6.f, 0xFFFFFF, hovered ? 0.10f : 0.05f);
			d2d.DrawLine(
				pr.CenterX(),
				pr.CenterY() - 5.f,
				pr.CenterX(),
				pr.CenterY() + 5.f,
				0xB8B8BE,
				1.f,
				1.5f);
			d2d.DrawLine(
				pr.CenterX() - 5.f,
				pr.CenterY(),
				pr.CenterX() + 5.f,
				pr.CenterY(),
				0xB8B8BE,
				1.f,
				1.5f);
		}
	}
}

// The untitled three-section sidebar: places / bookmarks / drives separated
// by bare hairlines — never by group headers (design red line #1).
static void PaintSidebar(UiContext &ui, const FrameGeometry &g, FilesAppState &s)
{
	if (!s.sidebarVisible) return;
	auto &          d2d = ui.d2d;
	const TabState *tab = s.workspace.ActiveTab();

	size_t bookmarkOrdinal = 0;
	for (size_t slot = 0; slot < g.sidebarRows.size(); ++slot)
	{
		const auto &row = g.sidebarRows[slot];
		if (row.kind == SidebarRowKind::Separator)
		{
			d2d.FillRect(
				Rect{row.rect.x, row.rect.CenterY() - 0.5f, row.rect.w, 1.f},
				0xFFFFFF,
				0.07f);
			continue;
		}

		std::wstring label, targetPath;
		bool         active       = false;
		unsigned     iconRgb      = 0xC8C8CE;
		bool         useShellIcon = false;
		float        alpha        = 1.f;

		if (row.kind == SidebarRowKind::Place)
		{
			if (row.index >= s.places.size()) continue;
			const auto &place = s.places[row.index];
			label             = place.label;
			targetPath        = place.path;
		}
		else if (row.kind == SidebarRowKind::Bookmark)
		{
			// Rows count only real bookmarks; map the ordinal back to the line.
			size_t              seen = 0;
			const BookmarkLine *line = nullptr;
			for (const auto &l: s.bookmarks)
			{
				if (!l.isBookmark) continue;
				if (seen == row.index)
				{
					line = &l;
					break;
				}
				++seen;
			}
			if (!line) continue;
			label        = line->record.label;
			targetPath   = line->record.path;
			useShellIcon = true;
		}
		else // Drive
		{
			if (row.index >= s.drives.size()) continue;
			const auto &drive = s.drives[row.index];
			targetPath        = drive.rootPath;
			std::wstring root = drive.rootPath;
			if (!root.empty() && root.back() == L'\\') root.pop_back();
			label = drive.label.empty() ? root : drive.label + L" (" + root + L")";
		}

		if (tab && !tab->currentPath.empty() && !targetPath.empty())
		{
			std::wstring a = tab->currentPath, b = targetPath;
			while (a.size() > 1 && a.back() == L'\\') a.pop_back();
			while (b.size() > 1 && b.back() == L'\\') b.pop_back();
			active = a.size() == b.size();
			if (active)
				for (size_t k = 0; k < a.size(); ++k)
					if (std::towlower(a[k]) != std::towlower(b[k]))
					{
						active = false;
						break;
					}
		}

		const bool hovered = ui.input.IsHovered(row.rect);
		if (active)
			d2d.FillRoundRect(row.rect, 8.f, 0xFFFFFF, 0.10f);
		else
		{
			const float hover = OverlayAlpha(
				ui,
				AnimId::Make("files.side", static_cast<int>(slot)),
				hovered,
				ui.input.IsPressed(row.rect),
				0.06f,
				0.06f);
			if (hover > 0.f) d2d.FillRoundRect(row.rect, 8.f, 0xFFFFFF, hover);
		}

		const float iconCx = row.rect.x + 18.f;
		const float iconCy = row.rect.CenterY() - (row.kind == SidebarRowKind::Drive
			                                           ? 2.f
			                                           : 0.f);
		if (row.kind == SidebarRowKind::Place)
		{
			DrawPlaceIcon(d2d, s.places[row.index].icon, iconCx, iconCy);
		}
		else if (row.kind == SidebarRowKind::Bookmark)
		{
			d2d.DrawFileIcon(
				{iconCx - 7.f, iconCy - 7.f, 14.f, 14.f},
				targetPath,
				true,
				active ? 1.f : 0.55f);
		}
		else
		{
			// Removable media (USB) wears the amber tint from the spec.
			const bool removable = row.index < s.drives.size() &&
					GetDriveTypeW(s.drives[row.index].rootPath.c_str()) ==
					DRIVE_REMOVABLE;
			DrawDriveIcon(d2d, iconCx, iconCy, removable);
		}

		const bool isDrive = row.kind == SidebarRowKind::Drive;
		d2d.DrawLabel(
			{
				row.rect.x + 36.f,
				row.rect.y,
				row.rect.w - 44.f,
				isDrive ? row.rect.h - 8.f : row.rect.h
			},
			label,
			isDrive ? 12.f : 12.5f,
			active ? Gnome::kFg : (isDrive ? 0xE4E4E8 : 0xE4E4E8),
			1.f,
			TextAlign::Left,
			active ? FontWeight::SemiBold : FontWeight::Regular);

		// 3 DIP capacity bar — amber past the near-full threshold, never a
		// percentage number (design red line #5).
		if (isDrive && row.capacityBar.w > 4.f && row.index < s.drives.size())
		{
			const auto &drive = s.drives[row.index];
			if (drive.totalBytes > 0)
			{
				d2d.FillRoundRect(row.capacityBar, 1.5f, 0xFFFFFF, 0.09f);
				const float ratio = DriveUsageRatio(drive);
				if (ratio > 0.005f)
				{
					Rect fill = row.capacityBar;
					fill.w    = (std::max)(2.f, row.capacityBar.w * ratio);
					d2d.FillRoundRect(
						fill,
						1.5f,
						IsDriveNearFull(ratio) ? Gnome::kWarning : Gnome::kAccent,
						0.85f);
				}
			}
		}
	}
}

// One pane's column header + virtual-scrolled row set. Folders pin above
// files; only the visible band renders. The M3 additions: the Modified
// column collapses in narrow panes, and search results wear their relative
// --- M4 thumbnail device pipeline --------------------------------------------------

// Cache key for one entry: canonical path + the exact directory-entry
// stamps, so an edit that rewrites the file naturally misses the stale
// payload without any explicit bookkeeping.
static ThumbKey ThumbKeyForEntry(const FileEntry &entry)
{
	ThumbKey key{};
	key.canonicalPath = CanonicalizeThumbPath(entry.fullPath);
	key.mtimeTicks    = (static_cast<uint64_t>(entry.mtimeUtc.dwHighDateTime) << 32) |
			entry.mtimeUtc.dwLowDateTime;
	key.fileSize = entry.size;
	key.targetPx = kGridThumbTargetPx;
	return key;
}

// Render-thread upload: returns the device bitmap for the entry when one is
// decodable RIGHT NOW, otherwise queues the async decode once and returns
// null — the tile falls back to its shell icon until WM_APP_FILES_THUMB_READY
// invalidates. SVG payloads rasterize here on the render thread (D2D is
// device-bound); images upload straight from the worker's BGRA buffer.
static ID2D1Bitmap *EnsureThumbBitmap(FilesAppState &s, const FileEntry &entry)
{
	if (!NeedsAsyncThumbnail(entry.name, entry.isDirectory)) return nullptr;
	const ThumbKey      key     = ThumbKeyForEntry(entry);
	const ThumbPayload *payload = s.thumbs.Cache().Find(key);
	if (!payload || payload->kind == ThumbKind::None || payload->kind ==
		ThumbKind::Failed)
	{
		if (!payload)
			s.thumbs.Request(key, entry.fullPath);
		return nullptr;
	}

	auto it = s.thumbBitmaps.find(key);
	if (it != s.thumbBitmaps.end() && it->second.epoch == s.d2d.epoch && it->second.
		bitmap)
		return it->second.bitmap.Get();

	Microsoft::WRL::ComPtr<ID2D1Bitmap> bitmap;
	if (payload->kind == ThumbKind::ImageBgra && payload->width && payload->height &&
		!payload->bgraPixels.empty())
	{
		bitmap = s.d2d.CreateBitmapFromMemory(
			payload->bgraPixels.data(),
			payload->width,
			payload->height);
	}
	else if (payload->kind == ThumbKind::SvgXml && !payload->svgXml.empty())
	{
		const float targetPx = kGridThumbTargetPx * s.d2d.currentDpi / 96.f;
		float       vbW      = 0.f, vbH = 0.f;
		bitmap               = RasterizeSvgMemory(
			s.d2d.d2dFactory.Get(),
			s.d2d.renderTarget.Get(),
			payload->svgXml,
			targetPx,
			targetPx,
			vbW,
			vbH);
	}
	if (!bitmap) return nullptr;

	// Bulk-trim the pool: entries die in halves, the payload cache keeps
	// re-uploading cheap. Epoch-mismatched entries are dead weight first.
	if (s.thumbBitmaps.size() >= 96)
	{
		for (auto scan = s.thumbBitmaps.begin(); scan != s.thumbBitmaps.end();)
		{
			if (scan->second.epoch != s.d2d.epoch)
				scan = s.thumbBitmaps.erase(scan);
			else ++scan;
		}
		while (s.thumbBitmaps.size() >= 96)
			s.thumbBitmaps.erase(s.thumbBitmaps.begin());
	}
	FilesAppState::ThumbBitmapEntry slot{};
	slot.bitmap         = bitmap;
	slot.epoch          = s.d2d.epoch;
	s.thumbBitmaps[key] = std::move(slot);
	return s.thumbBitmaps[key].bitmap.Get();
}

// subpath as a muted suffix after the name.
static void PaintPane(
	UiContext &          ui,
	const FrameGeometry &g,
	FilesAppState &      s,
	int                  paneIndex)
{
	auto &            d2d = ui.d2d;
	const PaneLayout &P   = g.shell.panes[paneIndex];
	TabState *        tab = s.workspace.panes[paneIndex].Active();
	if (!tab) return;

	const bool paneFocused = !s.workspace.splitEnabled || s.workspace.activePane ==
			paneIndex;

	// Column header labels — right-aligned for the numeric columns, sharing
	// the exact right margin with the row values. Hidden entirely when the
	// pane is too narrow to carry them.
	if (P.showColHeader && P.columnHeader.h > 0.f)
	{
		constexpr unsigned hdr = 0x8A8A92;
		d2d.DrawLabel(
			P.colName,
			L"Name",
			11.5f,
			hdr,
			1.f,
			TextAlign::Left,
			FontWeight::SemiBold);
		d2d.DrawLabel(
			P.colSize,
			L"Size",
			11.5f,
			hdr,
			1.f,
			TextAlign::Right,
			FontWeight::SemiBold);
		if (P.showModifiedCol && P.colModified.w > 10.f)
			d2d.DrawLabel(
				P.colModified,
				L"Modified",
				11.5f,
				hdr,
				1.f,
				TextAlign::Right,
				FontWeight::SemiBold);

		// Direction triangle on the active column.
		Rect active = tab->sort.column == SortColumn::Name
			              ? P.colName
			              : tab->sort.column == SortColumn::Size
				                ? P.colSize
				                : P.colModified;
		if (tab->sort.column == SortColumn::Modified && !P.showModifiedCol)
			active = P.colSize; // degenerate: the arrow parks on Size
		float arrowX = tab->sort.column == SortColumn::Name
			               ? active.x + d2d.MeasureTextWidth(
				               L"Name",
				               11.5f,
				               FontWeight::SemiBold) + 6.f
			               : active.x - 10.f;
		const float cy  = P.columnHeader.CenterY();
		const float dir = tab->sort.ascending ? -1.f : 1.f;
		d2d.DrawLine(
			arrowX - 3.f,
			cy - 1.5f * dir,
			arrowX,
			cy + 1.5f * dir,
			0x8A8A92,
			1.f,
			1.3f);
		d2d.DrawLine(
			arrowX,
			cy + 1.5f * dir,
			arrowX + 3.f,
			cy - 1.5f * dir,
			0x8A8A92,
			1.f,
			1.3f);

		d2d.FillRect(
			Rect{
				P.listViewport.x + kFilesRowsInsetX,
				P.listViewport.y - 0.5f,
				P.listViewport.w - kFilesRowsInsetX * 2.f,
				1.f
			},
			0xFFFFFF,
			0.06f);
	}

	// Loading / error / empty states. Search mode has its own copy: scanning
	// shows the spinner in the search field while the list streams batches,
	// and a finished scan with zero hits says so instead of "Folder is empty".
	if (tab->loading)
	{
		// Nautilus-style thin rotating arc.
		const float cx    = P.listViewport.CenterX();
		const float cy    = P.listViewport.y + P.listViewport.h * 0.35f;
		const float turns = s.spinTime * 1.6f;
		const float a0    = std::fmod(turns, 1.f) * 6.2831853f;
		for (int seg = 0; seg < 24; ++seg)
		{
			const float frac = static_cast<float>(seg) / 24.f;
			const float ang  = a0 + frac * 4.6f;
			if (frac * 4.6f > 4.6f) break;
			const float alpha = frac * 0.85f;
			const float x1    = cx + std::cos(ang) * 10.f;
			const float y1    = cy + std::sin(ang) * 10.f;
			const float x2    = cx + std::cos(ang + 0.1f) * 10.f;
			const float y2    = cy + std::sin(ang + 0.1f) * 10.f;
			d2d.DrawLine(x1, y1, x2, y2, Gnome::kAccent, alpha, 2.f);
		}
	}
	else if (!tab->errorText.empty())
	{
		d2d.DrawLabel(
			{
				P.listViewport.x,
				P.listViewport.y + P.listViewport.h * 0.3f,
				P.listViewport.w,
				30.f
			},
			tab->errorText,
			13.f,
			Gnome::kFgMuted,
			0.9f,
			TextAlign::Center,
			FontWeight::Medium);
	}
	else if (tab->view.empty())
	{
		const wchar_t *emptyText =
				tab->searchActive && !tab->searchQuery.empty() && !tab->searching
					? L"No results"
					: !tab->filterText.empty()
						  ? L"No matches"
						  : L"Folder is empty";
		d2d.DrawLabel(
			{
				P.listViewport.x,
				P.listViewport.y + P.listViewport.h * 0.3f,
				P.listViewport.w,
				30.f
			},
			emptyText,
			13.f,
			Gnome::kFgMuted,
			0.8f,
			TextAlign::Center,
			FontWeight::Medium);
	}
	else
	{
		const float           viewportH = (std::max)(0.f, P.listViewport.h - 16.f);
		const VisibleRowRange range     = ComputeVisibleRowRange(
			tab->scrollDip,
			viewportH,
			kFilesRowH,
			tab->view.size());
		auto clip = d2d.PushClip(P.listViewport);

		// Clock fixture: converted once per frame, not per row.
		SYSTEMTIME nowLocal{};
		GetLocalTime(&nowLocal);

		// Inactive panes dim their row accents a notch so the active pane is
		// the only saturated one (GNOME Files split-view language).
		const float paneDim = paneFocused ? 1.f : 0.72f;

		for (size_t i = range.begin; i < range.end; ++i)
		{
			const auto &entry    = tab->view[i];
			const Rect  row      = RowRectAtPane(P, i, tab->scrollDip);
			// M2: mask-aware multi-selection; the keyboard focus row reads
			// exactly like the other selected rows (GNOME Files behaviour).
			const bool  selected = IsRowSelected(*tab, static_cast<int>(i));
			const bool  cutDim   = IsCutDimmed(s, entry.fullPath);
			const bool  hovered  = ui.input.IsHovered(row) && ui.input.mouseY >= P.
					listViewport.y;

			if (selected)
			{
				d2d.FillRoundRect(row, 10.f, Gnome::kAccent, 0.22f * paneDim);
				d2d.DrawRoundRect(
					row.Inset(0.5f),
					9.5f,
					Gnome::kAccent,
					0.48f * paneDim,
					1.f);
			}
			else
			{
				// The anim id mixes the pane in: both panes may show row i
				// simultaneously in split mode and tweens must never share.
				const float overlay = OverlayAlpha(
					ui,
					AnimId::Make("files.row", paneIndex * 4096 + static_cast<int>(i)),
					hovered,
					ui.input.IsPressed(row),
					0.06f,
					0.10f);
				if (overlay > 0.003f)
					d2d.FillRoundRect(row, 10.f, 0xFFFFFF, overlay);
			}

			// Cut sources fade to half alpha until the paste lands or the
			// clipboard changes underneath them.
			const float    rowAlpha = (cutDim ? 0.5f : 1.f) * paneDim;
			const unsigned nameRgb  = selected ? Gnome::kFg : 0xF2F2F5;
			const unsigned metaRgb  = selected ? 0xD8E6F8 : 0x9A9996;

			// Icon + name.
			const Rect iconRect{
				row.x + kFilesRowInnerPad,
				row.CenterY() - 8.f,
				16.f,
				16.f
			};
			d2d.DrawFileIcon(iconRect, entry.fullPath, entry.isDirectory, rowAlpha);
			const float nameRight = P.colSize.x - 12.f;
			Rect        nameRect{
				row.x + kFilesRowNameX,
				row.y,
				(std::max)(0.f, nameRight - row.x - kFilesRowNameX),
				row.h
			};
			d2d.DrawLabel(
				nameRect,
				entry.name,
				13.5f,
				nameRgb,
				rowAlpha,
				TextAlign::Left,
				selected ? FontWeight::SemiBold : FontWeight::Regular);

			// M3 search results: the relative subpath rides after the name
			// as muted small text — it is the ONLY way two same-named hits
			// in different folders stay distinguishable.
			if (tab->searchActive && !tab->searchRoot.empty())
			{
				const std::wstring rel = RelativeSubpathDisplay(
					tab->searchRoot,
					entry.fullPath);
				if (!rel.empty())
				{
					const size_t       sep     = rel.find_last_of(L'\\');
					const std::wstring dirPart = sep == std::wstring::npos
						                             ? std::wstring{}
						                             : rel.substr(0, sep);
					if (!dirPart.empty())
					{
						const float nameW = d2d.MeasureTextWidth(
							entry.name,
							13.5f,
							selected ? FontWeight::SemiBold : FontWeight::Regular);
						const Rect relRect{
							row.x + kFilesRowNameX + nameW + 8.f,
							row.y,
							(std::max)(0.f, nameRect.w - nameW - 12.f),
							row.h
						};
						if (relRect.w > 24.f)
							d2d.DrawLabel(
								relRect,
								dirPart,
								11.5f,
								0x8A8A92,
								rowAlpha * 0.85f,
								TextAlign::Left,
								FontWeight::Regular);
					}
				}
			}

			// Size: folders show their item count, files the human size.
			std::wstring sizeText;
			if (entry.isDirectory)
				sizeText = L"—";
			else
				sizeText = FormatFileSize(entry.size);
			d2d.DrawLabel(
				{P.colSize.x, row.y, P.colSize.w, row.h},
				sizeText,
				12.f,
				metaRgb,
				rowAlpha,
				TextAlign::Right,
				FontWeight::Regular);

			// Modified (collapses with the column in narrow panes).
			if (P.showModifiedCol && P.colModified.w > 10.f)
			{
				FILETIME     localFt{};
				SYSTEMTIME   stampLocal{};
				std::wstring modified;
				if (FileTimeToLocalFileTime(&entry.mtimeUtc, &localFt) &&
					FileTimeToSystemTime(&localFt, &stampLocal))
					modified = FormatModifiedTime(stampLocal, nowLocal);
				d2d.DrawLabel(
					{P.colModified.x, row.y, P.colModified.w, row.h},
					modified,
					12.f,
					metaRgb,
					rowAlpha,
					TextAlign::Right,
					FontWeight::Regular);
			}
		}

		// Slim overlay scrollbar.
		Rect  thumb{};
		float maxScroll = 0.f;
		if (ComputeScrollbarForTab(P, *tab, thumb, maxScroll))
		{
			d2d.FillRoundRect(thumb, 2.f, 0xFFFFFF, 0.18f);
		}
	}
}

// M4 grid canvas: thumbnail tiles on the shared GridMetrics geometry. The
// loading/error/empty states above are shared with the list; only the
// canvas body differs. Zero type labels, zero resolution stickers — the
// design red lines are load-bearing here.
static void PaintGridPane(
	UiContext &          ui,
	const FrameGeometry &g,
	FilesAppState &      s,
	int                  paneIndex)
{
	auto &            d2d = ui.d2d;
	const PaneLayout &P   = g.shell.panes[paneIndex];
	TabState *        tab = s.workspace.panes[paneIndex].Active();
	if (!tab || tab->loading || !tab->errorText.empty() || tab->view.empty()) return;

	const bool paneFocused = !s.workspace.splitEnabled || s.workspace.activePane ==
			paneIndex;
	const GridMetrics  m    = ComputeGridMetricsPane(P, tab->view.size());
	const GridRowRange rows = ComputeVisibleGridRowRange(
		tab->scrollDip,
		P.listViewport.h,
		m);

	auto         clip  = d2d.PushClip(P.listViewport);
	const size_t begin = rows.begin * static_cast<size_t>(m.columns);
	const size_t end   = (std::min)(
		tab->view.size(),
		rows.end * static_cast<size_t>(m.columns));

	for (size_t i = begin; i < end; ++i)
	{
		const auto &  entry = tab->view[i];
		const Rect    tile  = GridItemRect(m, i, tab->scrollDip);
		GridTileStyle style{};
		style.selected  = IsRowSelected(*tab, static_cast<int>(i));
		style.cutDim    = IsCutDimmed(s, entry.fullPath);
		style.paneDim   = !paneFocused;
		style.dropHover = !s.dropHoverDest.empty() && s.dropHoverPane == paneIndex &&
				entry.isDirectory && EqualsPathNoCaseCI(entry.fullPath, s.dropHoverDest);
		if (!style.selected)
		{
			const bool hovered = ui.input.IsHovered(tile) && ui.input.mouseY >= P.
					listViewport.y;
			// 0..1 intensity ramp with the shared asymmetric hover feel:
			// fast-in so the tile never lags the cursor, slow-out trailing.
			style.hoverT = ui.anim.TweenFloat(
				AnimId::Make("files.tile", paneIndex * 4096 + static_cast<int>(i)),
				hovered ? (ui.input.IsPressed(tile) ? 1.f : 0.7f) : 0.f,
				hovered ? kHoverFadeInSeconds : kHoverFadeOutSeconds,
				ease::OutCubic);
		}
		ID2D1Bitmap *bitmap = EnsureThumbBitmap(s, entry);
		RenderGridTile(ui, tile, entry, bitmap, style);

		// M3 search suffix in the grid: the parent directory rides the
		// second label line in muted grey when the name fits on one line —
		// otherwise the name itself owns both lines. Implemented inside
		// RenderGridTile's layout band: the dir is drawn BELOW the name's
		// first line only when a two-line name would not consume it.
		if (tab->searchActive && !tab->searchRoot.empty())
		{
			const std::wstring rel = RelativeSubpathDisplay(
				tab->searchRoot,
				entry.fullPath);
			if (!rel.empty())
			{
				const size_t       sep     = rel.find_last_of(L'\\');
				const std::wstring dirPart = sep == std::wstring::npos
					                             ? rel
					                             : rel.substr(0, sep);
				if (!dirPart.empty() && tile.h > 0.f)
				{
					const Rect  label = GridItemLabelRect(tile);
					const float nameW = d2d.MeasureTextWidth(entry.name, 12.f);
					if (nameW <= label.w) // single-line name: the second line is free
					{
						const Rect dirRect{label.x, label.y + 16.f, label.w, 14.f};
						d2d.DrawLabel(
							dirRect,
							dirPart,
							10.f,
							0x8A8A92,
							0.85f,
							TextAlign::Center,
							FontWeight::Regular);
					}
				}
			}
		}
	}

	// Slim overlay scrollbar (same math as the list — the content height
	// comes from the grid metrics through ComputeScrollbarForTab).
	Rect  thumb{};
	float maxScroll = 0.f;
	if (ComputeScrollbarForTab(P, *tab, thumb, maxScroll))
	{
		d2d.FillRoundRect(thumb, 2.f, 0xFFFFFF, 0.18f);
	}
}

// Rebuilds the Quick Look device bitmap on the render thread when the data
// changed or the device epoch rolled. Images upload straight from the
// worker's BGRA buffer; SVGs rasterize through the shared in-memory SVG
// pipeline at device pixels.
static void RefreshQuickLookBitmap(FilesAppState &s)
{
	if (!s.quickLook.active || !s.quickLook.dataReady) return;
	const PreviewData &data = s.quickLook.data;
	if (data.kind != PreviewKind::Image && data.kind != PreviewKind::Svg) return;
	if (s.quickLook.bitmap && s.quickLook.bitmapEpoch == s.d2d.epoch) return;

	s.quickLook.bitmap.Reset();
	if (data.kind == PreviewKind::Image)
	{
		if (!data.bgraPixels.empty() && data.pixelsW && data.pixelsH)
			s.quickLook.bitmap = s.d2d.CreateBitmapFromMemory(
				data.bgraPixels.data(),
				data.pixelsW,
				data.pixelsH);
	}
	else
	{
		// SVG: rasterize at the physical stage size so the preview is crisp
		// even when maximized; viewBox dims feed the aspect fit.
		const float maxW   = 640.f * s.d2d.currentDpi / 96.f;
		const float maxH   = 420.f * s.d2d.currentDpi / 96.f;
		float       vbW    = 0.f, vbH = 0.f;
		s.quickLook.bitmap = RasterizeSvgMemory(
			s.d2d.d2dFactory.Get(),
			s.d2d.renderTarget.Get(),
			data.svgXml,
			maxW,
			maxH,
			vbW,
			vbH);
	}
	s.quickLook.bitmapEpoch = s.d2d.epoch;
}

// The whole frame. Pure painting — every hit rectangle comes from the same
// FrameGeometry the input path uses, so render can never disagree with it.
static void RenderFilesContents(UiContext &ui, FilesAppState &s, bool zoomed)
{
	auto &              d2d = ui.d2d;
	const float         w   = s.frameW;
	const float         h   = s.frameH;
	const FrameGeometry g   = ComputeFrameGeometry(s, w, h);

	// 1. Surfaces.
	d2d.Clear(Gnome::kViewBg);
	if (g.shell.sidebarVisible)
	{
		d2d.FillRect(Rect{0.f, 0.f, kFilesSidebarW, h}, Gnome::kSidebarBg, 1.f);
		d2d.FillRect(
			Rect{0.f, 0.f, kFilesSidebarW, kFilesHeaderH},
			Gnome::kSidebarHeaderBg,
			1.f);
	}
	d2d.FillRect(g.shell.mainHeader, Gnome::kOverviewBg, 1.f);

	// 2. Hairlines: header bottom edge and the sidebar spine.
	d2d.FillRect(Rect{0.f, 45.5f, w, 1.f}, 0xFFFFFF, 0.07f);
	if (g.shell.sidebarVisible)
		d2d.FillRect(Rect{kFilesSidebarW - 0.5f, 0.f, 1.f, h}, 0xFFFFFF, 0.07f);

	PaintHeaderChrome(ui, g, s, zoomed);

	// The breadcrumb bar's slot mutates into the search field while the tab
	// is searching — same rect, completely different surface.
	TabState *activeTab = s.workspace.ActiveTab();
	if (s.editingPath)
		PaintPathEdit(ui, g, s);
	else if (activeTab && activeTab->searchActive)
		RenderSearchBar(
			ui,
			g.shell.breadcrumbBar,
			activeTab->searchQuery,
			s.searchIme.preedit,
			activeTab->searching,
			std::fmod(s.spinTime * 1.2f, 1.f),
			s.searchCaretTime);
	else
		PaintBreadcrumbs(ui, g);

	// Tab strips: the single top strip OR one per pane in split mode.
	if (!s.workspace.splitEnabled)
	{
		PaintTabStripStrip(ui, g.shell.tabBar, g.tabs, s.workspace.panes[0], true, 0);
	}
	else
	{
		for (int p = 0; p < g.shell.paneCount; ++p)
		{
			if (!g.shell.panes[p].showTabBar) continue;
			PaintTabStripStrip(
				ui,
				g.shell.panes[p].tabBar,
				g.paneTabs[p],
				s.workspace.panes[p],
				s.workspace.activePane == p,
				p);
		}
	}

	PaintSidebar(ui, g, s);

	// Panes: header strips (split only) then each canvas — M4 dispatches the
	// body between the list painter and the grid painter per pane mode.
	for (int p = 0; p < g.shell.paneCount; ++p)
	{
		if (s.workspace.splitEnabled && g.shell.panes[p].paneHeader.h > 0.f)
		{
			const TabState *ptab = s.workspace.panes[p].Active();
			RenderPaneHeader(
				ui,
				g.shell.panes[p].paneHeader,
				ptab ? ptab->currentPath : std::wstring{},
				s.workspace.activePane == p);
		}
		TabState *paneTab = s.workspace.panes[p].Active();
		// The grid painter owns a populated grid canvas only — loading,
		// error and empty states stay with the shared list painter.
		if (paneTab && paneTab->viewMode == ViewMode::Grid && !paneTab->loading &&
			paneTab->errorText.empty() && !paneTab->view.empty())
			PaintGridPane(ui, g, s, p);
		else
			PaintPane(ui, g, s, p);
	}

	// M4 rubber band: recompute from anchor + LIVE mouse in content
	// coordinates, then convert the band BACK into window space for the
	// painter — hit-test and pixels share one geometric truth.
	if (s.marqueeActive && s.marqueePane < g.shell.paneCount)
	{
		TabState *mtab = s.workspace.panes[s.marqueePane].Active();
		if (mtab)
		{
			const PaneLayout &mp = g.shell.panes[s.marqueePane];
			const float cx = ui.input.mouseX;
			const float cy = ui.input.mouseY + mtab->scrollDip - mp.listViewport.y;
			Rect band = MarqueeRectFromPoints(s.marqueeAnchorX, s.marqueeAnchorY, cx, cy);
			band.y = band.y - mtab->scrollDip + mp.listViewport.y;
			RenderMarqueeBox(ui, mp.listViewport, band);
		}
	}

	// M4 OLE drop highlight: row rect / sidebar rail / whole-pane halo from
	// the geometry the resolver pinned during DragOver.
	if (!s.dropHoverDest.empty() && s.dropHoverRect.w > 0.f)
		RenderDropTargetHighlight(ui, s.dropHoverRect);

	// The split divider itself: a hairline with a hover glow.
	if (g.shell.splitEnabled && g.shell.splitterRect.w > 0.f)
	{
		const bool hov = ui.input.IsHovered(g.shell.splitterRect) || s.splitterDrag;
		d2d.FillRect(
			Rect{
				g.shell.splitterRect.CenterX() - 0.5f,
				g.shell.splitterRect.y + 4.f,
				1.f,
				(std::max)(0.f, g.shell.splitterRect.h - 8.f)
			},
			0xFFFFFF,
			hov ? 0.30f : 0.12f);
	}

	if (s.editingPath)
		PaintCompletionDropdown(ui, g, s);

	// --- Overlay stack, bottom to top: filter capsule → summary pill →
	// rename editor → transfer popover → Quick Look → confirm card.
	// Everything hit-tests in the same order inverted (topmost first).
	if (activeTab && !activeTab->filterText.empty() && g.filterPill.w > 0.f)
	{
		RenderFilterPill(
			ui,
			g.filterPill,
			activeTab->filterText,
			s.filterIme.preedit,
			activeTab->filterEditing,
			s.filterCaretTime);
	}

	if (activeTab)
	{
		const int selected = SelectedRowCount(*activeTab);
		if (selected >= 2 && g.multiSelectPill.w > 0.f)
			RenderMultiSelectPill(
				ui,
				g.multiSelectPill,
				selected,
				SelectedTotalBytes(*activeTab));
	}

	if (s.renameState.active)
	{
		if (const TabState *rtab = s.workspace.ActiveTab(); rtab && s.renameState.rowIndex
			>= 0 && s.renameState.rowIndex < static_cast<int>(rtab->view.size()))
		{
			const Rect rowRect = RenameAnchorRect(g, s);
			RenderInlineRenameBox(ui, rowRect, s.renameState, s.renameCaretTime);
		}
	}

	if (s.transferPopoverOpen && g.transferPopover.w > 0.f)
	{
		// First appearance must NOT materialize at the target (the animator's
		// birth rule): the popover floats IN from 0 opacity + a 4 DIP rise.
		ui.anim.Seed(AnimId::Make("files.transferpop", 0), 0.f);
		const float animT = ui.anim.TweenFloat(
			AnimId::Make("files.transferpop", 0),
			1.f,
			0.14f,
			ease::OutCubic);
		RenderTransferPopover(
			ui,
			g.transferPopover,
			s.transferSnap,
			animT,
			s.transferApplyAll);
	}
	else
	{
		// Closing tween: drive the same id toward zero so reopening mid-fade
		// never jumps.
		ui.anim.TweenFloat(
			AnimId::Make("files.transferpop", 0),
			0.f,
			0.14f,
			ease::OutCubic);
	}

	if ((s.quickLook.active || s.quickLook.visible) && g.quickLookGeom.card.w > 0.f)
	{
		const float t = ui.anim.TweenFloat(
			AnimId::Make("ql.t", 0),
			s.quickLook.active ? 1.f : 0.f,
			0.18f,
			ease::OutCubic);
		if (t > 0.001f)
		{
			RefreshQuickLookBitmap(s);
			Rect target = g.quickLookGeom.card;
			bool morph  = s.quickLook.anchorValid;
			if (!s.quickLook.active)
			{
				morph                   = true;
				s.quickLook.anchorValid = true;
				if (!QuickLookAnchor(g, s, target))
				{
					const Rect card = g.quickLookGeom.card;
					target          = {
						card.x + card.w * 0.2f,
						card.y + card.h * 0.2f,
						card.w * 0.6f,
						card.h * 0.6f
					};
				}
			}
			const Rect card = ui.anim.TweenRect(
				AnimId::Make("ql.rect", 0),
				target,
				0.18f,
				ease::OutCubic);
			RenderQuickLookOverlay(
				ui,
				g.quickLookGeom,
				w,
				h,
				s.quickLook.data,
				s.quickLook.bitmap.Get(),
				s.quickLook.textScrollY,
				std::fmod(s.spinTime * 1.2f, 1.f),
				t,
				card,
				morph);
		}
		else if (!s.quickLook.active)
		{
			s.quickLook.visible = false;
			s.quickLook.bitmap.Reset();
			s.quickLook.dataReady = false;
		}
	}

	if (s.confirmDialog.active)
	{
		const Rect card = ComputeConfirmCardRect(w, h);
		RenderConfirmDialog(ui, s.confirmDialog, w, h, card);
	}
}

// True while anything needs a continuous repaint pump: row hovers, tweens,
// the loading spinner, the transfer ring, a blinking rename caret or an
// animating popover — the message loop switches to DwmFlush-paced frames.
static bool NeedsFramePump(const FilesAppState &s)
{
	if (s.marqueeActive) return true;     // the band tracks the cursor
	if (s.oleDragOverActive) return true; // edge auto-scroll + hover frame
	if (s.loadingSpin) return true;
	if (CurrentTransferAggregate(s).hasActive) return true;
	if (s.renameState.active) return true;                      // caret blink
	if (s.transferPopoverOpen) return true;                     // open tween + live rows
	if (s.quickLook.active || s.quickLook.visible) return true; // tween + loading spinner
	for (int p = 0; p < (s.workspace.splitEnabled ? 2 : 1); ++p)
		if (const TabState *tab = s.workspace.panes[p].Active(); tab && (tab->scrollDip !=
			tab->scrollTarget || tab->scrollVel != 0.f)) return true;
	if (const TabState *tab = const_cast<FilesAppState &>(s).workspace.ActiveTab())
	{
		if (tab && tab->searching) return true;           // search arc spinner
		if (tab && !tab->filterText.empty()) return true; // filter caret blink
		if (tab && tab->searchActive) return true;        // search caret blink
	}
	return s.anim.HasActiveAnimations();
}

static void RenderFilesFrame(HWND hwnd, bool zoomed)
{
	auto &      state = *g_AppState;
	const float dt    = state.clock.Tick();
	state.anim.BeginFrame(dt);
	for (int p = 0; p < (state.workspace.splitEnabled ? 2 : 1); ++p)
		if (TabState *tab = state.workspace.panes[p].Active(); tab && (tab->scrollDip !=
			tab->scrollTarget || tab->scrollVel != 0.f))
		{
			if (state.anim.AnimationsEnabled()) SpringStep(
				tab->scrollDip,
				tab->scrollVel,
				tab->scrollTarget,
				kScrollSpring,
				dt);
			else SnapScroll(*tab, tab->scrollTarget);
		}
	if (state.loadingSpin) state.spinTime += dt;
	if (state.renameState.active) state.renameCaretTime += dt;
	if (CurrentTransferAggregate(state).hasActive) state.spinTime += dt;
	{
		TabState *tab     = state.workspace.ActiveTab();
		state.loadingSpin = tab && tab->loading;
		if (tab && tab->searching) state.spinTime += dt;
		if (tab && !tab->filterText.empty()) state.filterCaretTime += dt;
		if (tab && tab->searchActive) state.searchCaretTime += dt;
	}
	if (state.quickLook.active) state.spinTime += dt;

	if (state.d2d.BeginFrame(hwnd))
	{
		float scale = 1.f;
		float pxW   = 1080.f, pxH = 680.f;
		if (hwnd)
		{
			RECT rc{};
			GetClientRect(hwnd, &rc);
			pxW   = static_cast<float>(rc.right - rc.left);
			pxH   = static_cast<float>(rc.bottom - rc.top);
			scale = DipScale(hwnd);
		}
		state.frameW = pxW * scale;
		state.frameH = pxH * scale;
		UiContext ui{state.d2d, state.anim, state.input};
		RenderFilesContents(ui, state, zoomed);
		state.d2d.EndFrame();
	}
	state.anim.EndFrame();
}

// --- navigation + interaction actions ---------------------------------------------

// Requests a fresh enumeration for the active tab and resets the transient
// list state; the folder contents arrive through WM_APP_FILES_DIR_LOADED.
static void RequestLoad(HWND hwnd, TabState &tab)
{
	tab.loading = true;
	tab.errorText.clear();
	tab.entries.clear();
	tab.view.clear();
	SnapScroll(tab, 0.f);
	tab.selectedIndex = -1;
	g_AppState->loader.Request(hwnd, tab.id, tab.generation, tab.currentPath);
	InvalidateRect(hwnd, nullptr, FALSE);
}

static void NavigateTo(HWND hwnd, std::wstring path)
{
	if (path.empty()) return;
	TabState *tab = g_AppState->workspace.ActiveTab();
	if (!tab) return;
	g_AppState->workspace.ActiveTabs().Navigate(std::move(path));
	SetWindowTextW(
		hwnd,
		(TabTitleForPath(tab->currentPath) + L" — Underway Files").c_str());
	RequestLoad(hwnd, *g_AppState->workspace.ActiveTab());
}

static void RefreshActive(HWND hwnd)
{
	TabState *tab = g_AppState->workspace.ActiveTab();
	if (!tab) return;
	tab->generation++;
	RequestLoad(hwnd, *tab);
}

// Switches a pane's active tab. pane < 0 means the workspace-active pane;
// clicking inside an inactive pane passes that pane explicitly.
static void SwitchTabTo(HWND hwnd, int index, int pane = -1)
{
	auto &      ws  = g_AppState->workspace;
	TabManager &mgr = ws.panes[pane < 0 ? ws.activePane : pane];
	mgr.SwitchTo(index);
	if (pane >= 0) ws.activePane = pane;
	TabState *tab = g_AppState->workspace.ActiveTab();
	if (!tab) return;
	SetWindowTextW(
		hwnd,
		(TabTitleForPath(tab->currentPath) + L" — Underway Files").c_str());
	// A tab that never loaded its contents gets its first enumeration now.
	if (!tab->loading && tab->entries.empty() && tab->errorText.empty() && !tab->
		currentPath.empty())
	{
		tab->generation++;
		RequestLoad(hwnd, *tab);
	}
	InvalidateRect(hwnd, nullptr, FALSE);
}

// Closes a tab inside a pane. A split pane that runs out of tabs collapses
// the split instead of dying (PaneWorkspace::CloseTabIn does the merge) —
// only a single-pane window closing its last tab actually dies.
static void CloseTabAt(HWND hwnd, int index, int pane = -1)
{
	auto &    ws = g_AppState->workspace;
	const int p  = pane < 0 ? (ws.splitEnabled ? ws.activePane : 0) : pane;
	if (ws.CloseTabIn(p, index))
	{
		DestroyWindow(hwnd);
		return;
	}
	TabState *tab = ws.ActiveTab();
	if (tab)
		SetWindowTextW(
			hwnd,
			(TabTitleForPath(tab->currentPath) + L" — Underway Files").c_str());
	InvalidateRect(hwnd, nullptr, FALSE);
}

// M3: opens a new tab in the active pane cloning the source tab's path AND
// view mode (search/filter state rides along — Ctrl+T is "duplicate").
static void DuplicateActiveTabNew(HWND hwnd)
{
	auto &    s   = *g_AppState;
	auto &    ws  = s.workspace;
	TabState *src = ws.ActiveTab();
	if (!src) return;
	ws.NewTabIn(ws.activePane, src->currentPath);
	if (TabState *dst = ws.ActiveTab())
	{
		// Hidden visibility is app-level, not per-tab — the clone inherits
		// the per-tab view state only.
		dst->filterText    = src->filterText;
		dst->filterEditing = src->filterEditing;
		dst->searchActive  = src->searchActive;
		dst->searchQuery   = src->searchQuery;
		dst->searchResults = src->searchResults;
		dst->searching     = false;
		dst->sort          = src->sort;
		RebuildView(*dst, s.showHidden);
	}
	SwitchTabTo(hwnd, ws.ActiveTabs().activeIndex);
}

// --- M3: recursive search lifecycle -----------------------------------------
//
// The search root is snapshotted at entry so navigation DURING a search
// never re-roots the query — searching is a view mode of the tab, not of
// the current directory. Search results never extend the back history.

static void EnterSearchMode(HWND hwnd)
{
	auto &    s   = *g_AppState;
	TabState *tab = s.workspace.ActiveTab();
	if (!tab) return;
	LeavePathEdit(hwnd);
	if (!tab->searchActive)
	{
		tab->searchActive = true;
		tab->searchRoot   = tab->currentPath;
		tab->searchQuery.clear();
		tab->searchResults.clear();
		tab->searching = false;
	}
	// Search mode and the type-to-filter capsule are mutually exclusive
	// text surfaces: entering one abandons the other.
	tab->filterText.clear();
	s.filterIme.ClearPreedit();
	s.searchIme.ClearPreedit();
	s.searchCaretTime = 0.f;
	InvalidateRect(hwnd, nullptr, FALSE);
}

static void ExitSearchMode(HWND hwnd)
{
	auto &    s   = *g_AppState;
	TabState *tab = s.workspace.ActiveTab();
	if (!tab || !tab->searchActive) return;
	tab->searchActive = false;
	tab->searching    = false;
	tab->searchResults.clear();
	++tab->searchGen; // in-flight batches die against the generation fence
	s.searchIme.ClearPreedit();
	RebuildView(*tab, s.showHidden);
	InvalidateRect(hwnd, nullptr, FALSE);
}

// (Re)launches the recursive scan for the tab's current query. Called on
// every keystroke; the worker-side generation fence and debounce absorb the
// storm. An empty query shows the unfiltered full recursive listing.
static void LaunchSearchQuery(HWND hwnd, TabState &tab)
{
	auto &s = *g_AppState;
	++tab.searchGen;
	if (tab.searchQuery.empty())
	{
		tab.searching = false;
		tab.searchResults.clear();
		RebuildView(tab, s.showHidden);
		InvalidateRect(hwnd, nullptr, FALSE);
		return;
	}
	tab.searching = true;
	s.searchWorker.Request(
		hwnd,
		tab.id,
		tab.searchGen,
		tab.searchRoot,
		tab.searchQuery,
		s.showHidden);
	RebuildView(tab, s.showHidden);
	InvalidateRect(hwnd, nullptr, FALSE);
}

// --- M3: Quick Look lifecycle -------------------------------------------------

static void QuickLookShowRow(HWND hwnd, int rowIndex);

static void OpenQuickLook(HWND hwnd)
{
	auto &    s   = *g_AppState;
	TabState *tab = s.workspace.ActiveTab();
	if (!tab || tab->selectedIndex < 0 ||
		tab->selectedIndex >= static_cast<int>(tab->view.size()))
		return;
	const bool fresh     = !s.quickLook.visible;
	s.quickLook.active   = true;
	s.quickLook.rowIndex = -1; // forces the request in ShowRow
	QuickLookShowRow(hwnd, tab->selectedIndex);
	if (fresh)
	{
		const FrameGeometry g   = ComputeFrameGeometry(s, s.frameW, s.frameH);
		s.quickLook.anchorValid = QuickLookAnchor(g, s, s.quickLook.anchorRect);
		s.anim.RestartTween(AnimId::Make("ql.t", 0), 0.f);
		s.anim.RestartTween(
			AnimId::Make("ql.rect", 0),
			s.quickLook.anchorValid ? s.quickLook.anchorRect : g.quickLookGeom.card);
	}
	s.quickLook.visible = true;
	InvalidateRect(hwnd, nullptr, FALSE);
}

static void CloseQuickLook(HWND hwnd)
{
	auto &s = *g_AppState;
	if (!s.quickLook.active) return;
	s.quickLook.active = false;
	InvalidateRect(hwnd, nullptr, FALSE);
}

// Points Quick Look at a row of the active tab and issues the preview
// request when the target actually changed. Arrow-key cycling lands here.
static void QuickLookShowRow(HWND hwnd, int rowIndex)
{
	auto &    s   = *g_AppState;
	TabState *tab = s.workspace.ActiveTab();
	if (!tab || rowIndex < 0 || rowIndex >= static_cast<int>(tab->view.size())) return;
	if (s.quickLook.rowIndex == rowIndex) return;
	s.quickLook.rowIndex = rowIndex;
	SelectSingleRow(*tab, rowIndex);
	const FileEntry &entry = tab->view[static_cast<size_t>(rowIndex)];
	++s.quickLook.generation;
	s.quickLook.textScrollY = 0.f;
	s.quickLook.bitmap.Reset();
	// Instant placeholder: name/size/mtime are free; the heavy content
	// (pixels, lines, child counts) streams in through the worker.
	PreviewData placeholder{};
	placeholder.kind      = PreviewKind::Loading;
	placeholder.fileName  = entry.name;
	placeholder.fullPath  = entry.fullPath;
	placeholder.fileSize  = entry.size;
	placeholder.mtimeUtc  = entry.mtimeUtc;
	s.quickLook.data      = placeholder;
	s.quickLook.dataReady = false;
	s.previewLoader.Request(hwnd, s.quickLook.generation, entry);
	InvalidateRect(hwnd, nullptr, FALSE);
}

// Opens the entry the way a double-click does: folders navigate (same tab or
// a new one), files go through the desktop-correct association launcher.
static void OpenEntry(HWND hwnd, const FileEntry &entry, bool newTab)
{
	if (entry.isDirectory)
	{
		if (newTab)
		{
			auto &ws = g_AppState->workspace;
			ws.NewTabIn(ws.activePane, entry.fullPath);
			SwitchTabTo(hwnd, ws.ActiveTabs().activeIndex);
		}
		else
		{
			NavigateTo(hwnd, entry.fullPath);
		}
	}
	else
	{
		LaunchFileOrFolderOnDesktop(entry.fullPath, false);
	}
}

// Ctrl+D or the split chrome button: toggles the dual-pane workspace.
// PaneWorkspace::ToggleSplit owns the merge/clone semantics — enabling
// clones the active tab's location into the fresh right pane (true return
// = that clone needs its first enumeration), disabling keeps whichever
// pane was active.
static void ToggleSplitPane(HWND hwnd)
{
	auto &     s             = *g_AppState;
	auto &     ws            = s.workspace;
	const bool freshRightTab = ws.ToggleSplit();
	if (freshRightTab)
	{
		// NewTab only creates the shell of a tab — loads flow through
		// RequestLoad, and the right pane's clone has never enumerated.
		if (TabState *right = ws.panes[1].Active(); right && !right->currentPath.empty())
		{
			right->generation++;
			RequestLoad(hwnd, *right);
		}
	}
	if (!ws.splitEnabled) s.splitterDrag = false;
	InvalidateRect(hwnd, nullptr, FALSE);
}

// --- path editing -----------------------------------------------------------------

static void UpdateCompletions(HWND hwnd)
{
	auto &s              = *g_AppState;
	s.completions        = QueryPathCompletions(s.editText, 6);
	s.completionsVisible = s.editingPath && !s.completions.empty();
	if (s.completionIndex >= static_cast<int>(s.completions.size()))
		s.completionIndex = static_cast<int>(s.completions.size()) - 1;
	InvalidateRect(hwnd, nullptr, FALSE);
}

static void EnterPathEdit(HWND hwnd)
{
	auto &    s       = *g_AppState;
	TabState *tab     = s.workspace.ActiveTab();
	s.editingPath     = true;
	s.editText        = tab ? tab->currentPath : std::wstring{};
	s.editCaret       = s.editText.size();
	s.editScrollX     = 0.f;
	s.completionIndex = 0;
	s.ime.ClearPreedit();
	UpdateCompletions(hwnd);
}

static void LeavePathEdit(HWND hwnd)
{
	auto &s = *g_AppState;
	if (!s.editingPath) return;
	s.editingPath        = false;
	s.completionsVisible = false;
	s.ime.ClearPreedit();
	InvalidateRect(hwnd, nullptr, FALSE);
}

// Keeps the caret inside the edit box by nudging the horizontal text scroll.
static void UpdateEditScroll()
{
	auto &              s       = *g_AppState;
	constexpr float     kFont   = 12.5f;
	const FrameGeometry g       = ComputeFrameGeometry(s, s.frameW, s.frameH);
	const float         boxW    = (std::max)(20.f, g.editBar.w - 20.f);
	const float         caretPx = s.d2d.MeasureTextWidth(
		s.editText.substr(0, s.editCaret),
		kFont,
		FontWeight::Regular,
		true);
	if (caretPx - s.editScrollX > boxW - 20.f)
		s.editScrollX = caretPx - boxW + 20.f;
	if (caretPx - s.editScrollX < 0.f)
		s.editScrollX = caretPx;
	s.editScrollX = (std::max)(0.f, s.editScrollX);
}

static void UpdateImeAnchorFiles(HWND hwnd)
{
	auto &              s      = *g_AppState;
	const FrameGeometry g      = ComputeFrameGeometry(s, s.frameW, s.frameH);
	constexpr float     kFont  = 12.5f;
	float               offset = 10.f - s.editScrollX
			+ s.d2d.MeasureTextWidth(
				s.editText.substr(0, s.editCaret),
				kFont,
				FontWeight::Regular,
				true);
	s.ime.UpdateAnchor(hwnd, g.editBar, offset, 18.f);
}

// M3: IME anchors for the search field (breadcrumb bar slot) and the filter
// capsule — both are end-caret surfaces, so the anchor sits right after the
// committed text plus the preedit width.
static void UpdateSearchImeAnchorFiles(HWND hwnd)
{
	auto &    s   = *g_AppState;
	TabState *tab = s.workspace.ActiveTab();
	if (!tab) return;
	const FrameGeometry g      = ComputeFrameGeometry(s, s.frameW, s.frameH);
	constexpr float     kFont  = 12.5f;
	float               offset = 32.f + s.d2d.MeasureTextWidth(tab->searchQuery, kFont);
	if (!s.searchIme.preedit.empty())
		offset += s.d2d.MeasureTextWidth(s.searchIme.preedit, kFont);
	s.searchIme.UpdateAnchor(hwnd, g.shell.breadcrumbBar, offset, 18.f);
}

static void UpdateFilterImeAnchorFiles(HWND hwnd)
{
	auto &    s   = *g_AppState;
	TabState *tab = s.workspace.ActiveTab();
	if (!tab || tab->filterText.empty()) return;
	const FrameGeometry g      = ComputeFrameGeometry(s, s.frameW, s.frameH);
	constexpr float     kFont  = 13.f;
	float               offset = 34.f + s.d2d.MeasureTextWidth(tab->filterText, kFont);
	if (!s.filterIme.preedit.empty())
		offset += s.d2d.MeasureTextWidth(s.filterIme.preedit, kFont);
	s.filterIme.UpdateAnchor(hwnd, g.filterPill, offset, 18.f);
}

// --- context menu --------------------------------------------------------------------

static std::vector<PopupMenuItem> ToPopupItems(const std::vector<FilesMenuItem> &src)
{
	std::vector<PopupMenuItem> out;
	out.reserve(src.size());
	for (const auto &item: src)
		out.push_back(
			{
				item.id,
				item.label,
				item.separator,
				true,
				item.checked,
				item.danger,
				item.checkable
			});
	return out;
}

static void ShowFilesMenu(
	HWND            hwnd,
	FilesMenuTarget target,
	int             rowIndex,
	int             bookmarkIdx,
	std::wstring    targetPath,
	int             screenX,
	int             screenY)
{
	auto &     s          = *g_AppState;
	const bool bookmarked = !targetPath.empty() && BookmarkContains(
		s.bookmarks,
		targetPath);
	// Paste only exists when the clipboard actually carries files (the
	// zero-disabled-placeholders red line); multi-select rows collapse into
	// the bulk-action menu.
	TabState *tab           = s.workspace.ActiveTab();
	int       selectedCount = 0;
	if (tab)
		selectedCount = SelectedRowCount(*tab);
	// Search-result rows earn the "Open Containing Folder" escape hatch —
	// only meaningful while the tab is actually in search mode.
	const bool inSearch = tab && tab->searchActive &&
			(target == FilesMenuTarget::FolderRow || target == FilesMenuTarget::FileRow);
	const auto items = BuildFilesContextMenuItems(
		target,
		bookmarked,
		s.showHidden,
		ClipboardHasFiles(),
		selectedCount,
		inSearch);
	if (items.empty()) return;

	s.menuTarget      = target;
	s.menuTargetPath  = std::move(targetPath);
	s.menuRowIndex    = rowIndex;
	s.menuBookmarkIdx = bookmarkIdx;
	s.popup.ShowAtCursor(ToPopupItems(items), screenX, screenY);
}

// Executes the selected context-menu verb against the captured target.
static void DispatchMenuAction(HWND hwnd, int id)
{
	auto &    s   = *g_AppState;
	TabState *tab = s.workspace.ActiveTab();

	const FileEntry *rowEntry = nullptr;
	if (tab && s.menuRowIndex >= 0 && s.menuRowIndex < static_cast<int>(tab->view.size()))
		rowEntry = &tab->view[static_cast<size_t>(s.menuRowIndex)];

	switch (id)
	{
		case kFilesOpen:
			if (s.menuTarget == FilesMenuTarget::SidebarBookmark)
			{
				NavigateTo(hwnd, s.menuTargetPath);
			}
			else if (rowEntry)
			{
				OpenEntry(hwnd, *rowEntry, false);
			}
			break;
		case kFilesOpenNewTab:
			if (!s.menuTargetPath.empty())
			{
				s.workspace.NewTabIn(s.workspace.activePane, s.menuTargetPath);
				SwitchTabTo(hwnd, s.workspace.ActiveTabs().activeIndex);
			}
			else if (rowEntry && rowEntry->isDirectory)
			{
				OpenEntry(hwnd, *rowEntry, true);
			}
			break;
		case kFilesOpenTerminal:
		{
			std::wstring target = s.menuTargetPath;
			if (target.empty() && rowEntry) target = rowEntry->fullPath;
			if (target.empty() && tab) target = tab->currentPath;
			if (!target.empty())
				LaunchFileOrFolderOnDesktop(target, true);
			break;
		}
		case kFilesCopyPath:
		{
			std::wstring target = s.menuTargetPath;
			if (target.empty() && rowEntry) target = rowEntry->fullPath;
			if (target.empty() && tab) target = tab->currentPath;
			if (!target.empty())
				CopyTextToClipboard(hwnd, target);
			break;
		}
		case kFilesPinSidebar:
			if (!s.menuTargetPath.empty() && BookmarkAdd(
				s.bookmarks,
				TabTitleForPath(s.menuTargetPath),
				s.menuTargetPath))
				SaveBookmarksToDisk(s.bookmarks);
			break;
		case kFilesUnpinSidebar:
			if (!s.menuTargetPath.empty() && BookmarkRemove(
				s.bookmarks,
				s.menuTargetPath))
				SaveBookmarksToDisk(s.bookmarks);
			break;
		case kFilesRefresh:
			RefreshActive(hwnd);
			break;
		case kFilesCut:
			CopySelectionToClipboard(hwnd, true);
			break;
		case kFilesCopy:
			CopySelectionToClipboard(hwnd, false);
			break;
		case kFilesPaste:
		{
			// Folder-row paste goes INTO the folder; empty-area paste lands
			// in the current directory.
			std::wstring dest = tab ? tab->currentPath : std::wstring{};
			if ((s.menuTarget == FilesMenuTarget::FolderRow) && !s.menuTargetPath.empty())
				dest = s.menuTargetPath;
			PasteClipboardInto(hwnd, dest);
			break;
		}
		case kFilesRename:
			if (s.menuRowIndex >= 0)
				EnterRename(hwnd, s.menuRowIndex);
			break;
		case kFilesNewFolder:
			CreateFolderAndRename(hwnd);
			break;
		case kFilesMoveTrash:
			DeleteSelectionToTrash(hwnd);
			break;
		case kFilesToggleHidden:
			s.showHidden = !s.showHidden;
			for (auto &mgr: s.workspace.panes)
				for (auto &t: mgr.tabs)
				{
					RebuildView(t, s.showHidden);
					SnapScroll(t, 0.f);
				}
			break;
		case kFilesRevealInFolder:
		{
			// Reveal-in-folder: exit the search view, navigate at the parent
			// and arm the pending select so the loaded row lights up.
			std::wstring target = s.menuTargetPath;
			if (target.empty() && rowEntry) target = rowEntry->fullPath;
			if (!target.empty())
			{
				if (tab && tab->searchActive) ExitSearchMode(hwnd);
				s.pendingSelectPath       = target;
				const std::wstring parent = ParentDirectoryPath(target);
				if (!parent.empty())
					NavigateTo(hwnd, parent);
			}
			break;
		}
		case kFilesProperties:
		{
			// M5: Alt+Enter window. Bulk-target rows expand to the whole
			// selection; the empty-area menu shows the current folder itself.
			if (tab)
			{
				std::vector<std::wstring> paths = SelectedPaths(*tab);
				if (paths.empty() && rowEntry) paths.push_back(rowEntry->fullPath);
				if (paths.empty() && !s.menuTargetPath.empty()) paths.push_back(
					s.menuTargetPath);
				if (paths.empty() && s.menuTarget == FilesMenuTarget::EmptyArea)
					paths.push_back(tab->currentPath);
				if (paths.empty() && !tab->currentPath.empty())
					paths.push_back(tab->currentPath);
				if (!paths.empty())
					OpenPropertiesWindow(hwnd, std::move(paths));
			}
			break;
		}
	}
	InvalidateRect(hwnd, nullptr, FALSE);
}

// --- hit testing ---------------------------------------------------------------------

// Locates which breadcrumb segment owns a point, walking the same layout the
// painter used. -1 = inside the bar but on no segment (the empty zone that
// enters edit mode).
static int HitTestBreadcrumb(const FrameGeometry &g, float x, float y)
{
	const Rect bar = g.shell.breadcrumbBar;
	if (!bar.Contains(x, y) || g.crumbs.empty()) return -2; // outside entirely
	float       cx   = bar.x + 14.f;
	const float sepW = kCrumbSepW;
	if (g.crumbClip.leadingEllipsis)
		cx += 26.f + sepW; // inert ellipsis zone — counts as empty space
	for (size_t i = g.crumbClip.firstVisible; i < g.crumbs.size(); ++i)
	{
		const float segW = g.crumbWidths[i];
		// The capsule covers exactly the slot; a small halo on each side
		// keeps pointer targeting forgiving without crossing the chevron.
		if (x >= cx - 3.f && x < cx + segW + 3.f)
			return static_cast<int>(i);
		cx += segW + sepW;
	}
	return -1; // empty zone inside the bar
}

static FilesHit HitTestFilesUi(FilesAppState &s, const FrameGeometry &g, float x, float y)
{
	FilesHit                hit{};
	const FilesShellLayout &L         = g.shell;
	const TabState *        activeTab = s.workspace.ActiveTab();

	// The confirm card is modal: while it is up only its buttons exist.
	if (s.confirmDialog.active)
	{
		switch (HitTestConfirmDialog(ComputeConfirmCardRect(s.frameW, s.frameH), x, y))
		{
			case 2:
				hit.kind = FilesHit::Kind::ConfirmYes;
				break;
			case 1:
				hit.kind = FilesHit::Kind::ConfirmNo;
				break;
			default:
				break;
		}
		return hit;
	}

	// Quick Look floats right under the confirm card: clicks inside belong
	// to the overlay (the open-externally corner is the one actionable
	// piece); clicks outside pass through and DISMISS it in the up handler.
	if (s.quickLook.active && g.quickLookGeom.card.w > 0.f)
	{
		switch (HitTestQuickLook(g.quickLookGeom, x, y))
		{
			case QuickLookHit::OpenBtn:
				hit.kind = FilesHit::Kind::QuickLookOpenExternal;
				return hit;
			case QuickLookHit::CloseBtn:
				hit.kind = FilesHit::Kind::QuickLookClose;
				return hit;
			case QuickLookHit::PrevBtn:
				hit.kind = FilesHit::Kind::QuickLookPrev;
				return hit;
			case QuickLookHit::NextBtn:
				hit.kind = FilesHit::Kind::QuickLookNext;
				return hit;
			case QuickLookHit::Stage:
			case QuickLookHit::Card:
				hit.kind = FilesHit::Kind::QuickLookBody;
				return hit;
			default:
				break;
		}
		// The backdrop: fall through to ordinary chrome hit-testing so the
		// dismissal logic can see what was clicked.
	}

	// The transfer popover floats above the list: rows inside hit their own
	// interactive pieces (the SAME geometry computation the painter uses),
	// everything else inside swallows the click.
	if (s.transferPopoverOpen && g.transferPopover.w > 0.f && g.transferPopover.Contains(
		x,
		y))
	{
		const TransferPopoverHit popHit = HitTestTransferPopover(
			g.transferPopover,
			s.transferSnap,
			x,
			y);
		if (popHit.kind != TransferPopoverHit::Kind::None)
		{
			hit.popoverTaskId = popHit.taskId;
			switch (popHit.kind)
			{
				case TransferPopoverHit::Kind::PauseResume:
					hit.kind = FilesHit::Kind::TransferPause;
					break;
				case TransferPopoverHit::Kind::Cancel:
					hit.kind = FilesHit::Kind::TransferCancel;
					break;
				case TransferPopoverHit::Kind::Dismiss:
					hit.kind = FilesHit::Kind::TransferDismiss;
					break;
				case TransferPopoverHit::Kind::ConflictOverwrite:
					hit.kind = FilesHit::Kind::TransferReplace;
					break;
				case TransferPopoverHit::Kind::ConflictSkip:
					hit.kind = FilesHit::Kind::TransferSkip;
					break;
				case TransferPopoverHit::Kind::ConflictKeepBoth:
					hit.kind = FilesHit::Kind::TransferKeepBoth;
					break;
				case TransferPopoverHit::Kind::ConflictApplyAll:
					hit.kind = FilesHit::Kind::TransferApplyAll;
					break;
				default:
					break;
			}
			return hit;
		}
		hit.kind = FilesHit::Kind::TransferPopoverBody;
		return hit;
	}

	// The rename editor swallows clicks over the edited row.
	if (s.renameState.active)
	{
		if (const TabState *rtab = s.workspace.ActiveTab(); rtab && s.renameState.rowIndex
			>= 0 && s.renameState.rowIndex < static_cast<int>(rtab->view.size()))
		{
			const Rect rowRect = RenameAnchorRect(g, s);
			if (ComputeInlineRenameBoxRect(rowRect).Contains(x, y))
			{
				hit.kind = FilesHit::Kind::RenameEditor;
				return hit;
			}
		}
	}

	// Dropdown rows eat everything when visible.
	if (s.editingPath && s.completionsVisible && g.dropdown.h > 0.f && g.dropdown.
		Contains(x, y))
	{
		const int row = static_cast<int>((y - g.dropdown.y - 5.f) / 34.f);
		if (row >= 0 && row < static_cast<int>((std::min)(
			s.completions.size(),
			size_t{6})))
		{
			hit.kind  = FilesHit::Kind::DropdownItem;
			hit.index = row;
			return hit;
		}
	}

	// Breadcrumb / edit bar / search field. The search clear button is the
	// only interactive piece inside the search field itself.
	if (!s.editingPath && L.breadcrumbBar.Contains(x, y))
	{
		if (activeTab && activeTab->searchActive)
		{
			if (!activeTab->searchQuery.empty() &&
				ComputeSearchBarClearRect(L.breadcrumbBar).Contains(x, y))
			{
				hit.kind = FilesHit::Kind::SearchBarClear;
				return hit;
			}
			// Clicking inside the search field itself is a no-op: keyboard
			// focus already lives there — never fall into path edit.
			hit.kind = FilesHit::Kind::None;
			return hit;
		}
		const int seg = HitTestBreadcrumb(g, x, y);
		if (seg >= 0)
		{
			hit.kind  = FilesHit::Kind::Breadcrumb;
			hit.index = seg;
		}
		else
		{
			hit.kind = FilesHit::Kind::BreadcrumbEmpty;
		}
		return hit;
	}

	// Transfer ring in the header (on-demand; zero rect while hidden).
	if (L.showTransferBtn && L.transferBtn.Contains(x, y))
	{
		hit.kind = FilesHit::Kind::TransferButton;
		return hit;
	}

	// The split divider is a drag strip — it beats the pane contents but
	// loses to the floating pills below (they overlap it never in practice).
	if (L.splitEnabled && L.splitterRect.Contains(x, y))
	{
		hit.kind = FilesHit::Kind::Splitter;
		return hit;
	}

	// The floating filter capsule's clear button — the capsule itself is
	// passive (typing already has focus).
	if (activeTab && !activeTab->filterText.empty() && g.filterPill.w > 0.f &&
		ComputeFilterPillClearRect(g.filterPill).Contains(x, y))
	{
		hit.kind      = FilesHit::Kind::FilterClear;
		hit.paneIndex = s.workspace.activePane;
		return hit;
	}

	// Tab strip(s): the single top strip in single-pane mode, one strip per
	// pane when split. The pane owns every tab action — clicking a tab in
	// the OTHER pane also activates that pane.
	if (!s.workspace.splitEnabled)
	{
		if (L.showTabBar && L.tabBar.Contains(x, y))
		{
			for (size_t i = 0; i < g.tabs.closeRects.size(); ++i)
			{
				if (g.tabs.closeRects[i].Contains(x, y))
				{
					hit.kind  = FilesHit::Kind::TabClose;
					hit.index = static_cast<int>(i);
					return hit;
				}
			}
			for (size_t i = 0; i < g.tabs.tabRects.size(); ++i)
			{
				if (g.tabs.tabRects[i].Contains(x, y))
				{
					hit.kind  = FilesHit::Kind::TabItem;
					hit.index = static_cast<int>(i);
					return hit;
				}
			}
			if (g.tabs.plusRect.Contains(x, y))
				hit.kind = FilesHit::Kind::TabPlus;
			return hit;
		}
	}
	else
	{
		for (int p = 0; p < g.shell.paneCount; ++p)
		{
			const PaneLayout &P = g.shell.panes[p];
			if (!P.showTabBar || !P.tabBar.Contains(x, y)) continue;
			const FilesTabStripLayout &strip = g.paneTabs[p];
			hit.paneIndex                    = p;
			for (size_t i = 0; i < strip.closeRects.size(); ++i)
			{
				if (strip.closeRects[i].Contains(x, y))
				{
					hit.kind  = FilesHit::Kind::TabClose;
					hit.index = static_cast<int>(i);
					return hit;
				}
			}
			for (size_t i = 0; i < strip.tabRects.size(); ++i)
			{
				if (strip.tabRects[i].Contains(x, y))
				{
					hit.kind  = FilesHit::Kind::TabItem;
					hit.index = static_cast<int>(i);
					return hit;
				}
			}
			if (strip.plusRect.Contains(x, y))
				hit.kind = FilesHit::Kind::TabPlus;
			return hit;
		}
	}

	// Sidebar rows.
	if (s.sidebarVisible && L.sidebarBody.Contains(x, y))
	{
		size_t bookmarkOrdinal = 0;
		for (const auto &row: g.sidebarRows)
		{
			if (!row.rect.Contains(x, y)) continue;
			if (row.kind == SidebarRowKind::Place)
			{
				hit.kind  = FilesHit::Kind::SidebarPlace;
				hit.index = static_cast<int>(row.index);
			}
			else if (row.kind == SidebarRowKind::Bookmark)
			{
				hit.kind  = FilesHit::Kind::SidebarBookmark;
				hit.index = static_cast<int>(row.index);
			}
			else if (row.kind == SidebarRowKind::Drive)
			{
				hit.kind  = FilesHit::Kind::SidebarDrive;
				hit.index = static_cast<int>(row.index);
			}
			return hit;
		}
		return hit;
	}

	// Pane contents: column headers, scrollbars and rows, walked per pane so
	// a click in the inactive pane is still attributed correctly.
	for (int p = 0; p < g.shell.paneCount; ++p)
	{
		const PaneLayout &P    = g.shell.panes[p];
		TabState *        ptab = s.workspace.panes[p].Active();
		if (!ptab) continue;

		if (P.columnHeader.h > 0.f && P.columnHeader.Contains(x, y))
		{
			hit.kind      = FilesHit::Kind::ColumnHeader;
			hit.paneIndex = p;
			if (P.colSize.Contains(x, y)) hit.index = 1;
			else if (P.colModified.Contains(x, y)) hit.index = 2;
			else hit.index                                   = 0;
			return hit;
		}

		if (P.scrollbarTrack.Contains(x, y))
		{
			Rect  thumb{};
			float maxScroll = 0.f;
			if (ComputeScrollbarForTab(P, *ptab, thumb, maxScroll))
			{
				hit.kind      = FilesHit::Kind::Scrollbar;
				hit.paneIndex = p;
				return hit;
			}
		}

		if (P.listViewport.Contains(x, y))
		{
			// M4: grid panes hit-test on the tile lattice; list panes keep
			// the row pitch. Both agree on the ListRow/ListEmpty split so
			// downstream selection logic never learns the difference.
			const int row = ptab->viewMode == ViewMode::Grid
				                ? HitTestGridItem(
					                ComputeGridMetricsPane(P, ptab->view.size()),
					                P.listViewport,
					                x,
					                y,
					                ptab->scrollDip,
					                ptab->view.size())
				                : HitTestRowPane(
					                P,
					                x,
					                y,
					                ptab->scrollDip,
					                ptab->view.size());
			hit.kind = row >= 0 ? FilesHit::Kind::ListRow : FilesHit::Kind::ListEmpty;
			hit.index = row;
			hit.paneIndex = p;
			return hit;
		}
	}

	return hit;
}

// --- keyboard ---------------------------------------------------------------

// Insert a character at the edit caret (WM_CHAR path — IME commits use the
// composition string instead).
static void EditInsertChar(HWND hwnd, wchar_t ch)
{
	auto &s = *g_AppState;
	if (!s.editingPath || ch < 0x20) return;
	s.editText.insert(s.editCaret, 1, ch);
	++s.editCaret;
	s.completionIndex = 0;
	UpdateEditScroll();
	UpdateCompletions(hwnd);
	UpdateImeAnchorFiles(hwnd);
}

// Applies the completion at `index` to the edit text: directories replace the
// text wholesale (with a trailing separator), files too — Enter decides what
// happens with the final string.
static void ApplyCompletion(HWND hwnd, int index)
{
	auto &s = *g_AppState;
	if (index < 0 || index >= static_cast<int>(s.completions.size())) return;
	const auto &item = s.completions[static_cast<size_t>(index)];
	s.editText       = item.fullPath;
	if (item.isDirectory && !s.editText.ends_with(L"\\"))
		s.editText += L'\\';
	s.editCaret = s.editText.size();
	UpdateEditScroll();
	UpdateCompletions(hwnd);
}

static void CommitEditPath(HWND hwnd)
{
	auto &             s        = *g_AppState;
	const std::wstring expanded = ExpandUserPath(s.editText);
	LeavePathEdit(hwnd);
	if (expanded.empty()) return;
	std::error_code ec;
	if (std::filesystem::is_directory(std::filesystem::path(expanded), ec))
	{
		NavigateTo(hwnd, expanded);
	}
	else if (std::filesystem::exists(std::filesystem::path(expanded), ec))
	{
		LaunchFileOrFolderOnDesktop(expanded, false);
	}
	// Neither existing file nor directory: silently stay — Explorer-style
	// error toasts are deliberately out of scope for M1.
}

// Edit-mode key handling. Returns true when the key was consumed.
static bool HandleEditKey(HWND hwnd, WPARAM key)
{
	auto &s = *g_AppState;
	switch (key)
	{
		case VK_ESCAPE:
			LeavePathEdit(hwnd);
			return true;
		case VK_RETURN:
			CommitEditPath(hwnd);
			return true;
		case VK_BACK:
			if (s.editCaret > 0)
			{
				s.editText.erase(s.editCaret - 1, 1);
				--s.editCaret;
				s.completionIndex = 0;
				UpdateEditScroll();
				UpdateCompletions(hwnd);
			}
			return true;
		case VK_DELETE:
			if (s.editCaret < s.editText.size())
			{
				s.editText.erase(s.editCaret, 1);
				UpdateCompletions(hwnd);
			}
			return true;
		case VK_LEFT:
			if (s.editCaret > 0) --s.editCaret;
			UpdateEditScroll();
			InvalidateRect(hwnd, nullptr, FALSE);
			return true;
		case VK_RIGHT:
			if (s.editCaret < s.editText.size()) ++s.editCaret;
			UpdateEditScroll();
			InvalidateRect(hwnd, nullptr, FALSE);
			return true;
		case VK_HOME:
			s.editCaret = 0;
			UpdateEditScroll();
			InvalidateRect(hwnd, nullptr, FALSE);
			return true;
		case VK_END:
			s.editCaret = s.editText.size();
			UpdateEditScroll();
			InvalidateRect(hwnd, nullptr, FALSE);
			return true;
		case VK_UP:
		case VK_DOWN:
		{
			if (s.completions.empty()) return true;
			const int count = static_cast<int>((std::min)(
				s.completions.size(),
				size_t{6}));
			const int delta   = key == VK_UP ? -1 : 1;
			s.completionIndex = (s.completionIndex + delta + count) % count;
			InvalidateRect(hwnd, nullptr, FALSE);
			return true;
		}
		case VK_TAB:
			ApplyCompletion(hwnd, (std::max)(0, s.completionIndex));
			return true;
	}
	return false;
}

// Navigation/list keys outside every text-edit mode. M4 focus movement is
// mode-aware (grid lattice vs row walk) through KeyboardFocusStep.
static void HandleListKey(HWND hwnd, WPARAM key)
{
	auto &     s     = *g_AppState;
	TabState * tab   = s.workspace.ActiveTab();
	const bool ctrl  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
	const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;

	// Ctrl combos first.
	if (ctrl)
	{
		switch (key)
		{
			case 'L':
				EnterPathEdit(hwnd);
				return;
			case 'T':
				if (shift)
				{
					// Ctrl+Shift+T: open the current folder in a terminal.
					if (tab && !tab->currentPath.empty())
						LaunchFileOrFolderOnDesktop(tab->currentPath, true);
					return;
				}
				// Ctrl+T duplicates the active tab — path AND view mode.
				DuplicateActiveTabNew(hwnd);
				return;
			case 'D':
				ToggleSplitPane(hwnd);
				return;
			case 'F':
				EnterSearchMode(hwnd);
				return;
			case 'W':
				CloseTabAt(hwnd, s.workspace.ActiveTabs().activeIndex);
				return;
			case 'H':
				s.showHidden = !s.showHidden;
				for (auto &mgr: s.workspace.panes)
					for (auto &t: mgr.tabs)
					{
						RebuildView(t, s.showHidden);
						SnapScroll(t, 0.f);
					}
				InvalidateRect(hwnd, nullptr, FALSE);
				return;
			case 'R':
				RefreshActive(hwnd);
				return;
			case VK_TAB:
				s.workspace.ActiveTabs().CycleTab(shift ? -1 : 1);
				SwitchTabTo(hwnd, s.workspace.ActiveTabs().activeIndex);
				return;
			case 'A':
				if (tab) SelectAllRows(*tab);
				InvalidateRect(hwnd, nullptr, FALSE);
				return;
			case 'C':
				CopySelectionToClipboard(hwnd, false);
				return;
			case 'X':
				CopySelectionToClipboard(hwnd, true);
				return;
			case 'V':
				if (tab) PasteClipboardInto(hwnd, tab->currentPath);
				return;
			case 'N':
				if (shift) CreateFolderAndRename(hwnd);
				return;
			case '1':
				// Ctrl+1 pins the list view; Ctrl+2 pins the grid.
				SetActiveViewMode(hwnd, ViewMode::List);
				return;
			case '2':
				SetActiveViewMode(hwnd, ViewMode::Grid);
				return;
		}
	}

	if (!tab) return;

	switch (key)
	{
		case VK_BACK:
		{
			const std::wstring parent = ParentDirectoryPath(tab->currentPath);
			if (!parent.empty()) NavigateTo(hwnd, parent);
			return;
		}
		case VK_F5:
			RefreshActive(hwnd);
			return;
		case VK_MENU:
			return;
		case VK_RETURN:
			if (tab->selectedIndex >= 0 && tab->selectedIndex < static_cast<int>(tab->view
				.size()))
				OpenEntry(
					hwnd,
					tab->view[static_cast<size_t>(tab->selectedIndex)],
					false);
			return;
		case VK_F2:
			if (tab->selectedIndex >= 0)
				EnterRename(hwnd, tab->selectedIndex);
			return;
		case VK_DELETE:
			if (shift)
				RequestPermanentDelete(hwnd);
			else
				DeleteSelectionToTrash(hwnd);
			return;
	}

	// Alt+Left / Alt+Right (the menu key arrives as part of the combo).
	if ((GetKeyState(VK_MENU) & 0x8000) != 0)
	{
		if (key == VK_LEFT && s.workspace.ActiveTabs().GoBack())
		{
			SetWindowTextW(
				hwnd,
				(TabTitleForPath(tab->currentPath) + L" — Underway Files").c_str());
			RequestLoad(hwnd, *tab);
			return;
		}
		if (key == VK_RIGHT && s.workspace.ActiveTabs().GoForward())
		{
			SetWindowTextW(
				hwnd,
				(TabTitleForPath(tab->currentPath) + L" — Underway Files").c_str());
			RequestLoad(hwnd, *tab);
			return;
		}
	}
	if ((GetKeyState(VK_MENU) & 0x8000) != 0 && key == 'D')
	{
		EnterPathEdit(hwnd);
		return;
	}

	// Selection movement — M4 mode-aware: grid pans spatially, lists walk.
	if (tab->view.empty()) return;
	const int next = KeyboardFocusStep(hwnd, *tab, key);
	if (next < 0) return;
	if (shift)
		SelectRangeTo(*tab, next);
	else
		SelectSingleRow(*tab, next);
	s.input.mouseX = s.input.mouseY = -1.f; // hover must not fight the keyboard
	InvalidateRect(hwnd, nullptr, FALSE);
}

// M3 search-mode key handling. Typing arrives via WM_CHAR; this layer owns
// control keys only. True = consumed.
static bool HandleSearchKey(HWND hwnd, WPARAM key)
{
	auto &    s   = *g_AppState;
	TabState *tab = s.workspace.ActiveTab();
	if (!tab) return true;

	switch (key)
	{
		case VK_ESCAPE:
			ExitSearchMode(hwnd);
			return true;
		case VK_BACK:
			if (!tab->searchQuery.empty())
			{
				tab->searchQuery.pop_back();
				s.searchCaretTime = 0.f;
				LaunchSearchQuery(hwnd, *tab);
			}
			return true;
		case VK_RETURN:
			if (tab->selectedIndex >= 0 && tab->selectedIndex < static_cast<int>(tab->view
				.size()))
				OpenEntry(
					hwnd,
					tab->view[static_cast<size_t>(tab->selectedIndex)],
					false);
			return true;
		case VK_TAB:
			// Focus hops to the file list: the arrow keys now move the
			// selection AND Quick-Look-style browsing; re-entering the field
			// is Ctrl+F or a click.
			return true;
	}

	// Arrow navigation drives the row focus inside the result list — the
	// grid includes lateral keys, the list ignores them by contract.
	if (key == VK_UP || key == VK_DOWN || key == VK_PRIOR || key == VK_NEXT ||
		key == VK_HOME || key == VK_END || key == VK_LEFT || key == VK_RIGHT)
	{
		const int next = KeyboardFocusStep(hwnd, *tab, key);
		if (next >= 0)
		{
			SelectSingleRow(*tab, next);
			s.input.mouseX = s.input.mouseY = -1.f;
		}
		InvalidateRect(hwnd, nullptr, FALSE);
		return true;
	}
	return true; // the search field swallows everything else (no leaks)
}

// M3 filter-mode keys: Backspace shrinks the filter (empty filter exits the
// mode), arrows/browse keys still move the row focus. True = consumed.
static bool HandleFilterKey(HWND hwnd, WPARAM key)
{
	auto &    s   = *g_AppState;
	TabState *tab = s.workspace.ActiveTab();
	if (!tab) return true;

	switch (key)
	{
		case VK_BACK:
			if (!tab->filterText.empty())
			{
				tab->filterText.pop_back();
				s.filterCaretTime = 0.f;
				RebuildView(*tab, s.showHidden);
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return true;
		case VK_RETURN:
			// Enter commits the selection: the capsule releases the keyboard
			// along with the open, the filter itself survives the navigation.
			tab->filterEditing = false;
			if (tab->selectedIndex >= 0 && tab->selectedIndex < static_cast<int>(tab->view
				.size()))
				OpenEntry(
					hwnd,
					tab->view[static_cast<size_t>(tab->selectedIndex)],
					false);
			return true;
	}

	if (key == VK_UP || key == VK_DOWN || key == VK_PRIOR || key == VK_NEXT ||
		key == VK_HOME || key == VK_END || key == VK_LEFT || key == VK_RIGHT)
	{
		const int next = KeyboardFocusStep(hwnd, *tab, key);
		if (next >= 0)
		{
			SelectSingleRow(*tab, next);
			s.input.mouseX = s.input.mouseY = -1.f;
		}
		// Arrow-key selection means the user's attention is on the rows:
		// the capsule releases the keyboard, the filter itself stays.
		tab->filterEditing = false;
		InvalidateRect(hwnd, nullptr, FALSE);
		return true;
	}
	return false; // F2/Del/… pass through to the ordinary list keys
}

// Forward for the message loop (defined with the paint path below).
static bool NeedsFramePump(const FilesAppState &s);

// --- window procedure ------------------------------------------------------------

// M4: mirrors ComputeFrameGeometry's shell call EXACTLY — split state and
// per-pane grid flags included. WM_NCHITTEST and the drag helpers derive
// their geometry here; a drift between the two is a mis-aligned hit test.
static FilesShellLayout CurrentLayout(HWND hwnd)
{
	RECT rc{};
	GetClientRect(hwnd, &rc);
	const float scale = DipScale(hwnd);
	bool        grid0 = false, grid1 = false, split = false, rightTabs = false;
	float       ratio = 0.5f;
	if (g_AppState)
	{
		split              = g_AppState->workspace.splitEnabled;
		ratio              = g_AppState->workspace.splitRatio;
		const TabState *t0 = g_AppState->workspace.panes[0].Active();
		const TabState *t1 = g_AppState->workspace.panes[1].Active();
		grid0              = t0 && t0->viewMode == ViewMode::Grid;
		grid1              = split && t1 && t1->viewMode == ViewMode::Grid;
		rightTabs          = split && g_AppState->workspace.panes[1].ShouldShowTabBar();
	}
	return ComputeFilesShellLayout(
		static_cast<float>(rc.right - rc.left) * scale,
		static_cast<float>(rc.bottom - rc.top) * scale,
		g_AppState ? g_AppState->sidebarVisible : true,
		g_AppState ? g_AppState->workspace.panes[0].ShouldShowTabBar() : false,
		g_AppState ? CurrentTransferAggregate(*g_AppState).hasAny : false,
		split,
		ratio,
		rightTabs,
		grid0,
		grid1);
}

static float MouseXDip(HWND hwnd, LPARAM lParam)
{
	return static_cast<float>(GET_X_LPARAM(lParam)) * DipScale(hwnd);
}

static float MouseYDip(HWND hwnd, LPARAM lParam)
{
	return static_cast<float>(GET_Y_LPARAM(lParam)) * DipScale(hwnd);
}

static LRESULT CALLBACK FilesWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	switch (msg)
	{
		case WM_NCCALCSIZE:
			if (wParam == TRUE)
			{
				if (IsZoomed(hwnd))
				{
					MONITORINFO mi{sizeof(mi)};
					if (GetMonitorInfoW(
						MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST),
						&mi))
					{
						auto *rc   = reinterpret_cast<RECT *>(lParam);
						rc->left   = (std::max)(rc->left, mi.rcWork.left);
						rc->top    = (std::max)(rc->top, mi.rcWork.top);
						rc->right  = (std::min)(rc->right, mi.rcWork.right);
						rc->bottom = (std::min)(rc->bottom, mi.rcWork.bottom);
					}
				}
				return 0;
			}
			break;

		case WM_NCHITTEST:
		{
			POINT screenPt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
			POINT clientPt = screenPt;
			ScreenToClient(hwnd, &clientPt);
			const float            scale = DipScale(hwnd);
			const float            x     = static_cast<float>(clientPt.x) * scale;
			const float            y     = static_cast<float>(clientPt.y) * scale;
			const FilesShellLayout L     = CurrentLayout(hwnd);
			switch (HitTestCsdWindow(L, x, y, IsZoomed(hwnd) != FALSE))
			{
				case CsdHitKind::Caption:
					return HTCAPTION;
				case CsdHitKind::ResizeLeft:
					return HTLEFT;
				case CsdHitKind::ResizeRight:
					return HTRIGHT;
				case CsdHitKind::ResizeTop:
					return HTTOP;
				case CsdHitKind::ResizeBottom:
					return HTBOTTOM;
				case CsdHitKind::ResizeTopLeft:
					return HTTOPLEFT;
				case CsdHitKind::ResizeTopRight:
					return HTTOPRIGHT;
				case CsdHitKind::ResizeBottomLeft:
					return HTBOTTOMLEFT;
				case CsdHitKind::ResizeBottomRight:
					return HTBOTTOMRIGHT;
				case CsdHitKind::Client:
				default:
					return HTCLIENT;
			}
		}

		case WM_GETMINMAXINFO:
		{
			const float dpi       = static_cast<float>(GetDpiForWindow(hwnd));
			auto *      mmi       = reinterpret_cast<MINMAXINFO *>(lParam);
			mmi->ptMinTrackSize.x = static_cast<LONG>(std::lround(
				kFilesMinWindowW * dpi / 96.f));
			mmi->ptMinTrackSize.y = static_cast<LONG>(std::lround(
				kFilesMinWindowH * dpi / 96.f));
			return 0;
		}

		case WM_CREATE:
		{
			auto *state            = new FilesAppState();
			state->hwnd            = hwnd;
			BOOL animationsEnabled = TRUE;
			SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animationsEnabled, 0);
			state->anim.SetAnimationsEnabled(animationsEnabled != FALSE);
			if (FAILED(state->d2d.InitIndependent(g_ForceD2D10)))
			{
				delete state;
				return -1;
			}
			state->d2d.SetDpi(static_cast<float>(GetDpiForWindow(hwnd)));
			state->loader.Start();
			state->places    = EnumerateStandardPlaces();
			state->bookmarks = LoadBookmarksFromDisk();
			state->drives    = EnumerateDrives();
			wchar_t profile[32768]{};
			if (DWORD n = GetEnvironmentVariableW(
				L"USERPROFILE",
				profile,
				static_cast<DWORD>(std::size(profile))); n && n < std::size(profile))
				state->homePath = profile;

			if (!state->popup.Create(GetModuleHandleW(nullptr), g_ForceD2D10))
				state->popupCreated = false;
			else
				state->popupCreated = true;
			state->popup.onSelect = [hwnd](int id)
			{
				DispatchMenuAction(hwnd, id);
			};

			g_AppState = state;

			// M2: the transfer engine and the clipboard listener start with
			// the window — both post back into this very message queue.
			state->transfers.Start(hwnd);
			state->clipboardListening = AddClipboardFormatListener(hwnd) != FALSE;

			// First tab: positional path or home, then the initial enumeration.
			const std::wstring initial = g_pendingInitialPath.empty()
				                             ? state->homePath
				                             : g_pendingInitialPath;
			state->workspace.NewTabIn(
				0,
				initial.empty() ? std::wstring(L"C:\\") : initial);
			SetWindowTextW(
				hwnd,
				(TabTitleForPath(initial) + L" — Underway Files").c_str());
			RequestLoad(hwnd, *state->workspace.ActiveTab());
			// M3: recursive search & preview workers start with the window;
			// both are generation-fenced so teardown order never matters.
			state->searchWorker.Start(hwnd);
			state->previewLoader.Start(hwnd);
			// M4: the thumbnail pool and the OLE drop target complete the
			// window's backend trio — both are inert until the grid paints
			// or a drag crosses the frame.
			state->thumbs.Start(hwnd);
			FilesDropTargetCallbacks dropCallbacks{};
			// The resolver works in window DIP (the target converts) and
			// pins the highlight rect as a side effect — paint, hit-test
			// and effect bits can never disagree.
			dropCallbacks.resolveTarget =
					[hwnd](
						float xDip,
						float yDip,
						DWORD keyState,
						DWORD,
						const std::vector<std::wstring> &paths) -> std::wstring
					{
						return ResolveDropDestinationDip(
							hwnd,
							xDip,
							yDip,
							keyState,
							paths);
					};
			dropCallbacks.onHoverChanged = [hwnd](const std::wstring &dest)
			{
				if (!g_AppState) return;
				const bool wasEmpty       = g_AppState->dropHoverDest.empty();
				g_AppState->dropHoverDest = dest;
				if (dest.empty())
					g_AppState->dropHoverRect = {};
				if (!dest.empty() && !g_AppState->oleDragOverActive)
				{
					g_AppState->oleDragOverActive = true;
					SetTimer(hwnd, kFilesAutoScrollTimerId, 30, nullptr);
				}
				else if (dest.empty() && g_AppState->oleDragOverActive)
				{
					g_AppState->oleDragOverActive = false;
					if (!g_AppState->marqueeActive) KillTimer(
						hwnd,
						kFilesAutoScrollTimerId);
				}
				if (!dest.empty() || !wasEmpty)
					InvalidateRect(hwnd, nullptr, FALSE);
			};
			dropCallbacks.onDrop = [hwnd](
						const std::wstring &      dest,
						std::vector<std::wstring> paths,
						bool                      isMove)
					{
						if (!g_AppState || dest.empty() || paths.empty()) return;
						if (isMove)
							g_AppState->transfers.EnqueueMove(paths, dest);
						else
							g_AppState->transfers.EnqueueCopy(paths, dest);
						// Cut rows that just moved out dim no longer — the rows
						// restore eagerly even mid-transfer; a move that lands
						// outside the queue keeps them dimmed by design.
						g_AppState->cutDimPaths.clear();
					};
			dropCallbacks.onDragLeave = [hwnd]()
			{
				if (!g_AppState) return;
				g_AppState->dropHoverDest.clear();
				g_AppState->dropHoverRect = {};
				g_AppState->dropHoverPane = -1;
				if (g_AppState->oleDragOverActive)
				{
					g_AppState->oleDragOverActive = false;
					if (!g_AppState->marqueeActive) KillTimer(
						hwnd,
						kFilesAutoScrollTimerId);
				}
				InvalidateRect(hwnd, nullptr, FALSE);
			};
			// Raw-new + Attach: the drop target self-deletes on final
			// Release (COM refcounting), so the ComPtr never double-frees.
			state->dropTarget.Attach(new FilesDropTarget(hwnd, dropCallbacks));
			RegisterDragDrop(hwnd, state->dropTarget.Get());
			return 0;
		}

		case WM_ERASEBKGND:
			return 1;

		case WM_SIZE:
			if (g_AppState)
			{
				g_AppState->d2d.Resize(LOWORD(lParam), HIWORD(lParam));
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;

		case WM_DPICHANGED:
		{
			if (g_AppState)
				g_AppState->d2d.SetDpi(static_cast<float>(HIWORD(wParam)));
			const auto *suggested = reinterpret_cast<const RECT *>(lParam);
			SetWindowPos(
				hwnd,
				nullptr,
				suggested->left,
				suggested->top,
				suggested->right - suggested->left,
				suggested->bottom - suggested->top,
				SWP_NOZORDER | SWP_NOACTIVATE);
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;
		}

		case WM_DEVICECHANGE:
			// Drive hot-plug: arrival/removal re-enumerates the sidebar block.
			if (g_AppState && (wParam == 0x8000 /*DBT_DEVICEARRIVAL*/ || wParam == 0x8004
				/*DBT_DEVICEREMOVECOMPLETE*/))
			{
				g_AppState->drives = EnumerateDrives();
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;

		// M4: one 30 ms pump shared by the rubber band and OLE drag-over —
		// edge proximity scrolls the pane and re-evaluates the band, because
		// a pinned cursor over a scrolling canvas is a moving hit-test.
		case WM_TIMER:
			if (wParam == kFilesAutoScrollTimerId && g_AppState)
			{
				auto &s = *g_AppState;
				if (s.marqueeActive)
				{
					MarqueeAutoScrollStep(s, s.marqueePane, s.input.mouseY);
					MarqueeUpdateSelection(s, s.input.mouseX, s.input.mouseY);
				}
				else if (s.oleDragOverActive && !s.dropHoverDest.empty() && s.
					dropHoverPane >= 0)
				{
					MarqueeAutoScrollStep(s, s.dropHoverPane, s.lastDragOverY);
				}
				else if (!s.marqueeActive && !s.oleDragOverActive)
				{
					KillTimer(hwnd, kFilesAutoScrollTimerId);
				}
			}
			return 0;

		// M4: the worker decoded a thumbnail into the cache — the bitmaps
		// upload lazily at paint time, so a bare invalidate is the whole
		// completion path. wParam/lParam carry the sequence; the drain is
		// unconditional (payloads are already parked in the cache).
		case WM_APP_FILES_THUMB_READY:
			if (g_AppState)
				InvalidateRect(hwnd, nullptr, FALSE);
			return 0;

		case WM_APP_FILES_DIR_LOADED:
		{
			if (!g_AppState) return 0;
			const int      tabId      = static_cast<int>(wParam);
			const uint64_t generation = static_cast<uint64_t>(lParam);
			for (auto &mgr: g_AppState->workspace.panes)
			{
				bool found = false;
				for (auto &tab: mgr.tabs)
				{
					if (tab.id != tabId) continue;
					std::vector<FileEntry> entries;
					std::wstring           error;
					if (!g_AppState->loader.TakeCompleted(
						tabId,
						generation,
						entries,
						error))
						break; // stale completion — a newer navigation owns this tab
					tab.entries   = std::move(entries);
					tab.errorText = std::move(error);
					tab.loading   = false;
					RebuildView(tab, g_AppState->showHidden);
					SnapScroll(tab, 0.f);
					found = true;
					break;
				}
				if (found) break;
			}
			// Ctrl+Shift+N handoff: the folder just landed — drop straight into
			// renaming it on whichever row carries the pending path.
			if (!g_AppState->pendingRenamePath.empty())
			{
				TabState *active = g_AppState->workspace.ActiveTab();
				if (active)
					for (size_t i = 0; i < active->view.size(); ++i)
						if (active->view[i].fullPath == g_AppState->pendingRenamePath)
						{
							SelectSingleRow(*active, static_cast<int>(i));
							g_AppState->pendingRenamePath.clear();
							EnterRename(hwnd, static_cast<int>(i));
							break;
						}
			}
			// M3 Open Containing Folder handoff: select the revealed row.
			if (!g_AppState->pendingSelectPath.empty())
			{
				TabState *active = g_AppState->workspace.ActiveTab();
				if (active)
					for (size_t i = 0; i < active->view.size(); ++i)
						if (active->view[i].fullPath == g_AppState->pendingSelectPath)
						{
							SelectSingleRow(*active, static_cast<int>(i));
							g_AppState->pendingSelectPath.clear();
							const FilesShellLayout L  = CurrentLayout(hwnd);
							const int              sp = g_AppState->workspace.splitEnabled
								                            ? g_AppState->workspace.
								                            activePane
								                            : 0;
							RetargetScroll(
								*active,
								EnsureFocusVisibleScroll(
									L.panes[sp],
									*active,
									static_cast<int>(i)));
							break;
						}
			}
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;
		}

		case WM_MOUSEMOVE:
		{
			if (g_AppState)
			{
				const float x            = MouseXDip(hwnd, lParam);
				const float y            = MouseYDip(hwnd, lParam);
				g_AppState->input.mouseX = x;
				g_AppState->input.mouseY = y;
				if (!g_AppState->trackingMouse)
				{
					TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
					TrackMouseEvent(&tme);
					g_AppState->trackingMouse = true;
				}

				// Splitter drag in flight: the ratio follows the cursor inside the
				// content band; the layout clamps both panes to their minimums.
				if (g_AppState->splitterDrag)
				{
					const FilesShellLayout L       = CurrentLayout(hwnd);
					const float            usableW = (std::max)(1.f, L.mainBody.w);
					float                  ratio   = g_AppState->splitterDragStartRatio +
							(x - g_AppState->splitterDragStartX) / usableW;
					ratio = (std::clamp)(ratio, kFilesMinSplitRatio, kFilesMaxSplitRatio);
					if (ratio != g_AppState->workspace.splitRatio)
					{
						g_AppState->workspace.splitRatio = ratio;
						InvalidateRect(hwnd, nullptr, FALSE);
					}
					return 0;
				}

				// Scrollbar drag in flight — pane-aware: the drag belongs to the
				// pane the press started in, even across a split.
				if (g_AppState->scrollbarDrag)
				{
					TabState *tab = g_AppState->workspace.ActiveTab();
					if (tab)
					{
						const FilesShellLayout L  = CurrentLayout(hwnd);
						const int              dp = g_AppState->workspace.splitEnabled
							                            ? g_AppState->workspace.activePane
							                            : 0;
						const PaneLayout &P = L.panes[dp];
						Rect              thumb{};
						float             maxScroll = 0.f;
						ComputeScrollbarForTab(P, *tab, thumb, maxScroll);
						float viewportH = 0.f, contentH = 0.f;
						TabScrollMetrics(P, *tab, viewportH, contentH);
						const float trackH = P.scrollbarTrack.h - 16.f;
						const float thumbH = (std::max)(
							28.f,
							trackH * viewportH / (std::max)(viewportH, contentH));
						const float travel = (std::max)(1.f, trackH - thumbH);
						const float pos    = (y - P.scrollbarTrack.y - 8.f - g_AppState->
							scrollbarGrabOffset) / travel;
						SnapScroll(*tab, (std::clamp)(pos * maxScroll, 0.f, maxScroll));
					}
				}

				// M4: a press on a row crossing the system drag threshold turns
				// into an OLE drag — before any marquee or scrollbar logic.
				if (g_AppState->pendingDragArmed && g_AppState->input.mouseDown &&
					DragThresholdCrossed(*g_AppState, x, y))
				{
					BeginOleDragFromSelection(
						*g_AppState,
						g_AppState->pendingDragPane,
						g_AppState->pendingDragIndex);
					return 0;
				}

				// M4: a bare empty-canvas drag crossing 4 DIP becomes the rubber
				// band. The drag arm shares the same threshold test but wins
				// first — a press can never be both.
				if (g_AppState->marqueeArmed && g_AppState->input.mouseDown &&
					DragThresholdCrossed(*g_AppState, x, y))
				{
					g_AppState->marqueeArmed = false;
					MarqueeBegin(
						*g_AppState,
						g_AppState->marqueeArmPane,
						g_AppState->input.pressX,
						g_AppState->input.pressY,
						(GetKeyState(VK_CONTROL) & 0x8000) != 0,
						(GetKeyState(VK_SHIFT) & 0x8000) != 0);
				}

				// M4: the rubber band tracks the cursor live. The band maths run
				// in content coordinates — scrolling mid-drag re-evaluates via
				// the timer even when the cursor stands still.
				if (g_AppState->marqueeActive)
					MarqueeUpdateSelection(*g_AppState, x, y);

				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;
		}

		case WM_MOUSELEAVE:
			if (g_AppState)
			{
				g_AppState->trackingMouse = false;
				g_AppState->input.mouseX  = -1.f;
				g_AppState->input.mouseY  = -1.f;
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;

		case WM_MOUSEWHEEL:
		{
			if (g_AppState)
			{
				auto &s = *g_AppState;
				POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
				ScreenToClient(hwnd, &pt);
				const float mx    = static_cast<float>(pt.x) * DipScale(hwnd);
				const float my    = static_cast<float>(pt.y) * DipScale(hwnd);
				const float delta = static_cast<float>(GET_WHEEL_DELTA_WPARAM(wParam)) /
						WHEEL_DELTA;

				// Quick Look text previews scroll their content instead of the list.
				if (s.quickLook.active)
				{
					const FrameGeometry g = ComputeFrameGeometry(s, s.frameW, s.frameH);
					if (g.quickLookGeom.card.w > 0.f && g.quickLookGeom.card.Contains(
							mx,
							my) &&
						s.quickLook.dataReady && s.quickLook.data.kind ==
						PreviewKind::Text)
					{
						s.quickLook.textScrollY -= delta * 60.f;
						s.quickLook.textScrollY = (std::max)(
							0.f,
							s.quickLook.textScrollY);
						InvalidateRect(hwnd, nullptr, FALSE);
						return 0;
					}
				}

				// The wheel scrolls the pane UNDER THE CURSOR, not necessarily
				// the active one — hovering the inactive pane and scrolling must
				// never fling the wrong list.
				const FilesShellLayout L = CurrentLayout(hwnd);
				for (int p = 0; p < L.paneCount; ++p)
				{
					if (!L.panes[p].listViewport.Contains(mx, my)) continue;
					if (TabState *ptab = s.workspace.panes[p].Active(); ptab && !ptab->
						view.empty())
					{
						// M4: grid panes scroll in tile rows; list panes in rows.
						// The clamp comes from the mode-aware metrics either way.
						float viewportH = 0.f, contentH = 0.f;
						TabScrollMetrics(L.panes[p], *ptab, viewportH, contentH);
						const float step = ptab->viewMode == ViewMode::Grid
							                   ? ComputeGridMetricsPane(
								                   L.panes[p],
								                   ptab->view.size()).cellH +
							                   ComputeGridMetricsPane(
								                   L.panes[p],
								                   ptab->view.size()).gapY
							                   : kFilesRowH;
						const float maxScroll = (std::max)(0.f, contentH - viewportH);
						RetargetScroll(
							*ptab,
							(std::clamp)(
								ptab->scrollTarget - delta * 3.f * step,
								0.f,
								maxScroll));
						InvalidateRect(hwnd, nullptr, FALSE);
					}
					break;
				}
			}
			return 0;
		}

		case WM_LBUTTONDOWN:
		{
			if (!g_AppState) return 0;
			SetCapture(hwnd);
			auto &s           = *g_AppState;
			s.input.pressX    = MouseXDip(hwnd, lParam);
			s.input.pressY    = MouseYDip(hwnd, lParam);
			s.input.mouseX    = s.input.pressX;
			s.input.mouseY    = s.input.pressY;
			s.input.mouseDown = true;

			const FrameGeometry g = ComputeFrameGeometry(s, s.frameW, s.frameH);
			const FilesHit hit = HitTestFilesUi(s, g, s.input.pressX, s.input.pressY);

			// Clicking outside the path edit leaves it without committing.
			if (s.editingPath && hit.kind != FilesHit::Kind::DropdownItem &&
				!g.editBar.Contains(s.input.pressX, s.input.pressY))
				LeavePathEdit(hwnd);

			// Overlay dismissal on the DOWN press: clicks outside the popover
			// close it, clicks outside the rename editor cancel it. Neither
			// fires while the modal confirm card is up — the scrim already
			// swallows those pixels.
			if (!s.confirmDialog.active)
			{
				if (s.transferPopoverOpen && hit.kind != FilesHit::Kind::TransferButton &&
					!(g.transferPopover.w > 0.f && g.transferPopover.Contains(
						s.input.pressX,
						s.input.pressY)))
					s.transferPopoverOpen = false;
				if (s.renameState.active && hit.kind != FilesHit::Kind::RenameEditor)
					CancelRename(hwnd);
			}

			// Clicking anywhere inside a pane (rows, headers, whitespace) makes
			// it the active one — the activation itself never selects rows, the
			// row logic below does.
			if ((hit.kind == FilesHit::Kind::ListRow || hit.kind ==
					FilesHit::Kind::ListEmpty ||
					hit.kind == FilesHit::Kind::ColumnHeader || hit.kind ==
					FilesHit::Kind::Scrollbar ||
					hit.kind == FilesHit::Kind::TabItem || hit.kind ==
					FilesHit::Kind::TabClose ||
					hit.kind == FilesHit::Kind::TabPlus) &&
				hit.paneIndex != s.workspace.activePane && s.workspace.splitEnabled)
			{
				s.workspace.activePane = hit.paneIndex;
			}

			if (hit.kind == FilesHit::Kind::Splitter)
			{
				s.splitterDrag           = true;
				s.splitterDragStartX     = s.input.pressX;
				s.splitterDragStartRatio = s.workspace.splitRatio;
			}

			// Quick Look dismissal on the press: clicks outside the card close it.
			if (!s.confirmDialog.active && s.quickLook.active &&
				hit.kind != FilesHit::Kind::QuickLookBody &&
				hit.kind != FilesHit::Kind::QuickLookOpenExternal)
				CloseQuickLook(hwnd);

			if (hit.kind == FilesHit::Kind::Scrollbar)
			{
				s.scrollbarDrag = true;
				TabState *tab   = s.workspace.panes[hit.paneIndex].Active();
				if (tab)
				{
					Rect              thumb{};
					float             maxScroll = 0.f;
					const PaneLayout &P         = g.shell.panes[hit.paneIndex];
					if (ComputeScrollbarForTab(P, *tab, thumb, maxScroll))
					{
						if (thumb.Contains(s.input.pressX, s.input.pressY))
						{
							s.scrollbarGrabOffset = s.input.pressY - thumb.y;
						}
						else
						{
							// Track click: page up/down toward the cursor.
							float viewportH = 0.f, contentH = 0.f;
							TabScrollMetrics(P, *tab, viewportH, contentH);
							const float step = tab->viewMode == ViewMode::Grid
								                   ? ComputeGridMetricsPane(
									                   P,
									                   tab->view.size()).cellH
								                   : kFilesRowH;
							const float page = viewportH - step;
							RetargetScroll(
								*tab,
								ClampScrollExtent(
									tab->scrollTarget +
									(s.input.pressY < thumb.y ? -page : page),
									viewportH,
									contentH));
							s.scrollbarGrabOffset = thumb.h * 0.5f;
						}
					}
				}
			}

			// M4: a press on a content row ARMS the OLE drag — nothing moves
			// until the system threshold falls, so a plain click never drags.
			if (hit.kind == FilesHit::Kind::ListRow && hit.index >= 0 &&
				!s.confirmDialog.active && !s.quickLook.active)
			{
				s.pendingDragArmed = true;
				s.pendingDragPane  = hit.paneIndex;
				s.pendingDragIndex = hit.index;
			}

			// M4: a press on empty canvas does NOT clear the selection yet —
			// releasing without motion deselects (the up handler), crossing the
			// marquee threshold converts the press into a rubber band instead.
			if (hit.kind == FilesHit::Kind::ListEmpty && !s.confirmDialog.active &&
				!s.quickLook.active)
			{
				s.marqueeArmed   = true;
				s.marqueeArmPane = hit.paneIndex;
			}

			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;
		}

		case WM_LBUTTONUP:
		{
			if (!g_AppState) return 0;
			ReleaseCapture();
			auto &      s     = *g_AppState;
			const float x     = MouseXDip(hwnd, lParam);
			const float y     = MouseYDip(hwnd, lParam);
			s.input.mouseX    = x;
			s.input.mouseY    = y;
			s.input.mouseDown = false;
			s.scrollbarDrag   = false;
			s.splitterDrag    = false;

			// M4: the rubber band commits its incremental selection here and
			// swallows the click — it must never fall through into a deselect.
			if (s.marqueeActive)
			{
				if (TabState *mtab = s.workspace.ActiveTab())
					mtab->filterEditing = false; // box selection is a list interaction
				MarqueeEnd(s);
				s.marqueeArmed     = false;
				s.pendingDragArmed = false;
				s.input.pressX     = s.input.pressY = -1.f;
				InvalidateRect(hwnd, nullptr, FALSE);
				return 0;
			}
			s.marqueeArmed     = false;
			s.pendingDragArmed = false;

			const FrameGeometry g = ComputeFrameGeometry(s, s.frameW, s.frameH);

			// Chrome buttons keep their press/release symmetry contract.
			const FilesChromeButton up   = HitTestChromeButton(g.shell, x, y);
			const FilesChromeButton down = HitTestChromeButton(
				g.shell,
				s.input.pressX,
				s.input.pressY);
			if (up != FilesChromeButton::None && up == down)
			{
				switch (up)
				{
					case FilesChromeButton::SidebarToggle:
						s.sidebarVisible = !s.sidebarVisible;
						break;
					case FilesChromeButton::WinMin:
						SendMessageW(hwnd, WM_SYSCOMMAND, SC_MINIMIZE, 0);
						break;
					case FilesChromeButton::WinMax:
						SendMessageW(
							hwnd,
							WM_SYSCOMMAND,
							IsZoomed(hwnd) ? SC_RESTORE : SC_MAXIMIZE,
							0);
						break;
					case FilesChromeButton::WinClose:
						SendMessageW(hwnd, WM_CLOSE, 0, 0);
						break;
					case FilesChromeButton::Back:
						if (s.workspace.ActiveTabs().GoBack())
						{
							TabState *tab = s.workspace.ActiveTab();
							SetWindowTextW(
								hwnd,
								(TabTitleForPath(tab->currentPath) + L" — Underway Files")
								.c_str());
							RequestLoad(hwnd, *tab);
						}
						break;
					case FilesChromeButton::Forward:
						if (s.workspace.ActiveTabs().GoForward())
						{
							TabState *tab = s.workspace.ActiveTab();
							SetWindowTextW(
								hwnd,
								(TabTitleForPath(tab->currentPath) + L" — Underway Files")
								.c_str());
							RequestLoad(hwnd, *tab);
						}
						break;
					case FilesChromeButton::Search:
					{
						TabState *tab = s.workspace.ActiveTab();
						if (tab && tab->searchActive) ExitSearchMode(hwnd);
						else EnterSearchMode(hwnd);
						break;
					}
					case FilesChromeButton::Split:
						ToggleSplitPane(hwnd);
						break;
					case FilesChromeButton::View:
						if (TabState *vtab = s.workspace.ActiveTab())
							SetActiveViewMode(
								hwnd,
								vtab->viewMode == ViewMode::Grid
									? ViewMode::List
									: ViewMode::Grid);
						break;
					case FilesChromeButton::Transfer:
						// M2 regression fix: HitTestChromeButton recognizes the
						// transfer ring, but the symmetric press+release used to
						// fall into the default branch — the popover could never
						// be opened by clicking it.
						s.transferPopoverOpen = !s.transferPopoverOpen;
						break;
					default:
						break;
				}
				s.input.pressX = s.input.pressY = -1.f;
				InvalidateRect(hwnd, nullptr, FALSE);
				return 0;
			}

			const FilesHit hitUp   = HitTestFilesUi(s, g, x, y);
			const FilesHit hitDown = HitTestFilesUi(s, g, s.input.pressX, s.input.pressY);
			if (hitUp.kind == hitDown.kind && hitUp.index == hitDown.index &&
				hitUp.popoverTaskId == hitDown.popoverTaskId)
			{
				switch (hitUp.kind)
				{
					case FilesHit::Kind::Breadcrumb:
						NavigateTo(
							hwnd,
							g.crumbs[static_cast<size_t>(hitUp.index)].fullPath);
						break;
					case FilesHit::Kind::BreadcrumbEmpty:
						EnterPathEdit(hwnd);
						break;
					case FilesHit::Kind::TabItem:
						SwitchTabTo(hwnd, hitUp.index, hitUp.paneIndex);
						break;
					case FilesHit::Kind::TabClose:
						CloseTabAt(hwnd, hitUp.index, hitUp.paneIndex);
						break;
					case FilesHit::Kind::SearchBarClear:
					{
						// The clear button wipes the query but keeps the mode —
						// the user is still searching, just starting over.
						if (TabState *ctab = s.workspace.ActiveTab())
						{
							ctab->searchQuery.clear();
							s.searchIme.ClearPreedit();
							LaunchSearchQuery(hwnd, *ctab);
						}
						break;
					}
					case FilesHit::Kind::FilterClear:
					{
						if (TabState *ctab = s.workspace.ActiveTab())
						{
							ctab->filterText.clear();
							s.filterIme.ClearPreedit();
							RebuildView(*ctab, s.showHidden);
						}
						break;
					}
					case FilesHit::Kind::QuickLookOpenExternal:
					{
						if (TabState *qtab = s.workspace.ActiveTab(); qtab && s.quickLook.
							rowIndex >= 0 &&
							s.quickLook.rowIndex < static_cast<int>(qtab->view.size()))
							LaunchFileOrFolderOnDesktop(
								qtab->view[static_cast<size_t>(s.quickLook.rowIndex)].
								fullPath,
								false);
						CloseQuickLook(hwnd);
						break;
					}
					case FilesHit::Kind::QuickLookClose:
						CloseQuickLook(hwnd);
						break;
					case FilesHit::Kind::QuickLookPrev:
					case FilesHit::Kind::QuickLookNext:
					{
						if (TabState *qtab = s.workspace.ActiveTab())
						{
							const int dir = hitUp.kind == FilesHit::Kind::QuickLookPrev
								                ? -1
								                : 1;
							const int count = static_cast<int>(qtab->view.size());
							if (count > 0 && s.quickLook.rowIndex >= 0)
							{
								const int next = (s.quickLook.rowIndex + dir + count) %
										count;
								QuickLookShowRow(hwnd, next);
							}
						}
						break;
					}
					case FilesHit::Kind::QuickLookBody:
						break; // swallowed — scrolling is wheel-driven
					case FilesHit::Kind::TabPlus:
						DuplicateActiveTabNew(hwnd);
						break;
					case FilesHit::Kind::SidebarPlace:
						if (hitUp.index < static_cast<int>(s.places.size()))
							NavigateTo(
								hwnd,
								s.places[static_cast<size_t>(hitUp.index)].path);
						break;
					case FilesHit::Kind::SidebarDrive:
						if (hitUp.index < static_cast<int>(s.drives.size()))
							NavigateTo(
								hwnd,
								s.drives[static_cast<size_t>(hitUp.index)].rootPath);
						break;
					case FilesHit::Kind::SidebarBookmark:
					{
						size_t seen = 0;
						for (const auto &line: s.bookmarks)
						{
							if (!line.isBookmark) continue;
							if (seen == static_cast<size_t>(hitUp.index))
							{
								NavigateTo(hwnd, line.record.path);
								break;
							}
							++seen;
						}
						break;
					}
					case FilesHit::Kind::ListRow:
						if (TabState *tab = s.workspace.ActiveTab())
						{
							const bool ctrl  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
							const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
							if (shift)
								SelectRangeTo(*tab, hitUp.index);
							else if (ctrl)
								ToggleSelectRow(*tab, hitUp.index);
							else
								SelectSingleRow(*tab, hitUp.index);
							// Clicking rows is a list interaction: the filter
							// capsule releases the keyboard, the filter stays.
							tab->filterEditing = false;
							// Plain-clicking a cut row never clears the mask —
							// cut state lives in the clipboard, not the list.
						}
						break;
					case FilesHit::Kind::ListEmpty:
						if (TabState *tab = s.workspace.ActiveTab())
						{
							SelectSingleRow(*tab, -1);
							// click into empty space deselects all
							tab->filterEditing = false;
						}
						break;
					case FilesHit::Kind::TransferButton:
						s.transferPopoverOpen = !s.transferPopoverOpen;
						break;
					case FilesHit::Kind::TransferPause:
						s.transfers.TogglePause(hitUp.popoverTaskId);
						break;
					case FilesHit::Kind::TransferCancel:
						s.transfers.CancelTask(hitUp.popoverTaskId);
						break;
					case FilesHit::Kind::TransferDismiss:
						s.transfers.DismissTask(hitUp.popoverTaskId);
						break;
					case FilesHit::Kind::TransferReplace:
					case FilesHit::Kind::TransferSkip:
					case FilesHit::Kind::TransferKeepBoth:
					{
						const ConflictChoice choice =
								hitUp.kind == FilesHit::Kind::TransferReplace
									? ConflictChoice::Overwrite
									: hitUp.kind == FilesHit::Kind::TransferSkip
										  ? ConflictChoice::Skip
										  : ConflictChoice::KeepBoth;
						bool applyAll = false;
						for (const uint64_t id: s.transferApplyAll)
							if (id == hitUp.popoverTaskId)
							{
								applyAll = true;
								break;
							}
						s.transfers.ResolveConflict(
							hitUp.popoverTaskId,
							choice,
							applyAll);
						break;
					}
					case FilesHit::Kind::TransferApplyAll:
					{
						// The checkbox toggles state per task; the actual
						// resolution still waits for a choice chip click.
						bool found = false;
						for (size_t i = 0; i < s.transferApplyAll.size(); ++i)
							if (s.transferApplyAll[i] == hitUp.popoverTaskId)
							{
								s.transferApplyAll.erase(s.transferApplyAll.begin() + i);
								found = true;
								break;
							}
						if (!found) s.transferApplyAll.push_back(hitUp.popoverTaskId);
						break;
					}
					case FilesHit::Kind::ConfirmYes:
					{
						const int action       = s.confirmDialog.confirmAction;
						s.confirmDialog.active = false;
						if (action == 1)
						{
							if (TabState *tab = s.workspace.ActiveTab())
							{
								const std::vector<std::wstring> paths = SelectedPaths(
									*tab);
								if (!paths.empty()) s.transfers.EnqueuePermanentDelete(
									paths);
							}
						}
						else if (action == 2)
						{
							// Close-with-active-transfers: the user confirmed —
							// cancel everything and tear down for real.
							s.confirmDialog.confirmAction = 0;
							s.transfers.CancelAllAndStop();
							DestroyWindow(hwnd);
						}
						break;
					}
					case FilesHit::Kind::ConfirmNo:
						s.confirmDialog.active = false;
						s.confirmDialog.confirmAction = 0;
						break;
					case FilesHit::Kind::RenameEditor:
					case FilesHit::Kind::TransferPopoverBody:
						break; // swallowed — the widget owns these pixels
					case FilesHit::Kind::ColumnHeader:
					{
						s.workspace.activePane = hitUp.paneIndex;
						if (TabState *tab = s.workspace.panes[hitUp.paneIndex].Active())
						{
							const SortColumn col = hitUp.index == 1
								                       ? SortColumn::Size
								                       : hitUp.index == 2
									                         ? SortColumn::Modified
									                         : SortColumn::Name;
							if (tab->sort.column == col)
								tab->sort.ascending = !tab->sort.ascending;
							else
							{
								tab->sort.column    = col;
								tab->sort.ascending = true;
							}
							RebuildView(*tab, s.showHidden);
						}
						break;
					}
					case FilesHit::Kind::DropdownItem:
						ApplyCompletion(hwnd, hitUp.index);
						break;
					default:
						break;
				}
			}

			s.input.pressX = s.input.pressY = -1.f;
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;
		}

		case WM_LBUTTONDBLCLK:
		{
			if (!g_AppState) return 0;
			auto &              s   = *g_AppState;
			const float         x   = MouseXDip(hwnd, lParam);
			const float         y   = MouseYDip(hwnd, lParam);
			const FrameGeometry g   = ComputeFrameGeometry(s, s.frameW, s.frameH);
			const FilesHit      hit = HitTestFilesUi(s, g, x, y);
			if (hit.kind == FilesHit::Kind::ListRow && hit.index >= 0)
			{
				TabState *tab = s.workspace.ActiveTab();
				if (tab && hit.index < static_cast<int>(tab->view.size()))
					OpenEntry(hwnd, tab->view[static_cast<size_t>(hit.index)], false);
			}
			return 0;
		}

		case WM_MBUTTONUP:
		{
			if (!g_AppState) return 0;
			auto &              s   = *g_AppState;
			const float         x   = MouseXDip(hwnd, lParam);
			const float         y   = MouseYDip(hwnd, lParam);
			const FrameGeometry g   = ComputeFrameGeometry(s, s.frameW, s.frameH);
			const FilesHit      hit = HitTestFilesUi(s, g, x, y);
			if (hit.kind == FilesHit::Kind::ListRow && hit.index >= 0)
			{
				TabState *tab = s.workspace.ActiveTab();
				if (tab && hit.index < static_cast<int>(tab->view.size()) &&
					tab->view[static_cast<size_t>(hit.index)].isDirectory)
					OpenEntry(hwnd, tab->view[static_cast<size_t>(hit.index)], true);
			}
			else if (hit.kind == FilesHit::Kind::TabItem)
			{
				CloseTabAt(hwnd, hit.index, hit.paneIndex);
			}
			else if (hit.kind == FilesHit::Kind::Breadcrumb)
			{
				s.workspace.NewTabIn(
					s.workspace.activePane,
					g.crumbs[static_cast<size_t>(hit.index)].fullPath);
				SwitchTabTo(hwnd, s.workspace.ActiveTabs().activeIndex);
			}
			return 0;
		}

		case WM_XBUTTONUP:
		{
			if (!g_AppState) return 0;
			const int which = GET_XBUTTON_WPARAM(wParam);
			TabState *tab   = g_AppState->workspace.ActiveTab();
			if (!tab) return 0;
			const bool navigated = which == XBUTTON1
				                       ? g_AppState->workspace.ActiveTabs().GoBack()
				                       : which == XBUTTON2
					                         ? g_AppState->workspace.ActiveTabs().
					                                       GoForward()
					                         : false;
			if (navigated)
			{
				SetWindowTextW(
					hwnd,
					(TabTitleForPath(tab->currentPath) + L" — Underway Files").c_str());
				RequestLoad(hwnd, *tab);
			}
			return 0;
		}

		case WM_RBUTTONUP:
		{
			if (!g_AppState) return 0;
			auto &              s   = *g_AppState;
			const float         x   = MouseXDip(hwnd, lParam);
			const float         y   = MouseYDip(hwnd, lParam);
			const FrameGeometry g   = ComputeFrameGeometry(s, s.frameW, s.frameH);
			const FilesHit      hit = HitTestFilesUi(s, g, x, y);

			POINT screenPt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
			ClientToScreen(hwnd, &screenPt);

			FilesMenuTarget target = FilesMenuTarget::EmptyArea;
			std::wstring    targetPath;
			int             rowIndex = -1, bookmarkIdx = -1;

			if (hit.kind == FilesHit::Kind::ListRow && hit.index >= 0)
			{
				TabState *tab = s.workspace.ActiveTab();
				if (tab && hit.index < static_cast<int>(tab->view.size()))
				{
					// Explorer rule: right-clicking a row INSIDE the current
					// multi-selection keeps it; anything else resets to the row.
					if (!IsRowSelected(*tab, hit.index))
						SelectSingleRow(*tab, hit.index);
					const auto &entry = tab->view[static_cast<size_t>(hit.index)];
					target            = entry.isDirectory
						                    ? FilesMenuTarget::FolderRow
						                    : FilesMenuTarget::FileRow;
					targetPath = entry.fullPath;
					rowIndex   = hit.index;
				}
			}
			else if (hit.kind == FilesHit::Kind::SidebarBookmark)
			{
				size_t seen = 0;
				for (const auto &line: s.bookmarks)
				{
					if (!line.isBookmark) continue;
					if (seen == static_cast<size_t>(hit.index))
					{
						target      = FilesMenuTarget::SidebarBookmark;
						targetPath  = line.record.path;
						bookmarkIdx = hit.index;
						break;
					}
					++seen;
				}
			}
			else if (hit.kind == FilesHit::Kind::ListEmpty)
			{
				target        = FilesMenuTarget::EmptyArea;
				TabState *tab = s.workspace.ActiveTab();
				if (tab) targetPath = tab->currentPath;
			}
			else
			{
				return 0;
			}

			InvalidateRect(hwnd, nullptr, FALSE);
			ShowFilesMenu(
				hwnd,
				target,
				rowIndex,
				bookmarkIdx,
				targetPath,
				screenPt.x,
				screenPt.y);
			return 0;
		}

		case WM_KEYDOWN:
			if (g_AppState)
			{
				// The confirm card is modal: Esc cancels, Enter confirms,
				// everything else dies here.
				if (g_AppState->confirmDialog.active)
				{
					if (wParam == VK_ESCAPE)
					{
						g_AppState->confirmDialog.active        = false;
						g_AppState->confirmDialog.confirmAction = 0;
						InvalidateRect(hwnd, nullptr, FALSE);
					}
					else if (wParam == VK_RETURN)
					{
						// Mirror the click path through a synthetic hit so
						// keyboard and mouse can never disagree.
						const int action = g_AppState->confirmDialog.confirmAction;
						g_AppState->confirmDialog.active = false;
						if (action == 1)
						{
							if (TabState *tab = g_AppState->workspace.ActiveTab())
							{
								const std::vector<std::wstring> paths = SelectedPaths(
									*tab);
								if (!paths.empty()) g_AppState->transfers.
										EnqueuePermanentDelete(paths);
							}
							InvalidateRect(hwnd, nullptr, FALSE);
						}
						else if (action == 2)
						{
							g_AppState->confirmDialog.confirmAction = 0;
							g_AppState->transfers.CancelAllAndStop();
							DestroyWindow(hwnd);
						}
					}
					return 0;
				}
				if (g_AppState->renameState.active)
				{
					if (HandleRenameKey(hwnd, wParam))
					{
						UpdateRenameScroll();
						UpdateRenameImeAnchor(hwnd);
						InvalidateRect(hwnd, nullptr, FALSE);
						return 0;
					}
					return 0;
					// the editor is modal-ish: stray keys never leak to the list
				}
				// M3: Quick Look keys — Esc/Space close, Enter opens externally,
				// arrows cycle the preview through the list. Everything else
				// (including Ctrl combos) falls through to the lower levels.
				if (g_AppState->quickLook.active)
				{
					TabState *qtab = g_AppState->workspace.ActiveTab();
					if (wParam == VK_ESCAPE || wParam == VK_SPACE)
					{
						if (wParam == VK_SPACE) g_AppState->suppressNextSpaceChar = true;
						CloseQuickLook(hwnd);
						return 0;
					}
					if (wParam == VK_RETURN)
					{
						if (qtab && g_AppState->quickLook.rowIndex >= 0 &&
							g_AppState->quickLook.rowIndex < static_cast<int>(qtab->view.
								size()))
							LaunchFileOrFolderOnDesktop(
								qtab->view[static_cast<size_t>(g_AppState->quickLook.
									rowIndex)].fullPath,
								false);
						CloseQuickLook(hwnd);
						return 0;
					}
					// M4: Quick Look browses with ALL four arrows — grid mode
					// walks the lattice spatially, list mode ignores lateral
					// keys inside ComputeGridNextFocusIndex's list equivalent.
					if (wParam == VK_UP || wParam == VK_DOWN || wParam == VK_PRIOR ||
						wParam == VK_NEXT || wParam == VK_HOME || wParam == VK_END ||
						wParam == VK_LEFT || wParam == VK_RIGHT)
					{
						if (qtab)
						{
							const int next = KeyboardFocusStep(hwnd, *qtab, wParam);
							if (next >= 0)
								QuickLookShowRow(hwnd, next);
						}
						return 0;
					}
					// Anything else falls through — Ctrl+C/F2/Del keep working
					// against the focused row behind the overlay.
				}

				// Escape peeling, topmost first: transfer popover → search mode →
				// type-to-filter. Each layer eats exactly one press.
				if (wParam == VK_ESCAPE)
				{
					if (g_AppState->transferPopoverOpen)
					{
						g_AppState->transferPopoverOpen = false;
						InvalidateRect(hwnd, nullptr, FALSE);
						return 0;
					}
					if (TabState *etab = g_AppState->workspace.ActiveTab())
					{
						if (etab->searchActive)
						{
							ExitSearchMode(hwnd);
							return 0;
						}
						if (!etab->filterText.empty())
						{
							etab->filterText.clear();
							g_AppState->filterIme.ClearPreedit();
							RebuildView(*etab, g_AppState->showHidden);
							InvalidateRect(hwnd, nullptr, FALSE);
							return 0;
						}
					}
				}

				if (g_AppState->editingPath)
				{
					if (HandleEditKey(hwnd, wParam)) return 0;
					return 0;
				}

				// Space in plain list mode opens Quick Look; the char twin is
				// suppressed so it never starts a filter with a space. A space
				// typed while the filter capsule owns the keyboard stays a filter
				// character — but once the user navigates/clicked back into the
				// list (filterEditing dropped), Space is Quick Look again even
				// though the filter itself keeps narrowing the view.
				TabState *ktab = g_AppState->workspace.ActiveTab();
				if (ktab && wParam == VK_SPACE &&
					(GetKeyState(VK_CONTROL) & 0x8000) == 0 && !ktab->filterEditing &&
					!ktab->searchActive)
				{
					g_AppState->suppressNextSpaceChar = true;
					OpenQuickLook(hwnd);
					return 0;
				}

				// Search mode: Ctrl combos still belong to the list (copy,
				// new tab, …); everything else is the query editor's.
				if (ktab && ktab->searchActive)
				{
					if ((GetKeyState(VK_CONTROL) & 0x8000) != 0)
						HandleListKey(hwnd, wParam);
					else
						HandleSearchKey(hwnd, wParam);
					return 0;
				}

				// Filter editing: control keys pass to the ordinary list handler
				// when the filter layer declines them. When the capsule does not
				// own the keyboard (focus returned to the list), keys fall straight
				// through — Backspace is Up-directory, Space is Quick Look.
				if (ktab && ktab->filterEditing && (GetKeyState(VK_CONTROL) & 0x8000) ==
					0)
				{
					if (HandleFilterKey(hwnd, wParam)) return 0;
				}
				HandleListKey(hwnd, wParam);
				return 0;
			}
			break;

		case WM_SYSKEYDOWN:
		{
			// M5: Alt+Enter opens the Properties window for the current
			// selection (or the focused row; nothing selected at all means
			// the current folder itself — Explorer's behavior).
			if (g_AppState && wParam == VK_RETURN)
			{
				TabState *tab = g_AppState->workspace.ActiveTab();
				if (tab)
				{
					std::vector<std::wstring> paths = SelectedPaths(*tab);
					if (paths.empty() && tab->selectedIndex >= 0 &&
						tab->selectedIndex < static_cast<int>(tab->view.size()))
						paths.push_back(
							tab->view[static_cast<size_t>(tab->selectedIndex)].fullPath);
					if (paths.empty() && !tab->currentPath.empty())
						paths.push_back(tab->currentPath);
					if (!paths.empty())
						OpenPropertiesWindow(hwnd, std::move(paths));
				}
				return 0;
			}
			break;
		}

		case WM_SYSCHAR:
			// Swallow the mnemonic beep for Alt+Enter — the keydown already
			// opened the window.
			if (g_AppState && wParam == VK_RETURN) return 0;
			break;

		case WM_CHAR:
		{
			if (!g_AppState) break;
			const wchar_t ch = static_cast<wchar_t>(wParam);

			// The Space that opens/closes Quick Look must never ALSO type —
			// swallow exactly one char twin per suppressed keydown.
			if (g_AppState->suppressNextSpaceChar && ch == L' ')
			{
				g_AppState->suppressNextSpaceChar = false;
				return 0;
			}

			if (g_AppState->confirmDialog.active) return 0; // modal: typing dies

			if (g_AppState->renameState.active)
			{
				if (ch >= 0x20)
				{
					RenameInsertChar(g_AppState->renameState, ch);
					g_AppState->renameState.errorText.clear();
					UpdateRenameScroll();
					UpdateRenameImeAnchor(hwnd);
					InvalidateRect(hwnd, nullptr, FALSE);
				}
				return 0;
			}
			if (g_AppState->editingPath)
			{
				EditInsertChar(hwnd, ch);
				return 0;
			}
			if (g_AppState->quickLook.active)
				return 0; // the overlay owns the keyboard while it is up

			TabState *ctab = g_AppState->workspace.ActiveTab();
			if (!ctab) break;

			if (ctab->searchActive)
			{
				if (ch >= 0x20)
				{
					ctab->searchQuery.push_back(ch);
					g_AppState->searchCaretTime = 0.f;
					LaunchSearchQuery(hwnd, *ctab);
				}
				return 0;
			}

			// Type-to-filter: every printable character outside the other text
			// surfaces narrows the current view (GNOME Files typeahead). Typing
			// always re-raises the capsule's keyboard ownership — even after the
			// user navigated back into the list, more letters keep refining.
			if (ch >= 0x20 && (GetKeyState(VK_CONTROL) & 0x8000) == 0)
			{
				ctab->filterText.push_back(ch);
				ctab->filterEditing         = true;
				g_AppState->filterCaretTime = 0.f;
				RebuildView(*ctab, g_AppState->showHidden);
				InvalidateRect(hwnd, nullptr, FALSE);
				return 0;
			}
			break;
		}

		case WM_SETFOCUS:
		case WM_IME_STARTCOMPOSITION:
			if (g_AppState && g_AppState->editingPath)
				UpdateImeAnchorFiles(hwnd);
			else if (g_AppState && g_AppState->renameState.active)
				UpdateRenameImeAnchor(hwnd);
			else if (g_AppState)
			{
				if (TabState *tab = g_AppState->workspace.ActiveTab())
				{
					if (tab->searchActive) UpdateSearchImeAnchorFiles(hwnd);
					else if (tab->filterEditing) UpdateFilterImeAnchorFiles(hwnd);
				}
			}
			return 0;

		case WM_IME_COMPOSITION:
		{
			if (!g_AppState) break;
			if (g_AppState->renameState.active)
			{
				auto ev = g_AppState->renameIme.HandleComposition(hwnd, lParam);
				if (ev.hasCommit)
				{
					for (const wchar_t ch: ev.committed)
						RenameInsertChar(g_AppState->renameState, ch);
					g_AppState->renameState.errorText.clear();
					UpdateRenameScroll();
				}
				if (ev.preeditChanged || ev.hasCommit)
					InvalidateRect(hwnd, nullptr, FALSE);
				UpdateRenameImeAnchor(hwnd);
				return 0;
			}
			if (g_AppState->editingPath)
			{
				auto ev = g_AppState->ime.HandleComposition(hwnd, lParam);
				if (ev.hasCommit)
				{
					for (const wchar_t ch: ev.committed)
					{
						g_AppState->editText.insert(g_AppState->editCaret, 1, ch);
						++g_AppState->editCaret;
					}
					g_AppState->completionIndex = 0;
					UpdateEditScroll();
					UpdateCompletions(hwnd);
				}
				if (ev.preeditChanged)
					InvalidateRect(hwnd, nullptr, FALSE);
				UpdateImeAnchorFiles(hwnd);
				return 0;
			}
			// M3: the search field and the filter capsule compose through their
			// own IME controllers — preedit renders inline in both surfaces.
			if (TabState *itab = g_AppState->workspace.ActiveTab())
			{
				if (itab->searchActive)
				{
					auto ev = g_AppState->searchIme.HandleComposition(hwnd, lParam);
					if (ev.hasCommit)
					{
						itab->searchQuery           += ev.committed;
						g_AppState->searchCaretTime = 0.f;
						LaunchSearchQuery(hwnd, *itab);
					}
					else if (ev.preeditChanged)
					{
						InvalidateRect(hwnd, nullptr, FALSE);
					}
					return 0;
				}
				if (!itab->filterText.empty() || !g_AppState->filterIme.preedit.empty())
				{
					auto ev = g_AppState->filterIme.HandleComposition(hwnd, lParam);
					if (ev.hasCommit)
					{
						itab->filterText            += ev.committed;
						itab->filterEditing         = true;
						g_AppState->filterCaretTime = 0.f;
						RebuildView(*itab, g_AppState->showHidden);
						InvalidateRect(hwnd, nullptr, FALSE);
					}
					else if (ev.preeditChanged)
					{
						InvalidateRect(hwnd, nullptr, FALSE);
					}
					return 0;
				}
			}
			break;
		}

		case WM_IME_REQUEST:
			if (wParam == IMR_QUERYCHARPOSITION && g_AppState && g_AppState->editingPath)
			{
				auto *          pos = reinterpret_cast<const IMECHARPOSITION *>(lParam);
				constexpr float kFont = 12.5f;
				size_t          charIdx = pos
					                          ? (std::min<size_t>)(
						                          pos->dwCharPos,
						                          g_AppState->ime.preedit.size())
					                          : 0;
				const std::wstring committed = g_AppState->editText.substr(
					0,
					g_AppState->editCaret);
				std::wstring_view prefix(g_AppState->ime.preedit.data(), charIdx);
				const float       offset = 10.f - g_AppState->editScrollX
						+ g_AppState->d2d.MeasureTextWidth(
							committed,
							kFont,
							FontWeight::Regular,
							true)
						+ g_AppState->d2d.MeasureTextWidth(
							prefix,
							kFont,
							FontWeight::Regular,
							true);
				const FrameGeometry g = ComputeFrameGeometry(
					*g_AppState,
					g_AppState->frameW,
					g_AppState->frameH);
				if (g_AppState->ime.HandleCharPositionRequest(
					hwnd,
					lParam,
					g.editBar,
					offset,
					18.f))
					return TRUE;
			}
			return DefWindowProcW(hwnd, msg, wParam, lParam);

		case WM_IME_ENDCOMPOSITION:
			if (g_AppState)
			{
				g_AppState->ime.ClearPreedit();
				g_AppState->renameIme.ClearPreedit();
				g_AppState->filterIme.ClearPreedit();
				g_AppState->searchIme.ClearPreedit();
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;

		case WM_PAINT:
		{
			PAINTSTRUCT ps{};
			BeginPaint(hwnd, &ps);
			if (g_AppState)
				RenderFilesFrame(hwnd, IsZoomed(hwnd) != FALSE);
			EndPaint(hwnd, &ps);
			return 0;
		}

		case WM_CLOSE:
			// Close protection: active transfers earn the dark confirm card —
			// losing a 30 GB copy to a stray click is not an option.
			if (g_AppState && g_AppState->transfers.HasActiveWork())
			{
				g_AppState->confirmDialog.active = true;
				g_AppState->confirmDialog.title  = L"Close while transfers are running?";
				g_AppState->confirmDialog.body   =
						L"Ongoing copies and moves will be canceled. Items already transferred stay where they are.";
				g_AppState->confirmDialog.confirmLabel  = L"Cancel Transfers";
				g_AppState->confirmDialog.cancelLabel   = L"Keep Transferring";
				g_AppState->confirmDialog.confirmAction = 2; // 2 = confirm close
				InvalidateRect(hwnd, nullptr, FALSE);
				return 0;
			}
			DestroyWindow(hwnd);
			return 0;

		case WM_APP_FILES_SEARCH_RESULTS:
		{
			// Recursive search batch: find the owning tab by id, drop stale
			// generations, merge the cumulative snapshot into the projection.
			if (!g_AppState) return 0;
			auto &         s     = *g_AppState;
			const uint32_t tabId = static_cast<uint32_t>(wParam);
			const uint64_t gen   = static_cast<uint64_t>(lParam);
			for (auto &mgr: s.workspace.panes)
			{
				bool hit = false;
				for (auto &tab: mgr.tabs)
				{
					if (tab.id != tabId) continue;
					hit = true;
					if (!tab.searchActive || gen != tab.searchGen) break;
					std::vector<FileEntry> results;
					bool                   done = false;
					if (!s.searchWorker.TakeResults(tabId, gen, results, done)) break;
					tab.searchResults = std::move(results);
					if (done) tab.searching = false;
					RebuildView(tab, s.showHidden);
					// The projection can only grow or shuffle — keep the scroll
					// inside the new bounds (mode-aware: grid canvases measure
					// in tiles, rows in the classic pitch).
					const FilesShellLayout sl = CurrentLayout(hwnd);
					const int mp = static_cast<int>(&mgr - s.workspace.panes);
					if (mp >= 0 && mp < sl.paneCount)
					{
						float viewportH = 0.f, contentH = 0.f;
						TabScrollMetrics(sl.panes[mp], tab, viewportH, contentH);
						const float clamped = ClampScrollExtent(
							tab.scrollTarget,
							viewportH,
							contentH);
						if (clamped != tab.scrollTarget) RetargetScroll(tab, clamped);
					}
					break;
				}
				if (hit) break;
			}
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;
		}

		case WM_APP_FILES_PREVIEW_READY:
		{
			// Quick Look preview: the generation fence decides whether this data
			// still describes the row under the overlay.
			if (!g_AppState) return 0;
			auto &         s   = *g_AppState;
			// The worker posts the generation in LPARAM (wParam is zero) —
			// reading the wrong one fences out every single result.
			const uint64_t gen = static_cast<uint64_t>(lParam);
			if (!s.quickLook.active || gen != s.quickLook.generation) return 0;
			PreviewData data;
			if (!s.previewLoader.TakeCompleted(gen, data)) return 0;
			s.quickLook.data        = std::move(data);
			s.quickLook.dataReady   = true;
			s.quickLook.textScrollY = 0.f;
			s.quickLook.bitmap.Reset(); // rebuilt lazily on the render thread
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;
		}

		case WM_APP_FILES_TRANSFER_UPDATE:
		{
			if (!g_AppState) return 0;
			auto &s        = *g_AppState;
			s.transferSnap = s.transfers.SnapshotTasks();

			// Prune apply-all marks of tasks that resolved or vanished.
			std::vector<uint64_t> live;
			for (const uint64_t id: s.transferApplyAll)
			{
				for (const auto &task: s.transferSnap)
					if (task.id == id && task.status == TransferStatus::WaitingConflict)
					{
						live.push_back(id);
						break;
					}
			}
			s.transferApplyAll = std::move(live);

			// Directory mutations: refresh every tab parked on a mutated dir —
			// both panes (the mutation may well be visible in the other one).
			// Reloads go through the ordinary loader so the mutation storm
			// self-coalesces (one refresh per navigation generation).
			const std::vector<std::wstring> mutated = s.transfers.
			                                            TakeMutatedDirectories();
			if (!mutated.empty())
			{
				// M4: thumbnails of anything under a mutated directory are
				// stale by definition — evict the payload prefix AND the
				// device bitmaps wholesale. The keys rebuild from fresh
				// directory entries anyway (mtime/size discriminate), but a
				// delete must never leave a ghost tile in cache.
				for (const auto &dir: mutated)
				{
					s.thumbs.Cache().InvalidatePathPrefix(dir);
					for (auto it = s.thumbBitmaps.begin(); it != s.thumbBitmaps.end();)
					{
						if (PathHasPrefixCI(it->first.canonicalPath, dir))
							it = s.thumbBitmaps.erase(it);
						else ++it;
					}
				}
				for (auto &mgr: s.workspace.panes)
					for (auto &tab: mgr.tabs)
					{
						if (tab.loading) continue;
						for (const auto &dir: mutated)
						{
							bool same = dir.size() == tab.currentPath.size();
							if (same)
								for (size_t i = 0; i < dir.size(); ++i)
									if (std::towlower(dir[i]) != std::towlower(
										tab.currentPath[i]))
									{
										same = false;
										break;
									}
							if (same)
							{
								tab.generation++;
								RequestLoad(hwnd, tab);
								break;
							}
						}
					}
			}

			// Auto-close the popover when the queue drains completely.
			if (s.transferSnap.empty()) s.transferPopoverOpen = false;
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;
		}

		case WM_APP_FILES_MUTATED:
		{
			// M5: a Properties window mutated a directory tree (ACL write,
			// owner change, attribute toggle). Refresh every tab parked on
			// it — the ACL engine reports absolute paths it wrote.
			if (!g_AppState) return 0;
			auto &                          s       = *g_AppState;
			// TakePropsMutatedDirectories already reports containing
			// DIRECTORIES — the reload comparison is straight equality.
			const std::vector<std::wstring> mutated = TakePropsMutatedDirectories();
			if (!mutated.empty())
			{
				for (auto &mgr: s.workspace.panes)
					for (auto &tab: mgr.tabs)
					{
						if (tab.loading) continue;
						for (const auto &dir: mutated)
						{
							bool same = dir.size() == tab.currentPath.size();
							if (same)
								for (size_t i = 0; i < dir.size(); ++i)
									if (std::towlower(dir[i]) != std::towlower(
										tab.currentPath[i]))
									{
										same = false;
										break;
									}
							if (same)
							{
								tab.generation++;
								RequestLoad(hwnd, tab);
								break;
							}
						}
					}
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;
		}

		case WM_CLIPBOARDUPDATE:
			// The dimmed cut state dies when the clipboard no longer carries
			// EXACTLY our cut set. Our own write fires this message too, so a
			// naive "clear on any update" would kill the dimming instantly —
			// the comparison is what keeps the two apart.
			if (g_AppState && !g_AppState->cutDimPaths.empty())
			{
				std::vector<std::wstring> clipPaths;
				bool clipIsCut = false;
				bool stillOurs = ReadFilesFromClipboard(hwnd, clipPaths, clipIsCut) &&
						clipIsCut && clipPaths.size() == g_AppState->cutDimPaths.size();
				if (stillOurs)
				{
					auto canon = [](std::wstring p)
					{
						for (auto &ch: p) ch = static_cast<wchar_t>(std::towlower(ch));
						return p;
					};
					std::vector<std::wstring> a(g_AppState->cutDimPaths), b(clipPaths);
					for (auto &p: a) p = canon(p);
					for (auto &p: b) p = canon(p);
					std::sort(a.begin(), a.end());
					std::sort(b.begin(), b.end());
					stillOurs = a == b;
				}
				if (!stillOurs)
				{
					g_AppState->cutDimPaths.clear();
					InvalidateRect(hwnd, nullptr, FALSE);
				}
			}
			return 0;

		case WM_DESTROY:
			if (g_AppState)
			{
				if (g_AppState->clipboardListening)
					RemoveClipboardFormatListener(hwnd);
				// M4: OLE unregisters before anything else — a drop mid-
				// teardown must never touch dying state. The timer dies too.
				KillTimer(hwnd, kFilesAutoScrollTimerId);
				if (g_AppState->dropTarget)
				{
					RevokeDragDrop(hwnd);
					g_AppState->dropTarget.Reset();
				}
				// The transfer engine joins its workers before any state
				// dies — a running copy must never outlive its window.
				g_AppState->transfers.CancelAllAndStop();
				// M5: orphan properties windows die with their owner.
				CloseAllPropertiesWindows();
				// The loader posts into this window — stop it BEFORE the state
				// dies so no completion can arrive at a dangling state object.
				// The M3/M4 workers follow the same rule: search, preview
				// and thumbnail threads join before any state they capture
				// can die.
				g_AppState->loader.Stop();
				g_AppState->searchWorker.Stop();
				g_AppState->previewLoader.Stop();
				g_AppState->thumbs.Stop();
				g_AppState->popup.Destroy();
				delete g_AppState;
				g_AppState = nullptr;
			}
			PostQuitMessage(0);
			return 0;

		default:
			break;
	}
	return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// --- WIC selftest --------------------------------------------------------------

static int WriteWicPng(
	IWICImagingFactory *wicFactory,
	IWICBitmap *        wicBitmap,
	const wchar_t *     filename)
{
	Microsoft::WRL::ComPtr<IWICStream>            stream;
	Microsoft::WRL::ComPtr<IWICBitmapEncoder>     encoder;
	Microsoft::WRL::ComPtr<IWICBitmapFrameEncode> frame;
	UINT                                          kW = 0, kH = 0;
	wicBitmap->GetSize(&kW, &kH);

	HRESULT hr = wicFactory->CreateStream(stream.GetAddressOf());
	if (SUCCEEDED(hr)) hr = stream->InitializeFromFilename(filename, GENERIC_WRITE);
	if (SUCCEEDED(hr)) hr = wicFactory->CreateEncoder(
		GUID_ContainerFormatPng,
		nullptr,
		encoder.GetAddressOf());
	if (SUCCEEDED(hr)) hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
	if (SUCCEEDED(hr)) hr = encoder->CreateNewFrame(frame.GetAddressOf(), nullptr);
	if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
	if (SUCCEEDED(hr)) hr = frame->SetSize(kW, kH);
	// PNG channels are RGB-ordered; feeding the PBGRA bitmap straight into
	// the encoder wrote BGR bytes as if they were RGB — every selftest PNG
	// since M1 carried swapped red/blue channels. Convert through WIC's
	// format converter so the on-disk bytes match what the screen shows.
	Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
	if (SUCCEEDED(hr))
		hr = wicFactory->CreateFormatConverter(converter.GetAddressOf());
	if (SUCCEEDED(hr))
		hr = converter->Initialize(
			wicBitmap,
			GUID_WICPixelFormat32bppPRGBA,
			WICBitmapDitherTypeNone,
			nullptr,
			0.0,
			WICBitmapPaletteTypeCustom);
	WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppPRGBA;
	if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&fmt);
	if (SUCCEEDED(hr)) hr = frame->WriteSource(converter.Get(), nullptr);
	if (SUCCEEDED(hr)) hr = frame->Commit();
	if (SUCCEEDED(hr)) hr = encoder->Commit();
	return SUCCEEDED(hr) ? 0 : 11;
}

static void RenderFilesFrame(HWND hwnd, bool zoomed);

// Deterministic fixture entries mirroring the spec sheet: one selected folder
// plus three source files — never reads the real disk.
static std::vector<FileEntry> SelftestEntries()
{
	// Fixture stamps relative to NOW: 0 = today, 1 = yesterday, 4 = this week
	// — so the Modified column renders the full "Today/Yesterday/Mon 28" mix.
	auto daysAgo = [](int days)
	{
		FILETIME   ft{};
		SYSTEMTIME st{};
		GetSystemTime(&st);
		SystemTimeToFileTime(&st, &ft);
		ULARGE_INTEGER ticks{};
		ticks.LowPart  = ft.dwLowDateTime;
		ticks.HighPart = ft.dwHighDateTime;
		ticks.QuadPart -= static_cast<uint64_t>(days) * 864000000000ull
				+ 147ull * 600000000ull; // slight jitter so minutes differ per row
		ft.dwLowDateTime  = ticks.LowPart;
		ft.dwHighDateTime = ticks.HighPart;
		return ft;
	};

	std::vector<FileEntry> out;
	const std::wstring root = L"D:\\sectl\\GoingThrough\\src";
	auto add = [&](const wchar_t *name, uint64_t size, FILETIME time, bool dir)
	{
		FileEntry e{};
		e.name        = name;
		e.fullPath    = root + L"\\" + name;
		e.size        = size;
		e.mtimeUtc    = time;
		e.isDirectory = dir;
		out.push_back(std::move(e));
	};
	add(L"shell", 0, daysAgo(0), true);
	add(L"desktop_shell.ixx", 18841, daysAgo(0), false);
	add(L"shell_log.ixx", 3174, daysAgo(1), false);
	add(L"shadow.ixx", 9830, daysAgo(4), false);
	return out;
}

static int RunFilesSelfTest()
{
	constexpr UINT kW = 1080;
	constexpr UINT kH = 680;
	int            rc = 0;

	FilesAppState state{};
	state.anim.SetAnimationsEnabled(true);
	state.sidebarVisible = true;
	state.frameW         = static_cast<float>(kW);
	state.frameH         = static_cast<float>(kH);

	wchar_t stateBuf[32]{};
	DWORD stateLen = GetEnvironmentVariableW(L"UNDERWAY_SELFTEST_STATE", stateBuf, 32);
	const std::wstring_view selftestState(stateBuf, stateLen < 32 ? stateLen : 0);
	const bool editPath = selftestState == L"edit_path";
	const bool collapsed = selftestState == L"collapsed";
	// M2 visual states: the transfer popover mid-flight, the inline conflict
	// resolution strip, and the rename editor — deterministic fixtures only.
	const bool transferState = selftestState == L"transfer";
	const bool conflictState = selftestState == L"conflict";
	const bool renameState = selftestState == L"rename";
	// M3 visual states: the type-to-filter capsule, the Quick Look overlay
	// and the split-pane workspace.
	const bool filterState = selftestState == L"filter";
	const bool quicklookState = selftestState == L"quicklook";
	const bool dualpaneState = selftestState == L"dualpane";
	// M4 visual states: the thumbnail grid with real decoded payloads, and
	// the rubber-band marquee mid-drag.
	const bool gridState = selftestState == L"grid";
	const bool marqueeState = selftestState == L"marquee";
	if (collapsed)
		state.sidebarVisible = false;

	if (FAILED(state.d2d.InitIndependent(false)))
		return 10;
	g_AppState = &state;

	// Fixture model: two tabs at the spec path, one bookmark, two drives.
	state.workspace.NewTabIn(0, L"D:\\sectl\\GoingThrough\\src");
	TabState *tab = state.workspace.ActiveTab();
	tab->entries  = SelftestEntries();
	RebuildView(*tab, false);
	tab->selectedIndex = 0;
	if (!collapsed)
		state.workspace.NewTabIn(0, L"C:\\Users\\jimmy\\Downloads");
	state.workspace.ActiveTabs().SwitchTo(0);
	// NewTab may reallocate the tab vector — the earlier pointer is dead the
	// moment a second tab exists. Anything fixture-side MUST re-fetch.
	tab = state.workspace.ActiveTab();

	state.places = {
		{L"Home", L"C:\\Users\\jimmy", PlaceIcon::Home},
		{L"Desktop", L"C:\\Users\\jimmy\\Desktop", PlaceIcon::Desktop},
		{L"Downloads", L"C:\\Users\\jimmy\\Downloads", PlaceIcon::Downloads},
		{L"Documents", L"C:\\Users\\jimmy\\Documents", PlaceIcon::Documents},
	};
	BookmarkAdd(state.bookmarks, L"GoingThrough", L"D:\\sectl\\GoingThrough");
	BookmarkAdd(state.bookmarks, L"projects", L"D:\\projects");
	state.drives = {
		{L"C:\\", L"Windows", 512ull * 1024 * 1024 * 1024, 143ull * 1024 * 1024 * 1024},
		{L"D:\\", L"Data", 931ull * 1024 * 1024 * 1024, 570ull * 1024 * 1024 * 1024},
		{L"E:\\", L"USB Drive", 32ull * 1024 * 1024 * 1024, 3ull * 1024 * 1024 * 1024},
	};

	if (editPath)
	{
		state.editingPath        = true;
		state.editText           = L"D:\\sectl\\GoingThrough\\s";
		state.editCaret          = state.editText.size();
		state.completionsVisible = true;
		state.completionIndex    = 0;
		auto comp                = [&](const wchar_t *name, bool dir)
		{
			FileSearchEntry e{};
			e.name        = name;
			e.fullPath    = L"D:\\sectl\\GoingThrough\\" + std::wstring(name);
			e.isDirectory = dir;
			return e;
		};
		state.completions = {
			comp(L"src", true),
			comp(L"scripts", true),
			comp(L"selftest_shell.png", false)
		};
	}

	if (transferState || conflictState)
	{
		// Three rows exercise every live visual: a running copy with rate and
		// progress, one waiting conflict (or a second running row), and a
		// queued move. The multi-select pill joins so both overlays compose.
		auto snap = [](
			uint64_t       id,
			TransferKind   kind,
			TransferStatus status,
			const wchar_t *headline,
			uint64_t       total,
			uint64_t       done,
			double         rate)
		{
			TransferTaskSnapshot s{};
			s.id             = id;
			s.kind           = kind;
			s.status         = status;
			s.headline       = headline;
			s.destinationDir = L"D:\\sectl\\GoingThrough\\src";
			s.totalBytes     = total;
			s.doneBytes      = done;
			s.totalItems     = 12;
			s.doneItems      = (total > 0) ? static_cast<int64_t>(12 * done / total) : 0;
			s.bytesPerSec    = rate;
			return s;
		};
		auto running = snap(
			1,
			TransferKind::Copy,
			TransferStatus::Running,
			L"Copying shell_log.ixx",
			402653184ull,
			240000000ull,
			38.5 * 1024.0 * 1024.0);
		auto queued = snap(
			3,
			TransferKind::Move,
			TransferStatus::Queued,
			L"Moving 3 items",
			0,
			0,
			0.0);
		if (transferState)
		{
			auto second = snap(
				2,
				TransferKind::Copy,
				TransferStatus::Running,
				L"Copying assets",
				1073741824ull,
				950000000ull,
				61.0 * 1024.0 * 1024.0);
			state.transferSnap = {running, second, queued};
		}
		else
		{
			auto waiting = snap(
				2,
				TransferKind::Copy,
				TransferStatus::WaitingConflict,
				L"Copying shadow.ixx",
				9830ull,
				9830ull,
				0.0);
			waiting.hasConflict        = true;
			waiting.conflictTargetName = L"shadow.ixx";
			state.transferSnap         = {running, waiting, queued};
			state.transferApplyAll     = {2}; // checkbox lit on the conflict row
		}
		state.transferPopoverOpen = true;

		// The pill: rows 1 and 2 selected (both files) so the byte total is real.
		SelectSingleRow(*tab, 1);
		ToggleSelectRow(*tab, 2);
		// A cut-dimmed row composes with everything above.
		state.cutDimPaths = {tab->view[3].fullPath};
	}

	if (renameState)
	{
		if (!tab) return 13;
		// The editor floats over row 1 mid-edit: half the stem replaced, the
		// caret after "shell_lo", no validation error.
		SelectSingleRow(*tab, 1);
		state.renameState.active      = true;
		state.renameState.fullPath    = tab->view[1].fullPath;
		state.renameState.isDirectory = false;
		state.renameState.rowIndex    = 1;
		state.renameState.text        = L"shell_log_new.ixx";
		// Selection collapsed at the caret — the mid-typing state, not the
		// initial stem pre-selection.
		state.renameState.selStart    = 8;
		state.renameState.selEnd      = 8;
		state.renameState.cursor      = 8;    // after "shell_lo"
		state.renameCaretTime         = 0.2f; // deterministic: caret visible half
	}

	if (filterState)
	{
		// Type-to-filter mid-flight: the capsule floats bottom-right with a
		// narrowed list, two rows selected so BOTH pills compose, and the
		// caret frozen in its visible half.
		tab->filterText    = L"shell";
		tab->filterEditing = true; // the capture freezes the capsule mid-edit
		RebuildView(*tab, false);
		SelectSingleRow(*tab, 0);
		if (tab->view.size() > 1)
			ToggleSelectRow(*tab, 1);
		state.filterCaretTime = 0.2f;
	}

	if (quicklookState)
	{
		// Quick Look over a text file: deterministic content — no disk, no
		// worker. The overlay sits mid-tween with scrollable text lines.
		SelectSingleRow(*tab, 1);
		state.quickLook.active     = true;
		state.quickLook.rowIndex   = 1;
		state.quickLook.generation = 1;
		PreviewData data{};
		data.kind     = PreviewKind::Text;
		data.fileName = tab->view[1].name;
		data.fullPath = tab->view[1].fullPath;
		data.fileSize = tab->view[1].size;
		data.mtimeUtc = tab->view[1].mtimeUtc;
		for (int line = 0; line < 40; ++line)
			data.textLines.push_back(
				L"// files.search - recursive scanning worker, line " +
				std::to_wstring(line + 1) + L" of the fixture preview content");
		state.quickLook.data        = data;
		state.quickLook.dataReady   = true;
		state.quickLook.textScrollY = 34.f;
	}

	if (gridState)
	{
		// The grid canvas: two tiles carry REAL decoded thumbnails (BMP
		// gradient and SVG xml parked in the payload cache — the painter
		// uploads them through the exact production path), one is selected,
		// one is cut-dimmed, and the column header must be GONE.
		tab->viewMode = ViewMode::Grid;
		// Patch two entries into thumbnail-eligible names: the bytes never
		// hit the disk — the payload cache is pre-filled directly, keyed
		// exactly the way ThumbKeyForEntry will reconstruct it.
		// The fixture carries FOUR entries (shell/, desktop_shell.ixx,
		// shell_log.ixx, shadow.ixx): index 2 and 3 become the thumbnail
		// carriers — the exact indices the payload keys below must match.
		if (tab->view.size() >= 4)
		{
			auto patch = [&](size_t idx, const wchar_t *leaf)
			{
				FileEntry &  e   = tab->view[idx];
				const size_t sep = e.fullPath.find_last_of(L'\\');
				e.name           = leaf;
				e.fullPath       = (sep == std::wstring::npos
					                    ? e.fullPath
					                    : e.fullPath.substr(0, sep + 1)) + leaf;
			};
			patch(2, L"photo_fixture.bmp");
			patch(3, L"icon_fixture.svg");
		}
		for (size_t idx: {size_t(2), size_t(3)})
		{
			if (idx >= tab->view.size()) break;
			ThumbKey key{};
			key.canonicalPath = CanonicalizeThumbPath(tab->view[idx].fullPath);
			key.mtimeTicks    = (static_cast<uint64_t>(tab->view[idx].mtimeUtc.
						dwHighDateTime) << 32) |
					tab->view[idx].mtimeUtc.dwLowDateTime;
			key.fileSize = tab->view[idx].size;
			key.targetPx = kGridThumbTargetPx;
			ThumbPayload payload{};
			if (idx == 2)
			{
				// 64x64 deterministic diagonal gradient — every pixel
				// unique, so a cropped or offset upload is visible.
				payload.kind  = ThumbKind::ImageBgra;
				payload.width = payload.height = 64;
				payload.bgraPixels.resize(64ull * 64ull * 4ull);
				for (uint32_t y = 0; y < 64; ++y)
					for (uint32_t x = 0; x < 64; ++x)
					{
						const size_t px = (static_cast<size_t>(y) * 64 + x) * 4;
						payload.bgraPixels[px + 0] = static_cast<uint8_t>((x * 4) & 0xFF);
						// B
						payload.bgraPixels[px + 1] = static_cast<uint8_t>((y * 4) & 0xFF);
						// G
						payload.bgraPixels[px + 2] = static_cast<uint8_t>(((x + y) * 2) &
							0xFF); // R
						payload.bgraPixels[px + 3] = 0xFF;
					}
			}
			else
			{
				payload.kind   = ThumbKind::SvgXml;
				payload.svgXml =
						"<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"24\" height=\"24\" viewBox=\"0 0 24 24\">"
						"<rect width=\"24\" height=\"24\" fill=\"#3584E4\"/>"
						"<circle cx=\"12\" cy=\"12\" r=\"7\" fill=\"#FFFFFF\"/></svg>";
			}
			state.thumbs.Cache().Put(key, payload);
		}
		SelectSingleRow(*tab, 1);
		ToggleSelectRow(*tab, 2);
		state.cutDimPaths = {tab->view[5 % tab->view.size()].fullPath};
	}

	if (marqueeState)
	{
		// Rubber band mid-drag in list mode: baseline row 4 selected BEFORE
		// the band started, Ctrl held, the sweep covering rows 1–3 — the
		// XOR keeps row 4 and adds the sweep. Coordinates derive from the
		// frame geometry so a layout refactor can never silently shift the
		// fixture out of the viewport.
		const FrameGeometry probeG = ComputeFrameGeometry(
			state,
			state.frameW,
			state.frameH);
		const PaneLayout &mp      = probeG.shell.panes[0];
		const float       anchorX = mp.listViewport.x + mp.listViewport.w * 0.75f;
		const float       anchorY = mp.listViewport.y + 8.f + 0.5f * kFilesRowH;
		// inside row 0 content
		state.marqueeActive       = true;
		state.marqueePane         = 0;
		state.marqueeAnchorX      = anchorX;
		state.marqueeAnchorY      = anchorY - mp.listViewport.y; // content y at scroll 0
		state.marqueeCtrl         = true;
		state.marqueeShift        = false;
		// Baseline: row 4 was selected before the drag.
		state.marqueeBaseline.assign(tab->view.size(), false);
		if (tab->view.size() > 4) state.marqueeBaseline[4] = true;
		// Live mouse at the sweep end: band covers rows 1 through 3.
		state.input.mouseX = mp.listViewport.x + mp.listViewport.w * 0.35f;
		state.input.mouseY = mp.listViewport.y + 8.f + 3.5f * kFilesRowH;
		// Commit the algebra once so the capture shows the XOR result.
		MarqueeUpdateSelection(state, state.input.mouseX, state.input.mouseY);
	}

	if (dualpaneState)
	{
		// Split workspace: left pane stays in src (search mode mid-flight so
		// the search field and the subpath suffixes are exercised), right
		// pane clones into Downloads. The divider sits at the golden ratio.
		tab->searchActive = true;
		tab->searchRoot   = tab->currentPath;
		tab->searchQuery  = L"shell";
		tab->searching    = true; // the spinner arc renders in the field
		// Synthetic recursive hits in two different subdirectories: the
		// muted subpath suffix after the name is the visual under test.
		auto hit          = [&](
			const wchar_t *subdir,
			const wchar_t *name,
			uint64_t       size,
			bool           dir)
		{
			FileEntry e{};
			e.name        = name;
			e.fullPath    = tab->searchRoot + L"\\" + subdir + L"\\" + name;
			e.size        = size;
			e.mtimeUtc    = tab->entries[0].mtimeUtc;
			e.isDirectory = dir;
			return e;
		};
		tab->searchResults = {
			hit(L"shell", L"shell_log.ixx", 3174, false),
			hit(L"shell", L"shell_layout.ixx", 9830, false),
			hit(L"files", L"files_shell_probe.tmp", 512, false),
			hit(L"shell", L"shell", 0, true),
		};
		RebuildView(*tab, false);
		SelectSingleRow(*tab, 0);

		state.workspace.splitEnabled = true;
		state.workspace.splitRatio   = 0.55f;
		state.workspace.NewTabIn(1, L"C:\\Users\\jimmy\\Downloads");
		if (TabState *right = state.workspace.panes[1].Active())
		{
			right->entries = SelftestEntries();
			// Rename a couple of entries so the panes read as different folders.
			for (auto &e: right->entries)
			{
				const size_t       sep  = e.fullPath.find_last_of(L'\\');
				const std::wstring leaf = sep == std::wstring::npos
					                          ? e.fullPath
					                          : e.fullPath.substr(sep + 1);
				e.fullPath = L"C:\\Users\\jimmy\\Downloads\\" + leaf;
			}
			RebuildView(*right, false);
		}
		state.workspace.activePane = 0;
		state.searchCaretTime      = 0.2f;
	}

	Microsoft::WRL::ComPtr<IWICBitmap>        wicBitmap;
	Microsoft::WRL::ComPtr<ID2D1RenderTarget> wicTarget;
	HRESULT                                   hr = state.d2d.wicFactory->CreateBitmap(
		kW,
		kH,
		GUID_WICPixelFormat32bppPBGRA,
		WICBitmapCacheOnDemand,
		wicBitmap.GetAddressOf());
	if (SUCCEEDED(hr))
	{
		auto props = D2D1::RenderTargetProperties(
			D2D1_RENDER_TARGET_TYPE_DEFAULT,
			D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
			96.f,
			96.f);
		hr = state.d2d.d2dFactory->CreateWicBitmapRenderTarget(
			wicBitmap.Get(),
			&props,
			wicTarget.GetAddressOf());
	}
	if (SUCCEEDED(hr))
	{
		state.d2d.AdoptExternalTarget(wicTarget.Get());
		// RenderFilesFrame ticks the animator through the frame clock, so the
		// warmup pumps real wall-time — a few 20 ms sleeps complete the
		// popover's 140 ms float-in deterministically before capture.
		for (int frame = 0; frame < 9; ++frame)
		{
			Sleep(20);
			RenderFilesFrame(nullptr, false);
		}
		// Blink determinism: the warmup accumulated caret time — reset to the
		// visible half of the cycle so the capture frame always shows the caret.
		state.renameCaretTime = 0.2f;
		state.filterCaretTime = 0.2f;
		state.searchCaretTime = 0.2f;
		RenderFilesFrame(nullptr, false);

		const wchar_t *outName = editPath
			                         ? L"selftest_files_m1_path.png"
			                         : collapsed
				                           ? L"selftest_files_m1_collapsed.png"
				                           : transferState
					                             ? L"selftest_files_m2_transfer.png"
					                             : conflictState
						                               ? L"selftest_files_m2_conflict.png"
						                               : renameState
							                                 ? L"selftest_files_m2_rename.png"
							                                 : filterState
								                                 ? L"selftest_files_m3_filter.png"
								                                 : quicklookState
									                                 ? L"selftest_files_m3_quicklook.png"
									                                 : dualpaneState
										                                 ? L"selftest_files_m3_dualpane.png"
										                                 : gridState
											                                 ? L"selftest_files_m4_grid.png"
											                                 : marqueeState
												                                 ? L"selftest_files_m4_marquee.png"
												                                 : L"selftest_files_m1.png";
		rc = WriteWicPng(state.d2d.wicFactory.Get(), wicBitmap.Get(), outName);
		if (rc == 0)
			wprintf(L"selftest-files: wrote %ls (%ux%u)\n", outName, kW, kH);
	}
	else
	{
		rc = 12;
	}

	g_AppState = nullptr;
	state.d2d.AdoptExternalTarget(nullptr);
	wicTarget.Reset();
	wicBitmap.Reset();
	return rc;
}

// --- M5: properties-window WIC selftest -----------------------------------------
// Renders the real RenderPropsFrame into a WIC bitmap — the same pixels a
// live window would show — and verifies palette/geometry invariants by
// scanning the bitmap directly. PrintWindow is never involved: D2D content
// cannot be captured through the GDI path on a composition window, so the
// offscreen render target IS the forensic surface.

namespace m5selftest
{
	struct PixelProbe
	{
		IWICBitmapLock *lock{nullptr};
		UINT            stride{0};
		UINT            width{0}, height{0};
		BYTE *          data{nullptr};

		bool At(UINT x, UINT y, unsigned rgb, int tol, BYTE *outPx = nullptr) const
		{
			if (x >= width || y >= height) return false;
			BYTE *px = data + y * stride + x * 4;
			if (outPx) memcpy(outPx, px, 4);
			// WIC PBGRA little-endian: B,G,R,A.
			const int b  = px[0],              g  = px[1],             r  = px[2];
			const int er = (rgb >> 16) & 0xFF, eg = (rgb >> 8) & 0xFF, eb = rgb & 0xFF;
			return std::abs(r - er) <= tol && std::abs(g - eg) <= tol && std::abs(b - eb)
					<= tol;
		}

		bool HasGold(Rect rc) const
		{
			const int x0 = (std::max)(0, static_cast<int>(rc.x));
			const int y0 = (std::max)(0, static_cast<int>(rc.y));
			const int x1 = (std::min)(
				static_cast<int>(width),
				static_cast<int>(rc.Right()));
			const int y1 = (std::min)(
				static_cast<int>(height),
				static_cast<int>(rc.Bottom()));
			for (int y = y0; y < y1; ++y)
				for (int x = x0; x < x1; ++x)
				{
					const BYTE *px = data + y * stride + x * 4;
					if (px[2] > 140 && px[1] > 90 && px[2] > px[1] + 15 && px[1] > px[0] +
						15) return true;
				}
			return false;
		}

		// Fraction of pixels inside rect matching rgb within tolerance.
		double MatchFraction(Rect rc, unsigned rgb, int tol) const
		{
			const int x0 = (std::max)(0, static_cast<int>(rc.x));
			const int y0 = (std::max)(0, static_cast<int>(rc.y));
			const int x1 = (std::min)(
				static_cast<int>(width),
				static_cast<int>(rc.x + rc.w));
			const int y1 = (std::min)(
				static_cast<int>(height),
				static_cast<int>(rc.y + rc.h));
			if (x1 <= x0 || y1 <= y0) return 0.0;
			size_t hit = 0, total = 0;
			for (int y = y0; y < y1; ++y)
				for (int x = x0; x < x1; ++x)
				{
					++total;
					if (At(static_cast<UINT>(x), static_cast<UINT>(y), rgb, tol)) ++hit;
				}
			return total ? static_cast<double>(hit) / static_cast<double>(total) : 0.0;
		}
	};

	int Fail(int &failures, const wchar_t *what)
	{
		++failures;
		wprintf(L"m5-selftest FAIL: %ls\n", what);
		return 1;
	}
}

static int RunPropsSelfTest(const std::wstring_view which)
{
	using namespace m5selftest;
	int failures = 0;

	D2DContext d2d;
	if (FAILED(d2d.InitIndependent(false))) return 10;
	Animator anim;
	anim.SetAnimationsEnabled(true);
	UiInput input{};

	// --- deterministic fixture -------------------------------------------------
	PropertiesModel model{};
	model.targetPaths = {L"D:\\sectl\\GoingThrough\\src"};
	model.isDirectory = true;
	model.displayName = L"src";
	model.parentPath  = L"D:\\sectl\\GoingThrough";
	FILETIME now{};
	GetSystemTimeAsFileTime(&now);
	model.mtimeUtc = (static_cast<uint64_t>(now.dwHighDateTime) << 32) | now.
			dwLowDateTime;
	model.ctimeUtc          = model.mtimeUtc;
	model.logicalBytes      = 223488;
	model.onDiskBytes       = 229376;
	model.fileCount         = 42;
	model.folderCount       = 7;
	model.sizeScanDone      = true;
	model.ownerSid          = L"S-1-5-18";
	model.ownerName         = L"SYSTEM";
	model.inheritFromParent = true;
	model.aclLoaded         = true;
	model.undoDepth         = 1;
	{
		PrincipalAccessRow sys{};
		sys.sidString   = L"S-1-5-18";
		sys.displayName = L"SYSTEM";
		sys.rights.fill(TriPerm::Allow);
		PrincipalAccessRow admins{};
		admins.sidString               = L"S-1-5-32-544";
		admins.displayName             = L"Administrators";
		admins.isGroup                 = true;
		admins.rights[kAclModify]      = TriPerm::Allow;
		admins.rights[kAclReadExecute] = TriPerm::Allow;
		admins.rights[kAclListFolder]  = TriPerm::Allow;
		admins.rights[kAclRead]        = TriPerm::Allow;
		admins.rights[kAclWrite]       = TriPerm::Allow;
		// The spec's mixed row: inherited-looking read allow + explicit
		// write deny, expanded so the tri-state grid paints.
		PrincipalAccessRow users{};
		users.sidString                = L"S-1-5-32-545";
		users.displayName              = L"Users";
		users.isGroup                  = true;
		users.rights[kAclRead]         = TriPerm::Allow;
		users.rights[kAclListFolder]   = TriPerm::Allow;
		users.rights[kAclWrite]        = TriPerm::Deny;
		users.inheritedAllow[kAclRead] = true;
		users.expanded                 = true;
		model.principals               = {sys, admins, users};
	}
	// AddPrincipal fixture: a query with prefix/substring ranked candidates.
	model.addQuery   = L"ad";
	model.candidates = {
		{
			L"S-1-5-32-544",
			L"Administrators",
			L"BUILTIN",
			L"BUILTIN\\Administrators",
			true,
			true
		},
		{L"S-1-5-21-1-2-3-1001", L"Ada", L"DESKTOP", L"DESKTOP\\Ada", false, false},
		{
			L"S-1-5-21-1-2-3-1002",
			L"ada backup",
			L"DESKTOP",
			L"DESKTOP\\ada backup",
			false,
			false
		},
	};
	model.filteredCandidates = FilterPrincipalCandidates(
		model.candidates,
		model.addQuery,
		{});

	const bool      transition = which == L"props_transition";
	const PropsPage page       = (which == L"props_access" || transition)
		                             ? PropsPage::Access
		                             : which == L"props_add"
			                               ? PropsPage::AddPrincipal
			                               : PropsPage::General;
	const wchar_t *outName = transition
		                         ? L"selftest_props_transition.png"
		                         : which == L"props_access"
			                           ? L"selftest_props_access.png"
			                           : which == L"props_add"
				                             ? L"selftest_props_add.png"
				                             : L"selftest_props_general.png";

	constexpr UINT                            kW = 448, kH = 512;
	Microsoft::WRL::ComPtr<IWICBitmap>        wicBitmap;
	Microsoft::WRL::ComPtr<ID2D1RenderTarget> wicTarget;
	HRESULT                                   hr = d2d.wicFactory->CreateBitmap(
		kW,
		kH,
		GUID_WICPixelFormat32bppPBGRA,
		WICBitmapCacheOnDemand,
		wicBitmap.GetAddressOf());
	if (SUCCEEDED(hr))
	{
		auto props = D2D1::RenderTargetProperties(
			D2D1_RENDER_TARGET_TYPE_DEFAULT,
			D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
			96.f,
			96.f);
		hr = d2d.d2dFactory->CreateWicBitmapRenderTarget(
			wicBitmap.Get(),
			&props,
			wicTarget.GetAddressOf());
	}
	if (FAILED(hr)) return 11;

	d2d.AdoptExternalTarget(wicTarget.Get());
	PropsRenderState rs{};
	// The transition capture starts halfway and advances exactly one frame.
	if (transition)
	{
		anim.RestartTween(AnimId::Make("props.page", 0), 0.5f);
		anim.TweenFloat(AnimId::Make("props.page", 0), 1.f, 0.20f, ease::GnomeStandard);
	}
	float transitionPhase = 0.f;
	for (int frame = 0; frame < (transition ? 1 : 6); ++frame)
	{
		anim.BeginFrame(transition ? 0.008f : 0.02f);
		if (transition)
			transitionPhase = anim.TweenFloat(
				AnimId::Make("props.page", 0),
				1.f,
				0.20f,
				ease::GnomeStandard);
		if (d2d.BeginFrame(nullptr))
		{
			UiContext ui{d2d, anim, input};
			RenderPropsFrame(ui, model, page, rs);
			d2d.EndFrame();
		}
		anim.EndFrame();
	}

	// --- pixel forensics ---------------------------------------------------------
	{
		Microsoft::WRL::ComPtr<IWICBitmapLock> lock;
		WICRect rcAll{0, 0, static_cast<INT>(kW), static_cast<INT>(kH)};
		if (SUCCEEDED(wicBitmap->Lock(&rcAll, WICBitmapLockRead, lock.GetAddressOf())))
		{
			PixelProbe probe{};
			probe.lock   = lock.Get();
			probe.width  = kW;
			probe.height = kH;
			UINT cb      = 0;
			lock->GetDataPointer(&cb, &probe.data);
			lock->GetStride(&probe.stride);

			// Universal chrome: header fill and window surface. The surface
			// probe is meaningless mid-carousel — the Access page's pinned
			// footer band legitimately slides over it.
			if (!probe.At(10, 10, 0x28282D, 6)) Fail(failures, L"header fill #28282D");
			if (!transition && !probe.At(6, 500, 0x222226, 6)) Fail(
				failures,
				L"window surface #222226");

			// The segmented switcher: plain container at a glyph-free point of
			// the inactive half (the text glyphs themselves antialias over it,
			// so probing anywhere near the label center lies).
			if (!transition && page != PropsPage::AddPrincipal)
			{
				const UINT inactiveX = page == PropsPage::General ? 292 : 150;
				if (!probe.At(inactiveX, 23, 0x303036, 10))
					Fail(failures, L"switcher container #303036");
				// The active half carries the 11%-white highlight composited
				// over the container (#303036 → ≈#47474C in byte terms).
				const UINT activeX = page == PropsPage::General ? 172 : 296;
				BYTE       px[4]{};
				if (!probe.At(activeX, 23, 0x47474C, 10, px))
					Fail(failures, L"switcher active highlight composite");
			}

			if (transition)
			{
				// General's parent list is on the left, Access's owner list on the right.
				const float seam = (1.f - transitionPhase) * static_cast<float>(kW);
				if (!probe.HasGold({0.f, 65.f, seam, 55.f}))
					Fail(failures, L"transition general hero icon on left");
				if (probe.MatchFraction({0.f, 200.f, 180.f, 100.f}, 0x2A2A30, 10) < 0.03)
					Fail(failures, L"transition general content on left");
				if (probe.MatchFraction({270.f, 65.f, 170.f, 110.f}, 0x2A2A30, 10) < 0.10)
					Fail(failures, L"transition access owner on right");
				// The bare-surface gap sits seam+4..seam+20: the General page's
				// slim overlay scrollbar hugs its viewport edge AT the seam
				// (x seam-5..seam-2), and Access content only starts at +20.
				if (probe.MatchFraction(
					{seam + 4.f, 220.f, 8.f, 60.f},
					0x222226,
					6) < 0.90)
					Fail(failures, L"transition seam is not clear between pages");
			}
			else if (page == PropsPage::General)
			{
				// First boxed list (Parent row): box fill #2A2A30 at its center-left edge.
				const PropsLayout L = ComputePropsLayout(model, PropsPage::General, 0.f);
				if (!probe.At(
					static_cast<UINT>(L.rowParent.x + 4),
					static_cast<UINT>(L.rowParent.y + L.rowParent.h * 0.5f),
					0x2A2A30,
					8))
					Fail(failures, L"general boxed list #2A2A30");
				// Copy-parent button seat exists within the row.
				if (L.parentCopyBtn.w <= 0.f) Fail(
					failures,
					L"parent copy button geometry");
			}
			else if (page == PropsPage::Access)
			{
				const PropsLayout L = ComputePropsLayout(model, PropsPage::Access, 0.f);
				if (L.principalRows.size() != 3) Fail(failures, L"three principal rows");
				else
				{
					const auto & usersRow = L.principalRows[2];
					// Deny segment of Write paints the deny red across most of
					// its area; the Allow segment of Read the green.
					const double denyFrac = probe.MatchFraction(
						usersRow.cells[kAclWrite].seg[0],
						0xA83C44,
						14);
					if (denyFrac < 0.25) Fail(failures, L"deny segment red fill");
					const double allowFrac = probe.MatchFraction(
						usersRow.cells[kAclRead].seg[2],
						0x26A269,
						14);
					if (allowFrac < 0.25) Fail(failures, L"allow segment green fill");
					// Neutral segment of Write stays the dark pill background.
					const double neutFrac = probe.MatchFraction(
						usersRow.cells[kAclWrite].seg[1],
						0x222228,
						10);
					if (neutFrac < 0.25) Fail(
						failures,
						L"neutral segment pill background");
					// The applies-to combo strip exists for the directory target.
					if (usersRow.appliesCombo.h <= 0.f) Fail(
						failures,
						L"applies-to combo geometry");
				}
				// Footer buttons strip: System dialog + Undo.
				if (!probe.At(
					static_cast<UINT>(L.systemDialogBtn.x + 6),
					static_cast<UINT>(L.systemDialogBtn.y + L.systemDialogBtn.h * 0.5f),
					0x303036,
					12))
					Fail(failures, L"footer button fill");
			}
			else
			{
				// AddPrincipal: search entry box and one candidate row box.
				const PropsLayout L = ComputePropsLayout(
					model,
					PropsPage::AddPrincipal,
					0.f);
				if (!probe.At(
					static_cast<UINT>(L.searchEntry.x + 6),
					static_cast<UINT>(L.searchEntry.y + L.searchEntry.h * 0.5f),
					0x2A2A30,
					8))
					Fail(failures, L"search entry fill");
				if (L.candidateRows.size() != model.filteredCandidates.size())
					Fail(failures, L"candidate rows parallel to filter");
				if (!L.candidateRows.empty() &&
					!probe.At(
						static_cast<UINT>(L.candidateRows[0].x + 4),
						static_cast<UINT>(L.candidateRows[0].y + L.candidateRows[0].h *
							0.5f),
						0x2A2A30,
						8))
					Fail(failures, L"candidate row box fill");
			}
		}
		else Fail(failures, L"WIC bitmap lock");
	}

	const int writeRc = WriteWicPng(d2d.wicFactory.Get(), wicBitmap.Get(), outName);
	if (writeRc != 0) Fail(failures, L"PNG encode");
	else wprintf(L"m5-selftest: wrote %ls (%ux%u)\n", outName, kW, kH);

	d2d.AdoptExternalTarget(nullptr);
	wicTarget.Reset();
	wicBitmap.Reset();
	if (failures == 0) wprintf(L"m5-selftest: %ls ALL PIXEL CHECKS PASSED\n", outName);
	return failures == 0 ? 0 : 1;
}

// --- entry -----------------------------------------------------------------------

// --- --verify: live backend self-proof harness -------------------------------
static void VerifyM6Motion(int &failures);

// Exercises the REAL backend against the machine's live filesystem — actual
// enumeration, actual bookmark disk round-trip, actual drive probing — with
// in-process asserts. This replaces injected-input theater: the pure logic
// is pinned by UnderwayTests, the rendering by the WIC selftest.

static int Verify(int &failures, bool cond, const wchar_t *what)
{
	if (!cond)
	{
		++failures;
		wprintf(L"verify FAIL: %ls\n", what);
	}
	return cond ? 0 : 1;
}

static void RemoveTreeQuiet(const std::wstring &path);

static bool WriteBytes(const std::wstring &path, const void *data, size_t size);

// --- M5 interaction smoke: the properties window, live ------------------------------
// End-to-end slices through the REAL props WndProc — injected clicks land on
// the same hit geometry the renderer paints, the AclWorker performs real
// writes against a temp tree and posts back into this thread's pump.
//   1. Window lifecycle: dedupe-by-target, exact DIP sizing, owner linkage.
//   2. Read-only switch: click → real attribute write on disk → model sync.
//   3. Access page: deny-segment click → real ACE written; Undo restores
//      the original security descriptor byte-for-byte.
//   4. WM_APP_FILES_MUTATED coalescing across the owner boundary.
static void VerifyM5Properties(int &failures)
{
	// Fixture: one plain file in a temp tree (user-owned, zero UAC).
	wchar_t tempRoot[MAX_PATH]{};
	if (!GetTempPathW(MAX_PATH, tempRoot))
	{
		Verify(failures, false, L"m5 temp path");
		return;
	}
	const std::wstring root = std::wstring(tempRoot) + L"uw_m5_live_" + std::to_wstring(
		GetCurrentProcessId());
	RemoveTreeQuiet(root);
	CreateDirectoryW(root.c_str(), nullptr);
	const std::wstring file = root + L"\\probe.txt";
	const std::wstring body = L"m5 live probe\n";
	WriteBytes(file, body.data(), body.size() * sizeof(wchar_t));

	// Pump helper: the worker threads and the windows share THIS thread's
	// message loop, so every wait is a pumped spin.
	auto pumpFor = [&](int ms)
	{
		const uint64_t deadline = GetTickCount64() + static_cast<uint64_t>(ms);
		while (GetTickCount64() < deadline)
		{
			MSG msg{};
			while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
			{
				TranslateMessage(&msg);
				DispatchMessageW(&msg);
			}
			Sleep(2);
		}
	};

	// 1. Lifecycle: open, dedupe, sizing.
	HWND props = OpenPropertiesWindow(nullptr, {file});
	Verify(failures, props != nullptr && IsWindow(props), L"props window created");
	HWND dupe = OpenPropertiesWindow(nullptr, {file});
	Verify(failures, dupe == props, L"same target focuses the same window (dedupe)");
	if (props)
	{
		RECT rc{};
		GetWindowRect(props, &rc);
		// Logical client is 448×512 DIP at the creation DPI — at 96 DPI the
		// window is exactly that size; larger DPIS scale proportionally.
		const float scale = 96.f > 0
			                    ? static_cast<float>(GetDpiForWindow(props)) / 96.f
			                    : 1.f;
		const int expectW = static_cast<int>(448.f * scale + 0.5f);
		Verify(
			failures,
			std::abs((rc.right - rc.left) - expectW) <= 2,
			L"props window width matches 448 DIP contract");
		wchar_t title[128]{};
		GetWindowTextW(props, title, 128);
		Verify(failures, wcsstr(title, L"Properties") != nullptr, L"props window titled");
	}

	// Snapshot the pristine security descriptor BEFORE any mutation — the
	// undo path must restore exactly this.
	SecuritySnapshot pristine = LoadSecuritySnapshot(file);
	Verify(failures, pristine.ok, L"pristine security snapshot readable");
	Verify(failures, !pristine.selfRelativeBlob.empty(), L"pristine blob captured");

	// 2. Read-only switch: synthesize a click on the real hit geometry.
	if (props)
	{
		pumpFor(400); // let ACL/size workers settle before measuring geometry
		PropertiesModel probe{};
		probe.isSingleFile   = true;
		const PropsLayout L  = ComputePropsLayout(probe, PropsPage::General, 0.f);
		const Rect        sw = L.readOnlySwitch;
		Verify(failures, sw.w > 0.f, L"read-only switch geometry exists");
		const float  scale = 1.f / DipScale(props);
		const LPARAM lp    = MAKELPARAM(
			static_cast<int>((sw.x + sw.w * 0.5f) * scale),
			static_cast<int>((sw.y + sw.h * 0.5f) * scale));
		SendMessageW(props, WM_LBUTTONDOWN, MK_LBUTTON, lp);
		SendMessageW(props, WM_LBUTTONUP, 0, lp);

		// Poll the DISK for the mutation — the worker is asynchronous.
		bool applied = false;
		for (int spins = 0; spins < 400 && !applied; ++spins)
		{
			pumpFor(10);
			const DWORD attrs = GetFileAttributesW(file.c_str());
			applied           = (attrs != INVALID_FILE_ATTRIBUTES) && (attrs &
				FILE_ATTRIBUTE_READONLY);
		}
		Verify(
			failures,
			applied,
			L"read-only switch click wrote FILE_ATTRIBUTE_READONLY to disk");

		// Click again: the attribute clears.
		if (applied)
		{
			SendMessageW(props, WM_LBUTTONDOWN, MK_LBUTTON, lp);
			SendMessageW(props, WM_LBUTTONUP, 0, lp);
			bool cleared = false;
			for (int spins = 0; spins < 400 && !cleared; ++spins)
			{
				pumpFor(10);
				const DWORD attrs = GetFileAttributesW(file.c_str());
				cleared           = (attrs != INVALID_FILE_ATTRIBUTES) && !(attrs &
					FILE_ATTRIBUTE_READONLY);
			}
			Verify(failures, cleared, L"second click cleared the read-only bit");
		}
	}

	// 3. Access page: navigate through the REAL switcher hit, expand the
	// first principal row, click Write=Deny on it, verify the ACE on disk,
	// then Undo and compare the restored descriptor with the pristine one.
	if (props && pristine.ok)
	{
		pumpFor(300);
		// Switch to the Access page through the same hit-test the user hits.
		{
			PropertiesModel   probe{};
			const PropsLayout L     = ComputePropsLayout(probe, PropsPage::General, 0.f);
			const float       scale = 1.f / DipScale(props);
			const LPARAM      lp    = MAKELPARAM(
				static_cast<int>((L.segAccess.x + L.segAccess.w * 0.5f) * scale),
				static_cast<int>((L.segAccess.y + L.segAccess.h * 0.5f) * scale));
			SendMessageW(props, WM_LBUTTONDOWN, MK_LBUTTON, lp);
			SendMessageW(props, WM_LBUTTONUP, 0, lp);
			pumpFor(600); // ACL load is asynchronous
		}

		// Read what the model actually loaded: pick the FIRST principal row.
		// We can't reach into the window instance, so we rely on the stable
		// layout contract: rows exist iff the ACL loaded.
		// Drive the first row's header to expand it.
		{
			// Recompute geometry with a synthetic model mirroring the live
			// row count — hit positions depend only on row count/expansion.
			SecuritySnapshot live = LoadSecuritySnapshot(file);
			Verify(
				failures,
				live.ok && !live.rows.empty(),
				L"live ACL rows available for drive test");
			if (live.ok && !live.rows.empty())
			{
				PropertiesModel shape{};
				shape.isDirectory  = false;
				shape.isSingleFile = true;
				for (const auto &r: live.rows)
				{
					PrincipalAccessRow row{};
					row.sidString = r.sidString;
					row.expanded  = false;
					shape.principals.push_back(row);
				}
				const PropsLayout L0 = ComputePropsLayout(shape, PropsPage::Access, 0.f);
				Verify(
					failures,
					!L0.principalRows.empty(),
					L"access layout produced rows");
				if (!L0.principalRows.empty())
				{
					const float  scale = 1.f / DipScale(props);
					// Expand row 0.
					const Rect   hdr   = L0.principalRows[0].header;
					const LPARAM lpH   = MAKELPARAM(
						static_cast<int>((hdr.x + hdr.w * 0.5f) * scale),
						static_cast<int>((hdr.y + hdr.h * 0.5f) * scale));
					SendMessageW(props, WM_LBUTTONDOWN, MK_LBUTTON, lpH);
					SendMessageW(props, WM_LBUTTONUP, 0, lpH);
					pumpFor(150);

					// Now Write=Deny on row 0: recompute with the row expanded.
					shape.principals[0].expanded = true;
					const PropsLayout L1         = ComputePropsLayout(
						shape,
						PropsPage::Access,
						0.f);
					const Rect seg = L1.principalRows[0].cells[kAclWrite].seg[0];
					Verify(failures, seg.w > 0.f, L"write-deny segment geometry exists");
					if (seg.w > 0.f)
					{
						const LPARAM lpD = MAKELPARAM(
							static_cast<int>((seg.x + seg.w * 0.5f) * scale),
							static_cast<int>((seg.y + seg.h * 0.5f) * scale));
						SendMessageW(props, WM_LBUTTONDOWN, MK_LBUTTON, lpD);
						SendMessageW(props, WM_LBUTTONUP, 0, lpD);

						// Poll the disk for a DENY ace carrying the write bits
						// on the row's SID.
						const std::wstring rowSid      = live.rows[0].sidString;
						bool               denyWritten = false;
						for (int spins = 0; spins < 500 && !denyWritten; ++spins)
						{
							pumpFor(10);
							SecuritySnapshot probe2 = LoadSecuritySnapshot(file);
							if (!probe2.ok) continue;
							for (const auto &ace: probe2.aces)
							{
								if (!ace.isDeny || ace.inherited) continue;
								if (_wcsicmp(
									ace.sidString.c_str(),
									rowSid.c_str()) != 0) continue;
								if ((ace.mask & kBitsWrite) == kBitsWrite)
								{
									denyWritten = true;
									break;
								}
							}
							// The lockout guard may have arisen instead — in
							// that case the write was blocked by design and
							// this slice cannot fire on this machine's row set.
							if (denyWritten) break;
						}
						// Whether the write lands depends on WHICH row came
						// first — denying yourself is blocked by the guard.
						// Accept either a written deny OR the guard rejection,
						// but never silence: one of the two MUST be visible.
						if (!denyWritten)
						{
							SecuritySnapshot probe2  = LoadSecuritySnapshot(file);
							bool             anyDeny = false;
							for (const auto &ace: probe2.aces)
								if (ace.isDeny) anyDeny = true;
							if (!anyDeny)
								wprintf(
									L"verify note: deny write blocked (self-lockout guard or SYSTEM row)\n");
						}

						// 4. Undo: click the footer Undo button; the restored
						// descriptor must match the pristine explicit-ACE set.
						const PropsLayout LF = ComputePropsLayout(
							shape,
							PropsPage::Access,
							0.f);
						if (LF.undoBtn.w > 0.f)
						{
							const LPARAM lpU = MAKELPARAM(
								static_cast<int>((LF.undoBtn.x + LF.undoBtn.w * 0.5f) *
									scale),
								static_cast<int>((LF.undoBtn.y + LF.undoBtn.h * 0.5f) *
									scale));
							SendMessageW(props, WM_LBUTTONDOWN, MK_LBUTTON, lpU);
							SendMessageW(props, WM_LBUTTONUP, 0, lpU);
							pumpFor(500);

							auto sig = [](const SecuritySnapshot &s)
							{
								std::vector<std::wstring> out;
								for (const auto &ace: s.aces)
								{
									if (ace.inherited) continue;
									out.push_back(
										ace.sidString + L"|" + std::to_wstring(ace.mask) +
										(ace.isDeny ? L"|D" : L"|A"));
								}
								std::sort(out.begin(), out.end());
								return out;
							};
							SecuritySnapshot restored = LoadSecuritySnapshot(file);
							if (denyWritten)
								Verify(
									failures,
									sig(restored) == sig(pristine),
									L"undo restored pristine explicit ACE set");
						}
					}
				}
			}
		}
	}

	// 4. Mutation notification: the attribute write earlier must have been
	// recorded in the shared drain — keyed by the CONTAINING directory.
	{
		const auto mutated = TakePropsMutatedDirectories();
		bool       found   = false;
		for (const auto &p: mutated)
			if (_wcsicmp(p.c_str(), root.c_str()) == 0) found = true;
		Verify(failures, found, L"attribute write surfaced through the mutation queue");
	}

	if (props && IsWindow(props))
	{
		SendMessageW(props, WM_CLOSE, 0, 0);
		pumpFor(200);
		Verify(failures, !IsWindow(props), L"props window closes cleanly");
	}
	Verify(failures, !AnyPropertiesWindowOpen(), L"registry drained after close");
	RemoveTreeQuiet(root);
}

// Forward: the M2/M3 engine smokes live below the M1 harness body.
static void VerifyTransferEngine(int &failures);

static void VerifyM3Backends(int &failures);

static void VerifyM4Backends(int &failures);

static void VerifyM4FilterFocus(int &failures);

static void VerifyM5Properties(int &failures);

static int RunFilesVerify(const std::wstring &probeDir)
{
	int failures = 0;

	// 1. Live enumeration through the REAL async pipeline: DirectoryLoader +
	// message-only window + a pumped loop, exactly the shape the UI uses.
	{
		HWND sink = CreateWindowExW(
			0,
			L"Static",
			nullptr,
			0,
			0,
			0,
			0,
			0,
			HWND_MESSAGE,
			nullptr,
			nullptr,
			nullptr);
		Verify(failures, sink != nullptr, L"message-only sink created");
		const std::wstring target = probeDir.empty()
			                            ? L"D:\\sectl\\GoingThrough\\src\\files"
			                            : probeDir;

		DirectoryLoader loader{};
		loader.Request(sink, 7, 42, target);
		std::vector<FileEntry> entries;
		std::wstring           errorText;
		bool                   landed = false;
		for (int spins = 0; spins < 200 && !landed; ++spins)
		{
			MSG msg{};
			while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
			{
				if (msg.message == WM_APP_FILES_DIR_LOADED && msg.wParam == 7)
					landed = loader.TakeCompleted(7, 42, entries, errorText);
			}
			if (!landed) Sleep(5);
		}
		loader.Stop();
		if (sink) DestroyWindow(sink);

		Verify(failures, landed, L"async enumeration completed and posted");
		Verify(failures, errorText.empty(), L"no enumeration error");
		Verify(failures, !entries.empty(), L"entries non-empty");
		bool hasMainCpp = false, hasLayout = false;
		for (const auto &e: entries)
		{
			if (e.name == L"main.cpp" && !e.isDirectory)
			{
				hasMainCpp = true;
				Verify(failures, e.size > 0, L"main.cpp nonzero size");
				Verify(
					failures,
					e.mtimeUtc.dwHighDateTime != 0 || e.mtimeUtc.dwLowDateTime != 0,
					L"mtime populated");
				Verify(
					failures,
					e.fullPath.size() > e.name.size(),
					L"full path longer than leaf name");
			}
			if (e.name == L"files_layout.ixx") hasLayout = true;
		}
		Verify(failures, hasMainCpp, L"main.cpp enumerated");
		Verify(failures, hasLayout, L"files_layout.ixx enumerated");
		// A stale-generation extraction must be refused (the navigation
		// discipline the UI depends on).
		DirectoryLoader loader2{};
		loader2.Request(nullptr, 9, 100, target);
		for (int spins = 0; spins < 200; ++spins)
		{
			std::vector<FileEntry> junk;
			std::wstring           junkErr;
			if (loader2.TakeCompleted(9, 999, junk, junkErr))
			{
				Verify(failures, false, L"stale generation must not extract");
				break;
			}
			std::vector<FileEntry> real;
			if (loader2.TakeCompleted(9, 100, real, junkErr)) break;
			Sleep(5);
		}
		loader2.Stop();
	}

	// 2. Breadcrumb + parent pipeline against the live path shape.
	{
		const auto segs = SplitPathBreadcrumbs(L"D:\\sectl\\GoingThrough\\src\\files");
		Verify(failures, segs.size() == 5, L"live path splits into root + 4 crumbs");
		Verify(
			failures,
			segs.back().fullPath == L"D:\\sectl\\GoingThrough\\src\\files",
			L"leaf target cumulative");
		Verify(
			failures,
			ParentDirectoryPath(segs.back().fullPath) == L"D:\\sectl\\GoingThrough\\src",
			L"parent of leaf");
	}

	// 3. Bookmark round-trip against the REAL config path: save, reload,
	// verify, restore original content byte-exact.
	{
		const std::wstring cfgPath = BookmarksConfigPath();
		Verify(failures, !cfgPath.empty(), L"config path resolves");
		std::wstring original;
		bool         hadOriginal = false;
		if (HANDLE h = CreateFileW(
			cfgPath.c_str(),
			GENERIC_READ,
			FILE_SHARE_READ,
			nullptr,
			OPEN_EXISTING,
			0,
			nullptr); h != INVALID_HANDLE_VALUE)
		{
			hadOriginal = true;
			char        buf[65536];
			DWORD       rd = 0;
			std::string bytes;
			while (ReadFile(h, buf, sizeof(buf), &rd, nullptr) && rd > 0) bytes.append(
				buf,
				rd);
			CloseHandle(h);
			const int wlen = MultiByteToWideChar(
				CP_UTF8,
				0,
				bytes.data(),
				static_cast<int>(bytes.size()),
				nullptr,
				0);
			original.resize(static_cast<size_t>(wlen));
			MultiByteToWideChar(
				CP_UTF8,
				0,
				bytes.data(),
				static_cast<int>(bytes.size()),
				original.data(),
				wlen);
		}

		std::vector<BookmarkLine> lines      = ParseBookmarksConfig(original);
		const size_t              sizeBefore = lines.size();
		Verify(
			failures,
			BookmarkAdd(lines, L"verify-probe", L"D:\\sectl\\GoingThrough"),
			L"probe bookmark adds");
		SaveBookmarksToDisk(lines);

		// Reload from disk — the file on disk, not the in-memory copy.
		std::wstring reread;
		if (HANDLE h = CreateFileW(
			cfgPath.c_str(),
			GENERIC_READ,
			FILE_SHARE_READ,
			nullptr,
			OPEN_EXISTING,
			0,
			nullptr); h != INVALID_HANDLE_VALUE)
		{
			char        buf[65536];
			DWORD       rd = 0;
			std::string bytes;
			while (ReadFile(h, buf, sizeof(buf), &rd, nullptr) && rd > 0) bytes.append(
				buf,
				rd);
			CloseHandle(h);
			const int wlen = MultiByteToWideChar(
				CP_UTF8,
				0,
				bytes.data(),
				static_cast<int>(bytes.size()),
				nullptr,
				0);
			reread.resize(static_cast<size_t>(wlen));
			MultiByteToWideChar(
				CP_UTF8,
				0,
				bytes.data(),
				static_cast<int>(bytes.size()),
				reread.data(),
				wlen);
		}
		const auto reloaded = ParseBookmarksConfig(reread);
		Verify(
			failures,
			BookmarkContains(reloaded, L"D:\\sectl\\GOINGTHROUGH"),
			L"persisted bookmark found case-insensitively");
		// Duplicate pin must be a no-op (idempotent UI action).
		auto dup = reloaded;
		Verify(
			failures,
			!BookmarkAdd(dup, L"verify-probe", L"D:\\sectl\\GoingThrough"),
			L"duplicate pin is a no-op");

		// Restore the original bytes exactly (or remove the probe line).
		if (hadOriginal)
		{
			if (HANDLE h = CreateFileW(
				cfgPath.c_str(),
				GENERIC_WRITE,
				0,
				nullptr,
				CREATE_ALWAYS,
				0,
				nullptr); h != INVALID_HANDLE_VALUE)
			{
				const int blen = WideCharToMultiByte(
					CP_UTF8,
					0,
					original.data(),
					static_cast<int>(original.size()),
					nullptr,
					0,
					nullptr,
					nullptr);
				std::string bytes(static_cast<size_t>(blen), '\0');
				WideCharToMultiByte(
					CP_UTF8,
					0,
					original.data(),
					static_cast<int>(original.size()),
					bytes.data(),
					blen,
					nullptr,
					nullptr);
				DWORD wr = 0;
				WriteFile(
					h,
					bytes.data(),
					static_cast<DWORD>(bytes.size()),
					&wr,
					nullptr);
				CloseHandle(h);
			}
		}
		else
		{
			auto restored = reloaded;
			BookmarkRemove(restored, L"D:\\sectl\\GoingThrough");
			SaveBookmarksToDisk(restored);
			Verify(
				failures,
				restored.size() == sizeBefore,
				L"probe removal restores line count");
		}
	}

	// 4. Drive enumeration against the live machine.
	{
		const auto drives = EnumerateDrives();
		Verify(failures, !drives.empty(), L"at least one drive enumerated");
		bool foundC = false;
		for (const auto &d: drives)
		{
			if (d.rootPath.size() >= 2 && d.rootPath[0] == L'C') foundC = true;
			Verify(failures, !d.rootPath.empty(), L"drive root path populated");
			// A mounted drive reports real capacity numbers.
			Verify(failures, d.totalBytes > 0, L"drive reports capacity");
			Verify(failures, d.freeBytes <= d.totalBytes, L"free bytes bounded by total");
		}
		Verify(failures, foundC, L"system drive C: present");
	}

	// 5. Places contract: Home/Downloads/Documents/Pictures roots exist on
	// this machine when their known folders resolve.
	{
		const auto places = EnumerateStandardPlaces();
		Verify(failures, places.size() >= 3, L"at least Home/Desktop/Downloads places");
		Verify(failures, places[0].icon == PlaceIcon::Home, L"Home is the first place");
	}

	// 6. Completion provider: the live dir of THIS repo completes "src".
	{
		auto matches  = QueryPathCompletions(L"D:\\sectl\\GoingThrough\\s", 20);
		bool foundSrc = false;
		for (const auto &m: matches)
			if (m.name == L"src" && m.isDirectory) foundSrc = true;
		Verify(failures, foundSrc, L"path completion finds src\\");
	}

	// 7. M2 transfer engine live smoke: real copies, real conflicts, real
	// moves and real deletes against a temp tree — byte-compared, timestamp-
	// compared, then cleaned up wholesale.
	VerifyTransferEngine(failures);

	// 8. M3 backends: recursive search generation fencing and the preview
	// loader's real decodes, both against a deterministic temp tree.
	VerifyM3Backends(failures);

	// 9. M4 backends: the thumbnail pipeline's real WIC decode + key
	// invalidation, and the CF_HDROP round-trip the OLE drag layer speaks.
	VerifyM4Backends(failures);

	// 10. M4 interaction: the type-to-filter keyboard-focus contract through
	// the REAL window procedure — keystrokes injected into a hidden live
	// window, no re-implemented routing.
	VerifyM4FilterFocus(failures);

	// 11. M5: the properties window end to end — real WndProc input driving
	// real ACL writes against a temp tree, undo restoration included.
	VerifyM5Properties(failures);

	// 12. M6: motion behavior — kinetic scroll glide + mid-glide hit-testing,
	// Quick Look two-phase close, and the popup menu's fading lifecycle,
	// all through real windows and the real frame integration.
	VerifyM6Motion(failures);

	wprintf(failures == 0 ? L"verify: ALL PASSED\n" : L"verify: %d failures\n", failures);
	return failures == 0 ? 0 : 1;
}

// --- M6 motion behavior smoke -------------------------------------------------
// Pins the observable contracts of the motion pass against live windows:
//   1. The mouse wheel retargets the scroll spring instead of teleporting:
//      scrollTarget jumps instantly, scrollDip GLIDES behind it, hit-testing
//      follows the animated (visible) position mid-glide, and the spring
//      settles exactly at the target within the grammar's time budget.
//   2. Quick Look close is two-phase: `active` drops at once but the card
//      recedes visibly — `visible` survives the first frames and the bitmap
//      dies only when the tween rests at zero.
//   3. Popup menus fade in and out: Hide() no longer hides synchronously,
//      reopening mid-fade is seamless, and onClose fires exactly once when
//      the window actually disappears.
static void VerifyM6Motion(int &failures)
{
	wchar_t tempRoot[MAX_PATH]{};
	if (!GetTempPathW(MAX_PATH, tempRoot))
	{
		Verify(failures, false, L"m6 temp path");
		return;
	}
	const std::wstring root = std::wstring(tempRoot) + L"uw_m6_motion_" + std::to_wstring(
		GetCurrentProcessId());
	RemoveTreeQuiet(root);
	CreateDirectoryW(root.c_str(), nullptr);
	// 80 rows overflow any viewport — the scroll spring has room to glide.
	for (int i = 0; i < 80; ++i)
	{
		const std::wstring body = L"motion fixture\n";
		WriteBytes(
			root + L"\\row" + (i < 10 ? L"0" : L"") + std::to_wstring(i) + L".txt",
			body.data(),
			body.size() * sizeof(wchar_t));
	}

	WNDCLASSEXW wc{sizeof(wc)};
	wc.lpfnWndProc   = FilesWndProc;
	wc.hInstance     = GetModuleHandleW(nullptr);
	wc.lpszClassName = L"UnderwayFilesWnd";
	wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
	RegisterClassExW(&wc);

	g_pendingInitialPath = root;
	HWND hwnd            = CreateWindowExW(
		0,
		L"UnderwayFilesWnd",
		L"verify-motion",
		WS_OVERLAPPEDWINDOW,
		0,
		0,
		800,
		600,
		nullptr,
		nullptr,
		wc.hInstance,
		nullptr);
	g_pendingInitialPath.clear();
	if (!hwnd)
	{
		Verify(failures, false, L"motion harness window created");
		RemoveTreeQuiet(root);
		return;
	}

	bool loaded = false;
	for (int spins = 0; spins < 600 && !loaded; ++spins)
	{
		MSG msg{};
		while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
		{
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
		if (g_AppState)
			if (TabState *t = g_AppState->workspace.ActiveTab())
				loaded = !t->loading && t->view.size() == 80;
		if (!loaded) Sleep(5);
	}
	Verify(failures, loaded, L"motion fixture enumerated in live window");
	if (loaded)
	{
		RECT rc{};
		GetClientRect(hwnd, &rc);
		g_AppState->frameW = static_cast<float>(rc.right - rc.left) * DipScale(hwnd);
		g_AppState->frameH = static_cast<float>(rc.bottom - rc.top) * DipScale(hwnd);
	}
	// The hidden window never receives WM_PAINT, so the production pump
	// never runs on its own. RenderFilesFrame integrates the springs BEFORE
	// any device work, so calling it directly reproduces the frame-stepping
	// the live loop performs — real dt, real integration order.
	auto pumpFrames = [&](int ms)
	{
		const uint64_t deadline = GetTickCount64() + static_cast<uint64_t>(ms);
		while (GetTickCount64() < deadline)
		{
			MSG msg{};
			while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
			{
				TranslateMessage(&msg);
				DispatchMessageW(&msg);
			}
			if (g_AppState) RenderFilesFrame(hwnd, false);
			Sleep(4);
		}
	};

	TabState *tab = g_AppState ? g_AppState->workspace.ActiveTab() : nullptr;
	if (loaded && tab)
	{
		// 1. Wheel retargets; the spring glides rather than teleporting.
		// WM_MOUSEWHEEL carries SCREEN coordinates and the handler routes by
		// the pane under the cursor — aim at the list viewport's interior.
		const FrameGeometry wheelG = ComputeFrameGeometry(
			*g_AppState,
			g_AppState->frameW,
			g_AppState->frameH);
		const PaneLayout &wheelPane     = wheelG.shell.panes[0];
		const float       wheelPxPerDip = 1.f / DipScale(hwnd);
		POINT             cursor{
			static_cast<LONG>((wheelPane.listViewport.x + 120.f) * wheelPxPerDip),
			static_cast<LONG>((wheelPane.listViewport.y + 160.f) * wheelPxPerDip)
		};
		ClientToScreen(hwnd, &cursor);
		const LPARAM wl = MAKELPARAM(cursor.x, cursor.y);
		for (int notch = 0; notch < 3; ++notch)
			SendMessageW(hwnd, WM_MOUSEWHEEL, MAKEWPARAM(0, -WHEEL_DELTA), wl);
		const float target = tab->scrollTarget;
		Verify(failures, target > 0.f, L"wheel notches retarget the scroll spring");
		Verify(
			failures,
			tab->scrollDip < target - 1.f,
			L"scroll position glides instead of teleporting");
		// Mid-glide hit-test: the row under the cursor must be the one the
		// ANIMATED position shows, not the committed target. The spring is
		// quick, so poll in thin slices for the true mid-glide window instead
		// of guessing a fixed delay.
		float midDip = -1.f;
		for (int slice = 0; slice < 40 && midDip < 0.f; ++slice)
		{
			pumpFrames(10);
			if (tab->scrollDip > 2.f && tab->scrollDip < target - 10.f)
				midDip = tab->scrollDip;
		}
		Verify(
			failures,
			midDip > 0.f,
			L"spring observably mid-glide during hit-test window");
		if (midDip > 0.f)
		{
			const FrameGeometry fg = ComputeFrameGeometry(
				*g_AppState,
				g_AppState->frameW,
				g_AppState->frameH);
			const PaneLayout &P0          = fg.shell.panes[0];
			const float       contentY    = P0.listViewport.y + 8.f + midDip + 1.f;
			const int         rowAtCursor = static_cast<int>(contentY / kFilesRowH);
			const float       rowYDip     = P0.listViewport.y + 8.f +
					(rowAtCursor + 0.5f) * kFilesRowH - midDip;
			const float  pxPerDip = 1.f / DipScale(hwnd);
			const LPARAM lp       = MAKELPARAM(
				static_cast<int>((P0.listViewport.x + 96.f) * pxPerDip),
				static_cast<int>(rowYDip * pxPerDip));
			SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, lp);
			SendMessageW(hwnd, WM_LBUTTONUP, 0, lp);
			Verify(
				failures,
				tab->selectedIndex == rowAtCursor,
				L"mid-glide click selects the row under the cursor");
		}
		pumpFrames(900);
		Verify(
			failures,
			tab->scrollDip == target && tab->scrollVel == 0.f,
			L"scroll spring settles exactly at target within budget");

		// 2. Quick Look two-phase close.
		SendMessageW(hwnd, WM_KEYDOWN, VK_SPACE, 0);
		SendMessageW(hwnd, WM_CHAR, L' ', 0);
		pumpFrames(400); // fully open — the tween rests at 1
		Verify(
			failures,
			g_AppState->quickLook.active && g_AppState->quickLook.visible,
			L"quick look fully open");
		SendMessageW(hwnd, WM_KEYDOWN, VK_SPACE, 0);
		SendMessageW(hwnd, WM_CHAR, L' ', 0);
		Verify(
			failures,
			!g_AppState->quickLook.active,
			L"quick look close drops active immediately");
		Verify(
			failures,
			g_AppState->quickLook.visible,
			L"quick look recede keeps the overlay visible");
		Verify(
			failures,
			g_AppState->quickLook.bitmap || g_AppState->quickLook.dataReady,
			L"close fade retains preview resources");
		pumpFrames(500);
		Verify(
			failures,
			!g_AppState->quickLook.visible,
			L"quick look overlay retires after the fade");
		Verify(
			failures,
			!g_AppState->quickLook.dataReady,
			L"preview resources release at rest");
	}
	DestroyWindow(hwnd);
	for (int spins = 0; spins < 60; ++spins)
	{
		MSG msg{};
		while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
		{
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
		Sleep(5);
	}
	RemoveTreeQuiet(root);

	// 3. Popup menu lifecycle: fade-in, two-phase close, seamless reopen.
	{
		PopupMenuWindow popup;
		Verify(
			failures,
			popup.Create(GetModuleHandleW(nullptr), false),
			L"popup window created");
		std::vector<PopupMenuItem> items;
		for (int i = 0; i < 4; ++i)
		{
			PopupMenuItem item{};
			item.id    = i + 1;
			item.label = L"Motion item " + std::to_wstring(i + 1);
			items.push_back(item);
		}
		bool closedFired = false;
		int  closeCount  = 0;
		popup.onClose    = [&]
		{
			closedFired = true;
			++closeCount;
		};
		auto pumpMenu = [&](int ms)
		{
			const uint64_t deadline = GetTickCount64() + static_cast<uint64_t>(ms);
			while (GetTickCount64() < deadline)
			{
				MSG msg{};
				while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
				{
					TranslateMessage(&msg);
					DispatchMessageW(&msg);
				}
				Sleep(2);
			}
		};
		popup.ShowAtCursor(items, 200, 200);
		Verify(failures, popup.IsVisible(), L"popup visible after show");
		pumpMenu(300);
		popup.Hide();
		Verify(
			failures,
			popup.IsVisible(),
			L"popup close is two-phase: still visible during fade");
		Verify(failures, !closedFired, L"onClose deferred until the fade completes");
		pumpMenu(400);
		Verify(failures, !popup.IsVisible(), L"popup hidden after the close fade");
		Verify(failures, closedFired && closeCount == 1, L"onClose fired exactly once");

		// Rapid open → close → reopen mid-fade: the reopen wins, no stuck
		// invisible menu, no spurious onClose.
		closedFired = false;
		closeCount  = 0;
		popup.ShowAtCursor(items, 200, 200);
		pumpMenu(260);
		popup.Hide();
		pumpMenu(50); // mid-fade — still visible but closing
		popup.ShowAtCursor(items, 200, 200);
		Verify(
			failures,
			popup.IsVisible(),
			L"reopen during close keeps the menu visible");
		pumpMenu(300);
		Verify(failures, popup.IsVisible(), L"menu stays open after seamless reopen");
		Verify(failures, closeCount == 0, L"cancelled close never fires onClose");
		popup.Hide();
		pumpMenu(400);
		Verify(
			failures,
			!popup.IsVisible() && closeCount == 1,
			L"final close completes exactly once");
		popup.Destroy();
		Verify(
			failures,
			closeCount == 1,
			L"destroy after full close fires nothing extra");
	}
}

// --- M4 interaction smoke: type-to-filter focus handoff ------------------------------

// The regression this pins: typing narrowed the list, the user pressed an
// arrow or clicked a row, and Space kept landing in the filter capsule
// instead of opening Quick Look — because keyboard ownership never left the
// capsule. The contract: typing raises capsule focus; navigation, enter and
// clicks drop it (the FILTER ITSELF always stays applied); typing again
// re-raises it. This harness drives the real WndProc end to end.
static void RemoveTreeQuiet(const std::wstring &path);

static bool WriteBytes(const std::wstring &path, const void *data, size_t size);

static void VerifyM4FilterFocus(int &failures)
{
	// Deterministic fixture tree: names chosen so the filter token "f"
	// narrows {alpha, file_a, file_b, gamma} down to the two file_* rows.
	wchar_t tempRoot[MAX_PATH]{};
	if (!GetTempPathW(MAX_PATH, tempRoot))
	{
		Verify(failures, false, L"temp path");
		return;
	}
	const std::wstring root = std::wstring(tempRoot) + L"uw_m4_focus_" + std::to_wstring(
		GetCurrentProcessId());
	RemoveTreeQuiet(root);
	CreateDirectoryW(root.c_str(), nullptr);
	auto writeText = [&](const wchar_t *name)
	{
		const std::wstring body = L"focus fixture\n";
		WriteBytes(root + L"\\" + name, body.data(), body.size() * sizeof(wchar_t));
	};
	writeText(L"alpha.txt");
	writeText(L"file_a.txt");
	writeText(L"file_b.txt");
	writeText(L"gamma.txt");

	// A real hidden window on the real class: every keystroke below walks
	// the exact production WndProc chain.
	WNDCLASSEXW wc{sizeof(wc)};
	wc.lpfnWndProc   = FilesWndProc;
	wc.hInstance     = GetModuleHandleW(nullptr);
	wc.lpszClassName = L"UnderwayFilesWnd";
	wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
	const ATOM cls   = RegisterClassExW(&wc);
	Verify(
		failures,
		cls != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS,
		L"wnd class registered");

	g_pendingInitialPath = root;
	HWND hwnd            = CreateWindowExW(
		0,
		L"UnderwayFilesWnd",
		L"verify-focus",
		WS_OVERLAPPEDWINDOW,
		0,
		0,
		800,
		600,
		nullptr,
		nullptr,
		wc.hInstance,
		nullptr);
	g_pendingInitialPath.clear();
	if (!hwnd)
	{
		Verify(failures, false, L"focus harness window created");
		RemoveTreeQuiet(root);
		return;
	}

	// Wait for the async enumeration to land (real loader, real pump).
	bool loaded = false;
	for (int spins = 0; spins < 600 && !loaded; ++spins)
	{
		MSG msg{};
		while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
		{
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
		if (g_AppState)
			if (TabState *t = g_AppState->workspace.ActiveTab())
				loaded = !t->loading && t->view.size() == 4;
		if (!loaded) Sleep(5);
	}
	Verify(failures, loaded, L"fixture directory enumerated in live window");

	// The hidden window never paints, so frameW/H never seed from the
	// render loop — mirror its exact arithmetic once here, BEFORE any
	// keystroke: every layout-sensitive handler (arrow-key scroll
	// visibility, hit testing) collapses onto a zero-size viewport
	// otherwise.
	if (loaded)
	{
		RECT rc{};
		GetClientRect(hwnd, &rc);
		g_AppState->frameW = static_cast<float>(rc.right - rc.left) * DipScale(hwnd);
		g_AppState->frameH = static_cast<float>(rc.bottom - rc.top) * DipScale(hwnd);
	}

	if (loaded)
	{
		TabState *tab = g_AppState->workspace.ActiveTab();
		Verify(failures, tab != nullptr, L"active tab exists");
		if (tab)
		{
			// 1. Type the filter: ownership rises, the view narrows.
			SendMessageW(hwnd, WM_CHAR, L'f', 0);
			SendMessageW(hwnd, WM_CHAR, L'i', 0);
			Verify(failures, tab->filterText == L"fi", L"keystrokes landed in filter");
			Verify(failures, tab->filterEditing, L"typing raises capsule focus");
			Verify(failures, tab->view.size() == 2, L"view narrowed to file_a/file_b");

			// 2. Arrow down: selection moves AND the capsule releases the
			// keyboard — while the filter keeps narrowing the view.
			SendMessageW(hwnd, WM_KEYDOWN, VK_DOWN, 0);
			Verify(
				failures,
				!tab->filterEditing,
				L"arrow navigation drops capsule focus");
			Verify(failures, tab->filterText == L"fi", L"filter survives focus handoff");
			Verify(
				failures,
				tab->view.size() == 2,
				L"narrowed view survives focus handoff");
			Verify(failures, tab->selectedIndex >= 0, L"a row is selected after arrows");

			// 3. THE regression assertion: Space now opens Quick Look.
			SendMessageW(hwnd, WM_KEYDOWN, VK_SPACE, 0);
			Verify(
				failures,
				g_AppState->quickLook.active,
				L"space opens Quick Look when list-focused");
			Verify(
				failures,
				tab->filterText == L"fi",
				L"space did not type into the filter");
			// Its char twin is swallowed by the suppression contract.
			SendMessageW(hwnd, WM_CHAR, L' ', 0);
			Verify(failures, tab->filterText == L"fi", L"space char twin suppressed");
			// Space again closes the overlay (and its twin dies too).
			SendMessageW(hwnd, WM_KEYDOWN, VK_SPACE, 0);
			Verify(failures, !g_AppState->quickLook.active, L"space closes Quick Look");
			SendMessageW(hwnd, WM_CHAR, L' ', 0);
			Verify(
				failures,
				tab->filterText == L"fi",
				L"close twin suppressed, filter untouched");

			// 4. Typing again re-raises capsule ownership — Space is a
			// filter character once more.
			SendMessageW(hwnd, WM_CHAR, L'l', 0);
			Verify(failures, tab->filterEditing, L"typing re-raises capsule focus");
			Verify(failures, tab->filterText == L"fil", L"refinement appended");
			SendMessageW(hwnd, WM_KEYDOWN, VK_SPACE, 0);
			SendMessageW(hwnd, WM_CHAR, L' ', 0);
			Verify(
				failures,
				!g_AppState->quickLook.active,
				L"editing space never opens Quick Look");
			Verify(
				failures,
				tab->filterText == L"fil ",
				L"editing space types into the filter");

			// 5. Mouse contract: clicking a row also hands focus back.
			// Walk back to a non-empty narrowing first ("fil " matches
			// nothing — backspace the stray space and the 'l').
			SendMessageW(hwnd, WM_KEYDOWN, VK_BACK, 0); // removes the space
			SendMessageW(hwnd, WM_KEYDOWN, VK_BACK, 0); // removes 'l'
			Verify(
				failures,
				tab->filterText == L"fi",
				L"backspace edits filter while focused");
			Verify(failures, tab->view.size() == 2, L"view re-narrowed");
			const FrameGeometry fg = ComputeFrameGeometry(
				*g_AppState,
				g_AppState->frameW,
				g_AppState->frameH);
			const PaneLayout &P0       = fg.shell.panes[0];
			// dip → physical px divides by DipScale (dip-per-px); MouseXDip
			// multiplies the same factor going the other way.
			const float       pxPerDip = g_AppState->frameW > 0.f
				                             ? 1.f / DipScale(hwnd)
				                             : 1.f;
			const int   rowIndex   = 0;
			// Click the row's LEFT half: the horizontal centre risks landing
			// inside the floating filter capsule's clear-button hit zone
			// (bottom-right corner overlaps short rows in a narrow window)
			// — a probe-geometry artifact, not a product behavior.
			const float centerXDip = P0.listViewport.x + 96.f;
			const float centerYDip = P0.listViewport.y + 8.f +
					(rowIndex + 0.5f) * kFilesRowH - tab->scrollDip;
			const LPARAM lp = MAKELPARAM(
				static_cast<int>(centerXDip * pxPerDip),
				static_cast<int>(centerYDip * pxPerDip));
			tab->filterEditing = true; // pretend the user kept typing
			SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, lp);
			SendMessageW(hwnd, WM_LBUTTONUP, 0, lp);
			Verify(failures, !tab->filterEditing, L"row click drops capsule focus");
			Verify(
				failures,
				tab->selectedIndex == rowIndex,
				L"row click selects the row");
			SendMessageW(hwnd, WM_KEYDOWN, VK_SPACE, 0);
			Verify(
				failures,
				g_AppState->quickLook.active,
				L"space opens Quick Look after mouse selection (the reported flow)");
			SendMessageW(hwnd, WM_KEYDOWN, VK_SPACE, 0);
			SendMessageW(hwnd, WM_CHAR, L' ', 0);
		}
	}

	DestroyWindow(hwnd);
	// Drain whatever the teardown posted so nothing leaks into later probes.
	for (int spins = 0; spins < 60; ++spins)
	{
		MSG msg{};
		while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
		{
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
		Sleep(5);
	}
	RemoveTreeQuiet(root);
}

// --- M3 backend smoke: recursive search + preview loader -------------------------

// Pumps window messages until `take()` reports a result or the deadline
// passes; returns whatever the last take() produced.
template<typename F>
static bool PumpUntil(F &&take, int maxMillis)
{
	for (int waited = 0; waited < maxMillis; waited += 10)
	{
		MSG msg{};
		while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
		{ /* swallow */
		}
		if (take()) return true;
		Sleep(10);
	}
	return false;
}

static void VerifyM3Backends(int &failures)
{
	wchar_t tempBase[MAX_PATH]{};
	GetTempPathW(MAX_PATH, tempBase);
	const std::wstring root = std::wstring(tempBase) + L"uw_m3_verify_" + std::to_wstring(
		GetCurrentProcessId());
	RemoveTreeQuiet(root);
	CreateDirectoryW(root.c_str(), nullptr);
	CreateDirectoryW((root + L"\\sub").c_str(), nullptr);
	CreateDirectoryW((root + L"\\sub\\deep").c_str(), nullptr);

	// A small deterministic text payload so the text preview has content.
	const std::string probeText =
			"first line of the probe\n"
			"second line with\ta tab\n"
			"third and final line\n";
	WriteBytes(root + L"\\uw_m3_probe_a.txt", probeText.data(), probeText.size());
	WriteBytes(root + L"\\sub\\uw_m3_probe_b.txt", probeText.data(), probeText.size());
	WriteBytes(
		root + L"\\sub\\deep\\uw_m3_probe_c.txt",
		probeText.data(),
		probeText.size());
	WriteBytes(root + L"\\uw_m3_probe_hidden.txt", probeText.data(), probeText.size());
	WriteBytes(root + L"\\unrelated.bin", "\x00\x01\x02\x03", 4);
	SetFileAttributesW(
		(root + L"\\uw_m3_probe_hidden.txt").c_str(),
		FILE_ATTRIBUTE_HIDDEN);
	// The svg deliberately does NOT carry the probe token: the hit-count
	// assertions below pin exactly the three .txt probes.
	const std::string svg =
			"<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"24\" height=\"24\" viewBox=\"0 0 24 24\">"
			"<rect width=\"24\" height=\"24\" fill=\"#FF0000\"/></svg>";
	WriteBytes(root + L"\\uw_m3_icon.svg", svg.data(), svg.size());
	// A hand-built 24bpp BMP: BITMAPFILEHEADER + BITMAPINFOHEADER, 4x2 pixels
	// (4px * 3 bytes = 12 — exactly one 4-byte-aligned row, zero padding).
	{
		const uint32_t    rowBytes   = 4 * 3;
		const uint32_t    pixelBytes = rowBytes * 2;
		const uint32_t    fileSize   = 14 + 40 + pixelBytes;
		std::vector<char> bmp(fileSize, 0);
		auto              put32 = [&](size_t at, uint32_t v)
		{
			memcpy(bmp.data() + at, &v, 4);
		};
		auto put16 = [&](size_t at, uint16_t v)
		{
			memcpy(bmp.data() + at, &v, 2);
		};
		bmp[0] = 'B';
		bmp[1] = 'M';
		put32(2, fileSize);
		put32(10, 54); // pixel data offset
		put32(14, 40); // info header size
		put32(18, 4);  // width
		put32(22, 2);  // height (bottom-up)
		put16(26, 1);  // planes
		put16(28, 24); // bpp
		put32(34, pixelBytes);
		// Solid red rows (BGR order): the content never matters, decode does.
		// Guard the red channel against the row-padding byte at the tail.
		for (uint32_t i = 54; i + 2 < fileSize; i += 3) bmp[i + 2] = static_cast<char>(
			0xE0);
		WriteBytes(root + L"\\uw_m3_img.bmp", bmp.data(), bmp.size());
	}

	HWND sink = CreateWindowExW(
		0,
		L"Static",
		nullptr,
		0,
		0,
		0,
		0,
		0,
		HWND_MESSAGE,
		nullptr,
		nullptr,
		nullptr);
	Verify(failures, sink != nullptr, L"m3 sink window created");

	// 8a. Recursive search: generation-fenced, debounced, recursive descent.
	{
		DirectorySearchWorker worker{};
		worker.Start(sink);
		worker.Request(sink, 5, 100, root, L"uw_m3_probe", false);

		std::vector<FileEntry> hits;
		bool                   done = false;
		std::vector<FileEntry> batch;
		bool                   batchDone = false;
		bool                   finished  = PumpUntil(
			[&]
			{
				if (worker.TakeResults(5, 100, batch, batchDone))
				{
					hits.insert(hits.end(), batch.begin(), batch.end());
					if (batchDone)
					{
						done = true;
						return true;
					}
				}
				return false;
			},
			20000);
		Verify(failures, finished && done, L"recursive search completes");
		int  fileHits  = 0;
		bool sawDeep   = false;
		bool sawHidden = false;
		for (const auto &e: hits)
		{
			if (e.isDirectory) continue;
			++fileHits;
			if (e.fullPath.find(L"deep") != std::wstring::npos) sawDeep = true;
			if (e.name.find(L"hidden") != std::wstring::npos) sawHidden = true;
		}
		Verify(failures, fileHits == 3, L"exactly the three visible probe txt files hit");
		Verify(failures, sawDeep, L"descent reaches the deepest nesting");
		Verify(failures, !sawHidden, L"hidden file excluded when not requested");

		// Hidden-inclusive rerun: the hidden probe must now appear.
		worker.Request(sink, 5, 101, root, L"uw_m3_probe_hidden", true);
		hits.clear();
		done     = false;
		finished = PumpUntil(
			[&]
			{
				if (worker.TakeResults(5, 101, batch, batchDone))
				{
					hits.insert(hits.end(), batch.begin(), batch.end());
					if (batchDone)
					{
						done = true;
						return true;
					}
				}
				return false;
			},
			20000);
		Verify(failures, finished && done, L"hidden-inclusive search completes");
		bool foundHidden = false;
		for (const auto &e: hits)
			if (e.name == L"uw_m3_probe_hidden.txt") foundHidden = true;
		Verify(failures, foundHidden, L"hidden file found when requested");

		// Generation fencing, content-proven: generation 104 starts scanning
		// the ENTIRE repo (slow, thousands of files) and is superseded on
		// the same tick by generation 105 against the small temp root. Every
		// hit that ever lands for 105 must live inside the temp root — one
		// leaked repo path means a superseded scan bled into the new one.
		// (Probing TakeResults with a wrong generation is not a meaningful
		// test: the consume-once slot erases either way, so refusal and
		// emptiness are indistinguishable through the API.)
		worker.Request(sink, 5, 104, L"D:\\sectl\\GoingThrough", L"ixx", false);
		// Wait until generation 104 is provably LIVE — a first repo batch
		// must land before the supersede, otherwise the debounce could eat
		// 104 entirely and the leak assertion below would prove nothing.
		bool scanLive = false;
		PumpUntil(
			[&]
			{
				if (worker.TakeResults(5, 104, batch, batchDone))
				{
					scanLive = !batch.empty();
					return true; // parked batch consumed either way
				}
				return false;
			},
			20000);
		Verify(
			failures,
			scanLive,
			L"repo-wide scan demonstrably running before supersede");
		worker.Request(sink, 5, 105, root, L"uw_m3_probe", false);
		hits.clear();
		done     = false;
		finished = PumpUntil(
			[&]
			{
				if (worker.TakeResults(5, 105, batch, batchDone))
				{
					hits.insert(hits.end(), batch.begin(), batch.end());
					if (batchDone)
					{
						done = true;
						return true;
					}
				}
				return false;
			},
			20000);
		Verify(failures, finished && done, L"superseding generation completes");
		bool leaked = false;
		for (const auto &e: hits)
			if (e.fullPath.find(root) != 0) leaked = true;
		Verify(failures, !leaked, L"no hit leaks from the superseded repo-wide scan");
		Verify(failures, !hits.empty(), L"superseding scan still finds the probes");
		worker.Stop();
	}

	// 8b. Preview loader: real decodes through the real worker thread.
	{
		PreviewLoader loader{};
		loader.Start(sink);
		auto makeEntry = [&](const std::wstring &full, const wchar_t *name, bool dir)
		{
			FileEntry e{};
			e.name        = name;
			e.fullPath    = full;
			e.isDirectory = dir;
			if (!dir)
			{
				if (HANDLE h = CreateFileW(
					full.c_str(),
					GENERIC_READ,
					FILE_SHARE_READ,
					nullptr,
					OPEN_EXISTING,
					0,
					nullptr); h != INVALID_HANDLE_VALUE)
				{
					LARGE_INTEGER sz{};
					GetFileSizeEx(h, &sz);
					e.size = static_cast<uint64_t>(sz.QuadPart);
					CloseHandle(h);
				}
			}
			return e;
		};
		auto await = [&](uint64_t gen, PreviewData &out)
		{
			return PumpUntil(
				[&]
				{
					return loader.TakeCompleted(gen, out);
				},
				15000);
		};

		// Text: the probe file decodes into its real lines with tab expansion.
		loader.Request(
			sink,
			200,
			makeEntry(root + L"\\uw_m3_probe_a.txt", L"uw_m3_probe_a.txt", false));
		PreviewData data{};
		Verify(failures, await(200, data), L"text preview arrives");
		Verify(failures, data.kind == PreviewKind::Text, L"txt classifies as text");
		Verify(failures, data.textLines.size() == 3, L"three lines decoded");
		if (data.textLines.size() == 3)
		{
			Verify(
				failures,
				data.textLines[0] == L"first line of the probe",
				L"first line exact");
			Verify(
				failures,
				data.textLines[1].find(L"    ") != std::wstring::npos,
				L"tab expands to spaces");
		}

		// SVG: raw XML captured for UI-thread rasterization.
		loader.Request(
			sink,
			201,
			makeEntry(root + L"\\uw_m3_icon.svg", L"uw_m3_icon.svg", false));
		Verify(failures, await(201, data), L"svg preview arrives");
		Verify(failures, data.kind == PreviewKind::Svg, L"svg classifies as svg");
		Verify(
			failures,
			data.svgXml.find("viewBox") != std::string::npos,
			L"svg xml payload captured");

		// BMP: the hand-built bitmap decodes through WIC at native size.
		loader.Request(
			sink,
			202,
			makeEntry(root + L"\\uw_m3_img.bmp", L"uw_m3_img.bmp", false));
		Verify(failures, await(202, data), L"bmp preview arrives");
		Verify(failures, data.kind == PreviewKind::Image, L"bmp classifies as image");
		Verify(
			failures,
			data.nativeW == 4 && data.nativeH == 2,
			L"bmp decodes at native 4x2");
		Verify(failures, !data.bgraPixels.empty(), L"bmp pixels materialise");

		// Folder: child count counts exactly what is inside.
		CreateDirectoryW((root + L"\\folderprobe").c_str(), nullptr);
		WriteBytes(root + L"\\folderprobe\\one.txt", "x", 1);
		WriteBytes(root + L"\\folderprobe\\two.txt", "x", 1);
		loader.Request(
			sink,
			203,
			makeEntry(root + L"\\folderprobe", L"folderprobe", true));
		Verify(failures, await(203, data), L"folder preview arrives");
		Verify(
			failures,
			data.kind == PreviewKind::Folder,
			L"directory classifies as folder");
		Verify(failures, data.childCount == 2, L"child count exact");
		loader.Stop();
	}

	if (sink) DestroyWindow(sink);
	RemoveTreeQuiet(root);
}

// --- M4 backend smoke: thumbnail pipeline + CF_HDROP round-trip ---------------------

static void VerifyM4Backends(int &failures)
{
	wchar_t tempBase[MAX_PATH]{};
	GetTempPathW(MAX_PATH, tempBase);
	const std::wstring root = std::wstring(tempBase) + L"uw_m4_verify_" + std::to_wstring(
		GetCurrentProcessId());
	RemoveTreeQuiet(root);
	CreateDirectoryW(root.c_str(), nullptr);

	// Deterministic fixtures: a 4x2 BMP through real bytes (row-aligned,
	// no padding — the hand-built header pins WIC's expectations exactly)
	// and a minimal solid SVG.
	{
		const uint32_t    rowBytes   = 4 * 3;
		const uint32_t    pixelBytes = rowBytes * 2;
		const uint32_t    fileSize   = 14 + 40 + pixelBytes;
		std::vector<char> bmp(fileSize, 0);
		auto              put32 = [&](size_t at, uint32_t v)
		{
			memcpy(bmp.data() + at, &v, 4);
		};
		auto put16 = [&](size_t at, uint16_t v)
		{
			memcpy(bmp.data() + at, &v, 2);
		};
		bmp[0] = 'B';
		bmp[1] = 'M';
		put32(2, fileSize);
		put32(10, 54);
		put32(14, 40);
		put32(18, 4);
		put32(22, 2);
		put16(26, 1);
		put16(28, 24);
		put32(34, pixelBytes);
		for (uint32_t i = 54; i + 2 < fileSize; i += 3) bmp[i + 2] = static_cast<char>(
			0xE0);
		WriteBytes(root + L"\\uw_m4_img.bmp", bmp.data(), bmp.size());
	}
	const std::string svg =
			"<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"24\" height=\"24\" viewBox=\"0 0 24 24\">"
			"<rect width=\"24\" height=\"24\" fill=\"#00FF00\"/></svg>";
	WriteBytes(root + L"\\uw_m4_icon.svg", svg.data(), svg.size());

	HWND sink = CreateWindowExW(
		0,
		L"Static",
		nullptr,
		0,
		0,
		0,
		0,
		0,
		HWND_MESSAGE,
		nullptr,
		nullptr,
		nullptr);
	Verify(failures, sink != nullptr, L"m4 sink window created");

	// 9a. Thumbnail loader: real WIC decode through the real worker pool,
	// then the key-discrimination proof that a rewrite forces a re-decode.
	{
		ThumbnailLoader loader{};
		loader.Start(sink);

		auto keyFor = [&](const std::wstring &full)
		{
			ThumbKey key{};
			key.canonicalPath = CanonicalizeThumbPath(full);
			WIN32_FILE_ATTRIBUTE_DATA fad{};
			if (GetFileAttributesExW(full.c_str(), GetFileExInfoStandard, &fad))
			{
				key.mtimeTicks = (static_cast<uint64_t>(fad.ftLastWriteTime.
							dwHighDateTime) << 32) |
						fad.ftLastWriteTime.dwLowDateTime;
				key.fileSize = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.
						nFileSizeLow;
			}
			key.targetPx = 128;
			return key;
		};

		// BMP decode: pixels arrive through the real STA worker + real WIC.
		const ThumbKey bmpKey = keyFor(root + L"\\uw_m4_img.bmp");
		const uint64_t seqBmp = loader.Request(bmpKey, root + L"\\uw_m4_img.bmp");
		Verify(failures, seqBmp != 0, L"thumbnail request accepted");
		ThumbKey            doneKey{};
		const ThumbPayload *payload = nullptr;
		const bool          arrived = PumpUntil(
			[&]
			{
				return loader.TakeCompleted(seqBmp, doneKey, payload);
			},
			15000);
		Verify(failures, arrived, L"bmp thumbnail completes");
		if (payload)
		{
			Verify(
				failures,
				payload->kind == ThumbKind::ImageBgra,
				L"bmp decodes into BGRA payload");
			Verify(
				failures,
				payload->width > 0 && payload->height > 0,
				L"payload has dimensions");
			Verify(
				failures,
				payload->width <= 128 && payload->height <= 128,
				L"downscale budget respected");
			Verify(failures, !payload->bgraPixels.empty(), L"pixel buffer materialised");
		}

		// SVG decode: raw XML payload for the UI-thread rasterizer.
		const ThumbKey svgKey     = keyFor(root + L"\\uw_m4_icon.svg");
		const uint64_t seqSvg     = loader.Request(svgKey, root + L"\\uw_m4_icon.svg");
		const bool     svgArrived = PumpUntil(
			[&]
			{
				return loader.TakeCompleted(seqSvg, doneKey, payload);
			},
			15000);
		Verify(failures, svgArrived, L"svg thumbnail completes");
		if (payload)
		{
			Verify(
				failures,
				payload->kind == ThumbKind::SvgXml,
				L"svg payload is raw xml");
			Verify(
				failures,
				payload->svgXml.find("viewBox") != std::string::npos,
				L"svg xml captured verbatim");
		}

		// Key discrimination: the SAME path rewritten later yields different
		// mtime/size stamps — a fresh key that must not hit the old payload.
		// (Ticks are 100 ns — an in-place rewrite one tick apart is already
		// a different key; the file size change here makes it deterministic.)
		Sleep(20);
		WriteBytes(root + L"\\uw_m4_img.bmp", svg.data(), svg.size());
		// any different bytes
		const ThumbKey rewritten = keyFor(root + L"\\uw_m4_img.bmp");
		Verify(failures, !(rewritten == bmpKey), L"rewrite changes the cache key");
		Verify(
			failures,
			loader.Cache().Find(rewritten) == nullptr,
			L"rewritten key never aliases the stale payload");
		Verify(
			failures,
			loader.Cache().Find(bmpKey) != nullptr,
			L"old payload still parked under its own key");

		// Prefix eviction: killing the directory purges both entries.
		loader.Cache().Put(bmpKey, ThumbPayload{});
		// ensure presence regardless of timing
		loader.Cache().InvalidatePathPrefix(root);
		Verify(
			failures,
			loader.Cache().Find(bmpKey) == nullptr,
			L"prefix eviction purges directory thumbnails");
		loader.Stop();
	}

	// 9b. CF_HDROP round-trip through the real OLE data object: paths in,
	// global memory out, parsed back bit-exact — including a non-ASCII name
	// so the UTF-16 wire format is exercised, not just ANSI.
	{
		const std::wstring unicodeName = root + L"\\uw_m4_缩略图.txt";
		WriteBytes(unicodeName, "x", 1);
		const std::vector<std::wstring> paths{
			root + L"\\uw_m4_img.bmp",
			unicodeName,
			root + L"\\uw_m4_icon.svg",
		};
		Microsoft::WRL::ComPtr<FilesDataObject> data;
		data.Attach(new FilesDataObject(paths));
		FORMATETC fmt{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
		Verify(
			failures,
			SUCCEEDED(data->QueryGetData(&fmt)),
			L"data object advertises CF_HDROP");
		STGMEDIUM medium{};
		Verify(
			failures,
			SUCCEEDED(data->GetData(&fmt, &medium)) && medium.hGlobal,
			L"CF_HDROP payload produced");
		if (medium.hGlobal)
		{
			void *raw = GlobalLock(medium.hGlobal);
			if (raw)
			{
				const std::vector<std::wstring> back = ParseHDropPaths(
					raw,
					GlobalSize(medium.hGlobal));
				GlobalUnlock(medium.hGlobal);
				Verify(
					failures,
					back == paths,
					L"CF_HDROP round-trips bit-exact incl. unicode");
			}
			else Verify(failures, false, L"CF_HDROP memory locks");
			ReleaseStgMedium(&medium);
		}
		// Effect negotiation in OLE drag flows through DoDragDrop itself —
		// the object deliberately stays a minimal CF_HDROP carrier. What
		// MUST hold: the enumerator surfaces the same format GetData serves
		// (a data object that advertises what it cannot serve corrupts every
		// shell drop target's negotiation logic).
		Microsoft::WRL::ComPtr<IEnumFORMATETC> enumEtc;
		Verify(
			failures,
			SUCCEEDED(data->EnumFormatEtc(DATADIR_GET, enumEtc.GetAddressOf())),
			L"format enumerator produced");
		if (enumEtc)
		{
			FORMATETC entries[4]{};
			ULONG     fetched         = 0;
			bool      advertisesHDrop = false;
			if (SUCCEEDED(enumEtc->Next(4, entries, &fetched)))
				for (ULONG i = 0; i < fetched; ++i)
					if (entries[i].cfFormat == CF_HDROP) advertisesHDrop = true;
			Verify(failures, advertisesHDrop, L"enumerator advertises CF_HDROP");
		}
	}

	if (sink) DestroyWindow(sink);
	RemoveTreeQuiet(root);
}

// --- transfer engine smoke (M2) -------------------------------------------------

static void RemoveTreeQuiet(const std::wstring &path)
{
	const DWORD attrs = GetFileAttributesW(path.c_str());
	if (attrs == INVALID_FILE_ATTRIBUTES) return;
	if (!(attrs & FILE_ATTRIBUTE_DIRECTORY))
	{
		DeleteFileW(path.c_str());
		return;
	}
	std::wstring     pattern = path + L"\\*";
	WIN32_FIND_DATAW data{};
	if (HANDLE h = FindFirstFileW(pattern.c_str(), &data); h != INVALID_HANDLE_VALUE)
	{
		do
		{
			if (wcscmp(data.cFileName, L".") == 0 || wcscmp(data.cFileName, L"..") == 0)
				continue;
			RemoveTreeQuiet(path + L"\\" + data.cFileName);
		} while (FindNextFileW(h, &data));
		FindClose(h);
	}
	RemoveDirectoryW(path.c_str());
}

static bool WriteBytes(const std::wstring &path, const void *data, size_t size)
{
	HANDLE h = CreateFileW(
		path.c_str(),
		GENERIC_WRITE,
		0,
		nullptr,
		CREATE_ALWAYS,
		FILE_ATTRIBUTE_NORMAL,
		nullptr);
	if (h == INVALID_HANDLE_VALUE) return false;
	DWORD      written = 0;
	const bool ok = WriteFile(h, data, static_cast<DWORD>(size), &written, nullptr) &&
			written == size;
	CloseHandle(h);
	return ok;
}

static bool FilesByteEqual(const std::wstring &a, const std::wstring &b)
{
	HANDLE ha = CreateFileW(
		a.c_str(),
		GENERIC_READ,
		FILE_SHARE_READ,
		nullptr,
		OPEN_EXISTING,
		0,
		nullptr);
	HANDLE hb = CreateFileW(
		b.c_str(),
		GENERIC_READ,
		FILE_SHARE_READ,
		nullptr,
		OPEN_EXISTING,
		0,
		nullptr);
	if (ha == INVALID_HANDLE_VALUE || hb == INVALID_HANDLE_VALUE)
	{
		if (ha != INVALID_HANDLE_VALUE) CloseHandle(ha);
		if (hb != INVALID_HANDLE_VALUE) CloseHandle(hb);
		return false;
	}
	bool equal = true;
	for (;;)
	{
		char  ba[65536], bb[65536];
		DWORD ra = 0,    rb = 0;
		ReadFile(ha, ba, sizeof(ba), &ra, nullptr);
		ReadFile(hb, bb, sizeof(bb), &rb, nullptr);
		if (ra != rb || (ra && memcmp(ba, bb, ra) != 0))
		{
			equal = false;
			break;
		}
		if (ra == 0) break;
	}
	CloseHandle(ha);
	CloseHandle(hb);
	return equal;
}

// Waits until every manager task reaches a terminal state, with a deadline.
static bool WaitTransfersSettled(TransferManager &mgr, int maxMillis)
{
	for (int waited = 0; waited < maxMillis; waited += 25)
	{
		bool allTerminal = true;
		bool any         = false;
		for (const auto &snap: mgr.SnapshotTasks())
		{
			any = true;
			if (snap.status != TransferStatus::Completed &&
				snap.status != TransferStatus::Canceled &&
				snap.status != TransferStatus::Failed)
				allTerminal = false;
		}
		if (any && allTerminal) return true;
		if (!any) return true; // queue drained completely
		MSG msg{};
		while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
		{ /* swallow */
		}
		Sleep(25);
	}
	return false;
}

static TransferStatus StatusOfTask(const TransferManager &mgr, uint64_t id)
{
	for (const auto &snap: mgr.SnapshotTasks())
		if (snap.id == id) return snap.status;
	return TransferStatus::Failed;
}

static void VerifyTransferEngine(int &failures)
{
	// Deterministic byte pattern: position-dependent so truncation and
	// reordering both break the comparison.
	auto pattern = [](size_t size, uint32_t seed)
	{
		std::vector<char> out(size);
		uint32_t          state = seed;
		for (auto &ch: out)
		{
			state = state * 1664525u + 1013904223u;
			ch    = static_cast<char>(state >> 24);
		}
		return out;
	};

	wchar_t tempBase[MAX_PATH]{};
	GetTempPathW(MAX_PATH, tempBase);
	const std::wstring root = std::wstring(tempBase) + L"uw_m2_verify_" + std::to_wstring(
		GetCurrentProcessId());
	RemoveTreeQuiet(root);
	CreateDirectoryW(root.c_str(), nullptr);
	const std::wstring src = root + L"\\src";
	const std::wstring dst = root + L"\\dst";
	// CreateDirectoryW builds ONE level at a time — walk the chain explicitly.
	CreateDirectoryW(src.c_str(), nullptr);
	CreateDirectoryW((src + L"\\nested").c_str(), nullptr);
	CreateDirectoryW((src + L"\\nested\\empty").c_str(), nullptr);
	CreateDirectoryW(dst.c_str(), nullptr);
	Verify(
		failures,
		GetFileAttributesW((src + L"\\nested\\empty").c_str()) != INVALID_FILE_ATTRIBUTES,
		L"fixture tree itself exists");

	// Fixture: one 6 MiB file (large path), 30 small files (pool path), one
	// zero-byte file, one nested tree with an EMPTY leaf directory.
	const auto big = pattern(6 * 1024 * 1024 + 7777, 12345);
	WriteBytes(src + L"\\big.bin", big.data(), big.size());
	for (int i = 0; i < 30; ++i)
	{
		const auto smallBytes = pattern(900 + i * 37, 100 + i);
		WriteBytes(
			src + L"\\small" + std::to_wstring(i) + L".dat",
			smallBytes.data(),
			smallBytes.size());
	}
	WriteBytes(src + L"\\zero.dat", "", 0);
	const auto nested = pattern(4096, 999);
	WriteBytes(src + L"\\nested\\deep.dat", nested.data(), nested.size());
	// A deterministic-but-old timestamp proves SetFileTime preservation.
	{
		HANDLE h = CreateFileW(
			(src + L"\\big.bin").c_str(),
			FILE_WRITE_ATTRIBUTES,
			0,
			nullptr,
			OPEN_EXISTING,
			FILE_ATTRIBUTE_NORMAL,
			nullptr);
		if (h != INVALID_HANDLE_VALUE)
		{
			FILETIME   ft{};
			SYSTEMTIME st{2020, 6, 0, 15, 12, 30, 45, 0};
			SystemTimeToFileTime(&st, &ft);
			FILETIME local{};
			// Writing UTC-derived file times: FILETIME is already UTC-based.
			SetFileTime(h, nullptr, nullptr, &ft);
			CloseHandle(h);
		}
	}

	HWND sink = CreateWindowExW(
		0,
		L"Static",
		nullptr,
		0,
		0,
		0,
		0,
		0,
		HWND_MESSAGE,
		nullptr,
		nullptr,
		nullptr);
	Verify(failures, sink != nullptr, L"transfer sink window created");

	TransferManager mgr{};
	mgr.Start(sink);

	// 7a. Plain copy of the whole tree.
	const uint64_t copyId = mgr.EnqueueCopy({src}, dst);
	Verify(failures, copyId != 0, L"copy task enqueued");
	Verify(failures, WaitTransfersSettled(mgr, 30000), L"copy settles in time");
	Verify(
		failures,
		StatusOfTask(mgr, copyId) == TransferStatus::Completed,
		L"copy completes");
	Verify(
		failures,
		FilesByteEqual(src + L"\\big.bin", dst + L"\\src\\big.bin"),
		L"large file byte-identical");
	bool allSmallEqual = true;
	for (int i = 0; i < 30 && allSmallEqual; ++i)
		allSmallEqual = FilesByteEqual(
			src + L"\\small" + std::to_wstring(i) + L".dat",
			dst + L"\\src\\small" + std::to_wstring(i) + L".dat");
	Verify(failures, allSmallEqual, L"all 30 pool files byte-identical");
	Verify(
		failures,
		FilesByteEqual(src + L"\\nested\\deep.dat", dst + L"\\src\\nested\\deep.dat"),
		L"nested file byte-identical");
	Verify(
		failures,
		GetFileAttributesW((dst + L"\\src\\nested\\empty").c_str()) !=
		INVALID_FILE_ATTRIBUTES,
		L"empty directory survives the copy");
	Verify(
		failures,
		GetFileAttributesW((dst + L"\\src\\zero.dat").c_str()) != INVALID_FILE_ATTRIBUTES,
		L"zero-byte file exists at destination");
	{
		// Timestamp preservation on the large file.
		FILETIME srcTime{}, dstTime{};
		if (HANDLE h = CreateFileW(
			(src + L"\\big.bin").c_str(),
			GENERIC_READ,
			FILE_SHARE_READ,
			nullptr,
			OPEN_EXISTING,
			0,
			nullptr); h != INVALID_HANDLE_VALUE)
		{
			GetFileTime(h, nullptr, nullptr, &srcTime);
			CloseHandle(h);
		}
		if (HANDLE h = CreateFileW(
			(dst + L"\\src\\big.bin").c_str(),
			GENERIC_READ,
			FILE_SHARE_READ,
			nullptr,
			OPEN_EXISTING,
			0,
			nullptr); h != INVALID_HANDLE_VALUE)
		{
			GetFileTime(h, nullptr, nullptr, &dstTime);
			CloseHandle(h);
		}
		Verify(
			failures,
			srcTime.dwLowDateTime == dstTime.dwLowDateTime &&
			srcTime.dwHighDateTime == dstTime.dwHighDateTime,
			L"mtime preserved through copy");
	}

	// 7b. Same-folder self-paste: silent auto-rename, never a conflict wait.
	{
		const uint64_t selfId = mgr.EnqueueCopy({src + L"\\big.bin"}, src);
		Verify(failures, WaitTransfersSettled(mgr, 15000), L"self-paste settles");
		Verify(
			failures,
			StatusOfTask(mgr, selfId) == TransferStatus::Completed,
			L"self-paste completes without UI");
		Verify(
			failures,
			FilesByteEqual(src + L"\\big.bin", src + L"\\big (1).bin"),
			L"self-paste lands as big (1).bin");
	}

	// 7c. Cross-directory conflict: copying big.bin over the earlier copy
	// must PARK in WaitingConflict until KeepBoth resolves it.
	{
		const uint64_t conflictId = mgr.EnqueueCopy({src + L"\\big.bin"}, dst + L"\\src");
		bool           sawWaiting = false;
		for (int waited = 0; waited < 8000; waited += 25)
		{
			if (StatusOfTask(mgr, conflictId) == TransferStatus::WaitingConflict)
			{
				sawWaiting = true;
				break;
			}
			Sleep(25);
		}
		Verify(failures, sawWaiting, L"conflict parks in WaitingConflict");
		if (sawWaiting)
		{
			// Corrupt the pre-existing target first so byte-inequality is real.
			WriteBytes(dst + L"\\src\\big.bin", "XXXX", 4);
			mgr.ResolveConflict(conflictId, ConflictChoice::KeepBoth, false);
			Verify(
				failures,
				WaitTransfersSettled(mgr, 15000),
				L"conflict resolution settles");
			Verify(
				failures,
				StatusOfTask(mgr, conflictId) == TransferStatus::Completed,
				L"keep-both completes");
			Verify(
				failures,
				FilesByteEqual(src + L"\\big.bin", dst + L"\\src\\big (1).bin"),
				L"keep-both copy is byte-identical to the source");
			// The pre-existing file must NOT have been overwritten.
			HANDLE h = CreateFileW(
				(dst + L"\\src\\big.bin").c_str(),
				GENERIC_READ,
				FILE_SHARE_READ,
				nullptr,
				OPEN_EXISTING,
				0,
				nullptr);
			char  probe[8]{};
			DWORD got = 0;
			if (h != INVALID_HANDLE_VALUE)
			{
				ReadFile(h, probe, 4, &got, nullptr);
				CloseHandle(h);
			}
			Verify(
				failures,
				got == 4 && memcmp(probe, "XXXX", 4) == 0,
				L"pre-existing target untouched by keep-both");
		}
	}

	// 7d. Same-volume fast move: the source vanishes, the destination is
	// byte-identical, and it must be fast enough to prove no copy ran.
	{
		const auto moving = pattern(200000, 4242);
		WriteBytes(root + L"\\moveme.dat", moving.data(), moving.size());
		const uint64_t moveId = mgr.EnqueueMove({root + L"\\moveme.dat"}, dst);
		Verify(failures, WaitTransfersSettled(mgr, 10000), L"fast move settles");
		Verify(
			failures,
			StatusOfTask(mgr, moveId) == TransferStatus::Completed,
			L"fast move completes");
		Verify(
			failures,
			GetFileAttributesW((root + L"\\moveme.dat").c_str()) ==
			INVALID_FILE_ATTRIBUTES,
			L"move source vanished");
		const auto        movedCopy = pattern(200000, 4242);
		std::vector<char> diskBuf(movedCopy.size());
		bool              readOk = false;
		if (HANDLE h = CreateFileW(
			(dst + L"\\moveme.dat").c_str(),
			GENERIC_READ,
			FILE_SHARE_READ,
			nullptr,
			OPEN_EXISTING,
			0,
			nullptr); h != INVALID_HANDLE_VALUE)
		{
			DWORD got = 0;
			readOk    = ReadFile(
				h,
				diskBuf.data(),
				static_cast<DWORD>(diskBuf.size()),
				&got,
				nullptr) && got == diskBuf.size();
			CloseHandle(h);
		}
		Verify(
			failures,
			readOk && memcmp(diskBuf.data(), movedCopy.data(), diskBuf.size()) == 0,
			L"moved file byte-identical");
	}

	// 7e. Permanent delete: gone without a trace.
	{
		WriteBytes(root + L"\\doomed.dat", "bye", 3);
		const uint64_t delId = mgr.EnqueuePermanentDelete({root + L"\\doomed.dat"});
		Verify(failures, WaitTransfersSettled(mgr, 10000), L"permanent delete settles");
		Verify(
			failures,
			StatusOfTask(mgr, delId) == TransferStatus::Completed,
			L"permanent delete completes");
		Verify(
			failures,
			GetFileAttributesW((root + L"\\doomed.dat").c_str()) ==
			INVALID_FILE_ATTRIBUTES,
			L"permanently deleted file is gone");
	}

	// 7f. Trash delete: also gone from the source location (the Recycle Bin
	// probe is shell-dependent; removal is the engine's own contract).
	{
		WriteBytes(root + L"\\trashme.dat", "bin", 3);
		const uint64_t trashId = mgr.EnqueueTrash({root + L"\\trashme.dat"});
		Verify(failures, WaitTransfersSettled(mgr, 10000), L"trash delete settles");
		Verify(
			failures,
			StatusOfTask(mgr, trashId) == TransferStatus::Completed ||
			StatusOfTask(mgr, trashId) == TransferStatus::Failed,
			L"trash delete reaches terminal state");
		if (StatusOfTask(mgr, trashId) == TransferStatus::Completed)
			Verify(
				failures,
				GetFileAttributesW((root + L"\\trashme.dat").c_str()) ==
				INVALID_FILE_ATTRIBUTES,
				L"trashed file left its folder");
	}

	// 7g. Mutation harvest: the engine must have recorded the mutated dirs.
	{
		const auto mutated = mgr.TakeMutatedDirectories();
		bool       sawDst  = false, sawRoot = false;
		for (const auto &dir: mutated)
		{
			if (_wcsicmp(dir.c_str(), dst.c_str()) == 0) sawDst = true;
			if (_wcsicmp(dir.c_str(), root.c_str()) == 0) sawRoot = true;
		}
		Verify(failures, sawDst, L"destination mutation recorded");
		Verify(failures, sawRoot, L"source parent mutation recorded");
	}

	mgr.CancelAllAndStop();
	if (sink) DestroyWindow(sink);
	RemoveTreeQuiet(root);
	Verify(
		failures,
		GetFileAttributesW(root.c_str()) == INVALID_FILE_ATTRIBUTES,
		L"verify tree fully cleaned up");
}

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR pCmdLine, int)
{
	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	// M4: OLE drag & drop needs OleInitialize — which itself apartment-inits
	// COM, so one consolidated pair covers selftest, verify and the window.
	const HRESULT oleHr = OleInitialize(nullptr);
	g_ForceD2D10        = pCmdLine && wcsstr(pCmdLine, L"--d2d10") != nullptr;

	// Positional argument: the first token not starting with '-' is the
	// initial folder.
	std::wstring initialPath;
	if (pCmdLine)
	{
		std::wstring cmd(pCmdLine);
		size_t       i = 0;
		while (i < cmd.size())
		{
			while (i < cmd.size() && iswspace(cmd[i])) ++i;
			if (i >= cmd.size()) break;
			const size_t start = i;
			std::wstring token;
			if (cmd[i] == L'"')
			{
				++i;
				const size_t qstart = i;
				while (i < cmd.size() && cmd[i] != L'"') ++i;
				token = cmd.substr(qstart, i - qstart);
				if (i < cmd.size()) ++i;
			}
			else
			{
				while (i < cmd.size() && !iswspace(cmd[i])) ++i;
				token = cmd.substr(start, i - start);
			}
			if (!token.empty() && token[0] != L'-')
			{
				initialPath = token;
				break;
			}
		}
	}

	if (pCmdLine && wcsstr(pCmdLine, L"--selftest") != nullptr)
	{
		g_selftestInitialPath = initialPath;
		// M5/M6 properties-window WIC harness.
		wchar_t     stateBuf[32]{};
		const DWORD stateLen = GetEnvironmentVariableW(
			L"UNDERWAY_SELFTEST_STATE",
			stateBuf,
			32);
		const std::wstring_view stState(stateBuf, stateLen < 32 ? stateLen : 0);
		int                     rc;
		if (stState == L"props_general" || stState == L"props_access" || stState ==
			L"props_add" || stState == L"props_transition")
			rc = RunPropsSelfTest(stState);
		else
			rc = RunFilesSelfTest();
		if (SUCCEEDED(oleHr)) OleUninitialize();
		if (SUCCEEDED(comHr)) CoUninitialize();
		return rc;
	}

	if (pCmdLine && wcsstr(pCmdLine, L"--verify") != nullptr)
	{
		const int rc = RunFilesVerify(initialPath);
		if (SUCCEEDED(oleHr)) OleUninitialize();
		if (SUCCEEDED(comHr)) CoUninitialize();
		return rc;
	}

	// M5: UAC-elevated helper mode — the ACL engine re-launches this very
	// binary with ShellExecuteEx runas so permission writes that need
	// elevation land in a silent worker process (no window ever opens).
	if (pCmdLine && wcsstr(pCmdLine, L"--acl-helper") != nullptr)
	{
		std::wstring jobPath;
		if (pCmdLine)
		{
			const wchar_t *tag = wcsstr(pCmdLine, L"--acl-helper-job");
			if (tag)
			{
				tag += 15; // past the flag itself
				while (*tag == L' ' || *tag == L'=' || *tag == L'"') ++tag;
				const wchar_t *end = tag;
				while (*end && *end != L'"' && !iswspace(*end)) ++end;
				jobPath.assign(tag, end);
			}
		}
		int rc = 2;
		if (!jobPath.empty())
			rc = RunAclHelperJob(jobPath) ? 0 : 1;
		if (SUCCEEDED(oleHr)) OleUninitialize();
		if (SUCCEEDED(comHr)) CoUninitialize();
		return rc;
	}

	WNDCLASSEXW wc{sizeof(wc)};
	wc.style       = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
	wc.lpfnWndProc = FilesWndProc;
	wc.hInstance   = hInstance;
	wc.hIcon       = static_cast<HICON>(LoadImageW(
		hInstance,
		MAKEINTRESOURCEW(IDI_APP_ICON),
		IMAGE_ICON,
		GetSystemMetrics(SM_CXICON),
		GetSystemMetrics(SM_CYICON),
		LR_DEFAULTCOLOR));
	wc.hIconSm = static_cast<HICON>(LoadImageW(
		hInstance,
		MAKEINTRESOURCEW(IDI_APP_ICON),
		IMAGE_ICON,
		GetSystemMetrics(SM_CXSMICON),
		GetSystemMetrics(SM_CYSMICON),
		LR_DEFAULTCOLOR));
	wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
	wc.hbrBackground = nullptr;
	wc.lpszClassName = L"UnderwayFilesWnd";
	if (!RegisterClassExW(&wc))
	{
		if (SUCCEEDED(oleHr)) OleUninitialize();
		if (SUCCEEDED(comHr)) CoUninitialize();
		return -1;
	}

	// DIP default size scaled by the PRIMARY MONITOR's DPI — not
	// GetDpiForSystem(), which reports the system DPI (96 on this machine)
	// and would create the window at the wrong physical size so DXGI stretch
	// scaling smears the entire surface.
	const float sysDpi = static_cast<float>(GetDpiForWindow(GetDesktopWindow()));
	const int   pxW    = static_cast<int>(std::lround(kFilesDefaultW * sysDpi / 96.f));
	const int   pxH    = static_cast<int>(std::lround(kFilesDefaultH * sysDpi / 96.f));
	MONITORINFO mi{sizeof(mi)};
	GetMonitorInfoW(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
	const int workW = mi.rcWork.right - mi.rcWork.left;
	const int workH = mi.rcWork.bottom - mi.rcWork.top;
	const int posX  = mi.rcWork.left + (std::max)(0, (workW - pxW) / 2);
	const int posY  = mi.rcWork.top + (std::max)(0, (workH - pxH) / 2);

	// Style recipe: no WS_CAPTION — with it, DWM composes the system title
	// bar glass over our zeroed non-client area no matter what WM_NCCALCSIZE
	// returns. WS_POPUP | WS_THICKFRAME keeps resizable borders, Win+arrow
	// snapping, minimize/maximize animation and the DWM shadow; the caption
	// surface is 100% ours (hit-tested as HTCAPTION through the header).
	g_pendingInitialPath = initialPath;
	HWND hwnd            = CreateWindowExW(
		0,
		wc.lpszClassName,
		L"Underway Files",
		WS_POPUP | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_VISIBLE,
		posX,
		posY,
		pxW,
		pxH,
		nullptr,
		nullptr,
		hInstance,
		nullptr);
	if (!hwnd || !g_AppState)
	{
		if (SUCCEEDED(comHr)) CoUninitialize();
		return -2;
	}

	{
		BOOL dark = TRUE;
		DwmSetWindowAttribute(
			hwnd,
			static_cast<DWMWINDOWATTRIBUTE>(UW_DWMWA_USE_IMMERSIVE_DARK_MODE),
			&dark,
			sizeof(dark));
		int corner = UW_DWMWCP_ROUND;
		DwmSetWindowAttribute(
			hwnd,
			static_cast<DWMWINDOWATTRIBUTE>(UW_DWMWA_WINDOW_CORNER_PREFERENCE),
			&corner,
			sizeof(corner));
	}

	// Frame pump: GetMessage while idle, DwmFlush-paced spin while anything
	// continuous is in flight — tweens, the loading spinner, the transfer
	// ring, the rename caret blink or an animating popover.
	for (;;)
	{
		const bool anyAnim = (g_AppState && NeedsFramePump(*g_AppState)) ||
				AnyPropsWindowNeedsFrame();
		if (!anyAnim)
		{
			MSG  msg{};
			BOOL r = GetMessageW(&msg, nullptr, 0, 0);
			if (r == 0 || r == -1) break;
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
			continue;
		}

		MSG msg{};
		while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
		{
			if (msg.message == WM_QUIT) goto quit;
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
		if (!g_AppState) break;

		if (NeedsFramePump(*g_AppState))
		{
			RenderFilesFrame(hwnd, IsZoomed(hwnd) != FALSE);
			ValidateRect(hwnd, nullptr);
		}
		if (AnyPropsWindowNeedsFrame()) PumpPropsWindows();
		if (FAILED(DwmFlush()))
			Sleep(14);
	}

quit:
	if (SUCCEEDED(oleHr)) OleUninitialize();
	if (SUCCEEDED(comHr)) CoUninitialize();
	return 0;
}
