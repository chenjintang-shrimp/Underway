#include "default_desktop_host.hpp"
#include "../common/session_ipc.hpp"
#include "../common/resource.h"
#include <shellapi.h>
#include <iostream>

namespace underway
{
	namespace
	{
		constexpr wchar_t  kHostClassName[] = L"UnderwayLauncherHostWnd";
		constexpr UINT     kHotkeyResume    = 1;
		constexpr UINT_PTR kTrayIconId      = 1;
		constexpr UINT     kTrayCallbackMsg = WM_APP + 1;
		constexpr UINT     kMenuResume      = 100;
		constexpr UINT     kMenuQuit        = 101;

		NOTIFYICONDATAW MakeTrayData(HWND hwnd, UINT flags)
		{
			NOTIFYICONDATAW nid{};
			nid.cbSize           = sizeof(nid);
			nid.hWnd             = hwnd;
			nid.uID              = kTrayIconId;
			nid.uFlags           = flags;
			nid.uCallbackMessage = kTrayCallbackMsg;
			return nid;
		}
	} // namespace

	bool DefaultDesktopHost::Create(HINSTANCE instance)
	{
		taskbarCreatedMsg_ = RegisterWindowMessageW(L"TaskbarCreated");

		WNDCLASSEXW wc{sizeof(wc)};
		wc.lpfnWndProc   = WndProcThunk;
		wc.hInstance     = instance;
		wc.lpszClassName = kHostClassName;
		if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
			return false;

		// A plain hidden window (not HWND_MESSAGE) so it can receive hotkeys,
		// broadcast endsession notifications and the TaskbarCreated re-registration
		// in addition to the tray callback.
		hwnd_ = CreateWindowExW(
			0,
			kHostClassName,
			L"UnderwayLauncherHost",
			WS_OVERLAPPED,
			0,
			0,
			0,
			0,
			nullptr,
			nullptr,
			instance,
			this);
		return hwnd_ != nullptr;
	}

	void DefaultDesktopHost::Destroy()
	{
		if (!hwnd_)
			return;
		LeaveSuspendedUi();
		DestroyWindow(hwnd_);
		hwnd_ = nullptr;
	}

	void DefaultDesktopHost::EnterSuspendedUi()
	{
		if (!hwnd_)
			return;
		if (!hotkeyRegistered_)
		{
			hotkeyRegistered_ = RegisterHotKey(
				hwnd_,
				kHotkeyResume,
				ipc::kToggleModifiers,
				ipc::kToggleVk) != FALSE;
			if (!hotkeyRegistered_)
				std::wcerr << L"[Underway] Resume hotkey unavailable (" << GetLastError()
						<< L"); the tray icon or a second Underway.exe still returns you.\n";
		}
		if (!trayVisible_)
			AddTrayIcon();
	}

	void DefaultDesktopHost::LeaveSuspendedUi()
	{
		if (hotkeyRegistered_ && hwnd_)
		{
			UnregisterHotKey(hwnd_, kHotkeyResume);
			hotkeyRegistered_ = false;
		}
		if (trayVisible_)
			RemoveTrayIcon();
	}

	HostRequest DefaultDesktopHost::TakePendingRequest()
	{
		HostRequest r = pending_;
		pending_      = HostRequest::None;
		return r;
	}

	void DefaultDesktopHost::AddTrayIcon()
	{
		if (!hwnd_)
			return;
		NOTIFYICONDATAW nid = MakeTrayData(
			hwnd_,
			NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP);
		nid.hIcon = static_cast<HICON>(LoadImageW(
			GetModuleHandleW(nullptr),
			MAKEINTRESOURCEW(IDI_APP_ICON),
			IMAGE_ICON,
			GetSystemMetrics(SM_CXSMICON),
			GetSystemMetrics(SM_CYSMICON),
			LR_DEFAULTCOLOR));
		wcscpy_s(nid.szTip, L"Underway 暗渡 — 已暂离（点击或按 Ctrl+Shift+Alt+D 返回）");
		if (Shell_NotifyIconW(NIM_ADD, &nid))
			trayVisible_ = true;
		if (nid.hIcon)
			DestroyIcon(nid.hIcon);
	}

	void DefaultDesktopHost::RemoveTrayIcon()
	{
		if (!hwnd_)
		{
			trayVisible_ = false;
			return;
		}
		NOTIFYICONDATAW nid = MakeTrayData(hwnd_, 0);
		Shell_NotifyIconW(NIM_DELETE, &nid);
		trayVisible_ = false;
	}

	void DefaultDesktopHost::ShowTrayMenu()
	{
		if (!hwnd_)
			return;
		HMENU menu = CreatePopupMenu();
		if (!menu)
			return;
		AppendMenuW(menu, MF_STRING, kMenuResume, L"回到隔离桌面 (Ctrl+Shift+Alt+D)");
		AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
		AppendMenuW(menu, MF_STRING, kMenuQuit, L"结束并清理隔离桌面");
		SetMenuDefaultItem(menu, kMenuResume, FALSE);

		// The foreground-window hop is the documented workaround for a context
		// menu that otherwise refuses to dismiss on outside clicks.
		SetForegroundWindow(hwnd_);
		POINT pt{};
		GetCursorPos(&pt);
		UINT cmd = static_cast<UINT>(TrackPopupMenu(
			menu,
			TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
			pt.x,
			pt.y,
			0,
			hwnd_,
			nullptr));
		PostMessageW(hwnd_, WM_NULL, 0, 0);
		DestroyMenu(menu);

		if (cmd == kMenuResume)
			pending_ = HostRequest::Resume;
		else if (cmd == kMenuQuit)
			pending_ = HostRequest::Quit;
	}

	LRESULT DefaultDesktopHost::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam)
	{
		if (msg == taskbarCreatedMsg_ && taskbarCreatedMsg_)
		{
			// Explorer restarted while suspended: the tray icon died with it.
			if (trayVisible_)
			{
				trayVisible_ = false;
				AddTrayIcon();
			}
			return 0;
		}

		switch (msg)
		{
			case WM_HOTKEY:
				if (wParam == kHotkeyResume)
					pending_ = HostRequest::Resume;
				return 0;

			case kTrayCallbackMsg:
				switch (LOWORD(lParam))
				{
					case WM_LBUTTONUP:
					case WM_LBUTTONDBLCLK:
						pending_ = HostRequest::Resume;
						break;
					case WM_RBUTTONUP:
					case WM_CONTEXTMENU:
						ShowTrayMenu();
						break;
					default:
						break;
				}
				return 0;

			case WM_QUERYENDSESSION:
				return TRUE;

			case WM_ENDSESSION:
				if (wParam)
					pending_ = HostRequest::Quit;
				return 0;

			default:
				return DefWindowProcW(hwnd_, msg, wParam, lParam);
		}
	}

LRESULT CALLBACK DefaultDesktopHost::WndProcThunk(
		HWND   hwnd,
		UINT   msg,
		WPARAM wParam,
		LPARAM lParam)
	{
		DefaultDesktopHost *self = nullptr;
		if (msg == WM_NCCREATE)
		{
			auto *cs = reinterpret_cast<CREATESTRUCTW *>(lParam);
			self     = static_cast<DefaultDesktopHost *>(cs->lpCreateParams);
			SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
			self->hwnd_ = hwnd;
		}
		else
		{
			self = reinterpret_cast<DefaultDesktopHost *>(GetWindowLongPtrW(
				hwnd,
				GWLP_USERDATA));
		}
		if (self)
			return self->HandleMessage(msg, wParam, lParam);
		return DefWindowProcW(hwnd, msg, wParam, lParam);
	}
} // namespace underway
