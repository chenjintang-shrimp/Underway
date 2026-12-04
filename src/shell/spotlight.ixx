module;
#include <Windows.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <imm.h>
#include <algorithm>
#include <cstdint>
#include <cwctype>
#include <filesystem>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

export module shell.spotlight;
import shell.layout;
import shell.color;
import shell.d2d;
import shell.anim;
import shell.ui;
import shell.ime;
import shell.catalog;
import shell.desktop;
import shell.apps;
import shell.file_search;

export struct SpotlightRenderState
{
	std::wstring_view                   query;
	std::wstring_view                   preedit;
	const std::vector<AppSearchResult> &results;
	int                                 selectedIndex{0};
	int                                 scrollOffset{0};
	float                               scrollPosPx{0.f}; // animated scroll position (px)
	float                               appearT{1.f};     // entrance progress 0..1
};

// Shared geometry constants for the floating card (GNOME Shell 51.1 tokens
// adapted). Kept in lockstep with SpotlightWindow's sizing math below.
export constexpr float kSpotlightPadX      = 12.f;
export constexpr float kSpotlightPadY      = 12.f;
export constexpr float kSpotlightListGap   = 10.f;
export constexpr float kSpotlightRowHeight = 48.f;
export constexpr float kSpotlightRowGap    = 2.f;
export constexpr float kSpotlightEmptyH    = 44.f;
export constexpr int   kSpotlightMaxRows   = 7;

// Pure render helper shared by live SpotlightWindow and --selftest-spotlight.
// Returns the clicked result index, -2 when the entry clear button was hit,
// -1 otherwise.
export int RenderSpotlightContents(
	UiContext &                 ui,
	Rect                        bounds,
	const SpotlightRenderState &s,
	bool                        animationsEnabled = true)
{
	auto &d2d = ui.d2d;
	(void) animationsEnabled;

	// GNOME system surface: flat $system_base_color #222226 card with the
	// system hairline border (fg 10%); rounded corners and the drop shadow
	// come natively from Win11 DWMWA_WINDOW_CORNER_PREFERENCE. The whole card
	// fades and drifts up 8px over 250ms EASE_OUT_QUAD on open, mirroring the
	// overview search visibility transition.
	const float appear = (std::clamp)(s.appearT, 0.f, 1.f);
	{
		auto shift   = d2d.PushTranslate(0.f, (1.f - appear) * 8.f);
		auto opacity = ScopedOpacity(d2d, appear);
		Rect shifted = bounds;
		shifted.y    += (1.f - appear) * 8.f;

		d2d.FillRect(shifted, Gnome::kOverviewBg, 1.f);
		d2d.DrawRoundRect(shifted.Inset(0.5f), 11.5f, 0xFFFFFF, 0.10f, 1.f);

		auto col       = ColumnLayout::Inside(shifted, kSpotlightPadX, kSpotlightPadY);
		Rect searchBar = col.NextTop(kSpotlightEntryHeight, kSpotlightListGap);
		bool clearHit  = DrawSpotlightSearchBar(ui, searchBar, s.query, s.preedit);
		if (clearHit) return -2;

		if (s.results.empty())
		{
			Rect emptyRect = col.NextTop(kSpotlightEmptyH);
			d2d.DrawLabel(
				emptyRect,
				L"No results",
				13.5f,
				Gnome::kFgMuted,
				0.88f,
				TextAlign::Center,
				FontWeight::Regular);
			return -1;
		}

		const int total = static_cast<int>(s.results.size());
		const int count = (std::min)(kSpotlightMaxRows, total);

		// Rows scroll continuously inside a clipped viewport; the window itself
		// already shrinks to fit fewer rows, so the clip only shows during
		// height/scroll animations.
		Rect viewport = col.NextTop(
			count * kSpotlightRowHeight + (count - 1) * kSpotlightRowGap);
		int clickedIndex = -1;
		{
			{
				auto  clip = ScopedClip(d2d, viewport, true);
				// Rows are laid out directly in CLIENT coordinates shifted by the
				// animated scroll position — never via a D2D transform — so pointer
				// hit testing inside the widgets stays in the same coordinate space.
				float y    = viewport.y - s.scrollPosPx;
				for (int idx = 0; idx < total; ++idx)
				{
					Rect rowRect{viewport.x, y, viewport.w, kSpotlightRowHeight};
					y += kSpotlightRowHeight + kSpotlightRowGap;
					if (rowRect.Bottom() < viewport.y - 1.f) continue;
					if (rowRect.y > viewport.Bottom() + 1.f) break;

					const auto &match = s.results[static_cast<size_t>(idx)];
					const auto &item  = match.item;

					// File/folder rows carry their own folded parent path as the
					// subtitle; app rows fall back to the exe filename as before.
					std::wstring subtitle = item.subtitle.empty()
						                        ? std::filesystem::path(
							                        item.exePath).filename().wstring()
						                        : item.subtitle;
					std::wstring badge;
					if (item.kind == AppSourceKind::RunningWindow)
						badge = L"Window";
					else if (item.kind == AppSourceKind::Custom)
						badge = L"Custom";
					else if (item.kind == AppSourceKind::Folder)
						badge = L"Folder";
					else if (item.kind == AppSourceKind::File)
					{
						// Uppercased extension without the dot (PDF/MD/CPP);
						// extensionless or overlong names read as a plain FILE.
						std::wstring ext = std::filesystem::path(item.exePath).extension()
								.wstring();
						if (!ext.empty() && ext[0] == L'.') ext.erase(ext.begin());
						for (auto &ch: ext) ch = static_cast<wchar_t>(std::towupper(ch));
						badge = (!ext.empty() && ext.size() <= 6) ? ext : L"File";
					}

					const bool fileKind = item.kind == AppSourceKind::File || item.kind ==
							AppSourceKind::Folder;
					if (SpotlightResultRow(
						ui,
						rowRect,
						idx,
						item.EffectiveIconPath(),
						item.iconIndex,
						item.exePath,
						item.title,
						subtitle,
						badge,
						idx == s.selectedIndex,
						match.isRunning,
						fileKind,
						item.kind == AppSourceKind::Folder))
					{
						clickedIndex = idx;
					}
				}
			}
		}
		return clickedIndex;
	}
}

export class SpotlightWindow
{
public:
	bool Create(
		HINSTANCE               hInstance,
		AppCatalog &            catalog,
		DesktopShellController &desktopShell,
		bool                    forceD2D10,
		bool                    animationsEnabled);

	void Destroy();

	void Toggle();

	void Show();

	void Hide(bool restorePrevFocus);

	HWND Handle() const
	{
		return hwnd_;
	}

	bool IsVisible() const
	{
		return visible_;
	}

	bool HasActiveAnimations() const
	{
		return visible_ && anim_.HasActiveAnimations();
	}

	void RenderAnimatedFrame();

private:
	static constexpr float kWidthDip = 620.f;

	static constexpr AnimId AppearId()
	{
		return AnimId::Make("spot.appear", 0);
	}

	static constexpr AnimId ScrollId()
	{
		return AnimId::Make("spot.scroll", 0);
	}

	static LRESULT CALLBACK StaticWndProc(
		HWND   hwnd,
		UINT   msg,
		WPARAM wParam,
		LPARAM lParam);

	LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

	Rect SearchBarDip() const;

	float DesiredHeightDip() const;

	void UpdateWindowBounds();

	void UpdateWindowBounds(float heightDip);

	void RefreshResults();

	void OnSearchResults(uint64_t gen);

	void MoveSelection(int delta);

	void LaunchResultAt(int index);

	void UpdateImeAnchor();

	int HitTestRow(float xDip, float yDip) const;

	void RenderFrame();

	HWND                    hwnd_{nullptr};
	HWND                    prevForeground_{nullptr};
	AppCatalog *            catalog_{nullptr};
	DesktopShellController *desktopShell_{nullptr};

	D2DContext                   d2d_;
	Animator                     anim_;
	FrameClock                   clock_;
	UiInput                      input_;
	ImeController                ime_;
	std::wstring                 searchQuery_;
	std::vector<AppSearchResult> results_;
	WindowsSearchWorker          searchWorker_;
	std::vector<AppSearchResult> syncResults_;
	uint64_t                     searchGen_{0};
	bool                         pathMode_{false};
	bool                         userNavigated_{false};
	int                          selectedIndex_{0};
	int                          scrollOffset_{0};
	float                        scrollPosPx_{0.f};
	float                        appearT_{1.f};
	int                          lastW_{0}, lastH_{0}, lastX_{0}, lastY_{0};
	int                          hoveredRow_{-1};
	bool                         trackingMouse_{false};
	bool                         visible_{false};
	bool                         forceD2D10_{false};
};

module :private;

namespace
{
	bool IsImeOrWeaselWindow(HWND hwnd)
	{
		if (!hwnd) return false;
		LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
		if (ex & WS_EX_NOACTIVATE) return true;

		wchar_t cls[128]{};
		if (GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls))))
		{
			std::wstring_view sv(cls);
			if (sv.find(L"Weasel") != std::wstring_view::npos ||
				sv.find(L"IME") != std::wstring_view::npos ||
				sv.find(L"MSCTFIME") != std::wstring_view::npos)
			{
				return true;
			}
		}
		return false;
	}

	void ForceForeground(HWND hwnd)
	{
		if (SetForegroundWindow(hwnd)) return;
		HWND fg = GetForegroundWindow();
		if (!fg || fg == hwnd) return;
		DWORD fgThread  = GetWindowThreadProcessId(fg, nullptr);
		DWORD curThread = GetCurrentThreadId();
		if (fgThread && fgThread != curThread && AttachThreadInput(
			curThread,
			fgThread,
			TRUE))
		{
			SetForegroundWindow(hwnd);
			AttachThreadInput(curThread, fgThread, FALSE);
		}
	}

	// Converts a file-search hit (path browse or index) into a result row. The
	// score only orders relative to other file rows when merged — sync catalog
	// results always outrank file hits.
	AppSearchResult FileEntryToResult(const FileSearchEntry &entry, int score)
	{
		AppSearchResult r{};
		r.item.kind     = entry.isDirectory ? AppSourceKind::Folder : AppSourceKind::File;
		r.item.title    = entry.name;
		r.item.exePath  = entry.fullPath;
		r.item.subtitle = ShortenDisplayPath(entry.parentDir);
		r.item.id       = (entry.isDirectory ? L"folder:" : L"file:") + entry.fullPath;
		r.score         = score;
		r.isRunning     = false;
		return r;
	}

	// Reads CF_UNICODETEXT clipboard text with line breaks stripped (paths and
	// one-liners are the only sensible paste payloads in a search box).
	std::wstring ClipboardText()
	{
		std::wstring out;
		if (!OpenClipboard(nullptr)) return out;
		if (HANDLE h = GetClipboardData(CF_UNICODETEXT))
		{
			if (const wchar_t *text = static_cast<const wchar_t *>(GlobalLock(h)))
			{
				for (const wchar_t *p = text; *p; ++p)
					if (*p != L'\r' && *p != L'\n')
						out += *p;
				GlobalUnlock(h);
			}
		}
		CloseClipboard();
		return out;
	}
} // namespace

bool SpotlightWindow::Create(
	HINSTANCE               hInstance,
	AppCatalog &            catalog,
	DesktopShellController &desktopShell,
	bool                    forceD2D10,
	bool                    animationsEnabled)
{
	catalog_      = &catalog;
	desktopShell_ = &desktopShell;
	forceD2D10_   = forceD2D10;
	anim_.SetAnimationsEnabled(animationsEnabled);

	WNDCLASSEXW wc{sizeof(wc)};
	wc.style         = CS_HREDRAW | CS_VREDRAW;
	wc.lpfnWndProc   = StaticWndProc;
	wc.hInstance     = hInstance;
	wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
	wc.lpszClassName = L"UnderwaySpotlightWnd";
	RegisterClassExW(&wc);

	hwnd_ = CreateWindowExW(
		WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
		wc.lpszClassName,
		L"Underway Spotlight",
		WS_POPUP,
		0,
		0,
		620,
		120,
		nullptr,
		nullptr,
		hInstance,
		this);
	return hwnd_ != nullptr;
}

void SpotlightWindow::Destroy()
{
	searchWorker_.Stop();
	if (hwnd_)
	{
		DestroyWindow(hwnd_);
		hwnd_ = nullptr;
	}
}

void SpotlightWindow::Toggle()
{
	if (visible_) Hide(true);
	else Show();
}

void SpotlightWindow::Show()
{
	if (!hwnd_) return;

	HWND fg = GetForegroundWindow();
	if (fg && fg != hwnd_ && !IsImeOrWeaselWindow(fg))
		prevForeground_ = fg;
	else if (!fg || fg == hwnd_)
		prevForeground_ = nullptr;

	searchQuery_.clear();
	ime_.ClearPreedit();
	selectedIndex_ = 0;
	scrollOffset_  = 0;
	scrollPosPx_   = 0.f;
	hoveredRow_    = -1;

	if (desktopShell_) desktopShell_->RefreshRunningWindows();
	RefreshResults();

	// GNOME overview entrance: the card fades in and drifts up 8px over
	// 250ms EASE_OUT_QUAD. Height/scroll start at their targets — the motion
	// comes from the appearance tween, not from geometric popping.
	anim_.RestartTween(AppearId(), 0.f);
	// surviving tracks from a previous session restart exactly at the fresh
	// target state instead of gliding in from a stale height/scroll position
	anim_.RestartTween(ScrollId(), 0.f);
	lastW_ = lastH_ = lastX_ = lastY_ = 0; // force one SetWindowPos
	UpdateWindowBounds();

	visible_ = true;
	ShowWindow(hwnd_, SW_SHOW);
	ForceForeground(hwnd_);
	SetFocus(hwnd_);
	UpdateImeAnchor();
	InvalidateRect(hwnd_, nullptr, FALSE);
}

void SpotlightWindow::Hide(bool restorePrevFocus)
{
	if (!hwnd_ || !visible_) return;
	// Hiding invalidates every pending async batch: a fresh generation with
	// an empty query cancels the in-flight search without posting results.
	++searchGen_;
	searchWorker_.Request(searchGen_, L"");
	visible_ = false;
	ime_.ClearPreedit();
	input_.mouseDown = false;
	input_.clicked   = false;
	ShowWindow(hwnd_, SW_HIDE);

	if (restorePrevFocus && prevForeground_ && IsWindow(prevForeground_))
		ForceForeground(prevForeground_);
	prevForeground_ = nullptr;
}

Rect SpotlightWindow::SearchBarDip() const
{
	return {
		kSpotlightPadX,
		kSpotlightPadY,
		kWidthDip - kSpotlightPadX * 2.f,
		kSpotlightEntryHeight
	};
}

float SpotlightWindow::DesiredHeightDip() const
{
	if (results_.empty())
		return kSpotlightPadY * 2.f + kSpotlightEntryHeight + kSpotlightListGap +
				kSpotlightEmptyH;
	int rows = (std::min)(kSpotlightMaxRows, static_cast<int>(results_.size()));
	return kSpotlightPadY * 2.f + kSpotlightEntryHeight + kSpotlightListGap
			+ rows * kSpotlightRowHeight + (rows - 1) * kSpotlightRowGap;
}

// Resize/reposition to an explicit DIP height. Called every frame while the
// height tween is in flight, so it must be cheap when nothing changed.
void SpotlightWindow::UpdateWindowBounds(float heightDip)
{
	if (!hwnd_) return;
	UINT  dpi   = GetDpiForWindow(hwnd_);
	float scale = static_cast<float>(dpi ? dpi : 96) / 96.f;

	const int sw = GetSystemMetrics(SM_CXSCREEN);
	const int sh = GetSystemMetrics(SM_CYSCREEN);
	const int w  = static_cast<int>(kWidthDip * scale + 0.5f);
	const int h  = static_cast<int>(heightDip * scale + 0.5f);
	const int x  = (sw - w) / 2;
	const int y  = (std::max)(48, static_cast<int>(sh * 0.22f));

	if (w == lastW_ && h == lastH_ && x == lastX_ && y == lastY_) return;
	lastW_ = w;
	lastH_ = h;
	lastX_ = x;
	lastY_ = y;

	SetWindowPos(hwnd_, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
	d2d_.Resize(static_cast<UINT>((std::max)(1, w)), static_cast<UINT>((std::max)(1, h)));
}

void SpotlightWindow::UpdateWindowBounds()
{
	UpdateWindowBounds(DesiredHeightDip());
}


void SpotlightWindow::RefreshResults()
{
	if (!catalog_) return;
	userNavigated_ = false;
	++searchGen_;
	pathMode_ = IsPathQuery(searchQuery_);

	if (pathMode_)
	{
		// Path browse is fully synchronous: directory enumeration is cheap
		// (scan-capped) and the async index knows nothing about partial paths.
		searchWorker_.Request(searchGen_, L"");
		syncResults_.clear();
		results_.clear();
		auto entries = QueryPathDirectory(searchQuery_, 40);
		int  score   = 400;
		for (const auto &entry: entries)
			results_.push_back(FileEntryToResult(entry, score--));
	}
	else
	{
		const std::vector<RunningWindowInfo> emptyWins;
		const auto &wins = desktopShell_ ? desktopShell_->RunningWindows() : emptyWins;
		syncResults_ = catalog_->Query(searchQuery_, wins, 40);
		results_ = syncResults_;

		// Queries of 2+ trimmed characters fire the async index search; the
		// debounced worker merges results back through WM_APP_SEARCH_RESULTS.
		size_t first = searchQuery_.find_first_not_of(L" \t");
		size_t len   = first == std::wstring::npos ? 0 : searchQuery_.size() - first;
		if (len >= 2)
			searchWorker_.Request(searchGen_, searchQuery_);
		else
			searchWorker_.Request(searchGen_, L"");
	}

	selectedIndex_ = results_.empty() ? -1 : 0;
	scrollOffset_  = 0;
	// A new result set invalidates any previous scroll position instantly —
	// gliding back to the top while the list contents just changed reads as
	// part of the same jelly bounce. RestartTween snaps both target and value.
	anim_.RestartTween(ScrollId(), 0.f);
	scrollPosPx_ = 0.f;
}

void SpotlightWindow::OnSearchResults(uint64_t gen)
{
	if (gen != searchGen_ || !visible_ || pathMode_) return;
	std::vector<FileSearchEntry> fileHits;
	if (!searchWorker_.TakeResults(searchGen_, fileHits))
		return;

	// Preserve the user's keyboard-driven selection across the rebuild:
	// re-find the row by its stable path identity after merging.
	std::wstring selectedId;
	if (userNavigated_ && selectedIndex_ >= 0 && selectedIndex_ < static_cast<int>(
		results_.size()))
		selectedId = results_[static_cast<size_t>(selectedIndex_)].item.exePath;

	// File hits append below the sync catalog results, deduplicated by path
	// (case-insensitive): an exe the catalog already offers must not appear
	// twice just because the index also knows it.
	int score = 1;
	for (const auto &r: syncResults_)
		score = (std::min)(score, r.score - 1);

	results_ = syncResults_;
	for (const auto &hit: fileHits)
	{
		bool dup = false;
		for (const auto &r: syncResults_)
		{
			if (!r.item.exePath.empty() &&
				_wcsicmp(r.item.exePath.c_str(), hit.fullPath.c_str()) == 0)
			{
				dup = true;
				break;
			}
		}
		if (!dup)
			results_.push_back(FileEntryToResult(hit, score));
	}

	if (userNavigated_ && !selectedId.empty())
	{
		for (size_t i = 0; i < results_.size(); ++i)
		{
			if (_wcsicmp(results_[i].item.exePath.c_str(), selectedId.c_str()) == 0)
			{
				selectedIndex_ = static_cast<int>(i);
				break;
			}
		}
		if (!results_.empty())
			selectedIndex_ = (std::clamp)(
				selectedIndex_,
				0,
				static_cast<int>(results_.size()) - 1);
	}
	else
	{
		selectedIndex_ = results_.empty() ? -1 : 0;
	}

	UpdateWindowBounds();
	InvalidateRect(hwnd_, nullptr, FALSE);
}

void SpotlightWindow::MoveSelection(int delta)
{
	if (results_.empty())
	{
		selectedIndex_ = -1;
		return;
	}
	int count      = static_cast<int>(results_.size());
	selectedIndex_ = (std::clamp)(selectedIndex_ + delta, 0, count - 1);
	if (selectedIndex_ < scrollOffset_)
		scrollOffset_ = selectedIndex_;
	else if (selectedIndex_ >= scrollOffset_ + kSpotlightMaxRows)
		scrollOffset_ = selectedIndex_ - kSpotlightMaxRows + 1;
	InvalidateRect(hwnd_, nullptr, FALSE);
}

void SpotlightWindow::LaunchResultAt(int index)
{
	if (index < 0 || index >= static_cast<int>(results_.size())) return;
	AppItem item = results_[static_cast<size_t>(index)].item;
	Hide(false);
	AppCatalog::Launch(item);
}

void SpotlightWindow::UpdateImeAnchor()
{
	if (!hwnd_) return;
	// entry-relative caret origin: exported entry constant minus the card padding
	constexpr float kTextOffset = kSpotlightTextOffset - kSpotlightPadX;
	// The text region scrolls horizontally when the query outgrows it; the
	// caret/IME anchor must ride the SAME offset as the rendered pixels. The
	// formula lives in shell.ui so renderer and anchor can never drift apart.
	const float     innerWidth  = SpotlightEntryTextWidth(SearchBarDip().w);
	const float     scrollX     = SpotlightEntryScrollX(
		d2d_,
		searchQuery_,
		ime_.preedit,
		innerWidth);
	constexpr float kFontSize = 16.f;
	float           caret     = kTextOffset
			+ d2d_.MeasureTextWidth(searchQuery_, kFontSize)
			+ d2d_.MeasureTextWidth(ime_.preedit, kFontSize)
			- scrollX;
	ime_.UpdateAnchor(hwnd_, SearchBarDip(), caret, 22.f);
}

int SpotlightWindow::HitTestRow(float xDip, float yDip) const
{
	if (results_.empty()) return -1;
	const float viewportY = kSpotlightPadY + kSpotlightEntryHeight + kSpotlightListGap;
	if (xDip < kSpotlightPadX || xDip >= kWidthDip - kSpotlightPadX || yDip < viewportY)
		return -1;

	// rows are laid out in client coordinates shifted by the ANIMATED scroll
	// position, so the hit test must use the same value the pixels used.
	const float relY = yDip - viewportY + scrollPosPx_;
	const float step = kSpotlightRowHeight + kSpotlightRowGap;
	const int   row  = static_cast<int>(relY / step);
	if (row < 0) return -1;
	const float inRow = relY - row * step;
	if (inRow >= kSpotlightRowHeight) return -1;
	if (row >= static_cast<int>(results_.size())) return -1;
	return row;
}


void SpotlightWindow::RenderFrame()
{
	if (!hwnd_ || !visible_) return;

	const float dt = clock_.Tick();
	anim_.BeginFrame(dt);

	// GNOME motion set, all driven from one place:
	//  - appear: 250ms EASE_OUT_QUAD fade + 8px upward drift (overview.js)
	//  - scroll: 250ms EASE_OUT_CUBIC continuous list position
	// Height follows input INSTANTLY (like macOS Spotlight): a 250ms tween on
	// something that changes per keystroke reads as jelly, and worse, direct
	// resizes racing the tween visibly bounce the window. Motion stays in the
	// entrance and in list scrolling, never in geometry chasing the caret.
	appearT_     = anim_.TweenFloat(AppearId(), 1.f, 0.25f, ease::OutQuad);
	scrollPosPx_ = anim_.TweenFloat(
		ScrollId(),
		scrollOffset_ * (kSpotlightRowHeight + kSpotlightRowGap),
		0.25f,
		ease::OutCubic);
	UpdateWindowBounds(DesiredHeightDip());

	RECT rc{};
	GetClientRect(hwnd_, &rc);
	float dpi    = static_cast<float>(GetDpiForWindow(hwnd_));
	float scale  = 96.f / (dpi > 0.f ? dpi : 96.f);
	Rect  bounds = Rect::FromSize(
		static_cast<float>(rc.right - rc.left) * scale,
		static_cast<float>(rc.bottom - rc.top) * scale);

	int clicked = -1;
	if (d2d_.BeginFrame(hwnd_))
	{
		UiContext            ui{d2d_, anim_, input_};
		SpotlightRenderState rs{
			searchQuery_,
			ime_.preedit,
			results_,
			selectedIndex_,
			scrollOffset_,
			scrollPosPx_,
			appearT_
		};
		clicked = RenderSpotlightContents(ui, bounds, rs, anim_.AnimationsEnabled());

		UINT64 epoch = d2d_.epoch;
		d2d_.EndFrame();
		if (epoch != d2d_.epoch) InvalidateRect(hwnd_, nullptr, FALSE);
	}
	anim_.EndFrame();
	input_.clicked = false;

	if (clicked == -2)
	{
		// trailing clear button inside the capsule entry
		searchQuery_.clear();
		ime_.ClearPreedit();
		RefreshResults();
		UpdateImeAnchor();
		InvalidateRect(hwnd_, nullptr, FALSE);
	}
	else if (clicked >= 0)
	{
		LaunchResultAt(clicked);
	}
}

void SpotlightWindow::RenderAnimatedFrame()
{
	RenderFrame();
	if (hwnd_) ValidateRect(hwnd_, nullptr);
}

LRESULT CALLBACK SpotlightWindow::StaticWndProc(
	HWND   hwnd,
	UINT   msg,
	WPARAM wParam,
	LPARAM lParam)
{
	if (msg == WM_NCCREATE)
	{
		auto *cs   = reinterpret_cast<const CREATESTRUCTW *>(lParam);
		auto *self = static_cast<SpotlightWindow *>(cs->lpCreateParams);
		SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
		if (self) self->hwnd_ = hwnd;
	}
	auto *self = reinterpret_cast<SpotlightWindow *>(GetWindowLongPtrW(
		hwnd,
		GWLP_USERDATA));
	if (self) return self->HandleMessage(hwnd, msg, wParam, lParam);
	return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT SpotlightWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	switch (msg)
	{
		case WM_CREATE:
		{
			if (FAILED(d2d_.InitIndependent(forceD2D10_))) return -1;

			// Native Win11 rounded corners, dark title/backdrop & crisp hairline border.
			// Gracefully ignored on Windows 10.
			constexpr DWORD kDwmwaUseImmersiveDarkMode   = 20;
			constexpr DWORD kDwmwaWindowCornerPreference = 33;
			constexpr DWORD kDwmwaBorderColor            = 34;
			constexpr DWORD kDwmwcpRound                 = 2;

			BOOL     dark   = TRUE;
			DWORD    corner = kDwmwcpRound;
			COLORREF border = RGB(0x46, 0x46, 0x52);
			DwmSetWindowAttribute(hwnd, kDwmwaUseImmersiveDarkMode, &dark, sizeof(dark));
			DwmSetWindowAttribute(
				hwnd,
				kDwmwaWindowCornerPreference,
				&corner,
				sizeof(corner));
			DwmSetWindowAttribute(hwnd, kDwmwaBorderColor, &border, sizeof(border));
			searchWorker_.Start(hwnd);
			return 0;
		}

		case WM_ERASEBKGND:
			return 1;

		case WM_SIZE:
			d2d_.Resize(LOWORD(lParam), HIWORD(lParam));
			return 0;

		case WM_DPICHANGED:
			d2d_.SetDpi(static_cast<float>(HIWORD(wParam)));
			if (visible_) UpdateWindowBounds();
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;

		case WM_ACTIVATE:
			if (LOWORD(wParam) == WA_INACTIVE && visible_)
			{
				HWND next = reinterpret_cast<HWND>(lParam);
				if (!IsImeOrWeaselWindow(next))
					Hide(false);
			}
			return 0;

		case WM_SETFOCUS:
		case WM_IME_STARTCOMPOSITION:
			UpdateImeAnchor();
			return 0;

		case WM_IME_COMPOSITION:
		{
			auto ev = ime_.HandleComposition(hwnd, lParam);
			if (ev.hasCommit)
			{
				searchQuery_ += ev.committed;
				RefreshResults();
			}
			UpdateImeAnchor();
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;
		}

		case WM_IME_REQUEST:
			if (wParam == IMR_QUERYCHARPOSITION)
			{
				auto * pos     = reinterpret_cast<const IMECHARPOSITION *>(lParam);
				size_t charIdx = pos
					                 ? (std::min<size_t>)(
						                 pos->dwCharPos,
						                 ime_.preedit.size())
					                 : 0;
				constexpr float   kFontSize = 16.f;
				std::wstring_view prefix(ime_.preedit.data(), charIdx);
				constexpr float   kTextOffset = kSpotlightTextOffset - kSpotlightPadX;
				float             offset      = kTextOffset
						+ d2d_.MeasureTextWidth(searchQuery_, kFontSize)
						+ d2d_.MeasureTextWidth(prefix, kFontSize);
				// Composition-window anchor rides the same horizontal scroll
				// as the rendered text region.
				offset -= SpotlightEntryScrollX(
					d2d_,
					searchQuery_,
					ime_.preedit,
					SpotlightEntryTextWidth(SearchBarDip().w));
				if (ime_.HandleCharPositionRequest(
					hwnd,
					lParam,
					SearchBarDip(),
					offset,
					22.f))
					return TRUE;
			}
			return DefWindowProcW(hwnd, msg, wParam, lParam);

		case WM_IME_ENDCOMPOSITION:
			ime_.ClearPreedit();
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;

		case WM_KEYDOWN:
			switch (wParam)
			{
				case VK_UP:
					userNavigated_ = true;
					MoveSelection(-1);
					return 0;
				case VK_DOWN:
					userNavigated_ = true;
					MoveSelection(1);
					return 0;
				case VK_TAB:
					// Descend into the selected folder: replace the query with
					// the folder path so RefreshResults enumerates its children.
					if (pathMode_ && selectedIndex_ >= 0 &&
						selectedIndex_ < static_cast<int>(results_.size()))
					{
						const auto &item = results_[static_cast<size_t>(selectedIndex_)].
								item;
						if (item.kind == AppSourceKind::Folder)
						{
							searchQuery_ = item.exePath;
							if (!searchQuery_.ends_with(L"\\"))
								searchQuery_ += L'\\';
							RefreshResults();
							UpdateImeAnchor();
							InvalidateRect(hwnd, nullptr, FALSE);
						}
					}
					return 0;
				case VK_RETURN:
				{
					const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
					if (shift && selectedIndex_ >= 0 && selectedIndex_ < static_cast<int>(
						results_.size()))
					{
						const auto &item = results_[static_cast<size_t>(selectedIndex_)].
								item;
						if (item.kind == AppSourceKind::File || item.kind ==
							AppSourceKind::Folder)
						{
							Hide(false);
							LaunchFileOrFolderOnDesktop(item.exePath, true);
							return 0;
						}
					}
					LaunchResultAt(selectedIndex_);
					return 0;
				}
				case VK_ESCAPE:
					if (!searchQuery_.empty())
					{
						searchQuery_.clear();
						RefreshResults();
						UpdateImeAnchor();
						InvalidateRect(hwnd_, nullptr, FALSE);
					}
					else
					{
						Hide(true);
					}
					return 0;
				default:
					return DefWindowProcW(hwnd, msg, wParam, lParam);
			}

		case WM_CHAR:
		{
			auto ch = static_cast<wchar_t>(wParam);
			if (ch == L'\b')
			{
				if (!searchQuery_.empty())
				{
					searchQuery_.pop_back();
					RefreshResults();
					UpdateImeAnchor();
					InvalidateRect(hwnd, nullptr, FALSE);
				}
			}
			else if (ch == 22)
			{
				// Ctrl+V: paste paths/text stripped of line breaks, capped at
				// the input limit. Clipboard failures stay silent by design.
				std::wstring pasted = ClipboardText();
				if (!pasted.empty())
				{
					searchQuery_ += pasted;
					if (searchQuery_.size() > 260)
						searchQuery_.resize(260);
					RefreshResults();
					UpdateImeAnchor();
					InvalidateRect(hwnd, nullptr, FALSE);
				}
			}
			else if (ch >= 32 && searchQuery_.size() < 260)
			{
				searchQuery_.push_back(ch);
				RefreshResults();
				UpdateImeAnchor();
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;
		}

		case WM_MOUSEWHEEL:
		{
			if (!results_.empty())
			{
				int delta  = GET_WHEEL_DELTA_WPARAM(wParam);
				int step   = delta > 0 ? -1 : 1;
				int maxOff = (std::max)(
					0,
					static_cast<int>(results_.size()) - kSpotlightMaxRows);
				scrollOffset_ = (std::clamp)(scrollOffset_ + step, 0, maxOff);
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;
		}

		case WM_MOUSEMOVE:
		{
			float scale   = 96.f / static_cast<float>(GetDpiForWindow(hwnd));
			input_.mouseX = static_cast<float>(GET_X_LPARAM(lParam)) * scale;
			input_.mouseY = static_cast<float>(GET_Y_LPARAM(lParam)) * scale;
			int row       = HitTestRow(input_.mouseX, input_.mouseY);
			if (row != hoveredRow_)
			{
				hoveredRow_ = row;
				if (row >= 0) selectedIndex_ = row;
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			if (!trackingMouse_)
			{
				TRACKMOUSEEVENT tr{sizeof(tr), TME_LEAVE, hwnd, 0};
				trackingMouse_ = TrackMouseEvent(&tr) != FALSE;
			}
			return 0;
		}

		case WM_MOUSELEAVE:
			trackingMouse_ = false;
			input_.mouseX = input_.mouseY = -1.f;
			if (hoveredRow_ != -1)
			{
				hoveredRow_ = -1;
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;

		case WM_LBUTTONDOWN:
		{
			float scale      = 96.f / static_cast<float>(GetDpiForWindow(hwnd));
			input_.mouseX    = static_cast<float>(GET_X_LPARAM(lParam)) * scale;
			input_.mouseY    = static_cast<float>(GET_Y_LPARAM(lParam)) * scale;
			input_.pressX    = input_.mouseX;
			input_.pressY    = input_.mouseY;
			input_.mouseDown = true;
			SetCapture(hwnd);
			int row = HitTestRow(input_.mouseX, input_.mouseY);
			if (row >= 0) selectedIndex_ = row;
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;
		}

		case WM_LBUTTONUP:
			if (input_.mouseDown)
			{
				float scale      = 96.f / static_cast<float>(GetDpiForWindow(hwnd));
				input_.mouseX    = static_cast<float>(GET_X_LPARAM(lParam)) * scale;
				input_.mouseY    = static_cast<float>(GET_Y_LPARAM(lParam)) * scale;
				input_.mouseDown = false;
				input_.clicked   = true;
				ReleaseCapture();
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;

		case WM_CAPTURECHANGED:
			if (input_.mouseDown)
			{
				input_.mouseDown = false;
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;

		case WM_PAINT:
		{
			PAINTSTRUCT ps{};
			BeginPaint(hwnd, &ps);
			RenderFrame();
			EndPaint(hwnd, &ps);
			return 0;
		}

		case WM_APP_SEARCH_RESULTS:
			OnSearchResults(static_cast<uint64_t>(wParam));
			return 0;

		default:
			return DefWindowProcW(hwnd, msg, wParam, lParam);
	}
}
