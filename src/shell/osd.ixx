module;
#include <Windows.h>
#include <windowsx.h>
#include <cwchar>
#include <algorithm>
#include <string_view>

export module shell.osd;
import shell.layout;
import shell.color;
import shell.d2d;
import shell.anim;
import shell.ui;
import shell.sys_status;

export constexpr float kOsdWidthDip  = 228.f;
export constexpr float kOsdHeightDip = 48.f;

export inline void RenderOsdContents(
	UiContext &ui,
	OsdKind    kind,
	float      value01,
	bool       mutedOrUnsupported,
	float      alpha)
{
	auto &d2d     = ui.d2d;
	auto  opacity = ScopedOpacity(d2d, (std::clamp)(alpha, 0.f, 1.f));
	Rect  card    = Rect::FromSize(kOsdWidthDip, kOsdHeightDip);
	d2d.FillRoundRect(card, 18.f, Gnome::kOverviewBg, 1.f);
	d2d.DrawRoundRect(card.Inset(0.5f), 17.5f, 0xFFFFFF, 0.10f, 1.f);
	if (kind == OsdKind::Volume)
		d2d.DrawSymbolicVolume(
			24.f,
			24.f,
			20.f,
			VolumeIconTier(value01, mutedOrUnsupported),
			Gnome::kFg,
			0.95f);
	else
		d2d.DrawSymbolicBrightness(
			24.f,
			24.f,
			20.f,
			Gnome::kFg,
			mutedOrUnsupported ? 0.5f : 0.95f);
	Rect track{44.f, 22.f, 164.f, 4.f};
	d2d.FillRoundRect(track, 2.f, 0xFFFFFF, 0.15f);
	const float width = track.w * (std::clamp)(value01, 0.f, 1.f);
	if (width > 0.f)
		d2d.FillRoundRect(
			Rect{track.x, track.y, width, track.h},
			(std::min)(2.f, width * 0.5f),
			mutedOrUnsupported ? 0x808080 : 0xFFFFFF,
			1.f);
}

export class OsdWindow
{
public:
	bool Create(HINSTANCE hInstance, bool forceD2D10, bool animationsEnabled);

	void Destroy();

	HWND Handle() const
	{
		return hwnd_;
	}

	void Show(OsdKind kind, float value01, bool mutedOrUnsupported);

	void Hide();

	bool HasActiveAnimations() const
	{
		return active_ && (dirty_ || fading_ || entering_ || value_ != target_ ||
			velocity_ != 0.f);
	}

	void RenderAnimatedFrame();

private:
	static constexpr UINT_PTR kHideTimerId = 1;

	static LRESULT CALLBACK StaticWndProc(
		HWND   hwnd,
		UINT   msg,
		WPARAM wParam,
		LPARAM lParam);

	LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

	float DpiScale() const;

	void UpdateWindowBounds();

	void RenderFrame();

	HWND hwnd_{nullptr};
	D2DContext d2d_;
	Animator anim_;
	FrameClock clock_;
	UiInput input_;
	bool forceD2D10_{false}, animationsEnabled_{true}, active_{false};
	bool muted_{false}, fading_{false}, entering_{false}, dirty_{false};
	OsdKind kind_{OsdKind::Volume};
	float value_{0.f}, target_{0.f}, velocity_{0.f}, alpha_{0.f}, fadeStartAlpha_{0.f};
	ULONGLONG transitionMs_{0};
};

module :private;

float OsdWindow::DpiScale() const
{
	if (!hwnd_) return 1.f;
	UINT dpi = GetDpiForWindow(hwnd_);
	return static_cast<float>(dpi ? dpi : 96) / 96.f;
}

bool OsdWindow::Create(HINSTANCE hInstance, bool forceD2D10, bool animationsEnabled)
{
	forceD2D10_        = forceD2D10;
	animationsEnabled_ = animationsEnabled;
	anim_.SetAnimationsEnabled(animationsEnabled);

	WNDCLASSEXW wc{sizeof(wc)};
	wc.style         = CS_HREDRAW | CS_VREDRAW;
	wc.lpfnWndProc   = StaticWndProc;
	wc.hInstance     = hInstance;
	wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
	wc.lpszClassName = L"UnderwayOsdWnd";
	RegisterClassExW(&wc);

	const float scale = static_cast<float>(GetDpiForSystem() ? GetDpiForSystem() : 96) /
			96.f;
	const int w = static_cast<int>((kOsdWidthDip + 48.f) * scale + 0.5f);
	const int h = static_cast<int>((kOsdHeightDip + 48.f) * scale + 0.5f);

	DWORD exStyle = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE |
			WS_EX_TRANSPARENT;
	exStyle |= forceD2D10 ? WS_EX_LAYERED : WS_EX_NOREDIRECTIONBITMAP;

	hwnd_ = CreateWindowExW(
		exStyle,
		wc.lpszClassName,
		L"Underway OSD",
		WS_POPUP,
		0,
		0,
		w,
		h,
		nullptr,
		nullptr,
		hInstance,
		this);
	return hwnd_ != nullptr;
}

void OsdWindow::Destroy()
{
	Hide();
	if (hwnd_)
	{
		DestroyWindow(hwnd_);
		hwnd_ = nullptr;
	}
}

void OsdWindow::UpdateWindowBounds()
{
	if (!hwnd_) return;
	const float scale = DpiScale();
	const int   w     = static_cast<int>((kOsdWidthDip + 48.f) * scale + 0.5f);
	const int   h     = static_cast<int>((kOsdHeightDip + 48.f) * scale + 0.5f);
	const int   sw    = GetSystemMetrics(SM_CXSCREEN);
	const int   sh    = GetSystemMetrics(SM_CYSCREEN);
	const int   x     = (sw - w) / 2;
	const int   y     = sh - static_cast<int>(96.f * scale + 0.5f) - h;
	SetWindowPos(hwnd_, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
	d2d_.Resize(static_cast<UINT>((std::max)(1, w)), static_cast<UINT>((std::max)(1, h)));
}

void OsdWindow::Show(OsdKind kind, float value01, bool mutedOrUnsupported)
{
	if (!hwnd_) return;
	kind_               = kind;
	muted_              = mutedOrUnsupported;
	target_             = (std::clamp)(value01, 0.f, 1.f);
	const ULONGLONG now = GetTickCount64();
	if (!active_)
	{
		active_         = true;
		value_          = target_;
		velocity_       = 0.f;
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
		entering_       = animationsEnabled_;
		fadeStartAlpha_ = alpha_;
		transitionMs_   = now;
	}
	fading_ = false;
	if (!animationsEnabled_)
	{
		value_    = target_;
		velocity_ = 0.f;
		alpha_    = 1.f;
	}
	dirty_ = true;
	SetTimer(hwnd_, kHideTimerId, 1400, nullptr);
	InvalidateRect(hwnd_, nullptr, FALSE);
}

void OsdWindow::Hide()
{
	if (!hwnd_) return;
	KillTimer(hwnd_, kHideTimerId);
	active_ = entering_ = fading_ = dirty_ = false;
	ShowWindow(hwnd_, SW_HIDE);
}

void OsdWindow::RenderFrame()
{
	if (!hwnd_ || !active_) return;
	const float dt = clock_.Tick();
	anim_.BeginFrame(dt);
	if (animationsEnabled_) SpringStep(
		value_,
		velocity_,
		target_,
		SpringParams::Snappy(),
		dt);
	const float elapsed = static_cast<float>(GetTickCount64() - transitionMs_);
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
			Hide();
			return;
		}
	}
	dirty_ = false;
	if (d2d_.BeginFrame(hwnd_))
	{
		d2d_.Clear(0, 0.f);
		{
			auto      shift = d2d_.PushTranslate(24.f, 24.f);
			UiContext ui{d2d_, anim_, input_};
			RenderOsdContents(ui, kind_, value_, muted_, alpha_);
		}
		UINT64 epoch = d2d_.epoch;
		d2d_.EndFrame();
		if (epoch != d2d_.epoch) InvalidateRect(hwnd_, nullptr, FALSE);
	}
	anim_.EndFrame();
}

void OsdWindow::RenderAnimatedFrame()
{
	RenderFrame();
	if (hwnd_) ValidateRect(hwnd_, nullptr);
}

LRESULT CALLBACK OsdWindow::StaticWndProc(
	HWND   hwnd,
	UINT   msg,
	WPARAM wParam,
	LPARAM lParam)
{
	if (msg == WM_NCCREATE)
	{
		auto *cs   = reinterpret_cast<const CREATESTRUCTW *>(lParam);
		auto *self = static_cast<OsdWindow *>(cs->lpCreateParams);
		SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
		if (self) self->hwnd_ = hwnd;
	}
	auto *self = reinterpret_cast<OsdWindow *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
	if (self) return self->HandleMessage(hwnd, msg, wParam, lParam);
	return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT OsdWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	switch (msg)
	{
		case WM_CREATE:
			if (FAILED(d2d_.InitIndependent(forceD2D10_, true))) return -1;
			return 0;

		case WM_ERASEBKGND:
			return 1;

		case WM_MOUSEACTIVATE:
			return MA_NOACTIVATE;

		case WM_NCHITTEST:
			// Click-through even outside the card: the OSD never consumes input.
			return HTTRANSPARENT;

		case WM_SIZE:
			d2d_.Resize(LOWORD(lParam), HIWORD(lParam));
			return 0;

		case WM_DPICHANGED:
			d2d_.SetDpi(static_cast<float>(HIWORD(wParam)));
			if (active_) UpdateWindowBounds();
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;

		case WM_TIMER:
			if (wParam == kHideTimerId && active_)
			{
				KillTimer(hwnd, kHideTimerId);
				if (!animationsEnabled_) Hide();
				else
				{
					entering_       = false;
					fading_         = true;
					fadeStartAlpha_ = alpha_;
					transitionMs_   = GetTickCount64();
					InvalidateRect(hwnd, nullptr, FALSE);
				}
				return 0;
			}
			return DefWindowProcW(hwnd, msg, wParam, lParam);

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
