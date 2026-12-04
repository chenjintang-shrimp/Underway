module;
#include <Windows.h>
#include <ShlObj.h>
#include <KnownFolders.h>
#include <algorithm>
#include <deque>
#include <cwctype>
#include <cwchar>
#include <cstring>
#include <map>
#include <mutex>
#include <condition_variable>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

export module files.backend;
import files.model;
import shell.file_search;

// ---------------------------------------------------------------------------
// files.backend — Win32-dependent services for UnderwayFiles: the asynchronous
// directory enumeration worker, standard places/drives discovery, bookmark
// persistence and the clipboard copy. All pure logic lives in files.model;
// this module is the ONLY place touching the filesystem/Win32.
// ---------------------------------------------------------------------------

// Posted to the files window when a directory load finishes.
// wParam = tabId (int), lParam = generation (uint64 in a signed 64-bit slot).
export inline constexpr UINT WM_APP_FILES_DIR_LOADED = WM_APP + 40;

// --- asynchronous directory enumeration -----------------------------------------

// Single worker thread; requests replace any pending same-tab request so a
// fast navigation sequence never processes stale directories. Results park in
// a per-tab slot and are extracted on the UI thread after the posted message.
export class DirectoryLoader
{
public:
	~DirectoryLoader()
	{
		Stop();
	}

	void Start()
	{
		std::lock_guard lock(mutex_);
		if (!thread_.joinable())
			thread_ = std::thread(&DirectoryLoader::ThreadMain, this);
	}

	void Stop()
	{
		{
			std::lock_guard lock(mutex_);
			stop_ = true;
		}
		cv_.notify_all();
		if (thread_.joinable()) thread_.join();
	}

	void Request(HWND hwnd, int tabId, uint64_t generation, std::wstring dirPath)
	{
		Start();
		{
			std::lock_guard lock(mutex_);
			for (auto it = queue_.begin(); it != queue_.end();)
			{
				if (it->tabId == tabId) it = queue_.erase(it);
				else ++it;
			}
			queue_.push_back({hwnd, tabId, generation, std::move(dirPath)});
		}
		cv_.notify_one();
	}

	// UI-thread extraction after WM_APP_FILES_DIR_LOADED. True only when the
	// parked completion matches BOTH tab and generation; mismatched or stale
	// completions are discarded (a newer navigation already owns the tab).
	bool TakeCompleted(
		int                     tabId,
		uint64_t                generation,
		std::vector<FileEntry> &outEntries,
		std::wstring &          outError)
	{
		std::lock_guard lock(mutex_);
		auto            it = completed_.find(tabId);
		if (it == completed_.end()) return false;
		const bool match = it->second.generation == generation;
		if (match)
		{
			outEntries = std::move(it->second.entries);
			outError   = std::move(it->second.errorText);
		}
		completed_.erase(it);
		return match;
	}

private:
	struct LoadRequest
	{
		HWND         hwnd{nullptr};
		int          tabId{0};
		uint64_t     generation{0};
		std::wstring path;
	};

	struct Completed
	{
		uint64_t               generation{0};
		std::vector<FileEntry> entries;
		std::wstring           errorText;
	};

	static std::wstring ErrorTextFor(DWORD error)
	{
		switch (error)
		{
			case ERROR_ACCESS_DENIED:
				return L"Access denied";
			case ERROR_FILE_NOT_FOUND:
			case ERROR_PATH_NOT_FOUND:
				return L"Folder not found";
			case ERROR_NOT_READY:
				return L"Device not ready";
			case ERROR_BAD_NETPATH:
				return L"Network path not found";
			default:
				return L"Unable to open this folder";
		}
	}

	void Enumerate(
		const std::wstring &    dirPath,
		std::vector<FileEntry> &out,
		std::wstring &          errorOut)
	{
		std::wstring pattern = dirPath;
		if (!pattern.empty() && pattern.back() != L'\\') pattern += L'\\';
		pattern += L'*';

		WIN32_FIND_DATAW data{};
		HANDLE           h = FindFirstFileExW(
			pattern.c_str(),
			FindExInfoBasic,
			&data,
			FindExSearchNameMatch,
			nullptr,
			FIND_FIRST_EX_LARGE_FETCH);
		if (h == INVALID_HANDLE_VALUE)
		{
			const DWORD error = GetLastError();
			// ERROR_FILE_NOT_FOUND just means the directory is empty.
			if (error != ERROR_FILE_NOT_FOUND) errorOut = ErrorTextFor(error);
			return;
		}
		do
		{
			if (wcscmp(data.cFileName, L".") == 0 || wcscmp(data.cFileName, L"..") == 0)
				continue;
			FileEntry entry{};
			entry.name     = data.cFileName;
			entry.fullPath = pattern.substr(0, pattern.size() - 1) + data.cFileName;
			entry.size     = (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.
					nFileSizeLow;
			entry.mtimeUtc    = data.ftLastWriteTime;
			entry.isDirectory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
			entry.isHidden    = (data.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) != 0;
			out.push_back(std::move(entry));
		} while (FindNextFileW(h, &data));
		FindClose(h);
	}

	void ThreadMain()
	{
		for (;;)
		{
			LoadRequest request;
			{
				std::unique_lock lock(mutex_);
				cv_.wait(
					lock,
					[&]
					{
						return stop_ || !queue_.empty();
					});
				if (stop_ && queue_.empty()) return;
				request = std::move(queue_.front());
				queue_.pop_front();
			}

			Completed done;
			done.generation = request.generation;
			Enumerate(request.path, done.entries, done.errorText);

			{
				std::lock_guard lock(mutex_);
				completed_[request.tabId] = std::move(done);
			}
			// Best-effort wake-up: a dead hwnd just swallows the post.
			PostMessageW(
				request.hwnd,
				WM_APP_FILES_DIR_LOADED,
				static_cast<WPARAM>(request.tabId),
				static_cast<LPARAM>(request.generation));
		}
	}

	std::mutex               mutex_;
	std::condition_variable  cv_;
	std::deque<LoadRequest>  queue_;
	std::map<int, Completed> completed_;
	std::thread              thread_;
	bool                     stop_{false};
};

// --- standard places ---------------------------------------------------------------

export enum class PlaceIcon { Home, Desktop, Downloads, Documents, Pictures };

export struct SidebarPlace
{
	std::wstring label;
	std::wstring path;
	PlaceIcon    icon{PlaceIcon::Home};
};

// Desktop/Downloads/Documents/Pictures from the Known Folder system plus the
// Home row; a folder that fails to resolve is skipped rather than fatal.
export inline std::vector<SidebarPlace> EnumerateStandardPlaces()
{
	std::vector<SidebarPlace> out;
	wchar_t                   profile[32768]{};
	if (DWORD n = GetEnvironmentVariableW(
		L"USERPROFILE",
		profile,
		static_cast<DWORD>(std::size(profile))); n && n < std::size(profile))
		out.push_back({L"Home", profile, PlaceIcon::Home});

	struct KnownDef
	{
		REFKNOWNFOLDERID id;
		const wchar_t *  label;
		PlaceIcon        icon;
	};
	static constexpr KnownDef kKnown[] = {
		{FOLDERID_Desktop, L"Desktop", PlaceIcon::Desktop},
		{FOLDERID_Downloads, L"Downloads", PlaceIcon::Downloads},
		{FOLDERID_Documents, L"Documents", PlaceIcon::Documents},
		{FOLDERID_Pictures, L"Pictures", PlaceIcon::Pictures},
	};
	for (const auto &def: kKnown)
	{
		PWSTR raw = nullptr;
		if (SUCCEEDED(SHGetKnownFolderPath(def.id, 0, nullptr, &raw)) && raw)
		{
			out.push_back({def.label, raw, def.icon});
			CoTaskMemFree(raw);
		}
	}
	return out;
}

// --- drives --------------------------------------------------------------------------

// Fixed + removable drives with volume label and capacity. Devices without
// media report totalBytes=0 (the sidebar skips their capacity bar instead of
// erroring). SEM_FAILCRITICALERRORS suppresses the legacy insert-disc dialog.
export inline std::vector<DriveInfo> EnumerateDrives()
{
	std::vector<DriveInfo> out;
	const UINT             previousMode = SetErrorMode(SEM_FAILCRITICALERRORS);

	wchar_t     names[1024]{};
	const DWORD len = GetLogicalDriveStringsW(
		static_cast<DWORD>(std::size(names)),
		names);
	for (const wchar_t *root = names; root < names + len && *root; root += wcslen(root) +
	     1)
	{
		DriveInfo info{};
		info.rootPath = root;

		wchar_t volume[MAX_PATH]{};
		if (GetVolumeInformationW(
			root,
			volume,
			static_cast<DWORD>(std::size(volume)),
			nullptr,
			nullptr,
			nullptr,
			nullptr,
			0))
			info.label = volume;

		ULARGE_INTEGER freeBytes{}, totalBytes{};
		if (GetDiskFreeSpaceExW(root, nullptr, &totalBytes, &freeBytes))
		{
			info.totalBytes = totalBytes.QuadPart;
			info.freeBytes  = freeBytes.QuadPart;
		}
		out.push_back(std::move(info));
	}

	SetErrorMode(previousMode);
	return out;
}

// --- bookmark persistence -------------------------------------------------------------

inline std::wstring Utf8ToWideLocal(std::string_view utf8)
{
	if (utf8.empty()) return {};
	const int len = MultiByteToWideChar(
		CP_UTF8,
		0,
		utf8.data(),
		static_cast<int>(utf8.size()),
		nullptr,
		0);
	if (len <= 0) return {};
	std::wstring out(static_cast<size_t>(len), L'\0');
	MultiByteToWideChar(
		CP_UTF8,
		0,
		utf8.data(),
		static_cast<int>(utf8.size()),
		out.data(),
		len);
	return out;
}

inline std::string WideToUtf8Local(std::wstring_view wide)
{
	if (wide.empty()) return {};
	const int len = WideCharToMultiByte(
		CP_UTF8,
		0,
		wide.data(),
		static_cast<int>(wide.size()),
		nullptr,
		0,
		nullptr,
		nullptr);
	if (len <= 0) return {};
	std::string out(static_cast<size_t>(len), '\0');
	WideCharToMultiByte(
		CP_UTF8,
		0,
		wide.data(),
		static_cast<int>(wide.size()),
		out.data(),
		len,
		nullptr,
		nullptr);
	return out;
}

export inline std::wstring BookmarksConfigPath()
{
	wchar_t     local[32768]{};
	const DWORD n = GetEnvironmentVariableW(
		L"LOCALAPPDATA",
		local,
		static_cast<DWORD>(std::size(local)));
	if (!n || n >= std::size(local)) return {};
	return std::wstring(local) + L"\\Underway\\files_bookmarks.cfg";
}

export inline std::vector<BookmarkLine> LoadBookmarksFromDisk()
{
	const std::wstring path = BookmarksConfigPath();
	if (path.empty()) return {};
	std::ifstream in(path, std::ios::binary);
	if (!in) return {};
	const std::string bytes(
		(std::istreambuf_iterator<char>(in)),
		std::istreambuf_iterator<char>());
	return ParseBookmarksConfig(Utf8ToWideLocal(bytes));
}

// Atomic rewrite: a sibling .tmp file swaps in with REPLACE_EXISTING so a
// crash mid-write can never leave a half-written bookmark list behind.
export inline bool SaveBookmarksToDisk(const std::vector<BookmarkLine> &lines)
{
	const std::wstring path = BookmarksConfigPath();
	if (path.empty()) return false;
	const std::wstring tmp = path + L".tmp";

	// The config directory may not exist yet on a fresh profile.
	wchar_t dirBuf[32768]{};
	wcscpy_s(dirBuf, path.c_str());
	if (wchar_t *slash = wcsrchr(dirBuf, L'\\'))
	{
		*slash = L'\0';
		CreateDirectoryW(dirBuf, nullptr); // best-effort; failure surfaces below
	}

	{
		std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
		if (!out) return false;
		const std::string bytes = WideToUtf8Local(SerializeBookmarksConfig(lines));
		out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
		out.flush();
		if (!out)
		{
			out.close();
			DeleteFileW(tmp.c_str());
			return false;
		}
	}
	if (!MoveFileExW(
		tmp.c_str(),
		path.c_str(),
		MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
	{
		DeleteFileW(tmp.c_str());
		return false;
	}
	return true;
}

// --- path completion + clipboard ---------------------------------------------------------

// Thin pass-through over shell.file_search's synchronous directory scan;
// exists so main.cpp never wires the search primitives itself.
export inline std::vector<FileSearchEntry> QueryPathCompletions(
	std::wstring_view rawInput,
	size_t            maxResults = 6)
{
	if (!IsPathQuery(rawInput)) return {};
	return QueryPathDirectory(rawInput, maxResults);
}

export inline bool CopyTextToClipboard(HWND hwnd, std::wstring_view text)
{
	if (!OpenClipboard(hwnd)) return false;
	bool ok = false;
	if (EmptyClipboard())
	{
		const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
		if (HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes))
		{
			if (void *ptr = GlobalLock(mem))
			{
				memcpy(ptr, text.data(), bytes - sizeof(wchar_t));
				static_cast<wchar_t *>(ptr)[text.size()] = L'\0';
				GlobalUnlock(mem);
				ok = SetClipboardData(CF_UNICODETEXT, mem) != nullptr;
			}
			if (!ok) GlobalFree(mem);
		}
	}
	CloseClipboard();
	return ok;
}
