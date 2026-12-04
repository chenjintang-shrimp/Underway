module;
#include <Windows.h>
#include <algorithm>
#include <cwchar>
#include <functional>
#include <string>
#include <vector>

export module shell.ime_osd;
import shell.log;
import shell.layout;
import shell.color;
import shell.d2d;
import shell.anim;
import shell.ui;
import shell.ime_model;

// ---------------------------------------------------------------------------
// shell.ime_osd — the GNOME 48 input-source switcher shown while Win+Space
// is held. Click-through transparent surface (mirrors OsdWindow), centered
// horizontally near the lower-middle of the screen. Selection sessions are
// step-driven by the low-level keyboard hook through main.cpp; committing
// fires onCommitIndex once and starts the hold-then-fadeout.
// ---------------------------------------------------------------------------

// Shared painter for the live window and the WIC selftest fixture. The card
// matches the quick-settings/OSD surface language exactly (#222226, 18 DIP
// radius, 1 DIP white hairline at 10%); the selected tile carries the
// 0.12 white fill + 2 DIP accent ring of GNOME 48 list selection.
export inline void RenderImeSwitcherOsdContents(
	UiContext &                         ui,
	const ImeSwitcherOsdLayout &        L,
	const std::vector<InputSourceItem> &sources,
	int                                 selectedIndex,
	float                               alpha)
{
	auto &d2d     = ui.d2d;
	auto  opacity = ScopedOpacity(d2d, (std::clamp)(alpha, 0.f, 1.f));
	d2d.FillRoundRect(L.card, 18.f, Gnome::kOverviewBg, 1.f);
	d2d.DrawRoundRect(L.card.Inset(0.5f), 17.5f, 0xFFFFFF, 0.10f, 1.f);

	for (size_t i = 0; i < L.tileRects.size(); ++i)
	{
		const int sourceIndex = L.windowStart + static_cast<int>(i);
		if (sourceIndex < 0 || sourceIndex >= static_cast<int>(sources.size())) break;
		const InputSourceItem &src      = sources[static_cast<size_t>(sourceIndex)];
		const Rect             tile     = L.tileRects[i];
		const bool             selected = sourceIndex == selectedIndex;

		if (selected)
		{
			d2d.FillRoundRect(tile, 12.f, 0xFFFFFF, 0.12f);
			d2d.DrawRoundRect(tile.Inset(1.f), 11.f, Gnome::kAccent, 1.f, 2.f);
		}

		// Upper half: the big short code (中 / EN / JA …).
		Rect codeRect{tile.x, tile.y + 10.f, tile.w, 30.f};
		d2d.DrawLabel(
			codeRect,
			src.shortCode,
			20.f,
			Gnome::kFg,
			selected ? 0.98f : 0.72f,
			TextAlign::Center,
			FontWeight::Bold);
		// Lower half: the profile label, one line, muted when unselected.
		Rect nameRect{tile.x + 6.f, tile.y + tile.h - 26.f, tile.w - 12.f, 18.f};
		d2d.DrawLabel(
			nameRect,
			src.displayName,
			11.5f,
			selected ? Gnome::kFg : Gnome::kFgMuted,
			selected ? 0.95f : 0.85f,
			TextAlign::Center,
			FontWeight::Medium);
	}
}

export class ImeSwitcherOsdWindow
{
public:
	bool Create(HINSTANCE hInstance, bool forceD2D10, bool animationsEnabled);

	void Destroy();

	HWND Handle() const
	{
		return hwnd_;
	}

	bool IsActive() const
	{
		return active_;
	}

	// Starts (or advances) one switching session: the selection steps by
	// `delta` with wraparound and the card (re)appears. The 250ms watchdog
	// inside polls the physical Win keys so a keyup the hook never saw still
	// commits cleanly instead of stranding the session.
	void Step(const std::vector<InputSourceItem> &sources, int currentIndex, int delta);

	// Commits the current selection (activates it through onCommitIndex) and
	// starts the 650ms hold-then-fadeout epilogue.
	void Commit();

	// Drops the session without activating anything.
	void Cancel();

	bool HasActiveAnimations() const
	{
		return active_ && (dirty_ || fading_ || entering_ || committed_);
	}

	void RenderAnimatedFrame();

	std::function<void(int)> onCommitIndex;
	std::function<void()>    onResetHook;
	// watchdog-fired commits re-sync the hook state machine

private:
	static constexpr UINT_PTR kWatchdogTimerId = 1;

	static LRESULT CALLBACK StaticWndProc(
		HWND   hwnd,
		UINT   msg,
		WPARAM wParam,
		LPARAM lParam);

	LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

	float DpiScale() const;

	void UpdateWindowBounds();

	void RenderFrame();

	void BeginFadeOut();

	HWND       hwnd_{nullptr};
	D2DContext d2d_;
	Animator   anim_;
	FrameClock clock_;
	UiInput    input_;

	bool                         forceD2D10_{false};
	bool                         animationsEnabled_{true};
	bool                         active_{false};
	bool                         dirty_{false};
	bool                         fading_{false};
	bool                         entering_{false};
	bool                         committed_{false};
	float                        alpha_{0.f};
	float                        fadeStartAlpha_{0.f};
	ULONGLONG                    transitionMs_{0};
	ULONGLONG                    holdStartMs_{0};
	int                          selectedIndex_{-1};
	std::vector<InputSourceItem> sources_;
};

module :private;

float ImeSwitcherOsdWindow::DpiScale() const
{
	if (!hwnd_) return 1.f;
	UINT dpi = GetDpiForWindow(hwnd_);
	return static_cast<float>(dpi ? dpi : 96) / 96.f;
}

bool ImeSwitcherOsdWindow::Create(
	HINSTANCE hInstance,
	bool      forceD2D10,
	bool      animationsEnabled)
{
	forceD2D10_        = forceD2D10;
	animationsEnabled_ = animationsEnabled;
	anim_.SetAnimationsEnabled(animationsEnabled);

	WNDCLASSEXW wc{sizeof(wc)};
	wc.style         = CS_HREDRAW | CS_VREDRAW;
	wc.lpfnWndProc   = StaticWndProc;
	wc.hInstance     = hInstance;
	wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
	wc.lpszClassName = L"UnderwayImeSwitcherOsdWnd";
	RegisterClassExW(&wc);

	DWORD exStyle = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE |
			WS_EX_TRANSPARENT;
	exStyle |= forceD2D10 ? WS_EX_LAYERED : WS_EX_NOREDIRECTIONBITMAP;

	hwnd_ = CreateWindowExW(
		exStyle,
		wc.lpszClassName,
		L"Underway IME Switcher OSD",
		WS_POPUP,
		0,
		0,
		8,
		8,
		nullptr,
		nullptr,
		hInstance,
		this);
	return hwnd_ != nullptr;
}

void ImeSwitcherOsdWindow::Destroy()
{
	KillTimer(hwnd_, kWatchdogTimerId);
	if (hwnd_)
	{
		DestroyWindow(hwnd_);
		hwnd_ = nullptr;
	}
	active_ = false;
}

void ImeSwitcherOsdWindow::UpdateWindowBounds()
{
	if (!hwnd_) return;
	const auto L = ComputeImeSwitcherOsdLayout(
		static_cast<int>(sources_.size()),
		selectedIndex_);
	const float scale = DpiScale();
	// 24 DIP breathing room around the card for the elevation shadow.
	const int   w     = static_cast<int>((L.card.w + 48.f) * scale + 0.5f);
	const int   h     = static_cast<int>((L.card.h + 48.f) * scale + 0.5f);
	const int   sw    = GetSystemMetrics(SM_CXSCREEN);
	const int   sh    = GetSystemMetrics(SM_CYSCREEN);
	const int   x     = (sw - w) / 2;
	const int   y     = sh - static_cast<int>(140.f * scale + 0.5f) - h;
	SetWindowPos(hwnd_, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
	d2d_.Resize(static_cast<UINT>((std::max)(1, w)), static_cast<UINT>((std::max)(1, h)));
}

void ImeSwitcherOsdWindow::Step(
	const std::vector<InputSourceItem> &sources,
	int                                 currentIndex,
	int                                 delta)
{
	wchar_t diag[128]{};
	swprintf_s(
		diag,
		L"imeosd step: sources=%zu current=%d delta=%d active=%d",
		sources.size(),
		currentIndex,
		delta,
		active_ ? 1 : 0);
	LogShellDiagnostic(diag);
	if (!hwnd_ || sources.empty()) return;
	sources_        = sources;
	const int count = static_cast<int>(sources_.size());
	const int base  = active_ ? selectedIndex_ : currentIndex;
	selectedIndex_  = StepInputSourceIndex(base, count, delta);
	if (selectedIndex_ < 0) return;

	const ULONGLONG now = GetTickCount64();
	if (!active_)
	{
		active_         = true;
		alpha_          = animationsEnabled_ ? 0.f : 1.f;
		fadeStartAlpha_ = 0.f;
		entering_       = animationsEnabled_;
		transitionMs_   = now;
		clock_.primed   = false;
		UpdateWindowBounds();
		ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
	}
	else if (fading_)
	{
		// A step during the epilogue re-opens the session seamlessly.
		fading_         = false;
		committed_      = false;
		entering_       = animationsEnabled_;
		fadeStartAlpha_ = alpha_;
		transitionMs_   = now;
	}
	if (!animationsEnabled_) alpha_ = 1.f;
	dirty_ = true;
	// The watchdog is the seatbelt for a swallowed or lost Win keyup: the
	// commit logic lives in exactly one place either way.
	SetTimer(hwnd_, kWatchdogTimerId, 250, nullptr);
	UpdateWindowBounds();
	InvalidateRect(hwnd_, nullptr, FALSE);
}

void ImeSwitcherOsdWindow::Commit()
{
	LogShellDiagnostic(L"imeosd: commit");
	if (!hwnd_ || !active_ || committed_) return;
	committed_ = true;
	KillTimer(hwnd_, kWatchdogTimerId);
	if (onCommitIndex && selectedIndex_ >= 0)
		onCommitIndex(selectedIndex_);
	holdStartMs_ = GetTickCount64();
	dirty_       = true;
	SetTimer(hwnd_, kWatchdogTimerId, 60, nullptr); // drives the hold-then-fade epilogue
	InvalidateRect(hwnd_, nullptr, FALSE);
}

void ImeSwitcherOsdWindow::Cancel()
{
	LogShellDiagnostic(L"imeosd: cancel");
	if (!hwnd_ || !active_) return;
	KillTimer(hwnd_, kWatchdogTimerId);
	committed_ = false;
	BeginFadeOut();
}

void ImeSwitcherOsdWindow::BeginFadeOut()
{
	if (!active_ || fading_) return;
	fading_         = true;
	fadeStartAlpha_ = alpha_;
	transitionMs_   = GetTickCount64();
	dirty_          = true;
	InvalidateRect(hwnd_, nullptr, FALSE);
}

void ImeSwitcherOsdWindow::RenderFrame()
{
	if (!hwnd_ || !active_) return;
	const float dt = clock_.Tick();
	anim_.BeginFrame(dt);

	const ULONGLONG now     = GetTickCount64();
	const float     elapsed = static_cast<float>(now - transitionMs_);
	if (entering_)
	{
		const float t = (std::min)(1.f, elapsed / 150.f);
		alpha_        = fadeStartAlpha_ + (1.f - fadeStartAlpha_) * t;
		if (t >= 1.f) entering_ = false;
	}
	if (fading_)
	{
		alpha_ = fadeStartAlpha_ * (std::max)(0.f, 1.f - elapsed / 180.f);
		if (elapsed >= 180.f)
		{
			anim_.EndFrame();
			active_ = false;
			fading_ = entering_ = committed_ = dirty_ = false;
			KillTimer(hwnd_, kWatchdogTimerId);
			ShowWindow(hwnd_, SW_HIDE);
			return;
		}
	}
	// Post-commit epilogue: hold 650ms fully visible, then fade.
	if (committed_ && !fading_ && now - holdStartMs_ >= 650)
		BeginFadeOut();

	dirty_ = false;
	if (d2d_.BeginFrame(hwnd_))
	{
		d2d_.Clear(0, 0.f);
		{
			auto       shift = d2d_.PushTranslate(24.f, 24.f);
			const auto L     = ComputeImeSwitcherOsdLayout(
				static_cast<int>(sources_.size()),
				selectedIndex_);
			UiContext ui{d2d_, anim_, input_};
			RenderImeSwitcherOsdContents(ui, L, sources_, selectedIndex_, alpha_);
		}
		UINT64 epoch = d2d_.epoch;
		d2d_.EndFrame();
		if (epoch != d2d_.epoch) InvalidateRect(hwnd_, nullptr, FALSE);
	}
	anim_.EndFrame();
}

void ImeSwitcherOsdWindow::RenderAnimatedFrame()
{
	RenderFrame();
	if (hwnd_) ValidateRect(hwnd_, nullptr);
}

LRESULT CALLBACK ImeSwitcherOsdWindow::StaticWndProc(
	HWND   hwnd,
	UINT   msg,
	WPARAM wParam,
	LPARAM lParam)
{
	if (msg == WM_NCCREATE)
	{
		auto *cs   = reinterpret_cast<const CREATESTRUCTW *>(lParam);
		auto *self = static_cast<ImeSwitcherOsdWindow *>(cs->lpCreateParams);
		SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
		if (self) self->hwnd_ = hwnd;
	}
	auto *self = reinterpret_cast<ImeSwitcherOsdWindow *>(GetWindowLongPtrW(
		hwnd,
		GWLP_USERDATA));
	if (self) return self->HandleMessage(hwnd, msg, wParam, lParam);
	return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT ImeSwitcherOsdWindow::HandleMessage(
	HWND   hwnd,
	UINT   msg,
	WPARAM wParam,
	LPARAM lParam)
{
	switch (msg)
	{
		case WM_CREATE:
			if (FAILED(d2d_.InitIndependent(forceD2D10_, true))) return -1;
			d2d_.SetDpi(static_cast<float>(GetDpiForWindow(hwnd)));
			return 0;

		case WM_ERASEBKGND:
			return 1;

		case WM_MOUSEACTIVATE:
			return MA_NOACTIVATE;

		case WM_NCHITTEST:
			return HTTRANSPARENT;

		case WM_SIZE:
			d2d_.Resize(LOWORD(lParam), HIWORD(lParam));
			return 0;

		case WM_DPICHANGED:
			d2d_.SetDpi(static_cast<float>(HIWORD(wParam)));
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;

		case WM_TIMER:
			if (wParam == kWatchdogTimerId)
			{
				if (committed_ || fading_)
				{
					// Epilogue driver: one tick is plenty — RenderFrame
					// re-arms through the animation pump.
					InvalidateRect(hwnd, nullptr, FALSE);
					if (committed_ && !fading_)
						SetTimer(hwnd, kWatchdogTimerId, 60, nullptr);
					return 0;
				}
				// Physical-state watchdog: a Win keyup the hook never saw
				// (focus theft, session handoff) must still commit — the
				// hook state machine is re-synced through onResetHook.
				const bool winStillDown =
						(GetAsyncKeyState(VK_LWIN) & 0x8000) || (GetAsyncKeyState(VK_RWIN)
							& 0x8000);
				if (!winStillDown && active_ && !committed_)
				{
					if (onResetHook) onResetHook();
					Commit();
				}
				return 0;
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

		default:
			return DefWindowProcW(hwnd, msg, wParam, lParam);
	}
}
