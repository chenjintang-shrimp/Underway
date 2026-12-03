module;
#include <algorithm>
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
export constexpr float kFilesTabBarH      = 32.f;   // compact strip, only with 2+ tabs
export constexpr float kFilesColHeaderH   = 30.f;   // Name/Size/Modified label row
export constexpr float kFilesRowH         = 38.f;   // virtual-scroll row pitch
export constexpr float kFilesSizeColW     = 100.f;  // right-aligned Size column
export constexpr float kFilesModColW      = 140.f;  // right-aligned Modified column
export constexpr float kFilesScrollbarW   = 8.f;    // slim overlay scrollbar
export constexpr float kFilesRowsInsetX   = 8.f;    // rows float 8 DIP off the edges
export constexpr float kFilesRowInnerPad  = 14.f;   // icon/text padding inside a row
export constexpr float kFilesRowNameX     = 46.f;   // name text x inside a row (icon + gap)

// Internal geometry constants (not exported — the struct carries the results).
namespace files_geom
{
	constexpr float kHeaderPadX   = 12.f;  // horizontal margin inside the header bar
	constexpr float kControlGap   = 8.f;   // spacing between control groups
	constexpr float kBtnSize      = 28.f;  // square control buttons (28x28, y=9)
	constexpr float kBtnY         = 9.f;   // (46-28)/2
	constexpr float kCrumbH       = 30.f;
	constexpr float kCrumbY       = 8.f;
	constexpr float kNavGroupW    = 58.f;  // back/forward joint capsule
	constexpr float kNavHalfW     = 29.f;
	constexpr float kWinBtnHitW   = 30.f;  // chrome hit rect width (visual circle is 22)
	constexpr float kCloseCenterFromRight = 32.f; // close circle center x measured from right edge
	constexpr float kWinBtnPitch  = 30.f;  // circle-center pitch between window controls
	constexpr float kWideBtnW     = 30.f;  // split/view buttons are 30 wide
	constexpr float kDividerGap   = 12.f;  // gap around the window-control divider line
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
	Rect transferBtn;    // M2: zero rect while showTransferBtn is false
	bool showTransferBtn{false};
	Rect winMinBtn;
	Rect winMaxBtn;
	Rect winCloseBtn;
	bool sidebarVisible{true};

	// M1 content chrome. tabBar collapses to zero height when `showTabBar`
	// is false; the column header and list viewport always exist.
	bool showTabBar{false};
	Rect tabBar;
	Rect columnHeader;
	Rect colName;
	Rect colSize;
	Rect colModified;
	Rect listViewport;    // rows clip region (below the column header)
	Rect scrollbarTrack;  // slim strip inside the viewport's right edge
	float contentTop{0.f};// header bottom + tab bar — where content starts
};

// Compute every rectangle of the CSD shell for a window of `w`x`h` DIP.
// The window*Btn rectangles are HIT/HOVER rectangles (full 46px header
// height); the 22px visual circle is their Center(22,22) at render time.
// `showTabBar` inserts the compact 32 DIP tab strip under the header and
// shifts the column header + list viewport down accordingly.
export inline FilesShellLayout ComputeFilesShellLayout(float w, float h, bool sidebarVisible,
	bool showTabBar = false, bool showTransferBtn = false)
{
	using namespace files_geom;
	FilesShellLayout L{};
	L.sidebarVisible = sidebarVisible;
	L.showTabBar     = showTabBar;
	L.showTransferBtn = showTransferBtn;

	const float sw    = sidebarVisible ? kFilesSidebarW : 0.f;
	const float mainX = sw;

	L.window        = Rect::FromSize((std::max)(0.f, w), (std::max)(0.f, h));
	L.sidebarHeader = {0.f, 0.f, sw, kFilesHeaderH};
	L.sidebarBody   = {0.f, kFilesHeaderH, sw, (std::max)(0.f, h - kFilesHeaderH)};
	const float mainW = (std::max)(0.f, w - mainX);
	L.mainHeader    = {mainX, 0.f, mainW, kFilesHeaderH};
	L.mainBody      = {mainX, kFilesHeaderH, mainW, (std::max)(0.f, h - kFilesHeaderH)};

	// Left edge: the sidebar toggle keeps its x=12 slot in both states, so
	// the muscle-memory target never moves when the sidebar folds away.
	L.sidebarToggleBtn = {kHeaderPadX, kBtnY, kBtnSize, kBtnSize};
	if (sidebarVisible)
	{
		L.searchBtn = {sw - kHeaderPadX - kBtnSize, kBtnY, kBtnSize, kBtnSize};
	}
	else
	{
		L.searchBtn = {mainX + kHeaderPadX + kBtnSize + kControlGap, kBtnY, kBtnSize, kBtnSize};
	}

	const float navGroupX = sidebarVisible
		? mainX + kHeaderPadX
		: mainX + kHeaderPadX + kBtnSize + kControlGap + kBtnSize + kControlGap;
	L.navGroup   = {navGroupX, kBtnY, kNavGroupW, kBtnSize};
	L.backBtn    = {navGroupX, kBtnY, kNavHalfW, kBtnSize};
	L.forwardBtn = {navGroupX + kNavHalfW, kBtnY, kNavHalfW, kBtnSize};

	// Window controls, from the right edge inwards. Hit rectangles span the
	// full header height so the topmost pixel rows still trigger the buttons.
	L.winCloseBtn = {w - kCloseCenterFromRight - kWinBtnHitW * 0.5f, 0.f, kWinBtnHitW, kFilesHeaderH};
	L.winMaxBtn   = {w - (kCloseCenterFromRight + kWinBtnPitch) - kWinBtnHitW * 0.5f, 0.f, kWinBtnHitW, kFilesHeaderH};
	L.winMinBtn   = {w - (kCloseCenterFromRight + 2.f * kWinBtnPitch) - kWinBtnHitW * 0.5f, 0.f, kWinBtnHitW, kFilesHeaderH};

	const float dividerX = w - (kCloseCenterFromRight + 2.f * kWinBtnPitch) - kWinBtnHitW * 0.5f - kDividerGap;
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
		L.transferBtn = {transferX, kBtnY, kWideBtnW, kBtnSize};
	}

	const float crumbX = L.navGroup.Right() + kControlGap;
	// The bar ends at the FIRST control of the right-side cluster — the
	// transfer ring when it exists, the split capsule otherwise. Measuring
	// to splitBtn.x directly would stretch the bar OVER the ring slot.
	const float rightClusterX = L.showTransferBtn ? L.transferBtn.x : L.splitBtn.x;
	L.breadcrumbBar = {crumbX, kCrumbY, (std::max)(0.f, rightClusterX - kControlGap - crumbX), kCrumbH};

	// --- M1 content column: tab bar → column header → virtual list ---
	const float tabH = showTabBar ? kFilesTabBarH : 0.f;
	L.contentTop = kFilesHeaderH + tabH;
	L.tabBar     = {mainX, kFilesHeaderH, mainW, tabH};
	L.columnHeader = {mainX, L.contentTop, mainW, kFilesColHeaderH};
	const float listY = L.contentTop + kFilesColHeaderH;
	L.listViewport   = {mainX, listY, mainW, (std::max)(0.f, h - listY)};
	L.scrollbarTrack = {w - kFilesScrollbarW, listY, kFilesScrollbarW, (std::max)(0.f, h - listY)};

	// Column text extents (click regions for sorting AND text anchors). Rows
	// float 8 DIP off the edges with a slim scrollbar strip at the far right;
	// the numeric columns right-align inside kFilesRowInnerPad of the row's
	// right edge so header labels and row values share one right margin.
	const float rowsRight = w - kFilesRowsInsetX - kFilesScrollbarW;
	L.colModified = {rowsRight - kFilesRowInnerPad - kFilesModColW, L.contentTop, kFilesModColW, kFilesColHeaderH};
	L.colSize     = {L.colModified.x - 12.f - kFilesSizeColW, L.contentTop, kFilesSizeColW, kFilesColHeaderH};
	const float colNameX = mainX + kFilesRowsInsetX + kFilesRowNameX;
	L.colName = {colNameX, L.contentTop, (std::max)(0.f, L.colSize.x - 12.f - colNameX), kFilesColHeaderH};
	return L;
}

// Which header chrome button (if any) owns the point, in window-local DIP.
// The close button extends its hit region all the way to the window's right
// edge: maximized, a mouse slammed into the screen corner must always hit it.
export inline FilesChromeButton HitTestChromeButton(const FilesShellLayout& L, float x, float y)
{
	if (y < 0.f || y >= kFilesHeaderH) return FilesChromeButton::None;
	if (x >= L.winCloseBtn.x)                        return FilesChromeButton::WinClose;
	if (L.winMaxBtn.Contains(x, y))                  return FilesChromeButton::WinMax;
	if (L.winMinBtn.Contains(x, y))                  return FilesChromeButton::WinMin;
	if (L.sidebarToggleBtn.Contains(x, y))           return FilesChromeButton::SidebarToggle;
	if (L.searchBtn.Contains(x, y))                  return FilesChromeButton::Search;
	if (L.backBtn.Contains(x, y))                    return FilesChromeButton::Back;
	if (L.forwardBtn.Contains(x, y))                 return FilesChromeButton::Forward;
	if (L.splitBtn.Contains(x, y))                   return FilesChromeButton::Split;
	if (L.viewBtn.Contains(x, y))                    return FilesChromeButton::View;
	if (L.showTransferBtn && L.transferBtn.Contains(x, y)) return FilesChromeButton::Transfer;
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
	const float pitch = 6.f;
	const float insetX = 8.f;
	float x = tabBar.x + insetX;
	float width = 136.f;
	if (tabCount > 0)
	{
		const float avail = (std::max)(0.f, tabBar.w - insetX * 2.f - 34.f - pitch * static_cast<float>(tabCount));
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
	float availWidth, const std::vector<float>& segWidths, float separatorW, float ellipsisW)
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
	float width = segWidths.back();
	for (size_t i = segWidths.size() - 1; i-- > 0;)
	{
		const float candidate = width + separatorW + segWidths[i];
		if (candidate + separatorW + ellipsisW > availWidth) break;
		width = candidate;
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
	size_t         index{0};   // index inside its own kind's vector
	Rect           rect;       // full-width row hit rect
	Rect           capacityBar;// Drive rows only: the 3 DIP usage track
};

export inline std::vector<SidebarRowLayout> ComputeSidebarItemsLayout(
	Rect sidebarBody, size_t placeCount, size_t bookmarkCount, size_t driveCount)
{
	std::vector<SidebarRowLayout> rows;
	const float rowInset = 8.f;
	const float hairInset = 12.f;
	float y = sidebarBody.y + 10.f;
	auto emitRows = [&](SidebarRowKind kind, size_t count, float rowH) {
		for (size_t i = 0; i < count; ++i)
		{
			SidebarRowLayout row{};
			row.kind  = kind;
			row.index = i;
			row.rect  = {sidebarBody.x + rowInset, y, (std::max)(0.f, sidebarBody.w - rowInset * 2.f), rowH};
			if (kind == SidebarRowKind::Drive)
			{
				// 150 DIP usage track hugging the row bottom (spec: x aligned
				// with the label text, 6 DIP above the row end).
				row.capacityBar = {row.rect.x + 36.f, row.rect.y + rowH - 7.f,
					(std::max)(0.f, (std::min)(150.f, row.rect.w - 44.f)), 3.f};
			}
			rows.push_back(row);
			y += rowH;
		}
	};
	auto emitSeparator = [&] {
		SidebarRowLayout sep{};
		sep.kind = SidebarRowKind::Separator;
		sep.rect = {sidebarBody.x + hairInset, y, (std::max)(0.f, sidebarBody.w - hairInset * 2.f), 11.f};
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
export inline Rect ComputePathDropdownRect(Rect breadcrumbBar, int itemCount, float windowH)
{
	constexpr float kRowH   = 34.f;
	constexpr float kGap    = 6.f;
	constexpr float kPad    = 5.f;
	const int rows = (std::clamp)(itemCount, 0, 6);
	const float h = rows > 0 ? kPad * 2.f + rows * kRowH : 0.f;
	float y = breadcrumbBar.Bottom() + kGap;
	if (y + h > windowH - 8.f)
	{
		const float above = breadcrumbBar.y - kGap - h;
		if (above >= 8.f) y = above;
		else y = (std::max)(8.f, windowH - 8.f - h);
	}
	return {breadcrumbBar.x, y, breadcrumbBar.w, rows > 0 ? h : 0.f};
}

// --- M2 overlay geometry --------------------------------------------------------

// Transfer queue popover anchored on the header ring button: right edges
// align, the panel drops 6 DIP below the header, and both axes clamp inside
// an 8 DIP window margin so narrow windows never clip it off-screen.
export inline Rect ComputeTransferPopoverRect(Rect transferBtn, float windowW, float windowH, float contentH)
{
	constexpr float kPopoverW = 332.f;
	constexpr float kGap      = 6.f;
	constexpr float kMargin   = 8.f;
	float x = transferBtn.Right() - kPopoverW;
	x = (std::clamp)(x, kMargin, (std::max)(kMargin, windowW - kPopoverW - kMargin));
	const float maxH = (std::max)(0.f, windowH - kFilesHeaderH - kMargin * 2.f);
	const float h = (std::min)(contentH, maxH);
	return {x, kFilesHeaderH + kGap, kPopoverW, h};
}

// Bottom-right multi-selection summary pill: a 28 DIP capsule hugging the
// list viewport's inner corner with a 14 DIP breathing margin on both sides.
export inline Rect ComputeMultiSelectPillRect(Rect listViewport, float contentW)
{
	constexpr float kPillH  = 28.f;
	constexpr float kPadX   = 12.f;
	constexpr float kMargin = 14.f;
	const float w = contentW + 2.f * kPadX;
	return {listViewport.Right() - kMargin - w,
		listViewport.Bottom() - kMargin - kPillH, w, kPillH};
}

// Centred confirmation card (the scrim itself is the renderer's business;
// geometry only owns the card rectangle).
export inline Rect ComputeConfirmCardRect(float windowW, float windowH, float cardW = 340.f, float cardH = 148.f)
{
	return {(windowW - cardW) * 0.5f, (windowH - cardH) * 0.5f, cardW, cardH};
}

// --- end M1 sub-layouts (+ M2 overlays above) --------------------------------------

export inline CsdHitKind HitTestCsdWindow(const FilesShellLayout& L, float x, float y, bool maximized)
{
	if (!maximized)
	{
		const bool left   = x < kFilesResizeBorder;
		const bool right  = x >= L.window.w - kFilesResizeBorder;
		const bool top    = y < kFilesResizeBorder;
		const bool bottom = y >= L.window.h - kFilesResizeBorder;
		if (top && left)     return CsdHitKind::ResizeTopLeft;
		if (top && right)    return CsdHitKind::ResizeTopRight;
		if (bottom && left)  return CsdHitKind::ResizeBottomLeft;
		if (bottom && right) return CsdHitKind::ResizeBottomRight;
		if (left)            return CsdHitKind::ResizeLeft;
		if (right)           return CsdHitKind::ResizeRight;
		if (top)             return CsdHitKind::ResizeTop;
		if (bottom)          return CsdHitKind::ResizeBottom;
	}
	if (HitTestChromeButton(L, x, y) != FilesChromeButton::None) return CsdHitKind::Client;
	if (L.breadcrumbBar.Contains(x, y)) return CsdHitKind::Client;
	if (L.sidebarHeader.Contains(x, y) || L.mainHeader.Contains(x, y)) return CsdHitKind::Caption;
	return CsdHitKind::Client;
}
