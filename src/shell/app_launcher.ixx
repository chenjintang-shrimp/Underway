module;
#include <Windows.h>
#include <shellapi.h>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

export module shell.apps;

export struct LaunchResult
{
	bool launched{false};
	DWORD win32Error{0}, earlyExitCode{0};
	std::wstring resolvedPath;
};

export std::wstring ResolveSystemBinary(std::wstring_view name);
export std::wstring ResolveBestTerminal();
export LaunchResult LaunchAppWithDiagnostics(const std::wstring& exe, std::wstring_view args = {}, DWORD probeMs = 0, const std::wstring& workingDir = {});
export LaunchResult LaunchConhostApp(const std::wstring& consoleExe);
export LaunchResult LaunchTerminal();
export bool         ActivateWindow(HWND hwnd);
export void         LogShellDiagnostic(std::wstring_view message);
// Fires one ShellExecuteEx "runas" elevation request at a trivial target
// (clip.exe) purely to exercise the AppInfo -> consent.exe pipeline; only
// runs when UNDERWAY_PROBE_ELEVATION=1 is set, so it is inert in normal use.
export void         ProbeElevationConsent();

module :private;

static std::filesystem::path ExecutableDirectory()
{
	wchar_t path[32768]{};
	DWORD n = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
	return n && n < std::size(path) ? std::filesystem::path(path).parent_path() : std::filesystem::path();
}

static void Log(const LaunchResult& result)
{
	wchar_t local[32768]{};
	DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, static_cast<DWORD>(std::size(local)));
	if (!n || n >= std::size(local)) return;
	std::error_code ec;
	auto dir = std::filesystem::path(local) / L"Underway";
	std::filesystem::create_directories(dir, ec);
	std::wofstream file(dir / L"shell.log", std::ios::app);
	SYSTEMTIME t{}; GetLocalTime(&t);
	file << t.wYear << L'-' << t.wMonth << L'-' << t.wDay << L' ' << t.wHour << L':' << t.wMinute << L':' << t.wSecond
		<< L" path=" << result.resolvedPath << L" launched=" << result.launched << L" error=" << result.win32Error << L" exit=" << result.earlyExitCode << L'\n';
}

void LogShellDiagnostic(std::wstring_view message)
{
	wchar_t local[32768]{};
	DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, static_cast<DWORD>(std::size(local)));
	if (!n || n >= std::size(local)) return;
	std::error_code ec;
	auto dir = std::filesystem::path(local) / L"Underway";
	std::filesystem::create_directories(dir, ec);
	std::wofstream file(dir / L"shell.log", std::ios::app);
	SYSTEMTIME t{}; GetLocalTime(&t);
	file << t.wYear << L'-' << t.wMonth << L'-' << t.wDay << L' ' << t.wHour << L':' << t.wMinute << L':' << t.wSecond
		<< L" diag " << message << L'\n';
}

void ProbeElevationConsent()
{
	wchar_t flag[8]{};
	if (!GetEnvironmentVariableW(L"UNDERWAY_PROBE_ELEVATION", flag, static_cast<DWORD>(std::size(flag))) || flag[0] != L'1')
		return;

	LogShellDiagnostic(L"elevation-probe: firing ShellExecuteEx runas clip.exe");
	SHELLEXECUTEINFOW sei{sizeof(sei)};
	sei.fMask  = SEE_MASK_NOCLOSEPROCESS;
	sei.lpVerb = L"runas";
	sei.lpFile = L"clip.exe";
	sei.nShow  = SW_HIDE;
	if (!ShellExecuteExW(&sei))
	{
		wchar_t msg[96]{};
		swprintf_s(msg, L"elevation-probe: ShellExecuteEx failed error=%lu", GetLastError());
		LogShellDiagnostic(msg);
		return;
	}
	LogShellDiagnostic(L"elevation-probe: ShellExecuteEx accepted (consent pipeline engaged)");
	if (sei.hProcess) CloseHandle(sei.hProcess);
}

std::wstring ResolveSystemBinary(std::wstring_view name)
{
	wchar_t dir[MAX_PATH]{}; UINT n = GetSystemDirectoryW(dir, MAX_PATH);
	return n && n < MAX_PATH ? (std::filesystem::path(dir) / name).wstring() : std::wstring(name);
}

static std::vector<std::wstring> TerminalCandidates()
{
	auto root = ExecutableDirectory();
	std::vector<std::wstring> paths;
	for (const auto& rel : {L"vendor\\wezterm\\wezterm-gui.exe", L"vendor\\alacritty\\alacritty.exe", L"wezterm\\wezterm-gui.exe", L"alacritty\\alacritty.exe"})
	{
		auto p = root / rel;
		if (std::filesystem::is_regular_file(p)) paths.push_back(p.wstring());
	}
	wchar_t programFiles[32768]{};
	if (GetEnvironmentVariableW(L"ProgramFiles", programFiles, static_cast<DWORD>(std::size(programFiles))))
	{
		for (const auto& rel : {L"WezTerm\\wezterm-gui.exe", L"Alacritty\\alacritty.exe"})
		{
			auto p = std::filesystem::path(programFiles) / rel;
			if (std::filesystem::is_regular_file(p)) paths.push_back(p.wstring());
		}
	}
	for (const auto& rel : {L"vendor\\wt", L"wt"})
	{
		auto dir = root / rel;
		if (std::filesystem::exists(dir / L".portable") && std::filesystem::is_regular_file(dir / L"WindowsTerminal.exe"))
			paths.push_back((dir / L"WindowsTerminal.exe").wstring());
	}
	paths.push_back(ResolveSystemBinary(L"WindowsPowerShell\\v1.0\\powershell.exe"));
	paths.push_back(ResolveSystemBinary(L"cmd.exe"));
	return paths;
}

std::wstring ResolveBestTerminal() { auto paths = TerminalCandidates(); return paths.front(); }

LaunchResult LaunchAppWithDiagnostics(const std::wstring& exe, std::wstring_view args, DWORD probeMs, const std::wstring& workingDir)
{
	LaunchResult result; result.resolvedPath = exe;

	// ShellExecuteEx is the correct shell launch primitive: it negotiates UAC
	// elevation with the AppInfo service for requireAdministrator targets,
	// honors highestAvailable manifests, and can execute non-binary targets
	// (.bat/.cmd/.msc) that CreateProcessW flatly rejects with error 740/193.
	std::wstring argCopy(args);
	SHELLEXECUTEINFOW sei{sizeof(sei)};
	sei.fMask        = SEE_MASK_NOCLOSEPROCESS;
	sei.lpVerb       = nullptr; // default verb: UAC consent fires automatically when needed
	sei.lpFile       = exe.c_str();
	sei.lpParameters = argCopy.empty() ? nullptr : argCopy.c_str();
	sei.lpDirectory  = workingDir.empty() ? nullptr : workingDir.c_str();
	sei.nShow        = SW_SHOWNORMAL;

	if (!ShellExecuteExW(&sei))
	{
		result.win32Error = GetLastError();
	}
	else
	{
		result.launched = true;
		if (sei.hProcess)
		{
			if (probeMs && WaitForSingleObject(sei.hProcess, probeMs) == WAIT_OBJECT_0)
			{
				GetExitCodeProcess(sei.hProcess, &result.earlyExitCode);
				result.launched = false;
			}
			CloseHandle(sei.hProcess);
		}
	}
	Log(result); return result;
}

bool ActivateWindow(HWND hwnd)
{
	if (!hwnd || !IsWindow(hwnd)) return false;
	if (IsIconic(hwnd))
		ShowWindow(hwnd, SW_RESTORE);
	return SetForegroundWindow(hwnd) != FALSE;
}

LaunchResult LaunchConhostApp(const std::wstring& consoleExe)
{
	// Invoking conhost.exe explicitly bypasses Windows 11 Default Terminal (wt.exe) delegation
	std::wstring conhost = ResolveSystemBinary(L"conhost.exe");
	std::wstring args    = L"\"" + consoleExe + L"\"";
	return LaunchAppWithDiagnostics(conhost, args, 0);
}

LaunchResult LaunchTerminal()
{
	LaunchResult result;
	for (const auto& path : TerminalCandidates())
	{
		std::wstring lower = path;
		for (auto& ch : lower) ch = static_cast<wchar_t>(towlower(ch));
		if (lower.ends_with(L"\\cmd.exe") || lower.ends_with(L"\\powershell.exe"))
			result = LaunchConhostApp(path);
		else
			result = LaunchAppWithDiagnostics(path, {}, 400);
		if (result.launched) break;
	}
	return result;
}
