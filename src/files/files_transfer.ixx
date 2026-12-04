module;
#include <Windows.h>
#include <ShlObj.h>
#include <shellapi.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cwchar>
#include <cwctype>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

export module files.transfer;
import files.transfer_model;

// ---------------------------------------------------------------------------
// files.transfer — the Win32 transfer engine for UnderwayFiles (M2).
//
// One FIFO scheduler thread runs tasks strictly in enqueue order; inside a
// copy/move task, files < 4 MiB fan out over a 4-thread pool while the
// scheduler itself streams the large ones through a reused 4 MiB buffer.
// Nothing here ever touches the UI thread: progress arrives through
// WM_APP_FILES_TRANSFER_UPDATE (~20 Hz throttled) and directory mutations
// through WM_APP_FILES_MUTATED. Deletion rides IFileOperation with the
// fully-silent flags — no system dialog, ever.
// ---------------------------------------------------------------------------

// Posted when any task's snapshot visibly changes (progress/state/conflict).
export inline constexpr UINT WM_APP_FILES_TRANSFER_UPDATE = WM_APP + 41;
// Posted when a task finished mutating directories; mutated parents ride in
// the manager's deduplicated set (TakeMutatedDirectories).
export inline constexpr UINT WM_APP_FILES_MUTATED         = WM_APP + 42;

// --- clipboard interop (CF_HDROP + Preferred DropEffect) ------------------------

// Lightweight probe: is the clipboard currently carrying a file list?
// Never opens the clipboard — reading the payload is Ctrl+V-time work.
export inline bool ClipboardHasFiles()
{
	return IsClipboardFormatAvailable(CF_HDROP) != FALSE;
}

// Writes a file list as CF_HDROP (double-null-terminated UTF-16 inside one
// contiguous DROPFILES allocation) plus the Preferred DropEffect hint that
// tells paste targets whether this is a copy or a cut.
export inline bool WriteFilesToClipboard(
	HWND                             hwnd,
	const std::vector<std::wstring> &paths,
	bool                             isCut)
{
	if (paths.empty()) return false;
	if (!OpenClipboard(hwnd)) return false;
	bool ok = false;
	if (EmptyClipboard())
	{
		size_t chars = 1; // final double-null terminator
		for (const auto &path: paths)
			chars += path.size() + 1;
		const size_t bytes = sizeof(DROPFILES) + chars * sizeof(wchar_t);
		if (HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes))
		{
			if (void *raw = GlobalLock(mem))
			{
				auto *drop      = static_cast<DROPFILES *>(raw);
				drop->pFiles    = sizeof(DROPFILES);
				drop->pt        = POINT{0, 0};
				drop->fNC       = FALSE;
				drop->fWide     = TRUE;
				wchar_t *cursor = reinterpret_cast<wchar_t *>(
					reinterpret_cast<char *>(raw) + sizeof(DROPFILES));
				for (const auto &path: paths)
				{
					memcpy(cursor, path.data(), path.size() * sizeof(wchar_t));
					cursor    += path.size();
					*cursor++ = L'\0';
				}
				*cursor = L'\0';
				GlobalUnlock(mem);
				ok = SetClipboardData(CF_HDROP, mem) != nullptr;
				// Ownership transferred to the system on success — never
				// GlobalFree a live clipboard allocation.
			}
			if (!ok) GlobalFree(mem);
		}
		if (ok && isCut)
		{
			const UINT fmt = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
			if (HGLOBAL effect = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD)))
			{
				if (void *ptr = GlobalLock(effect))
				{
					*static_cast<DWORD *>(ptr) = DROPEFFECT_MOVE;
					GlobalUnlock(ptr);
					if (!SetClipboardData(fmt, effect))
						GlobalFree(effect);
				}
				else
				{
					GlobalFree(effect);
				}
			}
		}
	}
	CloseClipboard();
	return ok;
}

// Reads CF_HDROP back into paths; outIsCut reflects the Preferred DropEffect
// hint (absent hint = copy). False when the clipboard holds no file list.
export inline bool ReadFilesFromClipboard(
	HWND                       hwnd,
	std::vector<std::wstring> &outPaths,
	bool &                     outIsCut)
{
	outPaths.clear();
	outIsCut = false;
	if (!IsClipboardFormatAvailable(CF_HDROP)) return false;
	if (!OpenClipboard(hwnd)) return false;
	bool ok = false;
	if (HGLOBAL mem = GetClipboardData(CF_HDROP))
	{
		if (HDROP drop = static_cast<HDROP>(GlobalLock(mem)))
		{
			const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
			for (UINT i = 0; i < count; ++i)
			{
				const UINT   len = DragQueryFileW(drop, i, nullptr, 0);
				std::wstring path(len, L'\0');
				DragQueryFileW(drop, i, path.data(), len + 1);
				if (!path.empty()) outPaths.push_back(std::move(path));
			}
			GlobalUnlock(mem);
			ok = !outPaths.empty();
		}
	}
	if (ok)
	{
		const UINT fmt = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
		if (HGLOBAL effect = GetClipboardData(fmt))
		{
			if (void *ptr = GlobalLock(effect))
			{
				outIsCut = (*static_cast<DWORD *>(ptr) & DROPEFFECT_MOVE) != 0;
				GlobalUnlock(effect);
			}
		}
	}
	CloseClipboard();
	return ok;
}

// --- small synchronous filesystem operations ---------------------------------------

inline std::wstring Win32ErrorText(DWORD error)
{
	wchar_t *   buffer = nullptr;
	const DWORD len    = FormatMessageW(
		FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
		FORMAT_MESSAGE_IGNORE_INSERTS,
		nullptr,
		error,
		MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
		reinterpret_cast<LPWSTR>(&buffer),
		0,
		nullptr);
	std::wstring text;
	if (len && buffer)
	{
		text.assign(buffer, len);
		LocalFree(buffer);
		while (!text.empty() && (text.back() == L'\r' || text.back() == L'\n' || text.
			back() == L' '))
			text.pop_back();
	}
	if (text.empty()) text = L"Operation failed";
	return text;
}

inline std::wstring JoinPath(std::wstring_view dir, std::wstring_view leaf)
{
	std::wstring out(dir);
	while (out.size() > 1 && out.back() == L'\\') out.pop_back();
	out += L'\\';
	out += leaf;
	return out;
}

inline std::wstring_view LeafName(std::wstring_view path)
{
	const size_t sep = path.find_last_of(L"\\/");
	return sep == std::wstring_view::npos ? path : path.substr(sep + 1);
}

// TransferParentDirRef is the module-local parent helper mirroring
// files.model's pure version — transfer cannot import the navigation layer.
inline std::wstring TransferParentDirRef(std::wstring_view path)
{
	std::wstring p(path);
	for (auto &ch: p)
		if (ch == L'/') ch = L'\\';
	while (p.size() > 1 && p.back() == L'\\') p.pop_back();
	if (p.size() <= 2) return {};
	if (p.size() >= 2 && p[0] == L'\\' && p[1] == L'\\')
	{
		const size_t serverEnd = p.find(L'\\', 2);
		if (serverEnd == std::wstring::npos) return {};
		if (p.find(L'\\', serverEnd + 1) == std::wstring::npos) return {};
	}
	const size_t sep = p.find_last_of(L'\\');
	if (sep == std::wstring::npos || sep == 0) return {};
	const size_t cut = (sep == 2 && p[1] == L':') ? 3 : sep;
	return p.substr(0, cut);
}

// Same-folder rename through MoveFileExW. outNewPath receives the full path
// of the renamed item on success.
export inline bool RenameItemOnDisk(
	std::wstring_view oldFullPath,
	std::wstring_view newName,
	std::wstring &    outNewPath,
	std::wstring &    outError)
{
	outError.clear();
	outNewPath.clear();
	const std::wstring parent = TransferParentDirRef(oldFullPath);
	if (parent.empty())
	{
		outError = L"Cannot rename a drive root";
		return false;
	}
	const std::wstring target = JoinPath(parent, newName);
	if (!MoveFileExW(std::wstring(oldFullPath).c_str(), target.c_str(), 0))
	{
		outError = Win32ErrorText(GetLastError());
		return false;
	}
	outNewPath = target;
	return true;
}

// Creates "New Folder" (or the first free "New Folder (n)") inside parentDir.
export inline bool CreateNewFolderOnDisk(
	std::wstring_view parentDir,
	std::wstring &    outNewPath,
	std::wstring &    outError)
{
	outError.clear();
	outNewPath.clear();
	const std::wstring parent(parentDir);
	auto               exists = [&](std::wstring_view name)
	{
		const std::wstring probe = JoinPath(parent, name);
		return GetFileAttributesW(probe.c_str()) != INVALID_FILE_ATTRIBUTES;
	};
	const std::wstring name   = GenerateUniqueName(L"New Folder", true, exists);
	const std::wstring target = JoinPath(parent, name);
	if (!CreateDirectoryW(target.c_str(), nullptr))
	{
		outError = Win32ErrorText(GetLastError());
		return false;
	}
	outNewPath = target;
	return true;
}

// --- the transfer queue ----------------------------------------------------------------

namespace transfer_detail
{
	constexpr uint64_t kSmallFileBytes = 4ull * 1024 * 1024;
	constexpr size_t   kCopyBufferSize = 4u * 1024 * 1024;
	constexpr int      kWorkerCount    = 4;

	// GUID literals verified against the 10.0.26100 SDK (shobjidl.h /
	// shlguid.h). Anonymous-namespace constexpr because INITGUID breaks
	// under clang modules (the file_search.ixx precedent).
	constexpr GUID kClsIdFileOperation = {
		0x3ad05575,
		0x8857,
		0x4850,
		{0x92, 0x77, 0x11, 0xb8, 0x5b, 0xdb, 0x8e, 0x09}
	};
	constexpr GUID kIidIFileOperation = {
		0x947aab5f,
		0x0a5c,
		0x4c13,
		{0xb4, 0xd6, 0x4b, 0xf7, 0x83, 0x6f, 0xc9, 0xf8}
	};

	struct ScanEntry
	{
		std::wstring relPath; // path relative to the top-level source root
		uint64_t     size{0};
		bool         isDirectory{false};
	};

	struct ScanRoot
	{
		std::wstring sourcePath; // the top-level item the user selected
		std::wstring destLeaf; // destination leaf name (after conflict resolution)
		std::vector<ScanEntry> entries; // recursive contents (dirs included)
	};

	struct CopyJob
	{
		std::wstring src;
		std::wstring dst;
		uint64_t     size{0};
	};

	struct ConflictState
	{
		std::mutex              mutex;
		std::condition_variable cv;
		bool                    waiting{false};
		bool                    pending{false}; // the engine is parked awaiting an answer
		ConflictChoice          answer{ConflictChoice::Ask};
		std::wstring            targetLeaf; // the conflicting destination leaf name
	};

	struct Task
	{
		uint64_t                  id{0};
		TransferKind              kind{TransferKind::Copy};
		std::vector<std::wstring> sources;
		std::wstring              destDir;

		// UI-written control surface. Atomic so the scheduler never waits on
		// the snapshot mutex while the UI pokes control flags.
		std::atomic<int>            ctrlState{static_cast<int>(TransferStatus::Queued)};
		std::atomic<bool>           cancelRequested{false};
		std::atomic<bool>           pauseRequested{false};
		std::atomic<ConflictChoice> policy{ConflictChoice::Ask}; // apply-to-all memory

		// Engine-written live counters (atomic — read by SnapshotTasks).
		std::atomic<uint64_t> totalBytes{0};
		std::atomic<uint64_t> doneBytes{0};
		std::atomic<uint32_t> totalItems{0};
		std::atomic<uint32_t> doneItems{0};

		ConflictState conflict;

		// Mutex-guarded text state: headline cached at enqueue, terminal
		// error string. Never hot — copying never touches it.
		mutable std::mutex textMutex;
		std::wstring       headline;
		std::wstring       errorText;
		bool               failedItems{false};

		// Rate estimation. Workers race the scheduler for samples, so the
		// tracker only runs inside textMutex and the 50 ms throttle is an
		// atomic CAS — exactly one thread owns each sample window.
		SpeedTracker         speed;
		double               bytesPerSec{0.0};
		std::atomic<int64_t> lastSampleNanos{0};
	};

	// --- the delete progress sink ------------------------------------------------
	// COM object identity must not leak into the module interface. The callback
	// thread is NOT guaranteed to be the scheduler thread, so the sink only
	// touches atomics and the pause/cancel control surface — never text state.
	struct DeleteSink : public IFileOperationProgressSink
	{
		explicit DeleteSink(Task &task, HWND notifyHwnd) : task_(task)
		                                                 , notifyHwnd_(notifyHwnd)
		{}

		STDMETHODIMP QueryInterface(REFIID riid, void **out) override
		{
			if (!out) return E_POINTER;
			if (riid == IID_IUnknown || riid == IID_IFileOperationProgressSink)
			{
				*out = static_cast<IFileOperationProgressSink *>(this);
				AddRef();
				return S_OK;
			}
			*out = nullptr;
			return E_NOINTERFACE;
		}

		STDMETHODIMP_ (ULONG) AddRef() override
		{
			return ++refcount_;
		}

		STDMETHODIMP_ (ULONG) Release() override
		{
			const ULONG remaining = --refcount_;
			if (remaining == 0) delete this;
			return remaining;
		}

		// IFileOperationProgressSink — the no-op majority.
		STDMETHODIMP StartOperations() override
		{
			return S_OK;
		}

		STDMETHODIMP FinishOperations(HRESULT) override
		{
			return S_OK;
		}

		STDMETHODIMP PreRenameItem(DWORD, IShellItem *, LPCWSTR) override
		{
			return S_OK;
		}

		STDMETHODIMP PostRenameItem(
			DWORD,
			IShellItem *,
			LPCWSTR,
			HRESULT,
			IShellItem *) override
		{
			return S_OK;
		}

		STDMETHODIMP PreMoveItem(DWORD, IShellItem *, IShellItem *, LPCWSTR) override
		{
			return S_OK;
		}

		STDMETHODIMP PostMoveItem(
			DWORD,
			IShellItem *,
			IShellItem *,
			LPCWSTR,
			HRESULT,
			IShellItem *) override
		{
			return S_OK;
		}

		STDMETHODIMP PreCopyItem(DWORD, IShellItem *, IShellItem *, LPCWSTR) override
		{
			return S_OK;
		}

		STDMETHODIMP PostCopyItem(
			DWORD,
			IShellItem *,
			IShellItem *,
			LPCWSTR,
			HRESULT,
			IShellItem *) override
		{
			return S_OK;
		}

		STDMETHODIMP PreNewItem(DWORD, IShellItem *, LPCWSTR) override
		{
			return S_OK;
		}

		STDMETHODIMP PostNewItem(
			DWORD,
			IShellItem *,
			LPCWSTR,
			LPCWSTR,
			DWORD,
			HRESULT,
			IShellItem *) override
		{
			return S_OK;
		}

		STDMETHODIMP PreDeleteItem(DWORD, IShellItem *) override
		{
			// Pause is a boundary wait: the engine holds inside the callback
			// (never burning CPU) until the user resumes or cancels.
			while (task_.pauseRequested.load() && !task_.cancelRequested.load())
				Sleep(1);
			return task_.cancelRequested.load() ? E_ABORT : S_OK;
		}

		STDMETHODIMP PostDeleteItem(DWORD, IShellItem *, HRESULT, IShellItem *) override
		{
			task_.doneItems.fetch_add(1);
			return S_OK;
		}

		STDMETHODIMP UpdateProgress(UINT workTotal, UINT workSoFar) override
		{
			// IFileOperation reports abstract "work units", not bytes — scale
			// the fraction onto the scanned byte total for a believable bar.
			if (workTotal > 0)
			{
				const double fraction = static_cast<double>(workSoFar) / static_cast<
					double>(workTotal);
				const uint64_t total = task_.totalBytes.load();
				task_.doneBytes.store(
					static_cast<uint64_t>(fraction * static_cast<double>(total)));
			}
			while (task_.pauseRequested.load() && !task_.cancelRequested.load())
				Sleep(1);
			if (task_.cancelRequested.load())
			{
				aborted_ = true;
				return E_ABORT;
			}
			// The scheduler thread is blocked inside PerformOperations, so the
			// sink posts progress itself — throttled by the shared sample clock.
			const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count();
			int64_t prev = task_.lastSampleNanos.load(std::memory_order_relaxed);
			if (now - prev >= 50000000 &&
				task_.lastSampleNanos.compare_exchange_strong(
					prev,
					now,
					std::memory_order_relaxed))
			{
				{
					std::lock_guard textLock(task_.textMutex);
					task_.speed.AddSample(
						task_.doneBytes.load(),
						static_cast<double>(now) * 1e-9);
					task_.bytesPerSec = task_.speed.SmoothedBytesPerSec();
				}
				if (notifyHwnd_)
					PostMessageW(notifyHwnd_, WM_APP_FILES_TRANSFER_UPDATE, 0, 0);
			}
			return S_OK;
		}

		STDMETHODIMP ResetTimer() override
		{
			return S_OK;
		}

		STDMETHODIMP PauseTimer() override
		{
			return S_OK;
		}

		STDMETHODIMP ResumeTimer() override
		{
			return S_OK;
		}

		bool Aborted() const
		{
			return aborted_;
		}

	private:
		Task &             task_;
		HWND               notifyHwnd_{nullptr};
		std::atomic<ULONG> refcount_{1};
		bool               aborted_{false};
	};
}

export class TransferManager
{
public:
	TransferManager() = default;

	TransferManager(const TransferManager &) = delete;

	TransferManager &operator=(const TransferManager &) = delete;

	~TransferManager()
	{
		CancelAllAndStop();
	}

	void Start(HWND notifyHwnd)
	{
		std::lock_guard lock(mutex_);
		notifyHwnd_ = notifyHwnd;
		if (!scheduler_.joinable())
		{
			stopping_  = false;
			scheduler_ = std::thread(&TransferManager::SchedulerMain, this);
		}
	}

	// Idempotent: safe to call from both WM_CLOSE confirm and WM_DESTROY.
	void CancelAllAndStop()
	{
		{
			std::lock_guard lock(mutex_);
			stopping_ = true;
			for (auto &task: tasks_)
			{
				task->cancelRequested.store(true);
				task->pauseRequested.store(false);
				std::lock_guard conflictLock(task->conflict.mutex);
				if (task->conflict.pending)
				{
					task->conflict.pending = false;
					task->conflict.answer  = ConflictChoice::Skip;
					task->conflict.cv.notify_all();
				}
			}
		}
		cv_.notify_all();
		if (scheduler_.joinable()) scheduler_.join();
	}

	uint64_t EnqueueCopy(std::vector<std::wstring> sources, std::wstring destDir)
	{
		return Enqueue(TransferKind::Copy, std::move(sources), std::move(destDir));
	}

	uint64_t EnqueueMove(std::vector<std::wstring> sources, std::wstring destDir)
	{
		return Enqueue(TransferKind::Move, std::move(sources), std::move(destDir));
	}

	uint64_t EnqueueTrash(std::vector<std::wstring> sources)
	{
		return Enqueue(TransferKind::Trash, std::move(sources), {});
	}

	uint64_t EnqueuePermanentDelete(std::vector<std::wstring> sources)
	{
		return Enqueue(TransferKind::PermanentDelete, std::move(sources), {});
	}

	void TogglePause(uint64_t taskId)
	{
		std::lock_guard lock(mutex_);
		if (Task *task = FindLocked(taskId))
		{
			const int state = task->ctrlState.load();
			if (state == static_cast<int>(TransferStatus::Running) ||
				state == static_cast<int>(TransferStatus::Scanning))
			{
				task->pauseRequested.store(true);
				task->ctrlState.store(static_cast<int>(TransferStatus::Paused));
			}
			else if (state == static_cast<int>(TransferStatus::Paused))
			{
				task->pauseRequested.store(false);
				task->ctrlState.store(static_cast<int>(TransferStatus::Running));
			}
		}
		NotifyUpdate();
	}

	void CancelTask(uint64_t taskId)
	{
		std::lock_guard lock(mutex_);
		if (Task *task = FindLocked(taskId))
		{
			task->cancelRequested.store(true);
			task->pauseRequested.store(false);
			std::lock_guard conflictLock(task->conflict.mutex);
			if (task->conflict.pending)
			{
				task->conflict.pending = false;
				task->conflict.answer  = ConflictChoice::Skip;
				task->conflict.cv.notify_all();
			}
		}
		cv_.notify_all(); // a Queued head-of-line task must re-evaluate
		NotifyUpdate();
	}

	void ResolveConflict(uint64_t taskId, ConflictChoice choice, bool applyToAll)
	{
		std::lock_guard lock(mutex_);
		if (Task *task = FindLocked(taskId))
		{
			if (applyToAll) task->policy.store(choice);
			std::lock_guard conflictLock(task->conflict.mutex);
			task->conflict.answer  = choice;
			task->conflict.pending = false;
			task->conflict.cv.notify_all();
		}
		NotifyUpdate();
	}

	void DismissTask(uint64_t taskId)
	{
		std::lock_guard lock(mutex_);
		for (auto it = tasks_.begin(); it != tasks_.end(); ++it)
		{
			if ((*it)->id != taskId) continue;
			const int state = (*it)->ctrlState.load();
			// Only terminal-state tasks may leave the list — dismissing a
			// running copy would orphan its progress reporting.
			if (state == static_cast<int>(TransferStatus::Completed) ||
				state == static_cast<int>(TransferStatus::Canceled) ||
				state == static_cast<int>(TransferStatus::Failed))
				tasks_.erase(it);
			break;
		}
		NotifyUpdate();
	}

	std::vector<TransferTaskSnapshot> SnapshotTasks() const
	{
		std::lock_guard                   lock(mutex_);
		std::vector<TransferTaskSnapshot> out;
		out.reserve(tasks_.size());
		for (const auto &task: tasks_)
		{
			TransferTaskSnapshot snap{};
			snap.id             = task->id;
			snap.kind           = task->kind;
			snap.status         = static_cast<TransferStatus>(task->ctrlState.load());
			snap.destinationDir = task->destDir;
			snap.totalBytes     = task->totalBytes.load();
			snap.doneBytes      = task->doneBytes.load();
			snap.totalItems     = task->totalItems.load();
			snap.doneItems      = task->doneItems.load();
			{
				std::lock_guard textLock(task->textMutex);
				snap.headline    = task->headline;
				snap.errorText   = task->errorText;
				snap.bytesPerSec = task->bytesPerSec;
			}
			if (snap.status == TransferStatus::WaitingConflict)
			{
				std::lock_guard conflictLock(task->conflict.mutex);
				snap.hasConflict        = true;
				snap.conflictTargetName = task->conflict.targetLeaf;
			}
			out.push_back(std::move(snap));
		}
		return out;
	}

	// Drains the deduplicated set of directories whose contents changed
	// (destination dirs, source parents, deletion parents).
	std::vector<std::wstring> TakeMutatedDirectories()
	{
		std::lock_guard           lock(mutatedMutex_);
		std::vector<std::wstring> out(mutated_.begin(), mutated_.end());
		mutated_.clear();
		return out;
	}

	bool HasActiveWork() const
	{
		std::lock_guard lock(mutex_);
		for (const auto &task: tasks_)
		{
			switch (static_cast<TransferStatus>(task->ctrlState.load()))
			{
				case TransferStatus::Queued:
				case TransferStatus::Scanning:
				case TransferStatus::Running:
				case TransferStatus::Paused:
				case TransferStatus::WaitingConflict:
					return true;
				default:
					break;
			}
		}
		return false;
	}

private:
	using Task      = transfer_detail::Task;
	using ScanRoot  = transfer_detail::ScanRoot;
	using ScanEntry = transfer_detail::ScanEntry;
	using CopyJob   = transfer_detail::CopyJob;

	static constexpr uint64_t kSmallFileBytes = transfer_detail::kSmallFileBytes;
	static constexpr size_t   kCopyBufferSize = transfer_detail::kCopyBufferSize;
	static constexpr int      kWorkerCount    = transfer_detail::kWorkerCount;

	// --- enqueue path ---------------------------------------------------------

	// Drops sources that are already inside the destination (self-paste no-ops
	// for move) or that ARE the destination/an ancestor of it (copying a
	// directory into itself would recurse without end).
	static std::vector<std::wstring> FilterSources(
		TransferKind                     kind,
		const std::vector<std::wstring> &sources,
		const std::wstring &             destDir)
	{
		std::vector<std::wstring> out;
		for (const auto &src: sources)
		{
			if (kind == TransferKind::Copy || kind == TransferKind::Move)
			{
				if (IsSameOrDescendantPath(src, destDir))
					continue; // into itself — always refuse
				if (IsSameParentDirectory(src, destDir) && kind == TransferKind::Move)
					continue; // moving onto its own folder: a true no-op
			}
			out.push_back(src);
		}
		return out;
	}

	uint64_t Enqueue(
		TransferKind              kind,
		std::vector<std::wstring> sources,
		std::wstring              destDir)
	{
		sources = FilterSources(kind, sources, destDir);
		if (sources.empty()) return 0;

		auto task     = std::make_shared<Task>();
		task->kind    = kind;
		task->sources = std::move(sources);
		task->destDir = std::move(destDir);
		{
			std::wstring    leafName(LeafName(task->sources.front()));
			std::lock_guard textLock(task->textMutex);
			task->headline = FormatTransferHeadline(kind, task->sources.size(), leafName);
		}

		std::lock_guard lock(mutex_);
		task->id = nextId_++;
		tasks_.push_back(task);
		cv_.notify_one();
		NotifyUpdate();
		return task->id;
	}

	Task *FindLocked(uint64_t id)
	{
		for (auto &task: tasks_)
			if (task->id == id) return task.get();
		return nullptr;
	}

	void NotifyUpdate()
	{
		// Best-effort wake — a destroyed window just swallows the message.
		if (notifyHwnd_)
			PostMessageW(notifyHwnd_, WM_APP_FILES_TRANSFER_UPDATE, 0, 0);
	}

	void NotifyMutated()
	{
		if (notifyHwnd_)
			PostMessageW(notifyHwnd_, WM_APP_FILES_MUTATED, 0, 0);
	}

	void RecordMutation(const std::wstring &dir)
	{
		if (dir.empty()) return;
		std::lock_guard lock(mutatedMutex_);
		mutated_.insert(dir);
	}

	// --- pause / cancellation plumbing -----------------------------------------

	// Block-at-a-copy-boundary pause: spin on a coarse sleep until the pause
	// lifts or cancellation arrives. True means "abort the current operation".
	static bool AbortIfNeeded(Task &task)
	{
		while (task.pauseRequested.load() && !task.cancelRequested.load())
			Sleep(1);
		return task.cancelRequested.load();
	}

	// Conflict choreography: same-parent collisions auto-rename silently;
	// everything else parks the copying thread on the task-local condition
	// variable while the UI decides. `applyToAll` memories bypass the wait.
	// Returns the resolution AND rewrites dstLeaf when KeepBoth wins.
	ConflictChoice ResolveCollision(
		Task &            task,
		std::wstring_view parentDir,
		std::wstring_view leafName,
		bool              isDirectory,
		std::wstring &    dstLeaf)
	{
		const ConflictChoice memorized = task.policy.load();
		if (memorized != ConflictChoice::Ask) return memorized;

		{
			std::lock_guard conflictLock(task.conflict.mutex);
			task.conflict.targetLeaf = leafName;
			task.conflict.pending    = true;
		}
		task.ctrlState.store(static_cast<int>(TransferStatus::WaitingConflict));
		NotifyUpdate();

		ConflictChoice answer = ConflictChoice::Skip;
		{
			std::unique_lock conflictLock(task.conflict.mutex);
			task.conflict.cv.wait(
				conflictLock,
				[&]
				{
					return !task.conflict.pending;
				});
			answer = task.conflict.answer;
		}

		// Back to work (unless cancellation already took the task down).
		if (!task.cancelRequested.load())
			task.ctrlState.store(static_cast<int>(TransferStatus::Running));
		NotifyUpdate();

		if (answer == ConflictChoice::KeepBoth)
		{
			const std::wstring parent(parentDir);
			auto               exists = [&](std::wstring_view candidate)
			{
				return GetFileAttributesW(JoinPath(parent, candidate).c_str()) !=
						INVALID_FILE_ATTRIBUTES;
			};
			dstLeaf = GenerateUniqueName(leafName, isDirectory, exists);
		}
		return answer;
	}

	// --- scanning ---------------------------------------------------------------

	// Recursive enumeration of one top-level source into flat relative entries.
	// Directories emit their own row so empty trees survive the copy.
	void ScanTree(
		const std::wstring &    root,
		const std::wstring &    relBase,
		std::vector<ScanEntry> &out,
		Task &                  task)
	{
		std::wstring pattern = root;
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
		if (h == INVALID_HANDLE_VALUE) return;
		do
		{
			if (wcscmp(data.cFileName, L".") == 0 || wcscmp(data.cFileName, L"..") == 0)
				continue;
			if (AbortIfNeeded(task))
			{
				FindClose(h);
				return;
			}

			ScanEntry entry{};
			entry.relPath = relBase.empty()
				                ? data.cFileName
				                : relBase + L"\\" + data.cFileName;
			entry.size = (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.
					nFileSizeLow;
			entry.isDirectory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
			out.push_back(entry);
			task.totalBytes.fetch_add(entry.isDirectory ? 0 : entry.size);
			task.totalItems.fetch_add(1);

			if (entry.isDirectory)
				ScanTree(root + L"\\" + data.cFileName, entry.relPath, out, task);
		} while (FindNextFileW(h, &data));
		FindClose(h);
	}

	// Scanning phase for copy/move: expands every top-level source, resolves
	// the TOP-LEVEL destination leaf (same-parent silent rename or conflict),
	// and accumulates totals. False = the task died during the scan.
	bool ScanCopyTask(Task &task, std::vector<ScanRoot> &roots)
	{
		for (const auto &src: task.sources)
		{
			if (AbortIfNeeded(task)) return false;

			const DWORD attrs = GetFileAttributesW(src.c_str());
			if (attrs == INVALID_FILE_ATTRIBUTES)
			{
				std::lock_guard textLock(task.textMutex);
				task.failedItems = true;
				continue;
			}
			const bool isDir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;

			std::wstring       dstLeaf(LeafName(src));
			const std::wstring desiredTarget = JoinPath(task.destDir, dstLeaf);
			if (GetFileAttributesW(desiredTarget.c_str()) != INVALID_FILE_ATTRIBUTES)
			{
				if (IsSameParentDirectory(src, task.destDir))
				{
					// Same-folder self-paste: silent "foo (1).txt", no UI.
					const std::wstring parent(task.destDir);
					auto               exists = [&](std::wstring_view candidate)
					{
						return GetFileAttributesW(JoinPath(parent, candidate).c_str()) !=
								INVALID_FILE_ATTRIBUTES;
					};
					dstLeaf = GenerateUniqueName(dstLeaf, isDir, exists);
				}
				else
				{
					const ConflictChoice choice = ResolveCollision(
						task,
						task.destDir,
						dstLeaf,
						isDir,
						dstLeaf);
					if (choice == ConflictChoice::Skip)
					{
						if (task.cancelRequested.load()) return false;
						continue;
					}
					if (choice == ConflictChoice::Overwrite)
					{
						// The overwrite deletes the collision wholesale before
						// the first write — partial trees never merge silently.
						DeleteTreeRecursive(JoinPath(task.destDir, dstLeaf));
					}
					// KeepBoth: dstLeaf was rewritten inside ResolveCollision.
				}
			}

			ScanRoot root{};
			root.sourcePath = src;
			root.destLeaf   = dstLeaf;
			if (isDir)
			{
				// The directory itself is a unit for empty-tree preservation.
				root.entries.push_back({{}, 0, true});
				ScanTree(src, {}, root.entries, task);
			}
			else
			{
				root.entries.push_back(
					{
						{},
						attrs & FILE_ATTRIBUTE_DIRECTORY
							? 0
							: (static_cast<uint64_t>([&]
							{
								WIN32_FILE_ATTRIBUTE_DATA info{};
								if (GetFileAttributesExW(
									src.c_str(),
									GetFileExInfoStandard,
									&info))
									return (static_cast<uint64_t>(info.nFileSizeHigh) <<
										32) | info.nFileSizeLow;
								return uint64_t{0};
							}())),
						false
					});
				task.totalBytes.fetch_add(root.entries.back().size);
				task.totalItems.fetch_add(1);
			}
			roots.push_back(std::move(root));
		}
		return !task.cancelRequested.load();
	}

	// Deletes a file or a whole tree without the shell — used only for the
	// overwrite-collision pre-clean, never user-visible deletion.
	static void DeleteTreeRecursive(const std::wstring &path)
	{
		const DWORD attrs = GetFileAttributesW(path.c_str());
		if (attrs == INVALID_FILE_ATTRIBUTES) return;
		if (!(attrs & FILE_ATTRIBUTE_DIRECTORY))
		{
			DeleteFileW(path.c_str());
			return;
		}
		std::wstring     pattern = path + L"\\*";
		WIN32_FIND_DATAW data{};
		if (HANDLE h = FindFirstFileW(pattern.c_str(), &data); h != INVALID_HANDLE_VALUE)
		{
			do
			{
				if (wcscmp(data.cFileName, L".") == 0 || wcscmp(data.cFileName, L"..") ==
					0) continue;
				DeleteTreeRecursive(path + L"\\" + data.cFileName);
			} while (FindNextFileW(h, &data));
			FindClose(h);
		}
		RemoveDirectoryW(path.c_str());
	}

	// --- copy engine ---------------------------------------------------------------

	// One file, streamed through the shared 4 MiB buffer with block-level
	// pause/cancel checks. Returns false on cancellation; write failures mark
	// the task as partially failed and also return false-ish via `hardError`.
	bool CopyOneFile(
		Task &              task,
		const std::wstring &src,
		const std::wstring &dst,
		char *              buffer,
		bool &              hardError)
	{
		hardError = false;
		if (AbortIfNeeded(task)) return false;

		// Nested collisions (pre-existing files inside a merged directory
		// tree) go through the same conflict pipeline as top-level ones.
		std::wstring finalDst = dst;
		if (GetFileAttributesW(dst.c_str()) != INVALID_FILE_ATTRIBUTES)
		{
			const std::wstring   parent = TransferParentDirRef(dst);
			std::wstring         leaf(LeafName(dst));
			std::wstring         rewritten = leaf;
			const ConflictChoice choice    = ResolveCollision(
				task,
				parent,
				leaf,
				false,
				rewritten);
			if (choice == ConflictChoice::Skip)
			{
				task.doneItems.fetch_add(1);
				return true;
			}
			if (choice == ConflictChoice::KeepBoth)
				finalDst = JoinPath(parent, rewritten);
			else if (choice == ConflictChoice::Overwrite)
				DeleteFileW(dst.c_str());
		}

		HANDLE hSrc = CreateFileW(
			src.c_str(),
			GENERIC_READ,
			FILE_SHARE_READ | FILE_SHARE_WRITE,
			nullptr,
			OPEN_EXISTING,
			FILE_FLAG_SEQUENTIAL_SCAN,
			nullptr);
		if (hSrc == INVALID_HANDLE_VALUE)
		{
			hardError = true;
			return false;
		}

		// Ensure the parent directory of the destination exists (workers share
		// this call for nested trees — ERROR_ALREADY_EXISTS is success here).
		{
			const std::wstring parent = TransferParentDirRef(finalDst);
			if (!parent.empty()) CreateDirectoryTree(parent);
		}

		HANDLE hDst = CreateFileW(
			finalDst.c_str(),
			GENERIC_WRITE,
			0,
			nullptr,
			CREATE_ALWAYS,
			FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
			nullptr);
		if (hDst == INVALID_HANDLE_VALUE)
		{
			CloseHandle(hSrc);
			hardError = true;
			return false;
		}

		// Preallocate the full extent up-front: NTFS writes the valid region
		// contiguously instead of growing the file fragment by fragment.
		// A failure (FAT32 beyond 4 GiB, tight quota) is harmless — the copy
		// simply proceeds as a plain stream.
		LARGE_INTEGER endOfFile{};
		if (GetFileSizeEx(hSrc, &endOfFile) && endOfFile.QuadPart > 0)
		{
			LARGE_INTEGER zero{};
			SetFilePointerEx(hDst, zero, nullptr, FILE_BEGIN);
			LARGE_INTEGER length{};
			length.QuadPart = endOfFile.QuadPart;
			SetFilePointerEx(hDst, length, nullptr, FILE_BEGIN);
			SetEndOfFile(hDst);
			SetFilePointerEx(hDst, zero, nullptr, FILE_BEGIN);
		}

		bool canceled = false;
		bool ioError  = false;
		for (;;)
		{
			if (AbortIfNeeded(task))
			{
				canceled = true;
				break;
			}
			DWORD bytesRead = 0;
			if (!ReadFile(
				hSrc,
				buffer,
				static_cast<DWORD>(kCopyBufferSize),
				&bytesRead,
				nullptr))
			{
				ioError = true;
				break;
			}
			if (bytesRead == 0) break; // EOF
			DWORD written = 0;
			DWORD offset  = 0;
			while (offset < bytesRead)
			{
				if (!WriteFile(
					hDst,
					buffer + offset,
					bytesRead - offset,
					&written,
					nullptr))
				{
					ioError = true;
					break;
				}
				offset += written;
				task.doneBytes.fetch_add(written);
				// Rate sampling doubles as the progress-post throttle: the UI
				// hears about movement at ~20 Hz, never per-write.
				SampleSpeedAndPost(task);
				if (AbortIfNeeded(task))
				{
					canceled = true;
					break;
				}
			}
			if (canceled || ioError) break;
		}

		if (canceled || ioError)
		{
			// A half-written destination is worse than none: Explorer semantics
			// keep completed files but never leave partial corpses behind.
			CloseHandle(hSrc);
			CloseHandle(hDst);
			DeleteFileW(finalDst.c_str());
			if (ioError && !canceled) hardError = true;
			return false;
		}

		// Preserve the source timestamps and attributes — a copy that rewrites
		// mtimes breaks build systems and backup logic downstream.
		FILETIME creation{}, access{}, write{};
		if (GetFileTime(hSrc, &creation, &access, &write))
			SetFileTime(hDst, &creation, &access, &write);
		CloseHandle(hSrc);
		const DWORD srcAttrs = GetFileAttributesW(src.c_str());
		CloseHandle(hDst);
		if (srcAttrs != INVALID_FILE_ATTRIBUTES)
			SetFileAttributesW(finalDst.c_str(), srcAttrs);
		task.doneItems.fetch_add(1);
		return true;
	}

	static void CreateDirectoryTree(const std::wstring &dir)
	{
		// Iterative ancestor walk: create the shallowest missing parent first.
		std::wstring              probe = dir;
		std::vector<std::wstring> missing;
		while (!probe.empty())
		{
			const DWORD attrs = GetFileAttributesW(probe.c_str());
			if (attrs != INVALID_FILE_ATTRIBUTES) break;
			missing.push_back(probe);
			const std::wstring parent = TransferParentDirRef(probe);
			if (parent == probe) break;
			probe = parent;
		}
		for (auto it = missing.rbegin(); it != missing.rend(); ++it)
			CreateDirectoryW(it->c_str(), nullptr);
	}

	// Directory skeleton pass: creates every destination directory BEFORE any
	// file copies so empty trees survive and nested parents always exist.
	void BuildDestinationSkeleton(Task &task, const std::vector<ScanRoot> &roots)
	{
		CreateDirectoryTree(task.destDir);
		for (const auto &root: roots)
		{
			for (const auto &entry: root.entries)
			{
				if (!entry.isDirectory) continue;
				const std::wstring rel = entry.relPath.empty()
					                         ? root.destLeaf
					                         : root.destLeaf + L"\\" + entry.relPath;
				CreateDirectoryTree(JoinPath(task.destDir, rel));
				task.doneItems.fetch_add(1);
			}
		}
	}

	// Expands roots into flat copy jobs partitioned by the 4 MiB threshold.
	void CollectCopyJobs(
		const std::vector<ScanRoot> &roots,
		const std::wstring &         destDir,
		std::vector<CopyJob> &       smallJobs,
		std::vector<CopyJob> &       largeJobs)
	{
		for (const auto &root: roots)
		{
			for (const auto &entry: root.entries)
			{
				if (entry.isDirectory) continue;
				CopyJob job{};
				job.src = entry.relPath.empty()
					          ? root.sourcePath
					          : root.sourcePath + L"\\" + entry.relPath;
				job.dst = JoinPath(
					destDir,
					entry.relPath.empty()
						? root.destLeaf
						: root.destLeaf + L"\\" + entry.relPath);
				job.size = entry.size;
				if (entry.size >= kSmallFileBytes) largeJobs.push_back(std::move(job));
				else smallJobs.push_back(std::move(job));
			}
		}
	}

	// The copy/move engine: scan → skeleton → parallel small-file pool →
	// serial large-file stream → move-source cleanup. Runs entirely on the
	// scheduler thread; workers are per-task transients joined before return.
	void RunCopyMoveTask(Task &task)
	{
		std::vector<ScanRoot> roots;
		task.ctrlState.store(static_cast<int>(TransferStatus::Scanning));
		NotifyUpdate();
		const bool scanOk = ScanCopyTask(task, roots);

		if (!scanOk || roots.empty())
		{
			FinishTask(
				task,
				scanOk && roots.empty()
					? TransferStatus::Completed
					: TransferStatus::Canceled);
			return;
		}

		task.ctrlState.store(static_cast<int>(TransferStatus::Running));
		NotifyUpdate();

		BuildDestinationSkeleton(task, roots);

		std::vector<CopyJob> smallJobs, largeJobs;
		CollectCopyJobs(roots, task.destDir, smallJobs, largeJobs);

		// Small-file pool: four workers steal indices off one atomic counter.
		std::atomic<size_t> next{0};
		std::atomic<bool>   poolError{false};
		auto                copyBuffer = std::make_unique<char[]>(kCopyBufferSize);

		auto workerBody = [&]
		{
			auto buffer = std::make_unique<char[]>(kCopyBufferSize);
			for (;;)
			{
				if (task.cancelRequested.load()) return;
				const size_t index = next.fetch_add(1);
				if (index >= smallJobs.size()) return;
				bool hardError = false;
				CopyOneFile(
					task,
					smallJobs[index].src,
					smallJobs[index].dst,
					buffer.get(),
					hardError);
				if (hardError) poolError.store(true);
			}
		};

		std::vector<std::thread> pool;
		pool.reserve(kWorkerCount);
		for (int i = 0; i < kWorkerCount; ++i)
			pool.emplace_back(workerBody);
		for (auto &worker: pool)
			worker.join();

		// Large files stream serially through the scheduler's own buffer.
		if (!task.cancelRequested.load())
		{
			for (const auto &job: largeJobs)
			{
				if (task.cancelRequested.load()) break;
				bool hardError = false;
				CopyOneFile(task, job.src, job.dst, copyBuffer.get(), hardError);
				if (hardError) poolError.store(true);
			}
		}

		if (task.cancelRequested.load())
		{
			FinishTask(task, TransferStatus::Canceled);
			return;
		}

		// Move semantics: sources only disappear once their copy is complete.
		if (task.kind == TransferKind::Move)
		{
			for (const auto &src: task.sources)
				DeleteTreeRecursive(src);
		}

		const bool partial = poolError.load() || [&]
		{
			std::lock_guard textLock(task.textMutex);
			return task.failedItems;
		}();
		if (partial)
		{
			std::lock_guard textLock(task.textMutex);
			if (task.errorText.empty())
				task.errorText = L"Some items could not be copied";
		}
		FinishTask(task, partial ? TransferStatus::Failed : TransferStatus::Completed);
	}

	// Same-volume move fast path: one rename per top-level item, O(1) each.
	// Returns false when the volume check fails and the caller must fall back
	// to copy+delete. Cross-volume moves never reach this path.
	bool TryFastMove(Task &task)
	{
		for (const auto &src: task.sources)
		{
			if (AbortIfNeeded(task)) return false;

			std::wstring leaf(LeafName(src));
			const DWORD  attrs = GetFileAttributesW(src.c_str());
			const bool   isDir = attrs != INVALID_FILE_ATTRIBUTES && (attrs &
				FILE_ATTRIBUTE_DIRECTORY) != 0;
			std::wstring dstLeaf = leaf;
			std::wstring target  = JoinPath(task.destDir, dstLeaf);

			if (GetFileAttributesW(target.c_str()) != INVALID_FILE_ATTRIBUTES)
			{
				const ConflictChoice choice = ResolveCollision(
					task,
					task.destDir,
					dstLeaf,
					isDir,
					dstLeaf);
				if (choice == ConflictChoice::Skip)
				{
					if (task.cancelRequested.load()) return false;
					continue;
				}
				if (choice == ConflictChoice::Overwrite)
					DeleteTreeRecursive(JoinPath(task.destDir, dstLeaf));
				target = JoinPath(task.destDir, dstLeaf);
			}

			// No MOVEFILE_COPY_ALLOWED: crossing a volume boundary must fail
			// here rather than silently degrade into a slow copy — the caller
			// already verified the volumes match.
			if (!MoveFileExW(src.c_str(), target.c_str(), 0))
			{
				std::lock_guard textLock(task.textMutex);
				task.failedItems = true;
				if (task.errorText.empty())
					task.errorText = Win32ErrorText(GetLastError());
				continue;
			}

			// Fast moves are effectively instant; count the item and its full
			// size in one shot so the progress ring flashes straight to done.
			WIN32_FILE_ATTRIBUTE_DATA info{};
			uint64_t                  size = 0;
			if (!isDir && GetFileAttributesExW(
				target.c_str(),
				GetFileExInfoStandard,
				&info))
				size = (static_cast<uint64_t>(info.nFileSizeHigh) << 32) | info.
						nFileSizeLow;
			task.totalBytes.fetch_add(size);
			task.doneBytes.fetch_add(size);
			task.totalItems.fetch_add(1);
			task.doneItems.fetch_add(1);
		}
		return !task.cancelRequested.load();
	}

	static bool SameVolumeVerified(const std::wstring &a, const std::wstring &b)
	{
		// String-level heuristic first (cheap), then the real volume root via
		// GetVolumePathNameW — junctions and mount points can lie about the
		// drive letter, so the Win32 answer is the one that counts.
		if (!ArePathsLikelySameVolume(a, b)) return false;
		wchar_t rootA[32768]{};
		wchar_t rootB[32768]{};
		if (!GetVolumePathNameW(a.c_str(), rootA, static_cast<DWORD>(std::size(rootA))))
			return false;
		if (!GetVolumePathNameW(b.c_str(), rootB, static_cast<DWORD>(std::size(rootB))))
			return false;
		return _wcsicmp(rootA, rootB) == 0;
	}

	// --- delete engine (IFileOperation, fully silent) ------------------------------

	void RunDeleteTask(Task &task)
	{
		task.ctrlState.store(static_cast<int>(TransferStatus::Scanning));
		NotifyUpdate();

		// Totals up-front: the sink's percentage stream multiplies into them.
		for (const auto &src: task.sources)
		{
			const DWORD attrs = GetFileAttributesW(src.c_str());
			if (attrs == INVALID_FILE_ATTRIBUTES) continue;
			if (attrs & FILE_ATTRIBUTE_DIRECTORY)
			{
				std::vector<ScanEntry> entries;
				ScanTree(src, {}, entries, task);
			}
			else
			{
				WIN32_FILE_ATTRIBUTE_DATA info{};
				if (GetFileAttributesExW(src.c_str(), GetFileExInfoStandard, &info))
					task.totalBytes.fetch_add(
						(static_cast<uint64_t>(info.nFileSizeHigh) << 32) | info.
						nFileSizeLow);
				task.totalItems.fetch_add(1);
			}
		}
		if (task.cancelRequested.load())
		{
			FinishTask(task, TransferStatus::Canceled);
			return;
		}

		task.ctrlState.store(static_cast<int>(TransferStatus::Running));
		NotifyUpdate();

		Microsoft::WRL::ComPtr<IFileOperation> operation;
		HRESULT                                hr = CoCreateInstance(
			transfer_detail::kClsIdFileOperation,
			nullptr,
			CLSCTX_INPROC_SERVER,
			transfer_detail::kIidIFileOperation,
			reinterpret_cast<void **>(operation.GetAddressOf()));
		if (FAILED(hr) || !operation)
		{
			std::lock_guard textLock(task.textMutex);
			task.errorText = L"Could not start the delete operation";
			FinishTask(task, TransferStatus::Failed);
			return;
		}

		DWORD flags = FOF_SILENT | FOF_NOCONFIRMATION | FOF_NOERRORUI |
				FOF_NOCONFIRMMKDIR;
		if (task.kind == TransferKind::Trash)
			flags |= FOF_ALLOWUNDO | FOFX_RECYCLEONDELETE;
		operation->SetOperationFlags(flags);

		// Progress sink: item counts and the abort/pause plumbing live here.
		auto *sink       = new transfer_detail::DeleteSink(task, notifyHwnd_);
		DWORD sinkCookie = 0;
		operation->Advise(sink, &sinkCookie);

		int staged = 0;
		for (const auto &src: task.sources)
		{
			Microsoft::WRL::ComPtr<IShellItem> item;
			if (SUCCEEDED(
				SHCreateItemFromParsingName(
					src.c_str(),
					nullptr,
					IID_PPV_ARGS(item.GetAddressOf()))) && item)
			{
				operation->DeleteItem(item.Get(), nullptr);
				++staged;
			}
		}

		HRESULT result = E_FAIL;
		if (staged > 0)
			result = operation->PerformOperations();
		if (sinkCookie) operation->Unadvise(sinkCookie);
		const bool abortedBySink = sink->Aborted();
		sink->Release();

		if (task.cancelRequested.load() || abortedBySink)
		{
			FinishTask(task, TransferStatus::Canceled);
			return;
		}
		if (FAILED(result))
		{
			std::lock_guard textLock(task.textMutex);
			task.errorText = L"Some items could not be deleted";
			FinishTask(task, TransferStatus::Failed);
			return;
		}
		// AnyOperationsAborted reports user/system-level skips; silent flags
		// mean only hard failures land here — still worth surfacing.
		BOOL anyAborted = FALSE;
		operation->GetAnyOperationsAborted(&anyAborted);
		task.doneBytes.store(task.totalBytes.load());
		task.doneItems.store(task.totalItems.load());
		FinishTask(task, anyAborted ? TransferStatus::Failed : TransferStatus::Completed);
	}

	// --- shared task lifecycle ------------------------------------------------

	// Terminal transition: state store, mutated-directory harvest, UI nudge.
	void FinishTask(Task &task, TransferStatus terminal)
	{
		task.ctrlState.store(static_cast<int>(terminal));

		if (!task.destDir.empty()) RecordMutation(task.destDir);
		for (const auto &src: task.sources)
			RecordMutation(TransferParentDirRef(src));
		NotifyMutated();
		NotifyUpdate();
	}

	// Progress-rate sampling with a built-in ~20 Hz post throttle. Any engine
	// thread may call this after bumping doneBytes; the CAS guarantees a
	// single sampler per window and textMutex serializes the EMA math.
	void SampleSpeedAndPost(Task &task)
	{
		using namespace std::chrono;
		const int64_t now = duration_cast<nanoseconds>(
			steady_clock::now().time_since_epoch()).count();
		int64_t prev = task.lastSampleNanos.load(std::memory_order_relaxed);
		if (now - prev < 50000000) return;
		if (!task.lastSampleNanos.compare_exchange_strong(
			prev,
			now,
			std::memory_order_relaxed))
			return;
		{
			std::lock_guard textLock(task.textMutex);
			task.speed.AddSample(task.doneBytes.load(), static_cast<double>(now) * 1e-9);
			task.bytesPerSec = task.speed.SmoothedBytesPerSec();
		}
		NotifyUpdate();
	}

	void SchedulerMain()
	{
		// IFileOperation requires a single-threaded apartment on the calling
		// thread; the copy workers never touch COM.
		CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

		for (;;)
		{
			std::shared_ptr<Task> active;
			{
				std::unique_lock lock(mutex_);
				cv_.wait(
					lock,
					[&]
					{
						if (stopping_) return true;
						for (const auto &task: tasks_)
							if (task->ctrlState.load() == static_cast<int>(
								TransferStatus::Queued))
								return true;
						return false;
					});
				if (stopping_) break;
				for (auto &task: tasks_)
				{
					if (task->ctrlState.load() == static_cast<int>(
						TransferStatus::Queued))
					{
						if (task->cancelRequested.load())
						{
							// Canceled while still queued: never even starts.
							const std::shared_ptr<Task> dead = task;
							lock.unlock();
							FinishTask(*dead, TransferStatus::Canceled);
							lock.lock();
							break;
						}
						active = task;
						break;
					}
				}
			}
			if (!active) continue;

			Task &task = *active;
			{
				std::lock_guard textLock(task.textMutex);
				task.speed.Reset();
				task.bytesPerSec = 0.0;
			}
			task.lastSampleNanos.store(0, std::memory_order_relaxed);

			if (task.kind == TransferKind::Trash || task.kind ==
				TransferKind::PermanentDelete)
			{
				RunDeleteTask(task);
			}
			else if (task.kind == TransferKind::Move && SameVolumeVerified(
				task.sources.front(),
				task.destDir))
			{
				task.ctrlState.store(static_cast<int>(TransferStatus::Running));
				NotifyUpdate();
				const bool fastOk = TryFastMove(task);
				if (!fastOk)
				{
					FinishTask(task, TransferStatus::Canceled);
				}
				else
				{
					bool partial = false;
					{
						std::lock_guard textLock(task.textMutex);
						partial = task.failedItems;
					}
					FinishTask(
						task,
						partial ? TransferStatus::Failed : TransferStatus::Completed);
				}
			}
			else
			{
				RunCopyMoveTask(task);
			}
		}

		CoUninitialize();
	}

	mutable std::mutex                  mutex_;
	std::condition_variable             cv_;
	std::vector<std::shared_ptr<Task> > tasks_;
	std::thread                         scheduler_;
	HWND                                notifyHwnd_{nullptr};
	uint64_t                            nextId_{1};
	bool                                stopping_{false};

	std::mutex             mutatedMutex_;
	std::set<std::wstring> mutated_;
};

// (the sink now lives inside transfer_detail, next to the task struct)
