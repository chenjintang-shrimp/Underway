#pragma once
#include <Windows.h>
#include <string>
#include <vector>

struct WeaselInstallInfo
{
	std::wstring weaselRoot, serverExe, setupExe, userDir, registeredDll,
			systemWeaselRoot;
	bool isBundledPortable{false};
	bool tsfRegistered{false};
	bool hasExternalSystemInstall{false};
};

class WeaselHost
{
public:
	WeaselHost() = default;

	~WeaselHost();

	WeaselHost(const WeaselHost &) = delete;

	WeaselHost &operator=(const WeaselHost &) = delete;

	static WeaselInstallInfo ProbeInstall();

	bool StartOnDesktop(const wchar_t *desktopFullName, HANDLE job);

	bool SuspendToDefaultDesktop();

	bool ResumeOnIsolatedDesktop();

	void StopAndRestore();

	bool IsActive() const
	{
		return active_;
	}

	bool IsSuspended() const
	{
		return suspended_;
	}

private:
	WeaselInstallInfo info_;
	std::wstring      previousServer_;
	HANDLE            serverJob_{nullptr};
	HANDLE            server_{nullptr};
	std::vector<BYTE> previousUserDir_;
	DWORD             previousUserDirType_{0};
	bool              hadUserDir_{false}, changedUserDir_{false}, previousStopped_{false},
			unregisterOnExit_{false};
	bool         active_{false}, suspended_{false};
	std::wstring desktopName_;
};
