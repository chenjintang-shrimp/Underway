#pragma once
#include <Windows.h>

namespace underway
{
	enum class HostRequest
	{
		None,
		Resume,
		Quit,
	};

	// Invisible message-only-capable host window owned by the launcher thread.
	// It lives on the user's default desktop for the entire session and acts as
	// the return path while suspended: it owns the resume hotkey registration
	// (the shell owns the same chord while the isolated desktop is active — the
	// hotkey table is per window station, so exactly one side may hold it) and
	// the system tray icon the user can click to travel back.
	//
	// All user gestures are latched into a pending request consumed by the
	// launcher's main loop, so no desktop switching ever happens inside the
	// window procedure itself.
	class DefaultDesktopHost
	{
	public:
		bool Create(HINSTANCE instance);

		void Destroy();

		// Idempotent suspended-mode controls. EnterSuspendedUi() failure to
		// register the hotkey is non-fatal (the tray icon and a second Underway
		// invocation still return the user); it is reported via HotkeyActive().
		void EnterSuspendedUi();

		void LeaveSuspendedUi();

		bool HotkeyActive() const
		{
			return hotkeyRegistered_;
		}

		bool TrayVisible() const
		{
			return trayVisible_;
		}

		HWND Handle() const
		{
			return hwnd_;
		}

		HostRequest TakePendingRequest();

	private:
		static LRESULT CALLBACK WndProcThunk(
			HWND   hwnd,
			UINT   msg,
			WPARAM wParam,
			LPARAM lParam);

		LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

		void AddTrayIcon();

		void RemoveTrayIcon();

		void ShowTrayMenu();

		HWND        hwnd_{};
		UINT        taskbarCreatedMsg_{};
		bool        trayVisible_{false};
		bool        hotkeyRegistered_{false};
		HostRequest pending_{HostRequest::None};
	};
} // namespace underway
