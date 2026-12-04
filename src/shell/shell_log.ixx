//
// shell.log — leaf module owning the shell diagnostic log writer.
// Split out of shell.apps so lower-level modules (shell.file_search) can log
// without creating a circular module dependency (apps <-> file_search).
// shell.apps re-exports this module, so existing callers see no change.
//
module;
#include <Windows.h>
#include <filesystem>
#include <fstream>
#include <string_view>

export module shell.log;

export void LogShellDiagnostic(std::wstring_view message);

module :private;

void LogShellDiagnostic(std::wstring_view message)
{
	wchar_t local[32768]{};
	DWORD   n = GetEnvironmentVariableW(
		L"LOCALAPPDATA",
		local,
		static_cast<DWORD>(std::size(local)));
	if (!n || n >= std::size(local)) return;
	std::error_code ec;
	auto            dir = std::filesystem::path(local) / L"Underway";
	std::filesystem::create_directories(dir, ec);
	std::wofstream file(dir / L"shell.log", std::ios::app);
	SYSTEMTIME     t{};
	GetLocalTime(&t);
	file << t.wYear << L'-' << t.wMonth << L'-' << t.wDay << L' ' << t.wHour << L':' << t.
			wMinute << L':' << t.wSecond
			<< L" diag " << message << L'\n';
}
