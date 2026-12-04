#pragma once
#include <Windows.h>

/// Create a Job Object configured to kill all assigned and child processes on handle close.
inline HANDLE CreateKillOnCloseJob()
{
	HANDLE job = CreateJobObjectW(nullptr, nullptr);
	if (!job)
		return nullptr;

	JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
	jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
	if (!SetInformationJobObject(
		job,
		JobObjectExtendedLimitInformation,
		&jeli,
		sizeof(jeli)))
	{
		CloseHandle(job);
		return nullptr;
	}
	return job;
}

/// Terminate every active process in the job tree, wait briefly for kernel teardown, and close the handle.
inline void CloseAndDrainJob(HANDLE &job, DWORD waitMs = 2000)
{
	if (!job)
		return;

	TerminateJobObject(job, 0);
	const ULONGLONG deadline = GetTickCount64() + waitMs;
	for (;;)
	{
		JOBOBJECT_BASIC_ACCOUNTING_INFORMATION info{};
		if (!QueryInformationJobObject(
				job,
				JobObjectBasicAccountingInformation,
				&info,
				sizeof(info),
				nullptr)
			|| info.ActiveProcesses == 0
			|| GetTickCount64() >= deadline)
		{
			break;
		}
		Sleep(15);
	}

	CloseHandle(job);
	job = nullptr;
}
