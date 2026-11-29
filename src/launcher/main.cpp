#include <Windows.h>
#include "job_utils.hpp"
#include "weasel_host.hpp"
#include <cstdlib>
#include <iostream>
#include <string>

namespace
{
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
		if ((ctrlType == CTRL_CLOSE_EVENT || ctrlType == CTRL_LOGOFF_EVENT || ctrlType == CTRL_SHUTDOWN_EVENT)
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

	explicit DesktopSwitchGuard(HDESK prev) : oldDesktop(prev) {}
	~DesktopSwitchGuard()
	{
		if (switched && oldDesktop)
			SwitchDesktop(oldDesktop);
	}
	DesktopSwitchGuard(const DesktopSwitchGuard&)            = delete;
	DesktopSwitchGuard& operator=(const DesktopSwitchGuard&) = delete;
};

// SPI_SETWORKAREA is session-global, NOT per-desktop: shrinking it on behalf
// of the isolated desktop panel leaks straight back onto the user's normal
// desktop if cleanup is skipped. The shell process can be killed by the job
// object before its own restore runs (timeout path), so ownership lives here
// in the launcher whose cleanup is RAII-guaranteed. A backup file additionally
// self-heals crashes: next startup restores a leaked area before doing anything.
struct WorkAreaGuard
{
	RECT         original{};
	bool         modified{false};
	std::wstring backupPath;

	static std::wstring BackupFilePath()
	{
		wchar_t local[32768]{};
		DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, static_cast<DWORD>(std::size(local)));
		if (!n || n >= std::size(local)) return {};
		return std::wstring(local) + L"\\Underway\\workarea.backup";
	}

	// If a backup file exists, a previous session died without restoring:
	// put the work area back right now.
	static void SelfHealLeakedArea()
	{
		std::wstring path = BackupFilePath();
		if (path.empty()) return;
		if (FILE* f = _wfopen(path.c_str(), L"rb"))
		{
			RECT saved{};
			const bool ok = fread(&saved, sizeof(saved), 1, f) == 1;
			fclose(f);
			if (ok && saved.right > saved.left && saved.bottom > saved.top
				&& saved.left >= 0 && saved.top >= 0
				&& saved.right - saved.left <= 16384 && saved.bottom - saved.top <= 16384)
			{
				SystemParametersInfoW(SPI_SETWORKAREA, 0, &saved, 0);
			}
			DeleteFileW(path.c_str());
		}
	}

	bool ReserveTopStrip(int panelPx)
	{
		if (panelPx <= 0 || !SystemParametersInfoW(SPI_GETWORKAREA, 0, &original, 0))
			return false;
		backupPath = BackupFilePath();
		if (!backupPath.empty())
		{
			wchar_t dir[32768]{};
			DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", dir, static_cast<DWORD>(std::size(dir)));
			if (n && n < std::size(dir))
			{
				std::wstring under = std::wstring(dir) + L"\\Underway";
				CreateDirectoryW(under.c_str(), nullptr);
			}
			if (FILE* f = _wfopen(backupPath.c_str(), L"wb"))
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
		modified = true;
		return true;
	}

	~WorkAreaGuard()
	{
		if (modified)
		{
			SystemParametersInfoW(SPI_SETWORKAREA, 0, &original, 0);
			modified = false;
		}
		if (!backupPath.empty())
			DeleteFileW(backupPath.c_str());
	}

	WorkAreaGuard(const WorkAreaGuard&)            = delete;
	WorkAreaGuard& operator=(const WorkAreaGuard&) = delete;
	WorkAreaGuard()                                = default;
};
struct SessionCleanupGuard
{
	HDESK      newDesktop{};
	HANDLE     backEvent{};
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
		if (cleanupDoneEvent) CloseHandle(cleanupDoneEvent);
	}

	SessionCleanupGuard(const SessionCleanupGuard&)            = delete;
	SessionCleanupGuard& operator=(const SessionCleanupGuard&) = delete;
	SessionCleanupGuard()                                      = default;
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

DWORD ParseTimeoutMs(int argc, char** argv)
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
	{
		UINT dpi = GetDpiForSystem();
		workArea.ReserveTopStrip(MulDiv(32, static_cast<int>(dpi ? dpi : 96), 96));
	}

	SessionCleanupGuard session;
	HDESK               hOldDesktop = GetThreadDesktop(GetCurrentThreadId());
	session.newDesktop              = CreateDesktopW(
        L"IsolatedDesktop", nullptr, nullptr, 0, GENERIC_ALL, nullptr);
	if (!session.newDesktop)
	{
		std::cerr << "[Underway] CreateDesktopW failed: " << GetLastError() << "\n";
		return -2;
	}

	session.backEvent = CreateEventW(nullptr, TRUE, FALSE, L"Local\\UnderwayBackEvent");
	if (!session.backEvent)
		return -3;
	ResetEvent(session.backEvent);

	session.cleanupDoneEvent     = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	g_backEvent                  = session.backEvent;
	g_cleanupDoneEvent           = session.cleanupDoneEvent;
	session.ctrlHandlerInstalled = SetConsoleCtrlHandler(OnConsoleCtrl, TRUE) != FALSE;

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
		// SwitchDesktop can transiently fail while the shell process on the
		// new desktop is still pumping its first input events; the failure
		// leaves GetLastError at 0, so the only actionable signal is retry.
		bool switched = false;
		for (int attempt = 0; attempt < 5 && !switched; ++attempt)
		{
			if (SwitchDesktop(session.newDesktop))
			{
				switched = true;
				break;
			}
			std::cerr << "[Underway] SwitchDesktop attempt " << (attempt + 1) << " failed: " << GetLastError() << "\n";
			if (WaitForSingleObject(session.shellProcess, 0) == WAIT_OBJECT_0)
				break;
			Sleep(250);
		}
		if (!switched)
		{
			std::cerr << "[Underway] SwitchDesktop(IsolatedDesktop) failed permanently.\n";
			return -6;
		}
		switchGuard.switched = true;

		HANDLE waitHandles[2] = {session.backEvent, session.shellProcess};
		WaitForMultipleObjects(2, waitHandles, FALSE, timeoutMs);
		// switchGuard destructor switches back to hOldDesktop here before session unwinds
	}

	return 0;
}

int main(int argc, char** argv)
{
	DWORD timeoutMs = ParseTimeoutMs(argc, argv);
	return RunIsolatedShell(timeoutMs);
}
