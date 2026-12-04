module;
#include <algorithm>
#include <cmath>
#include <vector>

export module files.layout;
import shell.layout;

// ---------------------------------------------------------------------------
// files.layout — pure CSD geometry & hit-test logic for UnderwayFiles.
// No Win32, no D2D: everything is window-local DIP math (y-down) so the unit
// tests can pin every rectangle and hit region without a window or a GPU.
// Geometry reference: docs/underway-files-design.md §3 + the M0 plan.
// ---------------------------------------------------------------------------

export constexpr float kFilesHeaderH      = 46.f;
export constexpr float kFilesSidebarW     = 216.f;
export constexpr float kFilesResizeBorder = 6.f;
export constexpr float kFilesMinWindowW   = 640.f;
export constexpr float kFilesMinWindowH   = 420.f;
export constexpr float kFilesDefaultW     = 1080.f;
export constexpr float kFilesDefaultH     = 680.f;

// M1 list/chrome metrics (docs/underway-files-design.md §3).
export constexpr float kFilesTabBarH     = 32.f;  // compact strip, only with 2+ tabs
export constexpr float kFilesColHeaderH  = 30.f;  // Name/Size/Modified label row
export constexpr float kFilesRowH        = 38.f;  // virtual-scroll row pitch
export constexpr float kFilesSizeColW    = 100.f; // right-aligned Size column
export constexpr float kFilesModColW     = 140.f; // right-aligned Modified column
export constexpr float kFilesScrollbarW  = 8.f;   // slim overlay scrollbar
export constexpr float kFilesRowsInsetX  = 8.f;   // rows float 8 DIP off the edges
export constexpr float kFilesRowInnerPad = 14.f;  // icon/text padding inside a row
export constexpr float kFilesRowNameX    = 46.f;  // name text x inside a row (icon + gap)

// M3 efficiency overlays & dual-pane metrics.
export constexpr float kFilesPaneHeaderH    = 28.f;
export constexpr float kFilesSplitterHitW   = 6.f;
// hit width; the visual is still a 1px hairline
export constexpr float kFilesFilterPillH    = 34.f;
export constexpr float kFilesFilterPillMinW = 218.f;
export constexpr float kFilesFilterPillMaxW = 320.f;
export constexpr float kFilesMinSplitRatio  = 0.25f;
export constexpr float kFilesMaxSplitRatio  = 0.75f;

// M4 grid view metrics (docs/underway-files-design.md §3 canvas). Tiles are
// fixed-height cards whose width flexes between a minimum and a cap so the
// grid fills the pane without scattering single tiles across ultra-wide
// windows.
export constexpr float kFilesGridTileMinW           = 114.f;
export constexpr float kFilesGridTileMaxW           = 156.f;
export constexpr float kFilesGridTileH              = 122.f;
export constexpr float kFilesGridGapX               = 10.f;
export constexpr float kFilesGridGapY               = 10.f;
export constexpr float kFilesGridPadX               = 12.f;
export constexpr float kFilesGridPadY               = 10.f;
export constexpr float kFilesGridThumbSize          = 64.f;
export constexpr float kFilesMarqueeThreshold       = 4.f;
// drag distance that arms the rubber band
export constexpr float kFilesMarqueeAutoScrollInset = 28.f;
// viewport edge band that scrolls during marquee

// One pane's content geometry inside the main body: pane header (split mode
// only), tab strip, column header and the virtual list viewport.
export struct PaneLayout
{
	Rect  bounds;     // the pane's full region inside mainBody
	Rect  paneHeader; // 28 DIP path strip in split mode; zero rect in single-pane
	bool  showTabBar{false};
	Rect  tabBar;
	Rect  columnHeader;
	Rect  colName;
	Rect  colSize;
	Rect  colModified; // collapses to zero width below 360 DIP pane width
	bool  showModifiedCol{true};
	bool  showColHeader{true}; // the whole header row hides below 240 DIP pane width
	Rect  listViewport;
	Rect  scrollbarTrack;
	float contentTop{0.f};
};

// Internal geometry constants (not exported — the struct carries the results).
namespace files_geom
{
	constexpr float kHeaderPadX = 12.f; // horizontal margin inside the header bar
	constexpr float kControlGap = 8.f; // spacing between control groups
	constexpr float kBtnSize = 28.f; // square control buttons (28x28, y=9)
	constexpr float kBtnY = 9.f; // (46-28)/2
	constexpr float kCrumbH = 30.f;
	constexpr float kCrumbY = 8.f;
	constexpr float kNavGroupW = 58.f; // back/forward joint capsule
	constexpr float kNavHalfW = 29.f;
	constexpr float kWinBtnHitW = 30.f; // chrome hit rect width (visual circle is 22)
	constexpr float kCloseCenterFromRight = 32.f;
	// close circle center x measured from right edge
	constexpr float kWinBtnPitch = 30.f; // circle-center pitch between window controls
	constexpr float kWideBtnW = 30.f; // split/view buttons are 30 wide
	constexpr float kDividerGap = 12.f; // gap around the window-control divider line
}

// The HT*-style hit regions the CSD window reports for WM_NCHITTEST.
export enum class CsdHitKind
{
	Client,
	Caption,
	ResizeLeft,
	ResizeRight,
	ResizeTop,
	ResizeBottom,
	ResizeTopLeft,
	ResizeTopRight,
	ResizeBottomLeft,
	ResizeBottomRight,
};

// Interactive chrome buttons inside the header bar. `None` doubles as the
// fast rejection for the body area (y >= 46 can never hit a header button).
export enum class FilesChromeButton
{
	None,
	SidebarToggle,
	Search,
	Back,
	Forward,
	Split,
	View,
	Transfer,
	WinMin,
	WinMax,
	WinClose,
};

export struct FilesShellLayout
{
	Rect window;
	Rect sidebarHeader;
	Rect sidebarBody;
	Rect mainHeader;
	Rect mainBody;
	Rect sidebarToggleBtn;
	Rect searchBtn;
	Rect navGroup;
	Rect backBtn;
	Rect forwardBtn;
	Rect breadcrumbBar;
	Rect splitBtn;
	Rect viewBtn;
	Rect transferBtn; // M2: zero rect while showTransferBtn is false
	bool showTransferBtn{false};
	Rect winMinBtn;
	Rect winMaxBtn;
	Rect winCloseBtn;
	bool sidebarVisible{true};

	// M1 content chrome. tabBar collapses to zero height when `showTabBar`
	// is false; the column header and list viewport always exist.
	bool  showTabBar{false};
	Rect  tabBar;
	Rect  columnHeader;
	Rect  colName;
	Rect  colSize;
	Rect  colModified;
	Rect  listViewport;    // rows clip region (below the column header)
	Rect  scrollbarTrack;  // slim strip inside the viewport's right edge
	float contentTop{0.f}; // header bottom + tab bar — where content starts

	// M3 dual panes (paneCount == 1: panes[0] covers all of mainBody without
	// a pane header). The top-level M1 fields above always mirror panes[0]
	// bit-exactly so single-pane consumers never drift.
	int        paneCount{1};
	PaneLayout panes[2];
	bool       splitEnabled{false};
	Rect       splitterRect; // split-mode center seam hit rect (kFilesSplitterHitW wide)
};

// Compute every rectangle of the CSD shell for a window of `w`x`h` DIP.
// The window*Btn rectangles are HIT/HOVER rectangles (full 46px header
// height); the 22px visual circle is their Center(22,22) at render time.
// `showTabBar` inserts the compact 32 DIP tab strip under the header and
// shifts the column header + list viewport down accordingly.
// M3: `splitEnabled` divides mainBody into two panes at `splitRatio`
// (clamped to [kFilesMinSplitRatio, kFilesMaxSplitRatio]); each pane then
// carries its own 28 DIP pane header, tab strip and columns. Single-pane
// output is bit-exact with the pre-split layout.
// M4: `pane0Grid`/`pane1Grid` collapse the meaningless Name/Size/Modified
// column header for a grid-mode pane — the list viewport rises to directly
// below the tab strip and the column click regions zero out.
export inline FilesShellLayout ComputeFilesShellLayout(
	float w,
	float h,
	bool  sidebarVisible,
	bool  showTabBar      = false,
	bool  showTransferBtn = false,
	bool  splitEnabled    = false,
	float splitRatio      = 0.5f,
	bool  showRightTabBar = false,
	bool  pane0Grid       = false,
	bool  pane1Grid       = false)
{
	using namespace files_geom;
	FilesShellLayout L{};
	L.sidebarVisible  = sidebarVisible;
	L.showTabBar      = showTabBar;
	L.showTransferBtn = showTransferBtn;

	const float sw    = sidebarVisible ? kFilesSidebarW : 0.f;
	const float mainX = sw;

	L.window          = Rect::FromSize((std::max)(0.f, w), (std::max)(0.f, h));
	L.sidebarHeader   = {0.f, 0.f, sw, kFilesHeaderH};
	L.sidebarBody     = {0.f, kFilesHeaderH, sw, (std::max)(0.f, h - kFilesHeaderH)};
	const float mainW = (std::max)(0.f, w - mainX);
	L.mainHeader      = {mainX, 0.f, mainW, kFilesHeaderH};
	L.mainBody        = {mainX, kFilesHeaderH, mainW, (std::max)(0.f, h - kFilesHeaderH)};

	// Left edge: the sidebar toggle keeps its x=12 slot in both states, so
	// the muscle-memory target never moves when the sidebar folds away.
	L.sidebarToggleBtn = {kHeaderPadX, kBtnY, kBtnSize, kBtnSize};
	if (sidebarVisible)
	{
		L.searchBtn = {sw - kHeaderPadX - kBtnSize, kBtnY, kBtnSize, kBtnSize};
	}
	else
	{
		L.searchBtn = {
			mainX + kHeaderPadX + kBtnSize + kControlGap,
			kBtnY,
			kBtnSize,
			kBtnSize
		};
	}

	const float navGroupX = sidebarVisible
		                        ? mainX + kHeaderPadX
		                        : mainX + kHeaderPadX + kBtnSize + kControlGap + kBtnSize
		                        + kControlGap;
	L.navGroup   = {navGroupX, kBtnY, kNavGroupW, kBtnSize};
	L.backBtn    = {navGroupX, kBtnY, kNavHalfW, kBtnSize};
	L.forwardBtn = {navGroupX + kNavHalfW, kBtnY, kNavHalfW, kBtnSize};

	// Window controls, from the right edge inwards. Hit rectangles span the
	// full header height so the topmost pixel rows still trigger the buttons.
	L.winCloseBtn = {
		w - kCloseCenterFromRight - kWinBtnHitW * 0.5f,
		0.f,
		kWinBtnHitW,
		kFilesHeaderH
	};
	L.winMaxBtn = {
		w - (kCloseCenterFromRight + kWinBtnPitch) - kWinBtnHitW * 0.5f,
		0.f,
		kWinBtnHitW,
		kFilesHeaderH
	};
	L.winMinBtn = {
		w - (kCloseCenterFromRight + 2.f * kWinBtnPitch) - kWinBtnHitW * 0.5f,
		0.f,
		kWinBtnHitW,
		kFilesHeaderH
	};

	const float dividerX = w - (kCloseCenterFromRight + 2.f * kWinBtnPitch) - kWinBtnHitW
			* 0.5f - kDividerGap;
	L.viewBtn  = {dividerX - kDividerGap - kWideBtnW, kBtnY, kWideBtnW, kBtnSize};
	L.splitBtn = {L.viewBtn.x - kControlGap - kWideBtnW, kBtnY, kWideBtnW, kBtnSize};

	// M2 transfer button: the on-demand mini progress ring parks immediately
	// left of the split capsule. While the queue is empty the slot collapses
	// to nothing and every neighbour keeps its M1 pixel — bit-exact, no drift:
	// the 42 DIP comes out of the breadcrumb bar's width, never out of the
	// capsule cluster's position.
	if (showTransferBtn)
	{
		const float transferX = L.splitBtn.x - kControlGap - kWideBtnW;
		L.transferBtn         = {transferX, kBtnY, kWideBtnW, kBtnSize};
	}

	const float crumbX        = L.navGroup.Right() + kControlGap;
	// The bar ends at the FIRST control of the right-side cluster — the
	// transfer ring when it exists, the split capsule otherwise. Measuring
	// to splitBtn.x directly would stretch the bar OVER the ring slot.
	const float rightClusterX = L.showTransferBtn ? L.transferBtn.x : L.splitBtn.x;
	L.breadcrumbBar           = {
		crumbX,
		kCrumbY,
		(std::max)(0.f, rightClusterX - kControlGap - crumbX),
		kCrumbH
	};

	// --- content column: tab bar → column header → virtual list ---
	// One pane-local geometry pass; in single-pane mode `bounds` IS the full
	// mainBody and the pane header collapses away, so the result reproduces
	// the original M1/M2 rectangles bit-exactly.
	auto computePane = [&](
		Rect bounds,
		bool paneTabBar,
		bool withPaneHeader,
		bool gridMode) -> PaneLayout
	{
		PaneLayout P{};
		P.bounds     = bounds;
		P.showTabBar = paneTabBar;
		if (withPaneHeader)
			P.paneHeader = {bounds.x, bounds.y, bounds.w, kFilesPaneHeaderH};
		const float stripY = withPaneHeader ? P.paneHeader.Bottom() : bounds.y;

		const float tabH       = paneTabBar ? kFilesTabBarH : 0.f;
		P.contentTop           = stripY + tabH;
		P.tabBar               = {bounds.x, stripY, bounds.w, tabH};
		// M4 grid mode: the column header carries no meaning over a thumbnail
		// canvas, so it collapses entirely and the viewport rises to the tab
		// strip. List mode keeps the M1-M3 geometry bit-exact.
		const float colHeaderH = gridMode ? 0.f : kFilesColHeaderH;
		P.columnHeader         = {bounds.x, P.contentTop, bounds.w, colHeaderH};
		const float listY      = P.contentTop + colHeaderH;
		P.listViewport         = {
			bounds.x,
			listY,
			bounds.w,
			(std::max)(0.f, bounds.Bottom() - listY)
		};
		P.scrollbarTrack = {
			bounds.Right() - kFilesScrollbarW,
			listY,
			kFilesScrollbarW,
			(std::max)(0.f, bounds.Bottom() - listY)
		};

		// Column text extents (click regions for sorting AND text anchors).
		// Rows float 8 DIP off the edges with a slim scrollbar strip at the
		// far right; numeric columns right-align inside kFilesRowInnerPad of
		// the row's right edge so header labels and row values share one
		// right margin. Narrow panes (< 360 DIP) fold the Modified column.
		P.showModifiedCol     = bounds.w >= 360.f;
		// Compactness tiers (§1.1): full columns → Modified folds at 360 →
		// the entire header row folds at 240 so narrow panes never render a
		// clipped, illegible strip of labels. Grid mode forces the fold.
		P.showColHeader       = !gridMode && bounds.w >= 240.f;
		const float rowsRight = bounds.Right() - kFilesRowsInsetX - kFilesScrollbarW;
		const float modW      = P.showModifiedCol ? kFilesModColW : 0.f;
		P.colModified         = {
			rowsRight - kFilesRowInnerPad - modW,
			P.contentTop,
			modW,
			colHeaderH
		};
		P.colSize = {
			P.colModified.x - 12.f - kFilesSizeColW,
			P.contentTop,
			kFilesSizeColW,
			colHeaderH
		};
		const float colNameX = bounds.x + kFilesRowsInsetX + kFilesRowNameX;
		P.colName            = {
			colNameX,
			P.contentTop,
			(std::max)(0.f, P.colSize.x - 12.f - colNameX),
			colHeaderH
		};
		return P;
	};

	L.splitEnabled = splitEnabled;
	if (!splitEnabled)
	{
		L.paneCount = 1;
		L.panes[0]  = computePane(L.mainBody, showTabBar, false, pane0Grid);
		L.panes[1]  = {};
	}
	else
	{
		L.paneCount       = 2;
		const float ratio = (std::clamp)(
			splitRatio,
			kFilesMinSplitRatio,
			kFilesMaxSplitRatio);
		const float leftW       = L.mainBody.w * ratio;
		Rect        leftBounds  = {L.mainBody.x, L.mainBody.y, leftW, L.mainBody.h};
		Rect        rightBounds = {
			L.mainBody.x + leftW,
			L.mainBody.y,
			(std::max)(0.f, L.mainBody.w - leftW),
			L.mainBody.h
		};
		L.panes[0]        = computePane(leftBounds, showTabBar, true, pane0Grid);
		L.panes[1]        = computePane(rightBounds, showRightTabBar, true, pane1Grid);
		const float seamX = L.mainBody.x + leftW;
		L.splitterRect    = {
			seamX - kFilesSplitterHitW * 0.5f,
			L.mainBody.y,
			kFilesSplitterHitW,
			L.mainBody.h
		};
	}

	// The top-level M1 fields keep mirroring pane 0 bit-exactly: every
	// pre-split consumer reads exactly the values it always did.
	const PaneLayout &P0 = L.panes[0];
	L.tabBar             = P0.tabBar;
	L.columnHeader       = P0.columnHeader;
	L.colName            = P0.colName;
	L.colSize            = P0.colSize;
	L.colModified        = P0.colModified;
	L.listViewport       = P0.listViewport;
	L.scrollbarTrack     = P0.scrollbarTrack;
	L.contentTop         = P0.contentTop;
	L.showTabBar         = P0.showTabBar;
	return L;
}

// Center-seam hit test for the split divider; false in single-pane mode.
export inline bool HitTestSplitDivider(const FilesShellLayout &L, float x, float y)
{
	return L.splitEnabled && L.paneCount == 2 && L.splitterRect.Contains(x, y);
}

// Which header chrome button (if any) owns the point, in window-local DIP.
// The close button extends its hit region all the way to the window's right
// edge: maximized, a mouse slammed into the screen corner must always hit it.
export inline FilesChromeButton HitTestChromeButton(
	const FilesShellLayout &L,
	float                   x,
	float                   y)
{
	if (y < 0.f || y >= kFilesHeaderH) return FilesChromeButton::None;
	if (x >= L.winCloseBtn.x) return FilesChromeButton::WinClose;
	if (L.winMaxBtn.Contains(x, y)) return FilesChromeButton::WinMax;
	if (L.winMinBtn.Contains(x, y)) return FilesChromeButton::WinMin;
	if (L.sidebarToggleBtn.Contains(x, y)) return FilesChromeButton::SidebarToggle;
	if (L.searchBtn.Contains(x, y)) return FilesChromeButton::Search;
	if (L.backBtn.Contains(x, y)) return FilesChromeButton::Back;
	if (L.forwardBtn.Contains(x, y)) return FilesChromeButton::Forward;
	if (L.splitBtn.Contains(x, y)) return FilesChromeButton::Split;
	if (L.viewBtn.Contains(x, y)) return FilesChromeButton::View;
	if (L.showTransferBtn && L.transferBtn.Contains(x, y)) return
			FilesChromeButton::Transfer;
	return FilesChromeButton::None;
}

// Full-window hit classification for WM_NCHITTEST. Resize borders only exist
// while floating — a maximized window has no resize frame and the corners
// fall through to the chrome buttons (Fitts' law for the close button).
// --- M1 sub-layouts ------------------------------------------------------------

// The tab strip: tabs share the bar width evenly inside [100, 180] DIP; when
// they overflow they squeeze to a floor of 72 DIP and the plus button parks
// right after the last one. Each tab carries a 22x22 close hit box at its
// trailing edge.
export struct FilesTabStripLayout
{
	std::vector<Rect> tabRects;
	std::vector<Rect> closeRects;
	Rect              plusRect;
};

export inline FilesTabStripLayout ComputeTabStripLayout(Rect tabBar, size_t tabCount)
{
	FilesTabStripLayout out{};
	const float         pitch  = 6.f;
	const float         insetX = 8.f;
	float               x      = tabBar.x + insetX;
	float               width  = 136.f;
	if (tabCount > 0)
	{
		const float avail = (std::max)(
			0.f,
			tabBar.w - insetX * 2.f - 34.f - pitch * static_cast<float>(tabCount));
		width = (std::clamp)(avail / static_cast<float>(tabCount), 72.f, 180.f);
	}
	for (size_t i = 0; i < tabCount; ++i)
	{
		Rect r{x, tabBar.y + 4.f, width, tabBar.h - 8.f};
		out.tabRects.push_back(r);
		out.closeRects.push_back({r.Right() - 26.f, r.y + 1.f, 22.f, 22.f});
		x += width + pitch;
	}
	out.plusRect = {x, tabBar.y + 5.f, 22.f, 22.f};
	return out;
}

// Right-to-left breadcrumb overflow: the CURRENT directory segment is never
// folded — clipping consumes ancestors from the left and reports the ellipsis
// indicator. `availWidth` is the usable text width inside the bar; segments
// carry their own measured widths plus one separator width per gap.
export struct BreadcrumbClip
{
	size_t firstVisible{0};
	bool   leadingEllipsis{false};
};

export inline BreadcrumbClip ComputeBreadcrumbClips(
	float                     availWidth,
	const std::vector<float> &segWidths,
	float                     separatorW,
	float                     ellipsisW)
{
	BreadcrumbClip clip{};
	if (segWidths.empty()) return clip;
	float total = 0.f;
	for (size_t i = 0; i < segWidths.size(); ++i)
		total += segWidths[i] + (i ? separatorW : 0.f);
	if (total <= availWidth) return clip;

	// The leaf always survives whole; ancestors prepend greedily while they
	// fit WITH the ellipsis reserving its own width.
	clip.firstVisible = segWidths.size() - 1;
	float width       = segWidths.back();
	for (size_t i = segWidths.size() - 1; i-- > 0;)
	{
		const float candidate = width + separatorW + segWidths[i];
		if (candidate + separatorW + ellipsisW > availWidth) break;
		width             = candidate;
		clip.firstVisible = i;
	}
	// The ellipsis only exists when at least one segment actually hides.
	clip.leadingEllipsis = clip.firstVisible > 0;
	return clip;
}

// Sidebar rows. Places rows are 30 DIP, bookmarks 32, drives 38 (room for the
// 3 DIP capacity bar); 11 DIP separator slots carry a centred hairline. NO
// group headers exist anywhere — design red line #1.
export enum class SidebarRowKind { Place, Bookmark, Drive, Separator };

export struct SidebarRowLayout
{
	SidebarRowKind kind{SidebarRowKind::Place};
	size_t         index{0};    // index inside its own kind's vector
	Rect           rect;        // full-width row hit rect
	Rect           capacityBar; // Drive rows only: the 3 DIP usage track
};

export inline std::vector<SidebarRowLayout> ComputeSidebarItemsLayout(
	Rect   sidebarBody,
	size_t placeCount,
	size_t bookmarkCount,
	size_t driveCount)
{
	std::vector<SidebarRowLayout> rows;
	const float rowInset = 8.f;
	const float hairInset = 12.f;
	float y = sidebarBody.y + 10.f;
	auto emitRows = [&](SidebarRowKind kind, size_t count, float rowH)
	{
		for (size_t i = 0; i < count; ++i)
		{
			SidebarRowLayout row{};
			row.kind  = kind;
			row.index = i;
			row.rect  = {
				sidebarBody.x + rowInset,
				y,
				(std::max)(0.f, sidebarBody.w - rowInset * 2.f),
				rowH
			};
			if (kind == SidebarRowKind::Drive)
			{
				// 150 DIP usage track hugging the row bottom (spec: x aligned
				// with the label text, 6 DIP above the row end).
				row.capacityBar = {
					row.rect.x + 36.f,
					row.rect.y + rowH - 7.f,
					(std::max)(0.f, (std::min)(150.f, row.rect.w - 44.f)),
					3.f
				};
			}
			rows.push_back(row);
			y += rowH;
		}
	};
	auto emitSeparator = [&]
	{
		SidebarRowLayout sep{};
		sep.kind = SidebarRowKind::Separator;
		sep.rect = {
			sidebarBody.x + hairInset,
			y,
			(std::max)(0.f, sidebarBody.w - hairInset * 2.f),
			11.f
		};
		rows.push_back(sep);
		y += 11.f;
	};

	emitRows(SidebarRowKind::Place, placeCount, 30.f);
	const bool needSep1 = placeCount > 0 && bookmarkCount > 0;
	const bool needSep2 = (placeCount > 0 || bookmarkCount > 0) && driveCount > 0;
	if (needSep1) emitSeparator();
	emitRows(SidebarRowKind::Bookmark, bookmarkCount, 32.f);
	if (needSep2) emitSeparator();
	emitRows(SidebarRowKind::Drive, driveCount, 38.f);
	return rows;
}

// Path-completion dropdown anchored under the breadcrumb/edit bar: 34 DIP
// rows, at most 6 visible, 6 DIP below the bar, flipping above when the
// window bottom runs out of room.
export inline Rect ComputePathDropdownRect(
	Rect  breadcrumbBar,
	int   itemCount,
	float windowH)
{
	constexpr float kRowH = 34.f;
	constexpr float kGap  = 6.f;
	constexpr float kPad  = 5.f;
	const int       rows  = (std::clamp)(itemCount, 0, 6);
	const float     h     = rows > 0 ? kPad * 2.f + rows * kRowH : 0.f;
	float           y     = breadcrumbBar.Bottom() + kGap;
	if (y + h > windowH - 8.f)
	{
		const float above = breadcrumbBar.y - kGap - h;
		if (above >= 8.f) y = above;
		else y              = (std::max)(8.f, windowH - 8.f - h);
	}
	return {breadcrumbBar.x, y, breadcrumbBar.w, rows > 0 ? h : 0.f};
}

// --- M2 overlay geometry --------------------------------------------------------

// Transfer queue popover anchored on the header ring button: right edges
// align, the panel drops 6 DIP below the header, and both axes clamp inside
// an 8 DIP window margin so narrow windows never clip it off-screen.
export inline Rect ComputeTransferPopoverRect(
	Rect  transferBtn,
	float windowW,
	float windowH,
	float contentH)
{
	constexpr float kPopoverW = 332.f;
	constexpr float kGap = 6.f;
	constexpr float kMargin = 8.f;
	float           x = transferBtn.Right() - kPopoverW;
	x = (std::clamp)(x, kMargin, (std::max)(kMargin, windowW - kPopoverW - kMargin));
	const float maxH = (std::max)(0.f, windowH - kFilesHeaderH - kMargin * 2.f);
	const float h = (std::min)(contentH, maxH);
	return {x, kFilesHeaderH + kGap, kPopoverW, h};
}

// Bottom-right multi-selection summary pill: a 28 DIP capsule hugging the
// list viewport's inner corner with a 14 DIP breathing margin on both sides.
// `bottomLift` shifts the whole pill upward (the M3 filter pill raises it
// by kFilesFilterPillH + 8 DIP so the two capsules never overlap).
export inline Rect ComputeMultiSelectPillRect(
	Rect  listViewport,
	float contentW,
	float bottomLift = 0.f)
{
	constexpr float kPillH  = 28.f;
	constexpr float kPadX   = 12.f;
	constexpr float kMargin = 14.f;
	const float     w       = contentW + 2.f * kPadX;
	return {
		listViewport.Right() - kMargin - w,
		listViewport.Bottom() - kMargin - bottomLift - kPillH,
		w,
		kPillH
	};
}

// Type-to-filter capsule anchored on the list viewport's bottom-right corner
// (14 DIP margin on both axes). Width hugs the text within [min, max], never
// exceeding the viewport's own width minus the margins.
export inline Rect ComputeFilterPillRect(Rect listViewport, float textWidth)
{
	constexpr float kMargin = 14.f;
	const float hiW = (std::max)(kFilesFilterPillMinW, listViewport.w - kMargin * 2.f);
	const float w = (std::clamp)(
		textWidth + 72.f,
		kFilesFilterPillMinW,
		(std::min)(kFilesFilterPillMaxW, hiW));
	return {
		listViewport.Right() - kMargin - w,
		listViewport.Bottom() - kMargin - kFilesFilterPillH,
		w,
		kFilesFilterPillH
	};
}

// Quick Look floating card geometry (docs/underway-files-spec.svg FLOAT 3).
export struct QuickLookLayout
{
	Rect card;     // centred floating card
	Rect header;   // title + subtitle region (top-left)
	Rect openBtn;  // open-externally round button hit rect
	Rect closeBtn; // close round button hit rect
	Rect stage;    // preview stage
	Rect prevBtn;  // previous-item round button hit rect
	Rect nextBtn;  // next-item round button hit rect
};

export inline QuickLookLayout ComputeQuickLookLayout(float windowW, float windowH)
{
	QuickLookLayout ql{};
	const float     cardW = (std::clamp)(windowW * 0.72f, 440.f, 760.f);
	const float     cardH = (std::clamp)(windowH * 0.74f, 340.f, 560.f);
	ql.card = {(windowW - cardW) * 0.5f, (windowH - cardH) * 0.5f, cardW, cardH};

	ql.header = {
		ql.card.x + 20.f,
		ql.card.y + 14.f,
		(std::max)(0.f, ql.card.w - 120.f),
		40.f
	};

	// Hit rects: 24x24 squares centred on the spec circles (radius 12).
	// Close centre = (card.Right() - 24, card.y + 28); open 30 DIP left of it.
	ql.closeBtn = {ql.card.Right() - 24.f - 12.f, ql.card.y + 28.f - 12.f, 24.f, 24.f};
	ql.openBtn  = {ql.card.Right() - 54.f - 12.f, ql.card.y + 28.f - 12.f, 24.f, 24.f};

	ql.stage = {
		ql.card.x + 20.f,
		ql.card.y + 62.f,
		(std::max)(0.f, ql.card.w - 40.f),
		(std::max)(0.f, ql.card.h - 90.f)
	};

	// Prev/next: radius-13 circles centred 20 DIP inside the stage edges,
	// vertically centred on the stage; hit rects are the 26x26 bounding boxes.
	const float midY = ql.stage.CenterY();
	ql.prevBtn       = {ql.stage.x + 20.f - 13.f, midY - 13.f, 26.f, 26.f};
	ql.nextBtn       = {ql.stage.Right() - 20.f - 13.f, midY - 13.f, 26.f, 26.f};
	return ql;
}

// The × clear button's hit rect on the filter pill: the spec circle
// (radius 9 centred 17 DIP inside the pill's right edge) expanded by
// 4 DIP in every direction. Pure geometry — shared with the painter.
export inline Rect ComputeFilterPillClearRect(Rect pill)
{
	const float cx = pill.Right() - 17.f;
	const float cy = pill.y + pill.h * 0.5f;
	return {cx - 13.f, cy - 13.f, 26.f, 26.f};
}

// Quick Look hit priority: corner buttons first, chevrons next, then the
// stage, then anywhere else inside the card, and finally the dimmed
// backdrop (which dismisses the overlay).
export enum class QuickLookHit
{
	None, Backdrop, OpenBtn, CloseBtn, PrevBtn, NextBtn, Stage, Card
};

export inline QuickLookHit HitTestQuickLook(const QuickLookLayout &ql, float x, float y)
{
	if (ql.closeBtn.Contains(x, y)) return QuickLookHit::CloseBtn;
	if (ql.openBtn.Contains(x, y)) return QuickLookHit::OpenBtn;
	if (ql.prevBtn.Contains(x, y)) return QuickLookHit::PrevBtn;
	if (ql.nextBtn.Contains(x, y)) return QuickLookHit::NextBtn;
	if (ql.stage.Contains(x, y)) return QuickLookHit::Stage;
	if (ql.card.Contains(x, y)) return QuickLookHit::Card;
	return QuickLookHit::Backdrop;
}

// Aspect-preserving contain-fit of a srcW x srcH image inside `stage`.
// Zero-sized sources return a zero-area rect centred on the stage (the
// division is guarded, never UB).
export inline Rect ComputeAspectFitRect(
	Rect  stage,
	float srcW,
	float srcH,
	float pad = 0.f)
{
	const Rect inner = stage.Inset(pad);
	if (srcW <= 0.f || srcH <= 0.f)
		return {inner.CenterX(), inner.CenterY(), 0.f, 0.f};
	const float scale = (std::min)(inner.w / srcW, inner.h / srcH);
	const float w     = srcW * scale;
	const float h     = srcH * scale;
	return {inner.x + (inner.w - w) * 0.5f, inner.y + (inner.h - h) * 0.5f, w, h};
}

// Centred confirmation card (the scrim itself is the renderer's business;
// geometry only owns the card rectangle).
export inline Rect ComputeConfirmCardRect(
	float windowW,
	float windowH,
	float cardW = 340.f,
	float cardH = 148.f)
{
	return {(windowW - cardW) * 0.5f, (windowH - cardH) * 0.5f, cardW, cardH};
}

// --- end M1 sub-layouts (+ M2 overlays above) --------------------------------------

// --- M4 grid canvas & rubber-band marquee --------------------------------------
//
// The grid lives inside the pane's list viewport. Content coordinates are
// scroll-independent: content y = 0 maps to the viewport's top edge when
// scrollDip is 0, and x coordinates are plain window coordinates (the grid
// never scrolls horizontally). GridMetrics embeds the viewport position so
// the painter and the hit-test share one conversion.

export struct GridMetrics
{
	int    columns{1};
	float  cellW{kFilesGridTileMinW};
	float  cellH{kFilesGridTileH};
	float  gapX{kFilesGridGapX};
	float  gapY{kFilesGridGapY};
	float  originX{0.f}; // window x of the first column's left edge (viewport.x + padX)
	float  originY{0.f}; // window y of the viewport's top edge — the content y=0 anchor
	size_t rowCount{0};
	float  totalHeight{0.f};
	// full scrollable content height including both vertical paddings
};

// Responsive column count: as many minimum-width tiles as fit, the leftover
// width distributed evenly across the columns up to the 156 DIP cap. The
// slim overlay scrollbar strip is reserved so tiles never slide underneath
// it. Degenerate narrow viewports degrade to a single column rather than
// zero-width cells.
export inline GridMetrics ComputeGridMetrics(Rect listViewport, size_t itemCount)
{
	GridMetrics m{};
	const float usableW = (std::max)(
		0.f,
		listViewport.w - kFilesGridPadX * 2.f - kFilesScrollbarW);
	const float pitch = kFilesGridTileMinW + kFilesGridGapX;
	const int   cols  = (std::max)(
		1,
		static_cast<int>(std::floor((usableW + kFilesGridGapX) / pitch)));
	float cellW = (usableW - kFilesGridGapX * static_cast<float>(cols - 1)) / static_cast<
		float>(cols);
	if (!(cellW > 0.f)) cellW = kFilesGridTileMinW;
	m.columns         = cols;
	m.cellW           = (std::min)(kFilesGridTileMaxW, cellW);
	m.cellH           = kFilesGridTileH;
	m.gapX            = kFilesGridGapX;
	m.gapY            = kFilesGridGapY;
	m.originX         = listViewport.x + kFilesGridPadX;
	m.originY         = listViewport.y;
	const size_t rows = itemCount == 0
		                    ? 0
		                    : (itemCount + static_cast<size_t>(cols) - 1) / static_cast<
			                    size_t>(cols);
	m.rowCount    = rows;
	m.totalHeight = rows == 0
		                ? 0.f
		                : kFilesGridPadY * 2.f + static_cast<float>(rows) * m.cellH +
		                static_cast<float>(rows - 1) * m.gapY;
	return m;
}

// One tile in content coordinates: x is a window-frame x (no horizontal
// scrolling), y is the scroll-independent content y including the top
// padding. Convert to window coordinates with GridItemRect.
export inline Rect GridItemContentRect(const GridMetrics &m, size_t index)
{
	const size_t col = index % static_cast<size_t>(m.columns);
	const size_t row = index / static_cast<size_t>(m.columns);
	return {
		m.originX + static_cast<float>(col) * (m.cellW + m.gapX),
		kFilesGridPadY + static_cast<float>(row) * (m.cellH + m.gapY),
		m.cellW,
		m.cellH
	};
}

// The same tile in window coordinates for the current scroll offset.
export inline Rect GridItemRect(const GridMetrics &m, size_t index, float scrollDip)
{
	const Rect c = GridItemContentRect(m, index);
	return {c.x, m.originY + c.y - scrollDip, c.w, c.h};
}

// Row-window result twin of files.model::VisibleRowRange, kept layout-local
// so this module never imports the navigation layer.
export struct GridRowRange
{
	size_t begin{0};
	size_t end{0};
};

// Visible grid rows plus one row of scroll buffer above and below, in row
// indices (NOT item indices — multiply by columns for painting).
export inline GridRowRange ComputeVisibleGridRowRange(
	float              scrollDip,
	float              viewportH,
	const GridMetrics &m)
{
	if (m.rowCount == 0 || m.cellH <= 0.f) return {};
	const float     pitch = static_cast<float>(m.cellH + m.gapY);
	const long long rows  = static_cast<long long>(m.rowCount);
	const long long first = static_cast<long long>(std::floor(
		(scrollDip - kFilesGridPadY) / pitch)) - 1;
	const long long last = static_cast<long long>(std::ceil(
		(scrollDip + viewportH - kFilesGridPadY) / pitch)) + 1;
	const long long begin = (std::clamp)(first, 0ll, rows);
	const long long end   = (std::clamp)(last, 0ll, rows);
	return {static_cast<size_t>(begin), static_cast<size_t>(end)};
}

// Exact tile hit test in window coordinates. The gaps between tiles return
// -1 — empty canvas is where the rubber-band marquee arms, so a near-miss
// must never select a neighbour. Points outside the viewport never hit.
export inline int HitTestGridItem(
	const GridMetrics &m,
	Rect               listViewport,
	float              x,
	float              y,
	float              scrollDip,
	size_t             itemCount)
{
	if (!listViewport.Contains(x, y)) return -1;
	const float rx = x - m.originX;
	const float cy = y - m.originY + scrollDip - kFilesGridPadY;
	if (rx < 0.f || cy < 0.f) return -1;
	const float     pitchX = m.cellW + m.gapX;
	const float     pitchY = m.cellH + m.gapY;
	const long long col    = static_cast<long long>(std::floor(rx / pitchX));
	const long long row    = static_cast<long long>(std::floor(cy / pitchY));
	if (col < 0 || col >= m.columns || row < 0 || row >= static_cast<long long>(m.
		rowCount)) return -1;
	// Inside the pitch but past the tile edge means the gap — dead zone.
	if (rx - static_cast<float>(col) * pitchX >= m.cellW) return -1;
	if (cy - static_cast<float>(row) * pitchY >= m.cellH) return -1;
	const size_t index = static_cast<size_t>(row) * static_cast<size_t>(m.columns) +
			static_cast<size_t>(col);
	return index < itemCount ? static_cast<int>(index) : -1;
}

// Normalized rubber-band rectangle from two opposite corners (content or
// window coordinates — the math is frame-agnostic).
export inline Rect MarqueeRectFromPoints(float x0, float y0, float x1, float y1)
{
	const float left   = (std::min)(x0, x1);
	const float top    = (std::min)(y0, y1);
	const float right  = (std::max)(x0, x1);
	const float bottom = (std::max)(y0, y1);
	return {left, top, right - left, bottom - top};
}

// The 64 DIP thumbnail stage inside a tile: horizontally centred, pinned
// near the top with a 10 DIP breathing margin.
export inline Rect GridItemThumbRect(Rect tileRect)
{
	return {
		tileRect.x + (tileRect.w - kFilesGridThumbSize) * 0.5f,
		tileRect.y + 10.f,
		kFilesGridThumbSize,
		kFilesGridThumbSize
	};
}

// The filename label band under the thumbnail stage: the remainder of the
// tile, minus a small side inset and bottom breathing room. Two lines of
// wrapped text (or one line plus ellipsis) live here.
export inline Rect GridItemLabelRect(Rect tileRect)
{
	const float top = GridItemThumbRect(tileRect).Bottom() + 4.f;
	return {
		tileRect.x + 6.f,
		top,
		(std::max)(0.f, tileRect.w - 12.f),
		(std::max)(0.f, tileRect.Bottom() - 6.f - top)
	};
}

// The in-place rename editor floats over the label band, hugging the tile's
// width with a small horizontal inset — exactly where the user just read
// the filename.
export inline Rect ComputeGridRenameBoxRect(Rect tileRect)
{
	const Rect label = GridItemLabelRect(tileRect);
	return {tileRect.x + 4.f, label.y - 2.f, (std::max)(0.f, tileRect.w - 8.f), 26.f};
}

// Minimal scroll adjustment that brings a grid ITEM fully into view. Same
// contract as the list-mode EnsureRowVisibleScroll but row pitch comes from
// the grid metrics and the vertical padding is content space.
export inline float EnsureGridRowVisibleScroll(
	float              scrollDip,
	size_t             itemIndex,
	float              viewportH,
	const GridMetrics &m)
{
	if (m.columns <= 0) return scrollDip;
	const size_t row    = itemIndex / static_cast<size_t>(m.columns);
	const float  pitch  = m.cellH + m.gapY;
	const float  top    = kFilesGridPadY + static_cast<float>(row) * pitch;
	const float  bottom = top + m.cellH;
	if (top < scrollDip) return top - kFilesGridPadY < 0.f ? 0.f : top;
	if (bottom > scrollDip + viewportH) return bottom - viewportH;
	return scrollDip;
}

export inline CsdHitKind HitTestCsdWindow(
	const FilesShellLayout &L,
	float                   x,
	float                   y,
	bool                    maximized)
{
	if (!maximized)
	{
		const bool left   = x < kFilesResizeBorder;
		const bool right  = x >= L.window.w - kFilesResizeBorder;
		const bool top    = y < kFilesResizeBorder;
		const bool bottom = y >= L.window.h - kFilesResizeBorder;
		if (top && left) return CsdHitKind::ResizeTopLeft;
		if (top && right) return CsdHitKind::ResizeTopRight;
		if (bottom && left) return CsdHitKind::ResizeBottomLeft;
		if (bottom && right) return CsdHitKind::ResizeBottomRight;
		if (left) return CsdHitKind::ResizeLeft;
		if (right) return CsdHitKind::ResizeRight;
		if (top) return CsdHitKind::ResizeTop;
		if (bottom) return CsdHitKind::ResizeBottom;
	}
	if (HitTestChromeButton(L, x, y) != FilesChromeButton::None) return
			CsdHitKind::Client;
	if (L.breadcrumbBar.Contains(x, y)) return CsdHitKind::Client;
	if (L.sidebarHeader.Contains(x, y) || L.mainHeader.Contains(x, y)) return
			CsdHitKind::Caption;
	return CsdHitKind::Client;
}
