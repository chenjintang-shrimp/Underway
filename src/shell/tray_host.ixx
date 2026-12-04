module;
#include <Windows.h>
#include <wincodec.h>
#include <shlwapi.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

export module shell.tray_host;
import shell.tray_wire;
import shell.log;

// ---------------------------------------------------------------------------
// shell.tray_host — the runtime System Tray host: a hidden Shell_TrayWnd +
// child TrayNotifyWnd pair that third-party apps (WeaselServer, input
// method hosts, updaters) discover through FindWindow and feed through
// Shell_NotifyIcon's WM_COPYDATA wire protocol.
//
// SAFETY INVARIANT: this host is a no-op unless explicitly enabled
// (--wallpaper on IsolatedDesktop, or the --tray-host debug flag). Creating
// a second Shell_TrayWnd on the user's live default desktop while
// explorer.exe owns the taskbar would split the tray population
// nondeterministically between two hosts — the dormant path never even
// registers the window classes.
//
// Wire facts: see shell.tray_wire — every offset and reply semantic here was
// probe-verified on Windows 11 26H2 Build 26300.9974. Notably TrayNotifyWnd
// is NOT pre-registered by anything: creating the child before registering
// its class fails with ERROR_CANNOT_FIND_WND_CLASS (1407), so both classes
// are registered explicitly.
// ---------------------------------------------------------------------------

export class TrayHost
{
public:
	TrayHost() = default;

	TrayHost(const TrayHost &) = delete;

	TrayHost &operator=(const TrayHost &) = delete;

	// Creates the host windows. With enableHost == false the instance stays
	// dormant (returns true, touches nothing) — the default-desktop safety
	// gate. panelHeightPx is the vertical strip the fake taskbar reports.
	bool Create(HINSTANCE hInstance, bool enableHost, int panelHeightPx);

	void Destroy();

	HWND Handle() const
	{
		return trayHwnd_;
	}

	bool IsActive() const
	{
		return trayHwnd_ != nullptr;
	}

	// DPI/display-change follow-up: the fake taskbar keeps covering the top
	// strip of the primary screen.
	void UpdatePanelGeometry(int screenW, int panelHeightPx);

	// Visible (non-hidden) icons in registration order.
	std::vector<TrayIconSnapshot> VisibleIcons() const;

	// Drops entries whose owner window died. Posts onIconsChanged only when
	// something was actually removed.
	void PruneDeadIcons();

	// Forwards one user gesture to the owning app's callback message,
	// granting foreground rights first (Explorer behavior — otherwise the
	// app's popup menu can never come to the front).
	void DispatchMouseEvent(const TrayIconKey &key, TrayMouseEvent ev, POINT screenPtPx);

	// The tray strip changed (icon added/removed/modified, visibility flip).
	std::function<void()>                            onIconsChanged;
	// Resolves an icon's screen-pixel rectangle for Shell_NotifyIconGetRect;
	// the panel answers its exact on-screen slot (or the overflow chevron
	// for collapsed icons). Returning false falls back to the strip corner.
	std::function<bool(const TrayIconKey &, RECT &)> onQueryIconRectPx;

private:
	struct Entry
	{
		TrayIconSnapshot snapshot;
		HWND             ownerHwnd{nullptr};
	};

	static LRESULT CALLBACK StaticTrayWndProc(
		HWND   hwnd,
		UINT   msg,
		WPARAM wParam,
		LPARAM lParam);

	LRESULT HandleCopyData(HWND hwnd, WPARAM wParam, LPARAM lParam);

	void HandleNotifyIconMessage(const ParsedNotifyIcon &parsed);

	bool UpsertIcon(const ParsedNotifyIcon &parsed, bool isModify);

	bool RasterizeIcon(HICON hIcon, TrayIconSnapshot &into);

	Entry *FindEntry(const TrayIconKey &key);

	void NotifyIconsChanged();

	HINSTANCE                                  hInstance_{nullptr};
	HWND                                       trayHwnd_{nullptr};
	HWND                                       notifyHwnd_{nullptr};
	Microsoft::WRL::ComPtr<IWICImagingFactory> wicFactory_;

	std::vector<Entry> entries_;
	int                screenW_{0};
	int                panelHeightPx_{32};
	bool               inDestroy_{false};
};

module :private;

namespace
{
	LRESULT CALLBACK TrayNotifyWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
	{
		return DefWindowProcW(hwnd, msg, wParam, lParam);
	}
}

LRESULT CALLBACK TrayHost::StaticTrayWndProc(
	HWND   hwnd,
	UINT   msg,
	WPARAM wParam,
	LPARAM lParam)
{
	if (msg == WM_NCCREATE)
	{
		auto *cs   = reinterpret_cast<const CREATESTRUCTW *>(lParam);
		auto *self = static_cast<TrayHost *>(cs->lpCreateParams);
		SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
		if (self) self->trayHwnd_ = hwnd;
	}
	auto *self = reinterpret_cast<TrayHost *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
	if (self && msg == WM_COPYDATA)
		return self->HandleCopyData(hwnd, wParam, lParam);
	if (self && msg == WM_DESTROY)
		return 0;
	return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool TrayHost::Create(HINSTANCE hInstance, bool enableHost, int panelHeightPx)
{
	if (!enableHost) return true; // dormant: never touch Shell_TrayWnd on a live desktop
	if (trayHwnd_) return true;
	hInstance_     = hInstance;
	panelHeightPx_ = panelHeightPx;
	screenW_       = GetSystemMetrics(SM_CXSCREEN);

	// WIC factory for immediate HICON rasterization inside WM_COPYDATA —
	// icons arrive as borrowed handles the app may destroy right after
	// Shell_NotifyIcon returns, so pixels are copied synchronously.
	if (FAILED(
		CoCreateInstance(
			CLSID_WICImagingFactory,
			nullptr,
			CLSCTX_INPROC_SERVER,
			IID_PPV_ARGS(&wicFactory_))))
	{
		LogShellDiagnostic(L"trayhost: WIC factory creation failed");
		wicFactory_ = nullptr;
	}

	WNDCLASSEXW wc{sizeof(wc)};
	wc.style         = CS_HREDRAW | CS_VREDRAW;
	wc.lpfnWndProc   = StaticTrayWndProc;
	wc.hInstance     = hInstance;
	wc.lpszClassName = L"Shell_TrayWnd";
	if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
	{
		LogShellDiagnostic(L"trayhost: Shell_TrayWnd class registration failed");
		return false;
	}

	// TrayNotifyWnd is NOT pre-registered anywhere (probe: err 1407 without
	// this) — registering it explicitly is mandatory.
	WNDCLASSEXW wc2{sizeof(wc2)};
	wc2.lpfnWndProc   = TrayNotifyWndProc;
	wc2.hInstance     = hInstance;
	wc2.lpszClassName = L"TrayNotifyWnd";
	if (!RegisterClassExW(&wc2) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
	{
		LogShellDiagnostic(L"trayhost: TrayNotifyWnd class registration failed");
		return false;
	}

	trayHwnd_ = CreateWindowExW(
		WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
		wc.lpszClassName,
		L"Underway Tray Host",
		WS_POPUP | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
		0,
		0,
		screenW_,
		panelHeightPx_,
		nullptr,
		nullptr,
		hInstance,
		this);
	if (!trayHwnd_)
	{
		LogShellDiagnostic(L"trayhost: Shell_TrayWnd creation failed");
		return false;
	}

	notifyHwnd_ = CreateWindowExW(
		0,
		wc2.lpszClassName,
		L"",
		WS_CHILD,
		0,
		0,
		screenW_,
		panelHeightPx_,
		trayHwnd_,
		nullptr,
		hInstance,
		nullptr);
	if (!notifyHwnd_)
		LogShellDiagnostic(L"trayhost: TrayNotifyWnd child creation failed");

	// TaskbarCreated: apps that registered their icon before the shell came
	// up (or after a shell restart) re-add them on this broadcast.
	const UINT taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
	SendNotifyMessageW(HWND_BROADCAST, taskbarCreated, 0, 0);

	{
		wchar_t diag[160]{};
		swprintf_s(
			diag,
			L"trayhost: Shell_TrayWnd=%p TrayNotifyWnd=%p up, TaskbarCreated broadcast",
			static_cast<void *>(trayHwnd_),
			static_cast<void *>(notifyHwnd_));
		LogShellDiagnostic(diag);
	}
	return true;
}

void TrayHost::Destroy()
{
	inDestroy_ = true;
	if (notifyHwnd_)
	{
		DestroyWindow(notifyHwnd_);
		notifyHwnd_ = nullptr;
	}
	if (trayHwnd_)
	{
		DestroyWindow(trayHwnd_);
		trayHwnd_ = nullptr;
	}
	wicFactory_.Reset();
	entries_.clear();
	inDestroy_ = false;
}

void TrayHost::UpdatePanelGeometry(int screenW, int panelHeightPx)
{
	screenW_       = screenW;
	panelHeightPx_ = panelHeightPx;
	if (!trayHwnd_) return;
	SetWindowPos(
		trayHwnd_,
		nullptr,
		0,
		0,
		screenW,
		panelHeightPx,
		SWP_NOZORDER | SWP_NOACTIVATE);
	if (notifyHwnd_)
		SetWindowPos(
			notifyHwnd_,
			nullptr,
			0,
			0,
			screenW,
			panelHeightPx,
			SWP_NOZORDER | SWP_NOACTIVATE);
}

std::vector<TrayIconSnapshot> TrayHost::VisibleIcons() const
{
	std::vector<TrayIconSnapshot> out;
	out.reserve(entries_.size());
	for (const auto &e: entries_)
		if (!e.snapshot.hidden)
			out.push_back(e.snapshot);
	return out;
}

TrayHost::Entry *TrayHost::FindEntry(const TrayIconKey &key)
{
	for (auto &e: entries_)
		if (e.snapshot.key == key)
			return &e;
	return nullptr;
}

void TrayHost::NotifyIconsChanged()
{
	if (!inDestroy_ && onIconsChanged)
		onIconsChanged();
}

void TrayHost::PruneDeadIcons()
{
	const size_t before = entries_.size();
	entries_.erase(
		std::remove_if(
			entries_.begin(),
			entries_.end(),
			[](const Entry &e)
			{
				return !IsWindow(e.ownerHwnd);
			}),
		entries_.end());
	if (entries_.size() != before)
	{
		LogShellDiagnostic(L"trayhost: pruned dead-owner icons");
		NotifyIconsChanged();
	}
}

void TrayHost::DispatchMouseEvent(
	const TrayIconKey &key,
	TrayMouseEvent     ev,
	POINT              screenPtPx)
{
	Entry *entry = FindEntry(key);
	if (!entry) return;
	if (!IsWindow(entry->ownerHwnd))
	{
		PruneDeadIcons();
		return;
	}

	// Clicks first grant the owner process foreground rights so its popup
	// menu or window can actually come to the front (Explorer behavior).
	if (ev != TrayMouseEvent::HoverMove)
	{
		DWORD pid = 0;
		GetWindowThreadProcessId(entry->ownerHwnd, &pid);
		if (pid) AllowSetForegroundWindow(pid);
	}

	const auto messages = BuildTrayMouseCallbacks(
		entry->snapshot.key.uid,
		entry->snapshot.version,
		ev,
		screenPtPx);
	for (const auto &m: messages)
		PostMessageW(entry->ownerHwnd, entry->snapshot.callbackMsg, m.wParam, m.lParam);
}

bool TrayHost::RasterizeIcon(HICON hIcon, TrayIconSnapshot &into)
{
	if (!hIcon || !wicFactory_) return false;
	Microsoft::WRL::ComPtr<IWICBitmap> bitmap;
	if (FAILED(
		wicFactory_->CreateBitmapFromHICON(hIcon, bitmap.GetAddressOf())) || !bitmap)
		return false;
	Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
	if (FAILED(
		wicFactory_->CreateFormatConverter(converter.GetAddressOf())) || !converter)
		return false;
	if (FAILED(
		converter->Initialize(
			bitmap.Get(),
			GUID_WICPixelFormat32bppPBGRA,
			WICBitmapDitherTypeNone,
			nullptr,
			0.0,
			WICBitmapPaletteTypeCustom)))
		return false;
	UINT w = 0, h = 0;
	if (FAILED(converter->GetSize(&w, &h)) || w == 0 || h == 0 || w > 512 || h > 512)
		return false;
	const UINT                stride = w * 4;
	std::vector<std::uint8_t> pixels(static_cast<size_t>(stride) * h);
	if (FAILED(
		converter->CopyPixels(
			nullptr,
			stride,
			static_cast<UINT>(pixels.size()),
			pixels.data())))
		return false;
	into.iconWidth  = w;
	into.iconHeight = h;
	into.bgraPixels = std::move(pixels);
	return true;
}

bool TrayHost::UpsertIcon(const ParsedNotifyIcon &parsed, bool isModify)
{
	Entry *    entry = FindEntry(parsed.key);
	const bool isNew = entry == nullptr;
	if (isNew)
	{
		// NIM_MODIFY for a never-registered icon still creates it: after a
		// TaskbarCreated broadcast many apps blindly re-send MODIFY for the
		// icon they believe already exists (Explorer behavior).
		entries_.push_back({});
		entry                   = &entries_.back();
		entry->snapshot.key     = parsed.key;
		entry->snapshot.version = 0;
		entry->ownerHwnd        = parsed.ownerHwnd;
	}
	else if (!isModify)
	{
		// NIM_ADD for an existing key resets the registration wholesale.
		entry->snapshot     = {};
		entry->snapshot.key = parsed.key;
		entry->ownerHwnd    = parsed.ownerHwnd;
	}

	entry->ownerHwnd = parsed.ownerHwnd;
	if (parsed.flags & kNifMessage)
		entry->snapshot.callbackMsg = parsed.callbackMsg;
	if (parsed.flags & kNifTip)
		entry->snapshot.tip = parsed.tip;
	if (parsed.hiddenValid)
		entry->snapshot.hidden = parsed.hidden;
	if ((parsed.flags & kNifIcon) && parsed.icon)
	{
		// Pixels are copied NOW — the app may destroy the HICON the moment
		// Shell_NotifyIcon returns. A conversion failure keeps the previous
		// pixels, so a transiently broken icon handle never blanks the tray.
		if (RasterizeIcon(parsed.icon, entry->snapshot))
			++entry->snapshot.iconGen;
	}
	return true;
}

void TrayHost::HandleNotifyIconMessage(const ParsedNotifyIcon &parsed)
{
	switch (parsed.message)
	{
		case kNimAdd:
		case kNimModify:
		{
			if (!IsWindow(parsed.ownerHwnd)) return; // dead owners never register
			// Cheap before/after fingerprints (no pixel copies): visible
			// order + identity + generation per entry.
			struct Fingerprint
			{
				TrayIconKey   key;
				std::wstring  tip;
				std::uint64_t gen;
				bool          hidden;
			};
			auto fingerprint = [&]
			{
				std::vector<Fingerprint> out;
				out.reserve(entries_.size());
				for (const auto &e: entries_)
					out.push_back(
						{
							e.snapshot.key,
							e.snapshot.tip,
							e.snapshot.iconGen,
							e.snapshot.hidden
						});
				return out;
			};
			const auto before = fingerprint();
			if (UpsertIcon(parsed, parsed.message == kNimModify))
			{
				const auto after   = fingerprint();
				bool       changed = before.size() != after.size();
				for (size_t i = 0; !changed && i < before.size(); ++i)
					changed = !(before[i].key == after[i].key)
							|| before[i].tip != after[i].tip
							|| before[i].gen != after[i].gen
							|| before[i].hidden != after[i].hidden;
				if (changed)
				{
					wchar_t diag[192]{};
					swprintf_s(
						diag,
						L"trayhost: icon %s uid=%u visible=%zu",
						parsed.message == kNimAdd ? L"add" : L"modify",
						parsed.key.uid,
						VisibleIcons().size());
					LogShellDiagnostic(diag);
					NotifyIconsChanged();
				}
			}
			return;
		}
		case kNimDelete:
		{
			bool wasVisible = false;
			for (auto it = entries_.begin(); it != entries_.end(); ++it)
			{
				if (it->snapshot.key == parsed.key)
				{
					wasVisible = !it->snapshot.hidden;
					entries_.erase(it);
					break;
				}
			}
			if (wasVisible)
			{
				LogShellDiagnostic(L"trayhost: icon delete");
				NotifyIconsChanged();
			}
			return;
		}
		case kNimSetVersion:
		{
			Entry *entry = FindEntry(parsed.key);
			if (!entry) return;
			// Versions other than 0 / 3 / 4 are meaningless; Vista+ apps ask
			// for NOTIFYICON_VERSION_4 and the callback encoding hinges on it.
			if (parsed.version == 0 || parsed.version == 3 || parsed.version ==
				kNotifyIconVersion4)
				entry->snapshot.version = parsed.version;
			else
				entry->snapshot.version = kNotifyIconVersion4;
			return;
		}
		case kNimSetFocus:
		default:
			return;
	}
}

LRESULT TrayHost::HandleCopyData(HWND hwnd, WPARAM wParam, LPARAM lParam)
{
	(void) hwnd;
	(void) wParam;
	auto *cds = reinterpret_cast<COPYDATASTRUCT *>(lParam);
	if (!cds || !cds->lpData) return 0;

	if (cds->dwData == kCopyDataNotifyIcon)
	{
		ParsedNotifyIcon parsed{};
		if (!ParseNotifyIconCopyData(cds->lpData, cds->cbData, parsed))
			return 0;
		HandleNotifyIconMessage(parsed);
		return 1;
	}

	if (cds->dwData == kCopyDataIconRect)
	{
		ParsedIconRectQuery query{};
		if (!ParseIconRectCopyData(cds->lpData, cds->cbData, query))
			return 0;
		if (query.message != 1 && query.message != 2)
			return 0;

		RECT rcPx{};
		bool resolved = onQueryIconRectPx && onQueryIconRectPx(query.key, rcPx);
		if (!resolved)
		{
			// Fallback: the top-right strip corner — the icon lives somewhere
			// in that run even when the panel cannot resolve the exact slot
			// (e.g. during the first layout before any icon was drawn).
			const float scale = static_cast<float>(GetDpiForWindow(trayHwnd_)
				                                       ? GetDpiForWindow(trayHwnd_)
				                                       : 96) / 96.f;
			const int inset = static_cast<int>(24.f * scale + 0.5f);
			rcPx            = RECT{screenW_ - inset, 0, screenW_, panelHeightPx_};
		}
		return PackIconRectReply(static_cast<int>(query.message), rcPx);
	}

	if (cds->dwData == kCopyDataAppBar)
	{
		ParsedAppBarCopyData ab{};
		if (!ParseAppBarCopyData(cds->lpData, cds->cbData, ab))
			return 0;
		switch (ab.dwMessage)
		{
			case kAbmGetTaskbarPos:
			{
				if (!ab.hShared) return 1;
				void *blob = SHLockShared(ab.hShared, ab.sourcePid);
				if (!blob) return 1;
				// The fake taskbar IS the top strip the panel occupies: apps
				// positioning against it (or reserving workspace) align with
				// what the user actually sees.
				const RECT strip{0, 0, screenW_, panelHeightPx_};
				WriteTaskbarPosToSharedMemory(blob, 1 /*ABE_TOP*/, strip);
				SHUnlockShared(blob);
				return 1;
			}
			case kAbmGetState:
				// Neither auto-hide nor always-on-top beyond the panel's own
				// TOPMOST band (Explorer returns the same when auto-hide is off).
				return 0;
			case kAbmGetAutoHideBar:
				return 0; // no auto-hide bars exist in this shell
			case kAbmNew:
			case kAbmRemove:
			case kAbmQueryPos:
			case kAbmSetPos:
			case kAbmActivate:
			case kAbmSetState:
			case kAbmWindowPosChanged:
				// Accepted and ignored: full app-bar hosting (workspace
				// reservation for third-party docks) is out of scope.
				return 1;
			default:
				return 0;
		}
	}
	return 0;
}
