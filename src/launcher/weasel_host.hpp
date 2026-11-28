#pragma once
#include <Windows.h>
#include <string>
#include <vector>

struct WeaselInstallInfo
{
	std::wstring weaselRoot, serverExe, setupExe, userDir, registeredDll, systemWeaselRoot;
	bool isBundledPortable{false};
	bool tsfRegistered{false};
	bool hasExternalSystemInstall{false};
};

class WeaselHost
{
public:
	WeaselHost() = default;
	~WeaselHost();
	WeaselHost(const WeaselHost&) = delete;
	WeaselHost& operator=(const WeaselHost&) = delete;
	static WeaselInstallInfo ProbeInstall();
	bool StartOnDesktop(const wchar_t* desktopFullName, HANDLE job);
	void StopAndRestore();
private:
	WeaselInstallInfo info_;
	std::wstring previousServer_;
	HANDLE serverJob_{nullptr};
	HANDLE server_{nullptr};
	std::vector<BYTE> previousUserDir_;
	DWORD previousUserDirType_{0};
	bool hadUserDir_{false}, changedUserDir_{false}, previousStopped_{false}, unregisterOnExit_{false};
};
