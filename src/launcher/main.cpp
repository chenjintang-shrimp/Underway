#include <Windows.h>
#include "job_utils.hpp"
#include "weasel_host.hpp"
#include "default_desktop_host.hpp"
#include "../common/session_ipc.hpp"
#include "../common/session_state.hpp"
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>

namespace
{
	using underway::DefaultDesktopHost;
	using underway::HostRequest;
	using underway::SessionEvent;
	using underway::SessionMode;
	using underway::SessionStateMachine;
	using underway::SessionTransition;

	// File diagnostics mirrored after the shell's LogShellDiagnostic: the launcher
	// usually runs with a hidden or detached console, so stderr is unreliable
	// evidence. Every session lifecycle step lands in the same shell.log.
	void LogLauncherDiag(const std::wstring &message)
	{
		wchar_t local[32768]{};
		DWORD   n = GetEnvironmentVariableW(
			L"LOCALAPPDATA",
			local,
			static_cast<DWORD>(std::size(local)));
		if (!n || n >= std::size(local)) return;
		std::wstring path = std::wstring(local) + L"\\Underway\\shell.log";
		if (FILE *f = _wfopen(path.c_str(), L"a+, ccs=UTF-8"))
		{
			SYSTEMTIME t{};
			GetLocalTime(&t);
			fwprintf(
				f,
				L"%u-%u-%u %u:%u:%u launcher %ls\n",
				t.wYear,
				t.wMonth,
				t.wDay,
				t.wHour,
				t.wMinute,
				t.wSecond,
				message.c_str());
			fclose(f);
		}
	}

	HANDLE g_backEvent        = nullptr;
	HANDLE g_cleanupDoneEvent = nullptr;

	BOOL WINAPI OnConsoleCtrl(DWORD ctrlType)
	{
		switch (ctrlType)
		{
			case CTRL_C_EVENT:
			case CTRL_BREAK_EVENT:
			case CTRL_CLOSE_EVENT:
			case CTRL_LOGOFF_EVENT:
			case CTRL_SHUTDOWN_EVENT:
				if (g_backEvent)
					SetEvent(g_backEvent);
				if ((ctrlType == CTRL_CLOSE_EVENT || ctrlType == CTRL_LOGOFF_EVENT ||
						ctrlType == CTRL_SHUTDOWN_EVENT)
					&& g_cleanupDoneEvent)
				{
					WaitForSingleObject(g_cleanupDoneEvent, 4500);
				}
				return TRUE;
			default:
				return FALSE;
		}
	}

	struct DesktopSwitchGuard
	{
		HDESK oldDesktop{};
		bool  switched{false};

		explicit DesktopSwitchGuard(HDESK prev) : oldDesktop(prev)
		{}

		~DesktopSwitchGuard()
		{
			if (switched && oldDesktop)
				SwitchDesktop(oldDesktop);
		}

		DesktopSwitchGuard(const DesktopSwitchGuard &) = delete;

		DesktopSwitchGuard &operator=(const DesktopSwitchGuard &) = delete;
	};

	// SPI_SETWORKAREA is session-global, NOT per-desktop: shrinking it on behalf
	// of the isolated desktop panel leaks straight back onto the user's normal
	// desktop if cleanup is skipped. The shell process can be killed by the job
	// object before its own restore runs (timeout path), so ownership lives here
	// in the launcher whose cleanup is RAII-guaranteed. A backup file additionally
	// self-heals crashes: next startup restores a leaked area before doing anything.
	//
	// Invariant: the backup file exists exactly while the system work area is in
	// the isolated-desktop arrangement. Suspending the session therefore restores
	// the original area and deletes the backup; resuming re-reads the CURRENT
	// original (the user may have moved the taskbar or changed resolution while
	// suspended) before re-applying the panel strip.
	struct WorkAreaGuard
	{
		RECT         original{};
		bool         applied{false};
		std::wstring backupPath;

		static std::wstring BackupFilePath()
		{
			wchar_t local[32768]{};
			DWORD   n = GetEnvironmentVariableW(
				L"LOCALAPPDATA",
				local,
				static_cast<DWORD>(std::size(local)));
			if (!n || n >= std::size(local)) return {};
			return std::wstring(local) + L"\\Underway\\workarea.backup";
		}

		// If a backup file exists, a previous session died without restoring:
		// put the work area back right now.
		static void SelfHealLeakedArea()
		{
			std::wstring path = BackupFilePath();
			if (path.empty()) return;
			if (FILE *f = _wfopen(path.c_str(), L"rb"))
			{
				RECT       saved{};
				const bool ok = fread(&saved, sizeof(saved), 1, f) == 1;
				fclose(f);
				if (ok && saved.right > saved.left && saved.bottom > saved.top
					&& saved.left >= 0 && saved.top >= 0
					&& saved.right - saved.left <= 16384 && saved.bottom - saved.top <=
					16384)
				{
					SystemParametersInfoW(SPI_SETWORKAREA, 0, &saved, 0);
				}
				DeleteFileW(path.c_str());
			}
		}

		bool ApplyIsolatedArea(int panelPx)
		{
			if (applied || panelPx <= 0)
				return applied;
			if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &original, 0))
				return false;
			backupPath = BackupFilePath();
			if (!backupPath.empty())
			{
				wchar_t dir[32768]{};
				DWORD   n = GetEnvironmentVariableW(
					L"LOCALAPPDATA",
					dir,
					static_cast<DWORD>(std::size(dir)));
				if (n && n < std::size(dir))
				{
					std::wstring under = std::wstring(dir) + L"\\Underway";
					CreateDirectoryW(under.c_str(), nullptr);
				}
				if (FILE *f = _wfopen(backupPath.c_str(), L"wb"))
				{
					fwrite(&original, sizeof(original), 1, f);
					fclose(f);
				}
			}
			// The inherited work area carries the user's default-desktop exclusions
			// — most notably the bottom strip reserved for the Windows taskbar.
			// IsolatedDesktop has no taskbar, so honoring that inset leaves a dead
			// wallpaper gap beneath every maximized window. The isolated session's
			// work area is the physical screen minus only our own top panel; the
			// user's original rect is restored untouched on exit either way.
			RECT work{};
			work.left   = 0;
			work.top    = panelPx;
			work.right  = GetSystemMetrics(SM_CXSCREEN);
			work.bottom = GetSystemMetrics(SM_CYSCREEN);
			if (work.top >= work.bottom)
				return false;
			if (!SystemParametersInfoW(SPI_SETWORKAREA, 0, &work, 0))
				return false;
			applied = true;
			return true;
		}

		void RestoreOriginalArea()
		{
			if (!applied)
				return;
			SystemParametersInfoW(SPI_SETWORKAREA, 0, &original, 0);
			applied = false;
			if (!backupPath.empty())
				DeleteFileW(backupPath.c_str());
		}

		~WorkAreaGuard()
		{
			RestoreOriginalArea();
		}

		WorkAreaGuard(const WorkAreaGuard &) = delete;

		WorkAreaGuard &operator=(const WorkAreaGuard &) = delete;

		WorkAreaGuard() = default;
	};

	struct SessionCleanupGuard
	{
		HDESK      newDesktop{};
		HANDLE     backEvent{};
		HANDLE     suspendEvent{};
		HANDLE     resumeEvent{};
		HANDLE     resumedNotifyEvent{};
		HANDLE     exitRequestEvent{};
		HANDLE     cleanupDoneEvent{};
		HANDLE     job{};
		WeaselHost weasel{};
		HANDLE     shellProcess{};
		HANDLE     shellThread{};
		bool       ctrlHandlerInstalled{false};


		~SessionCleanupGuard()
		{
			// Give the shell a moment to finish WM_DESTROY cleanly, then kill & drain all
			// desktop child processes before unregistering Weasel TSF and closing the desktop.
			if (shellProcess)
				WaitForSingleObject(shellProcess, 1500);

			CloseAndDrainJob(job);
			weasel.StopAndRestore();

			if (shellThread) CloseHandle(shellThread);
			if (shellProcess) CloseHandle(shellProcess);
			if (newDesktop) CloseDesktop(newDesktop);

			if (cleanupDoneEvent)
				SetEvent(cleanupDoneEvent);
			if (ctrlHandlerInstalled)
				SetConsoleCtrlHandler(OnConsoleCtrl, FALSE);
			g_backEvent        = nullptr;
			g_cleanupDoneEvent = nullptr;
			if (backEvent) CloseHandle(backEvent);
			if (suspendEvent) CloseHandle(suspendEvent);
			if (resumeEvent) CloseHandle(resumeEvent);
			if (resumedNotifyEvent) CloseHandle(resumedNotifyEvent);
			if (exitRequestEvent) CloseHandle(exitRequestEvent);
			if (cleanupDoneEvent) CloseHandle(cleanupDoneEvent);
		}

		SessionCleanupGuard(const SessionCleanupGuard &) = delete;

		SessionCleanupGuard &operator=(const SessionCleanupGuard &) = delete;

		SessionCleanupGuard() = default;
	};

	struct SingleInstanceGuard
	{
		HANDLE mutex{};

		~SingleInstanceGuard()
		{
			if (mutex) CloseHandle(mutex);
		}

		SingleInstanceGuard(const SingleInstanceGuard &) = delete;

		SingleInstanceGuard &operator=(const SingleInstanceGuard &) = delete;

		SingleInstanceGuard() = default;
	};

	std::wstring GetSiblingShellPath()
	{
		wchar_t buf[MAX_PATH]{};
		DWORD   len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
		if (!len || len >= MAX_PATH)
			return L"UnderwayShell.exe";

		std::wstring path(buf, len);
		size_t       slash = path.find_last_of(L"\\/");
		if (slash != std::wstring::npos)
			path.resize(slash + 1);
		else
			path.clear();

		path.append(L"UnderwayShell.exe");
		return path;
	}

	DWORD ParseTimeoutMs(int argc, char **argv)
	{
		for (int i = 1; i + 1 < argc; ++i)
		{
			if (std::string(argv[i]) == "--timeout")
			{
				long sec = std::strtol(argv[i + 1], nullptr, 10);
				if (sec > 0)
					return static_cast<DWORD>(sec) * 1000u;
			}
		}
		return INFINITE;
	}

	bool HasQuitFlag(int argc, char **argv)
	{
		for (int i = 1; i < argc; ++i)
		{
			if (std::string(argv[i]) == "--quit")
				return true;
		}
		return false;
	}

	// SwitchDesktop can transiently fail while the shell process on the new
	// desktop is still pumping its first input events; the failure leaves
	// GetLastError at 0, so the only actionable signal is retry.
	bool SwitchDesktopWithRetry(HDESK target, const char *what)
	{
		for (int attempt = 0; attempt < 5; ++attempt)
		{
			if (SwitchDesktop(target))
				return true;
			std::cerr << "[Underway] SwitchDesktop(" << what << ") attempt " << (attempt +
						1)
					<< " failed: " << GetLastError() << "\n";
			Sleep(250);
		}
		return false;
	}

	HANDLE CreateAutoEvent(const wchar_t *name)
	{
		HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, name);
		return ev;
	}
} // namespace

int RunIsolatedShell(DWORD timeoutMs)
{
	const std::wstring shellPath = GetSiblingShellPath();
	if (GetFileAttributesW(shellPath.c_str()) == INVALID_FILE_ATTRIBUTES)
	{
		std::wcerr << L"[Underway] Missing shell executable: " << shellPath << L"\n";
		return -1;
	}

	// Session-global work area ownership: self-heal leaks from crashed sessions,
	// then reserve the shell panel strip for the duration of this one.
	WorkAreaGuard::SelfHealLeakedArea();
	WorkAreaGuard workArea;
	int           panelPx = 32;
	{
		UINT dpi = GetDpiForSystem();
		panelPx  = MulDiv(32, static_cast<int>(dpi ? dpi : 96), 96);
		workArea.ApplyIsolatedArea(panelPx);
	}

	SessionCleanupGuard session;
	HDESK               hOldDesktop = GetThreadDesktop(GetCurrentThreadId());
	session.newDesktop              = CreateDesktopW(
		L"IsolatedDesktop",
		nullptr,
		nullptr,
		0,
		GENERIC_ALL,
		nullptr);
	if (!session.newDesktop)
	{
		std::cerr << "[Underway] CreateDesktopW failed: " << GetLastError() << "\n";
		return -2;
	}

	session.backEvent = CreateEventW(nullptr, TRUE, FALSE, underway::ipc::kBackEvent);
	if (!session.backEvent)
		return -3;
	ResetEvent(session.backEvent);

	session.suspendEvent       = CreateAutoEvent(underway::ipc::kSuspendEvent);
	session.resumeEvent        = CreateAutoEvent(underway::ipc::kResumeEvent);
	session.resumedNotifyEvent = CreateAutoEvent(underway::ipc::kResumedNotifyEvent);
	session.exitRequestEvent   = CreateAutoEvent(underway::ipc::kExitRequestEvent);

	if (!session.suspendEvent || !session.resumeEvent || !session.resumedNotifyEvent || !
		session.exitRequestEvent)
		return -3;
	session.cleanupDoneEvent     = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	g_backEvent                  = session.backEvent;
	g_cleanupDoneEvent           = session.cleanupDoneEvent;
	session.ctrlHandlerInstalled = SetConsoleCtrlHandler(OnConsoleCtrl, TRUE) != FALSE;

	// The host window must be created while this thread is still attached to
	// the default desktop so its hotkey and tray live where the user can reach
	// them once suspended.
	DefaultDesktopHost host;
	if (!host.Create(GetModuleHandleW(nullptr)))
		std::cerr <<
				"[Underway] Host window creation failed; suspend/resume hotkey and tray will be unavailable.\n";

	session.job = CreateKillOnCloseJob();
	// UNDERWAY_NO_IME=1 skips the Weasel/ctfmon IME bootstrap entirely. The
	// TSF registration path can block for 15+ seconds in a broken state and
	// starve SwitchDesktop, so experiments that do not exercise text input
	// should prefer the skip.
	if (GetEnvironmentVariableW(L"UNDERWAY_NO_IME", nullptr, 0) == 0)
		session.weasel.StartOnDesktop(L"WinSta0\\IsolatedDesktop", session.job);

	std::wstring cmdLine       = L"\"" + shellPath + L"\" --wallpaper";
	wchar_t      desktopName[] = L"WinSta0\\IsolatedDesktop";
	STARTUPINFOW si{};
	si.cb        = sizeof(si);
	si.lpDesktop = desktopName;

	PROCESS_INFORMATION pi{};
	if (!CreateProcessW(
		shellPath.c_str(),
		cmdLine.data(),
		nullptr,
		nullptr,
		FALSE,
		CREATE_SUSPENDED,
		nullptr,
		nullptr,
		&si,
		&pi))
	{
		std::cerr << "[Underway] CreateProcessW failed: " << GetLastError() << "\n";
		return -4;
	}

	session.shellProcess = pi.hProcess;
	session.shellThread  = pi.hThread;
	if (session.job)
		AssignProcessToJobObject(session.job, session.shellProcess);
	ResumeThread(session.shellThread);

	// Wait until UnderwayShell enters its message loop before switching display
	WaitForInputIdle(session.shellProcess, 5000);
	if (WaitForSingleObject(session.shellProcess, 0) == WAIT_OBJECT_0)
	{
		std::cerr << "[Underway] UnderwayShell exited prematurely before switch.\n";
		return -5;
	}

	{
		DesktopSwitchGuard switchGuard(hOldDesktop);
		if (!SwitchDesktopWithRetry(session.newDesktop, "IsolatedDesktop"))
		{
			std::cerr <<
					"[Underway] SwitchDesktop(IsolatedDesktop) failed permanently.\n";
			return -6;
		}
		switchGuard.switched = true;


		// Force thread message-queue creation even if host window creation
		// failed above, so MsgWaitForMultipleObjects always has a queue object.
		{
			MSG boot{};
			PeekMessageW(&boot, nullptr, 0, 0, PM_NOREMOVE);
		}
		SessionStateMachine machine;
		const ULONGLONG     deadline = timeoutMs == INFINITE
			                           ? 0
			                           : GetTickCount64() + timeoutMs;
		bool terminate = false;

		// Executes one state transition in the canonical action order:
		//   1. disableDefaultHostControls   2. notifyShellExit
		//   3. work area                    4. weasel
		//   5. input-desktop switch         6. enableDefaultHostControls
		//   7. notifyShellResumed           8. terminateSession
		// A failed switch replaces the remainder of the transition with the
		// machine's symmetric rollback, at most once per direction.
		auto executeTransition = [&](const SessionTransition &t) -> int
		{
			// Returns 0 when nothing failed, 1 when switchToIsolated failed,
			// 2 when switchToDefault failed during a suspend.
			if (t.disableDefaultHostControls)
				host.LeaveSuspendedUi();
			if (t.notifyShellExit && session.exitRequestEvent)
				SetEvent(session.exitRequestEvent);
			if (t.applyWorkArea)
				workArea.ApplyIsolatedArea(panelPx);
			if (t.restoreWorkArea)
				workArea.RestoreOriginalArea();
			if (t.resumeWeasel)
				session.weasel.ResumeOnIsolatedDesktop();
			if (t.suspendWeasel)
				session.weasel.SuspendToDefaultDesktop();

			int failure = 0;
			if (t.switchToIsolated && !SwitchDesktopWithRetry(
				session.newDesktop,
				"IsolatedDesktop"))
				failure = 1;
			if (!failure && t.switchToDefault && !SwitchDesktopWithRetry(
				hOldDesktop,
				"Default"))
				failure = 2;

			if (!failure)
			{
				if (t.enableDefaultHostControls)
				{
					host.EnterSuspendedUi();
					wchar_t buf[128]{};
					swprintf_s(
						buf,
						L"suspended: host hotkey=%d tray=%d",
						host.HotkeyActive() ? 1 : 0,
						host.TrayVisible() ? 1 : 0);
					LogLauncherDiag(buf);
				}
				if (t.notifyShellResumed && session.resumedNotifyEvent)
				{
					SetEvent(session.resumedNotifyEvent);
					LogLauncherDiag(L"resumed: back on the isolated desktop");
				}
			}
			return failure;
		};

		LogLauncherDiag(L"session loop started");
		while (!terminate)
		{
			DWORD waitMs = INFINITE;
			if (deadline)
			{
				const ULONGLONG now = GetTickCount64();
				if (now >= deadline)
					waitMs = 0;
				else if (deadline - now < INFINITE)
					waitMs = static_cast<DWORD>(deadline - now);
			}

			HANDLE waits[4] = {
				session.backEvent,
				session.suspendEvent,
				session.resumeEvent,
				session.shellProcess
			};
			DWORD w = MsgWaitForMultipleObjects(4, waits, FALSE, waitMs, QS_ALLINPUT);

			SessionEvent ev{};
			bool         haveEvent = false;

			if (w == WAIT_OBJECT_0)
			{
				ev        = SessionEvent::QuitRequested;
				haveEvent = true;
				LogLauncherDiag(L"event QuitRequested (backEvent)");
			}
			else if (w == WAIT_OBJECT_0 + 1)
			{
				ev        = SessionEvent::SuspendRequested;
				haveEvent = true;
				LogLauncherDiag(L"event SuspendRequested");
			}
			else if (w == WAIT_OBJECT_0 + 2)
			{
				ev        = SessionEvent::ResumeRequested;
				haveEvent = true;
				LogLauncherDiag(L"event ResumeRequested");
			}
			else if (w == WAIT_OBJECT_0 + 3)
			{
				ev        = SessionEvent::ShellExited;
				haveEvent = true;
				LogLauncherDiag(L"event ShellExited");
			}
			else if (w == WAIT_TIMEOUT)
			{
				ev        = SessionEvent::TimeoutExpired;
				haveEvent = true;
				LogLauncherDiag(L"event TimeoutExpired");
			}
			else if (w == WAIT_OBJECT_0 + 4)
			{
				// Drain the queue so the host window procedure can latch its
				// pending request, then translate the latch into a session event.
				MSG  msg{};
				bool quitPosted = false;
				while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
				{
					if (msg.message == WM_QUIT)
						quitPosted = true;
					TranslateMessage(&msg);
					DispatchMessageW(&msg);
				}
				HostRequest req = host.TakePendingRequest();
				if (quitPosted || req == HostRequest::Quit)
				{
					ev        = SessionEvent::QuitRequested;
					haveEvent = true;
					LogLauncherDiag(L"event QuitRequested (host window)");
				}
				else if (req == HostRequest::Resume)
				{
					ev        = SessionEvent::ResumeRequested;
					haveEvent = true;
					LogLauncherDiag(L"event ResumeRequested (host window)");
				}
			}

			if (!haveEvent)
				continue;

			SessionTransition t               = machine.Apply(ev);
			bool              rollbackUsed[2] = {false, false};
			for (;;)
			{
				int failure = executeTransition(t);
				if (failure == 1 && !rollbackUsed[0])
				{
					// The input desktop never left the default one: rewind
					// work area, Weasel and host controls back into the
					// suspended arrangement and stay suspended.
					rollbackUsed[0] = true;
					std::cerr <<
							"[Underway] Resume switch failed; rolling back to the suspended state.\n";
					t = machine.RollbackResumeFailed();
					if (!t.suspendWeasel && !t.restoreWorkArea && !t.
						enableDefaultHostControls)
						break;
					continue;
				}
				if (failure == 2 && !rollbackUsed[1] && machine.Mode() ==
					SessionMode::SuspendedDefault)
				{
					// The suspend could not hand the display back: re-anchor
					// the session on the isolated desktop and let the shell
					// re-arm its suspend hotkey.
					rollbackUsed[1] = true;
					std::cerr <<
							"[Underway] Suspend switch failed; staying on the isolated desktop.\n";
					t = machine.RollbackSuspendFailed();
					if (!t.applyWorkArea && !t.resumeWeasel && !t.notifyShellResumed)
						break;
					continue;
				}
				break;
			}

			if (machine.Mode() == SessionMode::Stopping)
				terminate = true;
		}
		// switchGuard destructor switches back to hOldDesktop here before session unwinds
	}

	host.Destroy();
	return 0;
}

int main(int argc, char **argv)
{
	DWORD timeoutMs = ParseTimeoutMs(argc, argv);
	bool  quitFlag  = HasQuitFlag(argc, argv);

	SingleInstanceGuard instance;
	instance.mutex = CreateMutexW(nullptr, FALSE, underway::ipc::kSingleInstanceMutex);
	if (instance.mutex && GetLastError() != ERROR_ALREADY_EXISTS && quitFlag)
	{
		std::cout << "[Underway] No session is running.\n";
		return 0;
	}
	if (instance.mutex && GetLastError() == ERROR_ALREADY_EXISTS)
	{
		// A live session already owns this user session: forward the request
		// instead of nesting a second isolated desktop.
		if (quitFlag)
		{
			if (HANDLE ev = OpenEventW(
				EVENT_MODIFY_STATE,
				FALSE,
				underway::ipc::kBackEvent))
			{
				SetEvent(ev);
				CloseHandle(ev);
				std::cout <<
						"[Underway] Quit request forwarded to the running session.\n";
				return 0;
			}
			std::cerr <<
					"[Underway] The running session does not accept quit requests.\n";
			return 1;
		}
		if (HANDLE ev = OpenEventW(
			EVENT_MODIFY_STATE,
			FALSE,
			underway::ipc::kResumeEvent))
		{
			SetEvent(ev);
			CloseHandle(ev);
			std::cout <<
					"[Underway] Session already running; returning to the isolated desktop.\n";
			return 0;
		}
		std::cerr << "[Underway] Session already running but unreachable.\n";
		return 1;
	}

	return RunIsolatedShell(timeoutMs);
}
