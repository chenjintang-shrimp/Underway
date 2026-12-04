module;
#include <Windows.h>
#include <objbase.h>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cwctype>
#include <cwchar>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <condition_variable>
#include <string>
#include <thread>
#include <vector>

export module files.search;
import files.model;
import shell.file_search;

// ---------------------------------------------------------------------------
// files.search — recursive scoped search backend for Ctrl+F. A single STA
// worker thread runs a hybrid query: the Windows Search index scoped to the
// directory subtree first (when the index is available at all), then a BFS
// FindFirstFileExW walk that never descends into reparse points. Results are
// cumulative snapshots parked per tab and posted incrementally so hits start
// streaming in long before the scan finishes.
// ---------------------------------------------------------------------------

// wParam = tabId (int), lParam = generation. The parked batch is ALWAYS the
// full cumulative snapshot for that generation, not a delta.
export inline constexpr UINT WM_APP_FILES_SEARCH_RESULTS = WM_APP + 43;

export class DirectorySearchWorker
{
public:
	~DirectorySearchWorker()
	{
		Stop();
	}

	void Start(HWND targetHwnd)
	{
		std::lock_guard lock(mutex_);
		targetHwnd_ = targetHwnd;
		if (!thread_.joinable())
		{
			stop_   = false;
			thread_ = std::thread(&DirectorySearchWorker::ThreadMain, this);
		}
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

	// A fresh request replaces every pending same-tab request and bumps the
	// tab's latest generation, which is what invalidates an in-flight scan.
	void Request(
		HWND         hwnd,
		int          tabId,
		uint64_t     gen,
		std::wstring rootDir,
		std::wstring query,
		bool         showHidden)
	{
		{
			std::lock_guard lock(mutex_);
			latestGen_[tabId] = gen;
			for (auto it = queue_.begin(); it != queue_.end();)
			{
				if (it->tabId == tabId) it = queue_.erase(it);
				else ++it;
			}
			SearchRequest req{};
			req.hwnd       = hwnd;
			req.tabId      = tabId;
			req.gen        = gen;
			req.rootDir    = std::move(rootDir);
			req.query      = std::move(query);
			req.showHidden = showHidden;
			req.enqueuedAt = std::chrono::steady_clock::now();
			queue_.push_back(std::move(req));
		}
		cv_.notify_one();
	}

	// Invalidates any in-flight scan for `tab` without queueing new work.
	void Cancel(int tabId)
	{
		std::lock_guard lock(mutex_);
		++latestGen_[tabId];
		for (auto it = queue_.begin(); it != queue_.end();)
		{
			if (it->tabId == tabId) it = queue_.erase(it);
			else ++it;
		}
	}

	// UI-thread extraction after WM_APP_FILES_SEARCH_RESULTS. The parked slot
	// is erased EITHER WAY (DirectoryLoader's erase-on-mismatch semantics):
	// a stale batch must never resurrect into a newer generation's view.
	bool TakeResults(
		int                     tabId,
		uint64_t                expectedGen,
		std::vector<FileEntry> &out,
		bool &                  outDone)
	{
		std::lock_guard lock(mutex_);
		auto            it = parked_.find(tabId);
		if (it == parked_.end()) return false;
		const bool match = it->second.gen == expectedGen;
		if (match)
		{
			out     = it->second.entries;
			outDone = it->second.done;
		}
		parked_.erase(it);
		return match;
	}

private:
	struct SearchRequest
	{
		HWND                                  hwnd{nullptr};
		int                                   tabId{0};
		uint64_t                              gen{0};
		std::wstring                          rootDir;
		std::wstring                          query;
		bool                                  showHidden{false};
		std::chrono::steady_clock::time_point enqueuedAt{};
	};

	struct ParkedBatch
	{
		uint64_t               gen{0};
		std::vector<FileEntry> entries;
		bool                   done{false};
	};

	static std::wstring LowerCopy(std::wstring_view text)
	{
		std::wstring out(text);
		for (auto &ch: out)
			ch = static_cast<wchar_t>(std::towlower(ch));
		return out;
	}

	bool GenerationCurrent(int tabId, uint64_t gen)
	{
		std::lock_guard lock(mutex_);
		auto            it = latestGen_.find(tabId);
		return it != latestGen_.end() && it->second == gen;
	}

	bool Aborted(int tabId, uint64_t gen)
	{
		if (stop_) return true;
		return !GenerationCurrent(tabId, gen);
	}

	// Publishes a cumulative snapshot when it is still the newest generation
	// for the tab; stale batches die silently.
	void Publish(
		const SearchRequest &         req,
		const std::vector<FileEntry> &entries,
		bool                          done)
	{
		{
			std::lock_guard lock(mutex_);
			if (stop_) return;
			auto it = latestGen_.find(req.tabId);
			if (it == latestGen_.end() || it->second != req.gen) return;
			ParkedBatch batch{};
			batch.gen          = req.gen;
			batch.entries      = entries;
			batch.done         = done;
			parked_[req.tabId] = std::move(batch);
		}
		PostMessageW(
			req.hwnd,
			WM_APP_FILES_SEARCH_RESULTS,
			static_cast<WPARAM>(req.tabId),
			static_cast<LPARAM>(req.gen));
	}

	struct ScanThrottle
	{
		size_t                                sincePost{0};
		std::chrono::steady_clock::time_point lastPost{std::chrono::steady_clock::now()};

		bool ShouldPost() const
		{
			if (sincePost >= 25) return true;
			if (sincePost == 0) return false;
			const auto elapsed = std::chrono::steady_clock::now() - lastPost;
			return elapsed >= std::chrono::milliseconds(80);
		}

		void Posted()
		{
			sincePost = 0;
			lastPost  = std::chrono::steady_clock::now();
		}
	};

	void RunScan(const SearchRequest &req)
	{
		constexpr size_t kMaxHits    = 250;
		constexpr size_t kMaxVisited = 30000;

		std::vector<FileEntry>    hits;
		std::vector<std::wstring> seenLower; // lowercase fullPaths for dedupe
		size_t                    visited = 0;
		ScanThrottle              throttle;

		auto dedupeInsert = [&](const std::wstring &fullPath)
		{
			const std::wstring lower = LowerCopy(fullPath);
			for (const auto &existing: seenLower)
				if (existing == lower) return false;
			seenLower.push_back(lower);
			return true;
		};

		// --- phase 1: the Windows Search index scoped to the subtree ---
		std::vector<FileSearchEntry> indexHits;
		if (QueryScopedWindowsSearch(req.rootDir, req.query, indexHits, 100))
		{
			for (auto &hit: indexHits)
			{
				if (Aborted(req.tabId, req.gen) || hits.size() >= kMaxHits) break;

				WIN32_FILE_ATTRIBUTE_DATA attrs{};
				if (!GetFileAttributesExW(
					hit.fullPath.c_str(),
					GetFileExInfoStandard,
					&attrs))
					continue;

				FileEntry entry{};
				entry.name = hit.name.empty()
					             ? hit.fullPath.substr(
						             hit.fullPath.find_last_of(L'\\') + 1)
					             : hit.name;
				entry.fullPath = hit.fullPath;
				entry.size = (static_cast<uint64_t>(attrs.nFileSizeHigh) << 32) | attrs.
						nFileSizeLow;
				entry.mtimeUtc    = attrs.ftLastWriteTime;
				entry.isDirectory = hit.isDirectory ||
						(attrs.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
				entry.isHidden = (attrs.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) != 0;
				if (entry.isHidden && !req.showHidden) continue;
				if (!dedupeInsert(entry.fullPath)) continue;

				hits.push_back(std::move(entry));
				++throttle.sincePost;
				if (throttle.ShouldPost())
				{
					Publish(req, hits, false);
					throttle.Posted();
				}
			}
		}

		// --- phase 2: the BFS filesystem walk (the unindexed main path) ---
		// Iterative DFS over an explicit vector stack; directories carrying
		// FILE_ATTRIBUTE_REPARSE_POINT may still appear as hits but are never
		// descended into — symlink/junction loops cannot trap the scan.
		std::vector<std::wstring> dirs;
		dirs.push_back(req.rootDir);
		while (!dirs.empty() && hits.size() < kMaxHits && visited < kMaxVisited)
		{
			if (Aborted(req.tabId, req.gen)) return;

			const std::wstring dir = std::move(dirs.back());
			dirs.pop_back();

			std::wstring pattern = dir;
			if (!pattern.empty() && pattern.back() != L'\\') pattern += L'\\';
			const std::wstring prefix = pattern;
			pattern                   += L'*';

			WIN32_FIND_DATAW data{};
			HANDLE           h = FindFirstFileExW(
				pattern.c_str(),
				FindExInfoBasic,
				&data,
				FindExSearchNameMatch,
				nullptr,
				FIND_FIRST_EX_LARGE_FETCH);
			if (h == INVALID_HANDLE_VALUE) continue;
			do
			{
				if (wcscmp(data.cFileName, L".") == 0 || wcscmp(data.cFileName, L"..") ==
					0) continue;
				++visited;
				if ((visited & 63u) == 0 && Aborted(req.tabId, req.gen))
				{
					FindClose(h);
					return;
				}
				if (visited >= kMaxVisited || hits.size() >= kMaxHits) break;

				const bool isDir = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) !=
						0;
				if (MatchesFilterTokensCI(data.cFileName, req.query))
				{
					FileEntry entry{};
					entry.name = data.cFileName;
					entry.fullPath = prefix + data.cFileName;
					entry.size = (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.
							nFileSizeLow;
					entry.mtimeUtc = data.ftLastWriteTime;
					entry.isDirectory = isDir;
					entry.isHidden = (data.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) != 0;
					if ((!entry.isHidden || req.showHidden) && dedupeInsert(
						entry.fullPath))
					{
						hits.push_back(std::move(entry));
						++throttle.sincePost;
					}
				}
				if (isDir && (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0)
					dirs.push_back(prefix + data.cFileName);

				if (throttle.ShouldPost())
				{
					Publish(req, hits, false);
					throttle.Posted();
				}
			} while (FindNextFileW(h, &data));
			FindClose(h);
		}

		// Final batch only when the generation is still alive — a superseded
		// scan publishes nothing at all.
		if (!Aborted(req.tabId, req.gen))
			Publish(req, hits, true);
	}

	void ThreadMain()
	{
		const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
		for (;;)
		{
			SearchRequest req;
			{
				std::unique_lock lock(mutex_);
				cv_.wait(
					lock,
					[&]
					{
						return stop_ || !queue_.empty();
					});
				if (stop_ && queue_.empty()) break;
				req = std::move(queue_.front());
				queue_.pop_front();
			}

			// 120ms debounce: freshly typed characters keep the request parked;
			// only a quiet 120ms window lets the scan actually start.
			bool stale = false;
			for (;;)
			{
				const auto age = std::chrono::steady_clock::now() - req.enqueuedAt;
				if (age >= std::chrono::milliseconds(120)) break;
				const auto       remaining = std::chrono::milliseconds(120) - age;
				std::unique_lock lock(mutex_);
				cv_.wait_for(
					lock,
					remaining,
					[&]
					{
						return stop_ || latestGen_[req.tabId] != req.gen;
					});
				if (stop_ || latestGen_[req.tabId] != req.gen)
				{
					stale = true;
					break;
				}
			}
			if (stale)
			{
				if (stop_) break;
				continue;
			}
			if (!GenerationCurrent(req.tabId, req.gen)) continue;

			RunScan(req);
			if (stop_) break;
		}
		if (SUCCEEDED(comHr)) CoUninitialize();
	}

	std::mutex                 mutex_;
	std::condition_variable    cv_;
	HWND                       targetHwnd_{nullptr};
	std::deque<SearchRequest>  queue_;
	std::map<int, uint64_t>    latestGen_;
	std::map<int, ParkedBatch> parked_;
	std::thread                thread_;
	bool                       stop_{false};
};
