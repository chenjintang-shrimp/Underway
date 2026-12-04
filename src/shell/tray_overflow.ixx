module;
#include <Windows.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <d2d1.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

export module shell.tray_overflow;
import shell.layout;
import shell.color;
import shell.d2d;
import shell.anim;
import shell.ui;
import shell.tray_wire;
import shell.popup_menu;

// ---------------------------------------------------------------------------
// shell.tray_overflow — the GNOME 48 dark popover that hosts the tray icons
// which did not fit inline in the panel strip. Transparent-surface recipe
// mirrored from PopupMenuWindow (self-drawn corner radius IS the shape —
// DWMWCP_DONOTROUND), activatable WS_POPUP so clicks feel native, dismissed
// by WA_INACTIVE and VK_ESCAPE exactly like every other shell popup.
// ---------------------------------------------------------------------------

// Shared painter for the live window and the WIC selftest fixture. Tile
// feedback reads through `ui.input` (hover/press wash); `resolveBitmap`
// answers the device-local upload of one snapshot's pixels — the cache key
// discipline (key + iconGen + d2d epoch) lives in the window.
export inline void RenderTrayOverflowContents(
	UiContext &                                                    ui,
	const TrayOverflowLayout &                                     L,
	const std::vector<TrayIconSnapshot> &                          overflowIcons,
	const std::function<ID2D1Bitmap * (const TrayIconSnapshot &)> &resolveBitmap,
	float                                                          appearT)
{
	auto &d2d = ui.d2d;
	if (appearT < 1.f)
	{
		// Scale-up-from-92% + fade-in, GNOME popover language.
		const float s       = 0.92f + 0.08f * appearT;
		auto        opacity = d2d.PushOpacity(appearT);
		auto        scale   = d2d.PushScale(s, s, L.card.CenterX(), 0.f);
		RenderTrayOverflowContents(ui, L, overflowIcons, resolveBitmap, 1.f);
		return;
	}
	d2d.DrawElevation(L.card, 16.f, Elevation::Dock, 1.f);
	d2d.FillRoundRect(L.card, 16.f, Gnome::kPopoverBg, 1.f);
	d2d.DrawRoundRect(L.card.Inset(0.5f), 15.5f, 0xFFFFFF, 0.08f, 1.f);

	auto shape = d2d.PushRoundedClip(L.card, 16.f);
	for (size_t i = 0; i < overflowIcons.size() && i < L.tileRects.size(); ++i)
	{
		const Rect tile    = L.tileRects[i];
		float      overlay = OverlayAlpha(
			ui,
			AnimId::Make("trayoverflow.tile", static_cast<UINT>(i)),
			ui.input.IsHovered(tile),
			ui.input.IsPressed(tile),
			0.10f,
			0.16f);
		if (overlay > 0.003f)
			d2d.FillRoundRect(tile, 10.f, 0xFFFFFF, overlay);

		const TrayIconSnapshot &icon = overflowIcons[i];
		ID2D1Bitmap *           bmp  = resolveBitmap ? resolveBitmap(icon) : nullptr;
		if (bmp)
		{
			// 20×20 DIP centred in the 36 tile — small-icons language.
			const float k = kTrayOverflowTileDip;
			Rect box{tile.x + (k - 20.f) * 0.5f, tile.y + (k - 20.f) * 0.5f, 20.f, 20.f};
			d2d.DrawBitmap(box, bmp);
		}
		else
		{
			// Fallback glyph: a muted rounded dot — never an empty hole.
			d2d.FillRoundRect(
				Rect{tile.x + 11.f, tile.y + 11.f, 14.f, 14.f},
				7.f,
				Gnome::kFg,
				0.38f);
		}
	}
}

export class TrayOverflowWindow
{
public:
	bool Create(HINSTANCE hInstance, bool forceD2D10);

	void Destroy();

	HWND Handle() const
	{
		return hwnd_;
	}

	bool IsVisible() const
	{
		return visible_;
	}

	void SetIcons(std::vector<TrayIconSnapshot> icons);

	// Opens below the overflow chevron; anchorRightXpx is the chevron's right
	// edge in screen pixels so the card hugs it like Windows' own overflow.
	void Show(
		int                                  anchorRightXpx,
		const std::vector<TrayIconSnapshot> &allIcons,
		size_t                               inlineCount);

	void Hide();

	bool HasActiveAnimations() const
	{
		return visible_ && anim_.HasActiveAnimations();
	}

	void RenderAnimatedFrame();

	std::function<void(const TrayIconKey &, TrayMouseEvent, POINT)> onIconMouse;
	std::function<void(const std::wstring &, int, int)>             onIconHover;
	// tip, centerXpx, bottomYpx
	std::function<void()>                                           onHoverCleared;
	std::function<void()>                                           onClose;

private:
	static LRESULT CALLBACK StaticWndProc(
		HWND   hwnd,
		UINT   msg,
		WPARAM wParam,
		LPARAM lParam);

	LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

	float DpiScale() const;

	void RenderFrame();

	void UpdateMouseInput(LPARAM lParam);

	int TileAt(float x, float y) const;

	void ClearHover();

	// (key identity + iconGen + device epoch) → bitmap upload, exactly the
	// re-upload-once-per-generation discipline the panel cache uses.
	ID2D1Bitmap *ResolveBitmap(const TrayIconSnapshot &icon);

	HWND       hwnd_{nullptr};
	D2DContext d2d_;
	Animator   anim_;
	FrameClock clock_;
	UiInput    input_;

	bool                          forceD2D10_{false};
	bool                          visible_{false};
	bool                          closing_{false};
	bool                          trackingMouse_{false};
	float                         widthDip_{0.f};
	float                         heightDip_{0.f};
	TrayOverflowLayout            layout_{};
	std::vector<TrayIconSnapshot> icons_;
	int                           hoveredTile_{-1};
	DWORD                         hoverStartTick_{0};
	bool                          hoverTipShown_{false};

	struct BitmapEntry
	{
		TrayIconKey                         key{};
		std::uint64_t                       gen{0};
		UINT64                              epoch{0};
		Microsoft::WRL::ComPtr<ID2D1Bitmap> bitmap;
	};

	std::vector<BitmapEntry> bitmapCache_;
};

module :private;

float TrayOverflowWindow::DpiScale() const
{
	if (!hwnd_) return 1.f;
	UINT dpi = GetDpiForWindow(hwnd_);
	return static_cast<float>(dpi ? dpi : 96) / 96.f;
}

bool TrayOverflowWindow::Create(HINSTANCE hInstance, bool forceD2D10)
{
	forceD2D10_ = forceD2D10;

	WNDCLASSEXW wc{sizeof(wc)};
	wc.style         = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
	wc.lpfnWndProc   = StaticWndProc;
	wc.hInstance     = hInstance;
	wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
	wc.lpszClassName = L"UnderwayTrayOverflowWnd";
	RegisterClassExW(&wc);

	DWORD exStyle = WS_EX_TOPMOST | WS_EX_TOOLWINDOW;
	exStyle       |= forceD2D10 ? WS_EX_LAYERED : WS_EX_NOREDIRECTIONBITMAP;

	hwnd_ = CreateWindowExW(
		exStyle,
		wc.lpszClassName,
		L"Underway Tray Overflow",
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

void TrayOverflowWindow::Destroy()
{
	if (hwnd_)
	{
		visible_ = false;
		closing_ = false;
		KillTimer(hwnd_, 1);
		if (GetCapture() == hwnd_) ReleaseCapture();
		ShowWindow(hwnd_, SW_HIDE);
		DestroyWindow(hwnd_);
		hwnd_ = nullptr;
	}
	bitmapCache_.clear();
}

void TrayOverflowWindow::SetIcons(std::vector<TrayIconSnapshot> icons)
{
	icons_ = std::move(icons);
	if (hwnd_ && visible_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void TrayOverflowWindow::Show(
	int                                  anchorRightXpx,
	const std::vector<TrayIconSnapshot> &allIcons,
	size_t                               inlineCount)
{
	if (!hwnd_) return;
	// The popover hosts exactly the icons beyond the inline run.
	if (allIcons.size() > inlineCount)
		icons_.assign(
			allIcons.begin() + static_cast<ptrdiff_t>(inlineCount),
			allIcons.end());
	else
		icons_.clear();
	if (icons_.empty())
	{
		Hide();
		return;
	}

	layout_    = ComputeTrayOverflowLayout(icons_.size());
	widthDip_  = layout_.card.w;
	heightDip_ = layout_.card.h;

	const bool fresh       = !visible_;
	closing_               = false;
	BOOL animationsEnabled = TRUE;
	SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animationsEnabled, 0);
	anim_.SetAnimationsEnabled(animationsEnabled != FALSE);
	if (fresh) anim_.RestartTween(AnimId::Make("trayoverflow.open", 0), 0.f);
	input_       = {};
	hoveredTile_ = -1;

	const float scale = DpiScale();
	const int   w     = static_cast<int>(widthDip_ * scale + 0.5f);
	const int   h     = static_cast<int>(heightDip_ * scale + 0.5f);
	const int   sw    = GetSystemMetrics(SM_CXSCREEN);
	// Right edge kisses the chevron's right edge; the bar itself is 32 DIP,
	// the popover floats 6 DIP below it (GNOME panel-popover gap language).
	int         x     = anchorRightXpx - w;
	x                 = (std::clamp)(
		x,
		static_cast<int>(8.f * scale),
		(std::max)(8, sw - w - static_cast<int>(8.f * scale)));
	const int y = static_cast<int>(38.f * scale + 0.5f);

	SetWindowPos(hwnd_, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
	d2d_.Resize(static_cast<UINT>((std::max)(1, w)), static_cast<UINT>((std::max)(1, h)));
	visible_ = true;
	ShowWindow(hwnd_, SW_SHOW);
	{
		// Activatable popup (mirrors PopupMenuWindow): without foreground the
		// first click would only activate the window instead of acting.
		if (!SetForegroundWindow(hwnd_))
		{
			HWND  fg        = GetForegroundWindow();
			DWORD fgThread  = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
			DWORD curThread = GetCurrentThreadId();
			if (fgThread && fgThread != curThread && AttachThreadInput(
				curThread,
				fgThread,
				TRUE))
			{
				SetForegroundWindow(hwnd_);
				AttachThreadInput(curThread, fgThread, FALSE);
			}
		}
		if (GetForegroundWindow() == hwnd_) SetFocus(hwnd_);
	}
	InvalidateRect(hwnd_, nullptr, FALSE);
	if (visible_) SetTimer(hwnd_, 1, 16, nullptr);
}

void TrayOverflowWindow::Hide()
{
	if (!hwnd_ || !visible_ || closing_) return;
	closing_ = true;
	input_   = {};
	ClearHover();
	if (GetCapture() == hwnd_) ReleaseCapture();
	SetTimer(hwnd_, 1, 16, nullptr);
	InvalidateRect(hwnd_, nullptr, FALSE);
}

void TrayOverflowWindow::RenderAnimatedFrame()
{
	RenderFrame();
	if (hwnd_) ValidateRect(hwnd_, nullptr);
}

int TrayOverflowWindow::TileAt(float x, float y) const
{
	for (size_t i = 0; i < layout_.tileRects.size(); ++i)
		if (layout_.tileRects[i].Contains(x, y))
			return static_cast<int>(i);
	return -1;
}

void TrayOverflowWindow::ClearHover()
{
	if (hoveredTile_ >= 0)
	{
		hoveredTile_ = -1;
		if (onHoverCleared) onHoverCleared();
	}
}

ID2D1Bitmap *TrayOverflowWindow::ResolveBitmap(const TrayIconSnapshot &icon)
{
	if (icon.bgraPixels.empty() || icon.iconWidth == 0 || icon.iconHeight == 0)
		return nullptr;
	for (auto &e: bitmapCache_)
	{
		if (e.key == icon.key && e.gen == icon.iconGen && e.epoch == d2d_.epoch)
			return e.bitmap.Get();
	}
	auto bmp = d2d_.CreateBitmapFromMemory(
		icon.bgraPixels.data(),
		icon.iconWidth,
		icon.iconHeight);
	if (!bmp) return nullptr;
	BitmapEntry entry;
	entry.key    = icon.key;
	entry.gen    = icon.iconGen;
	entry.epoch  = d2d_.epoch;
	entry.bitmap = bmp;
	auto *raw    = bmp.Get();
	bitmapCache_.push_back(std::move(entry));
	// The cache is keyed by (identity, generation, device epoch): stale
	// entries can never be hit again, and the vector stays tiny in practice
	// (a handful of icons × at most one generation each).
	return raw;
}

void TrayOverflowWindow::RenderFrame()
{
	if (!hwnd_ || !visible_) return;
	anim_.BeginFrame(clock_.Tick());
	if (!d2d_.BeginFrame(hwnd_))
	{
		anim_.EndFrame();
		return;
	}
	d2d_.Clear(0, 0.f);
	UiContext   ui{d2d_, anim_, input_};
	const float openT = anim_.TweenFloat(
		AnimId::Make("trayoverflow.open", 0),
		closing_ ? 0.f : 1.f,
		0.12f,
		ease::OutCubic);
	RenderTrayOverflowContents(
		ui,
		layout_,
		icons_,
		[this](const TrayIconSnapshot &icon)
		{
			return ResolveBitmap(icon);
		},
		openT);
	const UINT64 epoch = d2d_.epoch;
	d2d_.EndFrame();
	anim_.EndFrame();
	if (epoch != d2d_.epoch) InvalidateRect(hwnd_, nullptr, FALSE);

	// Hover tooltip arming: 400ms stationary hover over one tile, fired once
	// per tile entry (re-armed on the next tile change or re-entry).
	if (hoveredTile_ >= 0 && !closing_ && !hoverTipShown_ && onIconHover)
	{
		if (GetTickCount() - hoverStartTick_ >= 400)
		{
			const auto &icon = icons_[static_cast<size_t>(hoveredTile_)];
			if (!icon.tip.empty())
			{
				RECT wr{};
				GetWindowRect(hwnd_, &wr);
				const float scale = DpiScale();
				const Rect tile = layout_.tileRects[static_cast<size_t>(hoveredTile_)];
				const int centerX = wr.left + static_cast<int>((tile.x + tile.w * 0.5f) *
					scale + 0.5f);
				const int bottomY = wr.top + static_cast<int>((tile.y + tile.h) * scale +
					0.5f);
				onIconHover(icon.tip, centerX, bottomY);
				hoverTipShown_ = true;
			}
		}
	}

	if (closing_ && openT == 0.f)
	{
		closing_ = false;
		visible_ = false;
		KillTimer(hwnd_, 1);
		ShowWindow(hwnd_, SW_HIDE);
		if (onClose) onClose();
	}
	else if (anim_.HasActiveAnimations() || hoveredTile_ >= 0)
		SetTimer(hwnd_, 1, 16, nullptr);
	else
		KillTimer(hwnd_, 1);
}

void TrayOverflowWindow::UpdateMouseInput(LPARAM lParam)
{
	const float scale = DpiScale();
	input_.mouseX     = static_cast<float>(GET_X_LPARAM(lParam)) / scale;
	input_.mouseY     = static_cast<float>(GET_Y_LPARAM(lParam)) / scale;
}

LRESULT CALLBACK TrayOverflowWindow::StaticWndProc(
	HWND   hwnd,
	UINT   msg,
	WPARAM wParam,
	LPARAM lParam)
{
	if (msg == WM_NCCREATE)
	{
		auto *cs   = reinterpret_cast<const CREATESTRUCTW *>(lParam);
		auto *self = static_cast<TrayOverflowWindow *>(cs->lpCreateParams);
		SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
		if (self) self->hwnd_ = hwnd;
	}
	auto *self = reinterpret_cast<TrayOverflowWindow *>(GetWindowLongPtrW(
		hwnd,
		GWLP_USERDATA));
	if (self) return self->HandleMessage(hwnd, msg, wParam, lParam);
	return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT TrayOverflowWindow::HandleMessage(
	HWND   hwnd,
	UINT   msg,
	WPARAM wParam,
	LPARAM lParam)
{
	if (closing_ && (msg == WM_KEYDOWN || msg == WM_KEYUP || msg == WM_CHAR ||
		msg == WM_MOUSEMOVE || msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP ||
		msg == WM_LBUTTONDBLCLK || msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP ||
		msg == WM_MBUTTONDOWN || msg == WM_MBUTTONUP || msg == WM_MOUSELEAVE))
		return 0;
	switch (msg)
	{
		case WM_CREATE:
		{
			// DONOTROUND: the transparent surface's own 16 DIP card radius IS
			// the corner shape (same lesson as the popup menu).
			const DWM_WINDOW_CORNER_PREFERENCE corners = DWMWCP_DONOTROUND;
			DwmSetWindowAttribute(
				hwnd,
				DWMWA_WINDOW_CORNER_PREFERENCE,
				&corners,
				sizeof(corners));
			if (FAILED(d2d_.InitIndependent(forceD2D10_, true))) return -1;
			d2d_.SetDpi(static_cast<float>(GetDpiForWindow(hwnd)));
		}
			return 0;

		case WM_ERASEBKGND:
			return 1;

		case WM_SIZE:
			d2d_.Resize(LOWORD(lParam), HIWORD(lParam));
			return 0;

		case WM_DPICHANGED:
			d2d_.SetDpi(static_cast<float>(HIWORD(wParam)));
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;

		case WM_ACTIVATE:
			if (LOWORD(wParam) == WA_INACTIVE && visible_)
				Hide();
			return 0;

		case WM_CANCELMODE:
			Hide();
			return 0;

		case WM_KEYDOWN:
			if (wParam == VK_ESCAPE)
			{
				Hide();
				return 0;
			}
			return 0;

		case WM_MOUSEMOVE:
		{
			UpdateMouseInput(lParam);
			const int tile = TileAt(input_.mouseX, input_.mouseY);
			if (tile != hoveredTile_)
			{
				if (tile >= 0)
				{
					hoveredTile_    = tile;
					hoverStartTick_ = GetTickCount();
					hoverTipShown_  = false;
					if (onHoverCleared) onHoverCleared();
					// re-arm: hide the previous bubble
					SetTimer(hwnd, 1, 16, nullptr);
				}
				else
				{
					ClearHover();
				}
			}
			else if (tile < 0)
			{
				ClearHover();
			}
			if (!trackingMouse_)
			{
				TRACKMOUSEEVENT tr{sizeof(tr), TME_LEAVE, hwnd, 0};
				trackingMouse_ = TrackMouseEvent(&tr) != FALSE;
			}
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;
		}

		case WM_MOUSELEAVE:
			trackingMouse_ = false;
			input_.mouseX = input_.mouseY = -1.f;
			ClearHover();
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;

		case WM_LBUTTONDOWN:
		case WM_RBUTTONDOWN:
		case WM_MBUTTONDOWN:
			UpdateMouseInput(lParam);
			input_.pressX    = input_.mouseX;
			input_.pressY    = input_.mouseY;
			input_.mouseDown = true;
			SetCapture(hwnd);
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;

		case WM_LBUTTONUP:
		case WM_RBUTTONUP:
		case WM_MBUTTONUP:
		case WM_LBUTTONDBLCLK:
		{
			UpdateMouseInput(lParam);
			const bool wasDown = input_.mouseDown;
			input_.mouseDown   = false;
			if (GetCapture() == hwnd) ReleaseCapture();
			const int  tile         = TileAt(input_.mouseX, input_.mouseY);
			const bool clickThrough = msg == WM_LBUTTONDBLCLK || (wasDown && tile >= 0
				&& layout_.tileRects[static_cast<size_t>(tile)].Contains(
					input_.pressX,
					input_.pressY));
			if (tile >= 0 && tile < static_cast<int>(icons_.size()) && clickThrough &&
				onIconMouse)
			{
				POINT screenPt{};
				GetCursorPos(&screenPt);
				TrayMouseEvent ev = TrayMouseEvent::LeftClick;
				if (msg == WM_RBUTTONUP) ev = TrayMouseEvent::RightClick;
				else if (msg == WM_MBUTTONUP) ev = TrayMouseEvent::MiddleClick;
				else if (msg == WM_LBUTTONDBLCLK) ev = TrayMouseEvent::DoubleClick;
				ClearHover();
				onIconMouse(icons_[static_cast<size_t>(tile)].key, ev, screenPt);
				// Left/right click semantics mirror Windows: the popover
				// closes once the gesture is dispatched. Middle click keeps
				// it open (multi-window close/open workflows).
				if (ev != TrayMouseEvent::MiddleClick)
					Hide();
			}
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;
		}

		case WM_CAPTURECHANGED:
			if (input_.mouseDown)
			{
				input_.mouseDown = false;
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;

		case WM_TIMER:
			if (wParam == 1) InvalidateRect(hwnd, nullptr, FALSE);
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
