#include "weasel_host.hpp"
#include "job_utils.hpp"
#include <TlHelp32.h>
#include <filesystem>
#include <iostream>

namespace
{
	constexpr wchar_t kUserKey[] = L"Software\\Rime\\Weasel";
	constexpr wchar_t kTsfKey[]  =
			L"CLSID\\{A3F4CDED-B1E9-41EE-9CA6-7B4D0DE6CB0A}\\InprocServer32";

	std::wstring RegistryString(
		HKEY           root,
		const wchar_t *key,
		const wchar_t *name,
		REGSAM         flags = 0)
	{
		DWORD bytes = 0;
		if (RegGetValueW(root, key, name, RRF_RT_REG_SZ | flags, nullptr, nullptr, &bytes)
			!= ERROR_SUCCESS || !bytes) return {};
		std::wstring value(bytes / sizeof(wchar_t), L'\0');
		if (RegGetValueW(
			root,
			key,
			name,
			RRF_RT_REG_SZ | flags,
			nullptr,
			value.data(),
			&bytes) != ERROR_SUCCESS) return {};
		while (!value.empty() && value.back() == L'\0') value.pop_back();
		return value;
	}

	bool SamePathCaseInsensitive(const std::wstring &a, const std::wstring &b)
	{
		if (a.empty() || b.empty()) return false;
		std::error_code ec;
		auto            ca = std::filesystem::weakly_canonical(a, ec).wstring();
		auto            cb = std::filesystem::weakly_canonical(b, ec).wstring();
		if (ca.empty() || cb.empty()) return false;
		return _wcsicmp(ca.c_str(), cb.c_str()) == 0;
	}

	bool FileExists(const std::wstring &path)
	{
		if (path.empty()) return false;
		DWORD attrs = GetFileAttributesW(path.c_str());
		return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) ==
				0;
	}

	bool StartProcess(
		const std::wstring &exe,
		const wchar_t *     args,
		const wchar_t *     desktop,
		HANDLE              job,
		HANDLE *            process)
	{
		std::wstring command = L"\"" + exe + L"\"";
		if (args && *args)
		{
			command += L' ';
			command += args;
		}
		STARTUPINFOW si{};
		si.cb        = sizeof(si);
		si.lpDesktop = const_cast<wchar_t *>(desktop);
		PROCESS_INFORMATION pi{};
		if (!CreateProcessW(
			exe.c_str(),
			command.data(),
			nullptr,
			nullptr,
			FALSE,
			job ? CREATE_SUSPENDED : 0,
			nullptr,
			nullptr,
			&si,
			&pi))
		{
			std::wcerr << L"[Weasel] Cannot launch " << exe << L": " << GetLastError() <<
					L"\n";
			return false;
		}
		if (job && !AssignProcessToJobObject(job, pi.hProcess))
		{
			std::wcerr << L"[Weasel] Cannot assign process to job: " << GetLastError() <<
					L"\n";
			TerminateProcess(pi.hProcess, 1);
			CloseHandle(pi.hThread);
			CloseHandle(pi.hProcess);
			return false;
		}
		if (job) ResumeThread(pi.hThread);
		CloseHandle(pi.hThread);
		if (process) *process = pi.hProcess;
		else CloseHandle(pi.hProcess);
		return true;
	}

	bool RunSetupCommand(const std::wstring &setupExe, const wchar_t *args)
	{
		HANDLE proc = nullptr;
		if (!StartProcess(
			setupExe,
			args,
			L"WinSta0\\Default",
			nullptr,
			&proc)) return false;
		DWORD wait     = WaitForSingleObject(proc, 15000);
		DWORD exitCode = 1;
		if (wait == WAIT_OBJECT_0) GetExitCodeProcess(proc, &exitCode);
		else
		{
			// A timed-out setup process is abandoned mid-registration in a state
			// we can no longer reason about; every leaked instance keeps hanging
			// the next registration attempt, so reap it instead of waiting on
			// the timeout again next launch.
			std::wcerr << L"[Weasel] Setup command timed out: " << args << L"\n";
			TerminateProcess(proc, 1);
		}
		CloseHandle(proc);
		return wait == WAIT_OBJECT_0 && exitCode == 0;
	}

	HANDLE FindServer(std::wstring &path)
	{
		DWORD session = 0;
		if (!ProcessIdToSessionId(GetCurrentProcessId(), &session)) return nullptr;
		HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
		if (snapshot == INVALID_HANDLE_VALUE) return nullptr;
		PROCESSENTRY32W entry{};
		entry.dwSize = sizeof(entry);
		HANDLE found = nullptr;
		if (Process32FirstW(snapshot, &entry))
			do
			{
				if (_wcsicmp(entry.szExeFile, L"WeaselServer.exe") != 0) continue;
				DWORD other = 0;
				if (!ProcessIdToSessionId(entry.th32ProcessID, &other) || other !=
					session) continue;
				HANDLE h = OpenProcess(
					PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE,
					FALSE,
					entry.th32ProcessID);
				if (!h) continue;
				wchar_t buf[32768];
				DWORD   len = static_cast<DWORD>(std::size(buf));
				if (QueryFullProcessImageNameW(h, 0, buf, &len))
				{
					path.assign(buf, len);
					found = h;
					break;
				}
				CloseHandle(h);
			} while (Process32NextW(snapshot, &entry));
		CloseHandle(snapshot);
		return found;
	}

	bool QuitServer(const std::wstring &exe, HANDLE server, const wchar_t *desktop)
	{
		HANDLE command = nullptr;
		if (!StartProcess(exe, L"/q", desktop, nullptr, &command)) return false;
		WaitForSingleObject(command, 3000);
		CloseHandle(command);
		return WaitForSingleObject(server, 3000) == WAIT_OBJECT_0;
	}
}

WeaselHost::~WeaselHost()
{
	StopAndRestore();
}

WeaselInstallInfo WeaselHost::ProbeInstall()
{
	WeaselInstallInfo info;
	wchar_t module[32768]{};
	DWORD n = GetModuleFileNameW(nullptr, module, static_cast<DWORD>(std::size(module)));
	if (n && n < std::size(module))
	{
		auto root = std::filesystem::path(module).parent_path() / L"weasel";
		if (std::filesystem::exists(root / L"WeaselServer.exe"))
		{
			info.weaselRoot        = root.wstring();
			info.isBundledPortable = true;
		}
	}
	info.systemWeaselRoot = RegistryString(
		HKEY_LOCAL_MACHINE,
		L"SOFTWARE\\Rime\\Weasel",
		L"WeaselRoot",
		RRF_SUBKEY_WOW6464KEY);
	if (info.systemWeaselRoot.empty())
		info.systemWeaselRoot = RegistryString(
			HKEY_LOCAL_MACHINE,
			L"SOFTWARE\\Rime\\Weasel",
			L"WeaselRoot",
			RRF_SUBKEY_WOW6432KEY);

	if (info.weaselRoot.empty())
		info.weaselRoot = info.systemWeaselRoot;

	if (!info.weaselRoot.empty())
	{
		info.serverExe = (std::filesystem::path(info.weaselRoot) / L"WeaselServer.exe").
				wstring();
		info.setupExe = (std::filesystem::path(info.weaselRoot) / L"WeaselSetup.exe").
				wstring();
		if (info.isBundledPortable) info.userDir = (std::filesystem::path(info.weaselRoot)
			/ L"usr").wstring();
	}

	info.registeredDll            = RegistryString(HKEY_CLASSES_ROOT, kTsfKey, nullptr);
	info.tsfRegistered            = FileExists(info.registeredDll);
	info.hasExternalSystemInstall = !info.systemWeaselRoot.empty()
			&& FileExists(
				(std::filesystem::path(info.systemWeaselRoot) / L"WeaselServer.exe").
				wstring())
			&& !SamePathCaseInsensitive(info.systemWeaselRoot, info.weaselRoot);
	return info;
}

bool WeaselHost::StartOnDesktop(const wchar_t *desktop, HANDLE job)
{
	info_ = ProbeInstall();
	if (info_.serverExe.empty() || !FileExists(info_.serverExe))
	{
		std::wcerr << L"[Weasel] No Weasel installation found.\n";
		return false;
	}
	if (!job)
	{
		std::wcerr << L"[Weasel] No job for ctfmon.\n";
		return false;
	}

	HANDLE previous = FindServer(previousServer_);
	if (previous)
	{
		if (!QuitServer(previousServer_, previous, L"WinSta0\\Default"))
		{
			std::wcerr <<
					L"[Weasel] Existing server did not stop; leaving it untouched.\n";
			CloseHandle(previous);
			return false;
		}
		CloseHandle(previous);
		previousStopped_ = true;
	}

	if (info_.isBundledPortable)
	{
		HKEY key{};
		if (RegCreateKeyExW(
			HKEY_CURRENT_USER,
			kUserKey,
			0,
			nullptr,
			0,
			KEY_QUERY_VALUE | KEY_SET_VALUE,
			nullptr,
			&key,
			nullptr) != ERROR_SUCCESS)
		{
			StopAndRestore();
			return false;
		}
		DWORD size   = 0;
		LONG  status = RegQueryValueExW(
			key,
			L"RimeUserDir",
			nullptr,
			&previousUserDirType_,
			nullptr,
			&size);
		if (status == ERROR_SUCCESS)
		{
			previousUserDir_.resize(size);
			status = RegQueryValueExW(
				key,
				L"RimeUserDir",
				nullptr,
				&previousUserDirType_,
				previousUserDir_.data(),
				&size);
			if (status != ERROR_SUCCESS)
			{
				RegCloseKey(key);
				StopAndRestore();
				return false;
			}
			hadUserDir_ = true;
		}
		else if (status != ERROR_FILE_NOT_FOUND)
		{
			RegCloseKey(key);
			StopAndRestore();
			return false;
		}
		RegCloseKey(key);
	}

	if (!info_.tsfRegistered)
	{
		if (info_.isBundledPortable && FileExists(info_.setupExe))
		{
			std::wcerr <<
					L"[Weasel] Registering bundled portable TSF via WeaselSetup.exe /s...\n";
			std::wstring regDll;
			if (!RunSetupCommand(info_.setupExe, L"/s") || !FileExists(
				regDll = RegistryString(HKEY_CLASSES_ROOT, kTsfKey, nullptr)))
			{
				std::wcerr << L"[Weasel] Portable TSF registration failed (dll='" <<
						regDll << L"').\n";
				StopAndRestore();
				return false;
			}
			info_.registeredDll = std::move(regDll);
			info_.tsfRegistered = true;
			unregisterOnExit_   = true;
		}
		else
		{
			std::wcerr << L"[Weasel] TSF is not registered. Run elevated: \"" << info_.
					setupExe << L"\" /s\n";
			StopAndRestore();
			return false;
		}
	}
	else if (info_.isBundledPortable && !info_.hasExternalSystemInstall && !
		previousStopped_)
	{
		// No external system Weasel install exists; clean up temporary portable TSF on exit
		unregisterOnExit_ = true;
	}

	if (info_.isBundledPortable)
	{
		HKEY key{};
		if (RegCreateKeyExW(
			HKEY_CURRENT_USER,
			kUserKey,
			0,
			nullptr,
			0,
			KEY_SET_VALUE,
			nullptr,
			&key,
			nullptr) != ERROR_SUCCESS)
		{
			StopAndRestore();
			return false;
		}
		LONG status = RegSetValueExW(
			key,
			L"RimeUserDir",
			0,
			REG_SZ,
			reinterpret_cast<const BYTE *>(info_.userDir.c_str()),
			static_cast<DWORD>((info_.userDir.size() + 1) * sizeof(wchar_t)));
		RegCloseKey(key);
		if (status != ERROR_SUCCESS)
		{
			StopAndRestore();
			return false;
		}
		changedUserDir_ = true;
	}

	wchar_t sys[MAX_PATH]{};
	if (GetSystemDirectoryW(sys, MAX_PATH))
	{
		if (!StartProcess(
			std::wstring(sys) + L"\\ctfmon.exe",
			nullptr,
			desktop,
			job,
			nullptr))
			std::wcerr <<
					L"[Weasel] ctfmon.exe skipped (non-elevated); continuing with WeaselServer.\n";
	}
	serverJob_ = CreateKillOnCloseJob();
	if (!StartProcess(info_.serverExe, nullptr, desktop, serverJob_, &server_))
	{
		StopAndRestore();
		return false;
	}
	if (WaitForSingleObject(server_, 400) == WAIT_OBJECT_0)
	{
		std::wcerr << L"[Weasel] Server exited during startup.\n";
		StopAndRestore();
		return false;
	}
	std::wcerr << L"[Weasel] Running on " << desktop << L": " << info_.serverExe << L"\n";
	desktopName_ = desktop;
	active_      = true;
	return true;
}

// Move the Weasel session back onto the user's default desktop WITHOUT
// touching the TSF registration: the isolated-desktop server instance shuts
// down gracefully, the portable user directory flips back to what it was
// before the session, and the default desktop gets its own server back if it
// had one. WeaselSetup /u is intentionally NOT run here — it blocks for
// seconds and needs elevation, which would make every round trip sluggish.
bool WeaselHost::SuspendToDefaultDesktop()
{
	if (!active_ || suspended_)
		return true;

	if (server_)
	{
		const wchar_t *isolated = desktopName_.empty()
			                          ? L"WinSta0\\IsolatedDesktop"
			                          : desktopName_.c_str();
		if (WaitForSingleObject(server_, 0) != WAIT_OBJECT_0 && !QuitServer(
			info_.serverExe,
			server_,
			isolated))
		{
			std::wcerr <<
					L"[Weasel] Isolated server did not stop for suspend; forcing termination.\n";
			TerminateProcess(server_, 1);
			WaitForSingleObject(server_, 3000);
		}
		CloseHandle(server_);
		server_ = nullptr;
	}

	if (changedUserDir_)
	{
		HKEY key{};
		if (RegOpenKeyExW(HKEY_CURRENT_USER, kUserKey, 0, KEY_SET_VALUE, &key) ==
			ERROR_SUCCESS)
		{
			LONG status = hadUserDir_
				              ? RegSetValueExW(
					              key,
					              L"RimeUserDir",
					              0,
					              previousUserDirType_,
					              previousUserDir_.data(),
					              static_cast<DWORD>(previousUserDir_.size()))
				              : RegDeleteValueW(key, L"RimeUserDir");
			if (status != ERROR_SUCCESS && status != ERROR_FILE_NOT_FOUND)
				std::wcerr << L"[Weasel] Failed to hand RimeUserDir back on suspend: " <<
						status << L"\n";
			RegCloseKey(key);
		}
		changedUserDir_ = false;
	}

	if (previousStopped_ && !previousServer_.empty())
	{
		StartProcess(previousServer_, nullptr, L"WinSta0\\Default", nullptr, nullptr);
		previousStopped_ = false;
	}
	suspended_ = true;
	return true;
}

// Mirror image of the suspend: shut down whatever WeaselServer is serving the
// default desktop right now, re-point the portable user directory at the
// bundled profile and relaunch the server on the isolated desktop inside the
// session job object.
bool WeaselHost::ResumeOnIsolatedDesktop()
{
	if (!active_ || !suspended_)
		return true;
	if (desktopName_.empty())
		return true;

	std::wstring runningPath;
	if (HANDLE running = FindServer(runningPath))
	{
		// The default desktop server we revived on suspend (or whatever the
		// user started meanwhile) must yield again — one server per session.
		previousServer_ = std::move(runningPath);
		if (!QuitServer(previousServer_, running, L"WinSta0\\Default"))
		{
			std::wcerr <<
					L"[Weasel] Default-desktop server did not stop for resume; forcing termination.\n";
			TerminateProcess(running, 1);
			WaitForSingleObject(running, 3000);
		}
		CloseHandle(running);
		previousStopped_ = true;
	}

	if (info_.isBundledPortable && !info_.userDir.empty())
	{
		HKEY key{};
		if (RegCreateKeyExW(
			HKEY_CURRENT_USER,
			kUserKey,
			0,
			nullptr,
			0,
			KEY_SET_VALUE,
			nullptr,
			&key,
			nullptr) == ERROR_SUCCESS)
		{
			LONG status = RegSetValueExW(
				key,
				L"RimeUserDir",
				0,
				REG_SZ,
				reinterpret_cast<const BYTE *>(info_.userDir.c_str()),
				static_cast<DWORD>((info_.userDir.size() + 1) * sizeof(wchar_t)));
			RegCloseKey(key);
			if (status == ERROR_SUCCESS)
				changedUserDir_ = true;
		}
	}

	if (!serverJob_)
		serverJob_ = CreateKillOnCloseJob();
	if (!StartProcess(
		info_.serverExe,
		nullptr,
		desktopName_.c_str(),
		serverJob_,
		&server_))
	{
		std::wcerr << L"[Weasel] Failed to relaunch server on the isolated desktop.\n";
		return false;
	}
	if (WaitForSingleObject(server_, 400) == WAIT_OBJECT_0)
	{
		std::wcerr << L"[Weasel] Server exited during resume startup.\n";
		CloseHandle(server_);
		server_ = nullptr;
		return false;
	}
	suspended_ = false;
	return true;
}

void WeaselHost::StopAndRestore()
{
	if (server_)
	{
		if (WaitForSingleObject(server_, 0) != WAIT_OBJECT_0 && !QuitServer(
			info_.serverExe,
			server_,
			desktopName_.empty() ? L"WinSta0\\IsolatedDesktop" : desktopName_.c_str()))
		{
			std::wcerr <<
					L"[Weasel] Server did not stop; forcing termination may risk user data.\n";
			TerminateProcess(server_, 1);
			WaitForSingleObject(server_, 3000);
		}
		CloseHandle(server_);
		server_ = nullptr;
	}
	CloseAndDrainJob(serverJob_);
	if (unregisterOnExit_)
	{
		if (FileExists(info_.setupExe))
		{
			std::wcerr <<
					L"[Weasel] Unregistering portable TSF via WeaselSetup.exe /u...\n";
			if (!RunSetupCommand(info_.setupExe, L"/u"))
				std::wcerr << L"[Weasel] WeaselSetup.exe /u failed or timed out.\n";
		}
		unregisterOnExit_ = false;
	}
	if (changedUserDir_)
	{
		HKEY key{};
		if (RegOpenKeyExW(HKEY_CURRENT_USER, kUserKey, 0, KEY_SET_VALUE, &key) ==
			ERROR_SUCCESS)
		{
			LONG status = hadUserDir_
				              ? RegSetValueExW(
					              key,
					              L"RimeUserDir",
					              0,
					              previousUserDirType_,
					              previousUserDir_.data(),
					              static_cast<DWORD>(previousUserDir_.size()))
				              : RegDeleteValueW(key, L"RimeUserDir");
			if (status != ERROR_SUCCESS && status != ERROR_FILE_NOT_FOUND) std::wcerr <<
					L"[Weasel] Failed to restore RimeUserDir: " << status << L"\n";
			RegCloseKey(key);
		}
		else std::wcerr << L"[Weasel] Failed to open RimeUserDir for restoration.\n";
		changedUserDir_ = false;
	}
	if (previousStopped_)
	{
		StartProcess(previousServer_, nullptr, L"WinSta0\\Default", nullptr, nullptr);
		previousStopped_ = false;
	}
	active_    = false;
	suspended_ = false;
}
