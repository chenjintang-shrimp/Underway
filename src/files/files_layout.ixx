module;
#include <algorithm>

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
	Rect winMinBtn;
	Rect winMaxBtn;
	Rect winCloseBtn;
	bool sidebarVisible{true};
};

// Compute every rectangle of the CSD shell for a window of `w`x`h` DIP.
// The window*Btn rectangles are HIT/HOVER rectangles (full 46px header
// height); the 22px visual circle is their Center(22,22) at render time.
export inline FilesShellLayout ComputeFilesShellLayout(float w, float h, bool sidebarVisible)
{
	using namespace files_geom;
	FilesShellLayout L{};
	L.sidebarVisible = sidebarVisible;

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

	const float crumbX = L.navGroup.Right() + kControlGap;
	L.breadcrumbBar = {crumbX, kCrumbY, (std::max)(0.f, L.splitBtn.x - kControlGap - crumbX), kCrumbH};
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
	return FilesChromeButton::None;
}

// Full-window hit classification for WM_NCHITTEST. Resize borders only exist
// while floating — a maximized window has no resize frame and the corners
// fall through to the chrome buttons (Fitts' law for the close button).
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
