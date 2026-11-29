module;
#include <Windows.h>
#include <shellapi.h>
#include <TlHelp32.h>
#include <ShlObj_core.h>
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
	std::wstring argCopy(args);
	const wchar_t* cwd = workingDir.empty() ? nullptr : workingDir.c_str();

	// Launch topology on custom desktops, established empirically:
	//  - CreateProcess children inherit the CREATING THREAD's desktop → correct.
	//  - ShellExecuteEx frequently delegates creation to a shell broker running
	//    on the default desktop → child windows land there, INVISIBLE here.
	//  - Elevated children are created by the AppInfo service on the INPUT
	//    desktop → correct as long as the user is sitting on this desktop.
	// Hence: CreateProcess first, ShellExecuteEx only when elevation or shell
	// semantics genuinely require it.

	std::wstring finalExe = exe;
	std::wstring fileName = std::filesystem::path(exe).filename().wstring();
	std::wstring lowerExt = std::filesystem::path(exe).extension().wstring();
	for (auto& ch : lowerExt) ch = static_cast<wchar_t>(towlower(ch));
	for (auto& ch : fileName) ch = static_cast<wchar_t>(towlower(ch));

	// Non-binary shortcut targets cannot go through CreateProcess at all:
	// re-express them as their host binary so desktop inheritance is preserved.
	if (lowerExt == L".bat" || lowerExt == L".cmd")
	{
		argCopy = L"/c \"" + exe + L"\"" + (argCopy.empty() ? L"" : L" " + argCopy);
		finalExe = ResolveSystemBinary(L"cmd.exe");
	}
	else if (lowerExt == L".msc")
	{
		argCopy = L"\"" + exe + L"\"" + (argCopy.empty() ? L"" : L" " + argCopy);
		finalExe = ResolveSystemBinary(L"mmc.exe");
	}
	// Bare explorer.exe forwards to the shell singleton on the DEFAULT desktop
	// and exits without opening anything here; a path argument forces a local
	// folder window instead.
	else if (fileName == L"explorer.exe" && argCopy.empty())
	{
		argCopy = L"shell:MyComputerFolder";
	}

	// Manifest sniff: decide whether elevation is genuinely required.
	bool needsElevation = false;
	bool isAdmin        = IsUserAnAdmin() != FALSE;
	if (HMODULE mod = LoadLibraryExW(finalExe.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE))
	{
		if (HRSRC res = FindResourceW(mod, MAKEINTRESOURCEW(1), RT_MANIFEST))
		{
			if (HGLOBAL data = LoadResource(mod, res))
			{
				DWORD size = SizeofResource(mod, res);
				if (const char* bytes = static_cast<const char*>(LockResource(data)))
				{
					std::string_view manifest(bytes, size);
					if (manifest.find("requireAdministrator") != std::string_view::npos)
						needsElevation = true;
					else if (manifest.find("highestAvailable") != std::string_view::npos && isAdmin)
						needsElevation = true;
				}
			}
		}
		FreeLibrary(mod);
	}

	std::wstring command = L"\"" + finalExe + L"\"";
	if (!argCopy.empty()) { command += L' '; command += argCopy; }

	auto launchElevated = [&]() -> bool {
		SHELLEXECUTEINFOW sei{sizeof(sei)};
		sei.fMask        = SEE_MASK_NOCLOSEPROCESS;
		sei.lpVerb       = nullptr; // default verb: UAC consent fires automatically when needed
		sei.lpFile       = finalExe.c_str();
		sei.lpParameters = argCopy.empty() ? nullptr : argCopy.c_str();
		sei.lpDirectory  = cwd;
		sei.nShow        = SW_SHOWNORMAL;
		if (!ShellExecuteExW(&sei))
		{
			result.win32Error = GetLastError();
			return false;
		}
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
		return true;
	};

	if (needsElevation)
	{
		launchElevated();
		Log(result); return result;
	}

	STARTUPINFOW si{}; si.cb = sizeof(si); PROCESS_INFORMATION pi{};
	if (!CreateProcessW(finalExe.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, cwd, &si, &pi))
	{
		result.win32Error = GetLastError();
		// Safety net: unusual or externally-mutated manifests that the sniff
		// missed still get the proper UAC treatment instead of a dead error 740.
		if (result.win32Error == ERROR_ELEVATION_REQUIRED)
		{
			result.win32Error = 0;
			launchElevated();
		}
	}
	else
	{
		result.launched = true;
		if (probeMs && WaitForSingleObject(pi.hProcess, probeMs) == WAIT_OBJECT_0)
		{
			GetExitCodeProcess(pi.hProcess, &result.earlyExitCode);
			result.launched = false;
		}
		CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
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
