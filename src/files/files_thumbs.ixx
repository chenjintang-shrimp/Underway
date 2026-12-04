module;
#include <Windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cwctype>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

export module files.thumbs;

// ---------------------------------------------------------------------------
// files.thumbs — asynchronous thumbnail pipeline for the M4 grid view.
//
// Two strictly separated halves live here:
//   1. ThumbnailLruCache — pure logic, internally synchronized but making no
//      Win32 calls: unit tests drive it single-threaded and pin every
//      eviction rule (256 items AND 48 MB pixel budget, whichever bites
//      first).
//   2. ThumbnailLoader — a 2-thread STA worker pool decoding images through
//      WIC (Fant-resampled, aspect-preserved, capped at the key's targetPx)
//      and slurping SVG markup for render-thread rasterization. Only image
//      and SVG payloads ever touch the disk: plain files and folders keep
//      their cheap shell icons and never enter the queue.
// ---------------------------------------------------------------------------

export inline constexpr UINT WM_APP_FILES_THUMB_READY = WM_APP + 45;
// Contract shared with the main window: wParam is 0, lParam is the request
// sequence number — the same bilateral slot convention as
// WM_APP_FILES_PREVIEW_READY (M3 lesson: never split the generation across
// the two parameters).

// --- pure logic --------------------------------------------------------------

export enum class ThumbKind { None, ImageBgra, SvgXml, Failed };

export struct ThumbKey
{
	std::wstring canonicalPath;
	// lowercase, slashes normalized, trailing separators trimmed
	uint64_t     mtimeTicks{0}; // FILETIME ticks captured with the directory entry
	uint64_t     fileSize{0};
	uint32_t     targetPx{128};

	bool operator==(const ThumbKey &) const = default;
};

export struct ThumbPayload
{
	ThumbKind            kind{ThumbKind::None};
	uint32_t             width{0};
	uint32_t             height{0};
	std::vector<uint8_t> bgraPixels; // premultiplied 32bpp BGRA, row stride = width * 4
	std::string          svgXml; // UTF-8 markup, rasterized lazily on the render thread
	size_t               ApproxBytes() const
	{
		return bgraPixels.size() + svgXml.size();
	}
};

// Canonical cache-key form: lowercase, forward slashes folded to backslashes,
// trailing separators stripped (drive root "D:\" keeps its single slash).
export inline std::wstring CanonicalizeThumbPath(std::wstring_view path)
{
	std::wstring p(path);
	while (p.size() > 1 && (p.back() == L'\\' || p.back() == L'/'))
	{
		// Never strip the root slash itself ("D:\" / "\\server\share\").
		if (p.size() <= 3 && p.size() >= 2 && p[1] == L':') break;
		p.pop_back();
	}
	for (auto &ch: p)
	{
		if (ch == L'/') ch = L'\\';
		else ch            = static_cast<wchar_t>(std::towlower(ch));
	}
	return p;
}

// True when this entry earns an asynchronous decode at all. Only raster
// images and SVGs pay disk I/O for pixels; everything else (folders, code,
// binaries, documents) renders its high-resolution shell icon instantly and
// never queues.
export inline bool NeedsAsyncThumbnail(std::wstring_view fileName, bool isDirectory)
{
	if (isDirectory) return false;
	const size_t dot = fileName.find_last_of(L'.');
	if (dot == std::wstring_view::npos) return false;
	const std::wstring_view ext  = fileName.substr(dot + 1);
	auto                    eqCI = [&](const wchar_t *literal)
	{
		const size_t len = wcslen(literal);
		if (ext.size() != len) return false;
		for (size_t i = 0; i < len; ++i)
			if (std::towlower(ext[i]) != std::towlower(literal[i])) return false;
		return true;
	};
	return eqCI(L"png") || eqCI(L"jpg") || eqCI(L"jpeg") || eqCI(L"bmp") ||
			eqCI(L"gif") || eqCI(L"webp") || eqCI(L"ico") || eqCI(L"tif") ||
			eqCI(L"tiff") || eqCI(L"dib") || eqCI(L"svg");
}

export inline bool IsSvgThumbnailName(std::wstring_view fileName)
{
	const size_t dot = fileName.find_last_of(L'.');
	if (dot == std::wstring_view::npos) return false;
	const std::wstring_view ext = fileName.substr(dot + 1);
	if (ext.size() != 3) return false;
	return std::towlower(ext[0]) == L's' && std::towlower(ext[1]) == L'v' &&
			std::towlower(ext[2]) == L'g';
}

// Shared hash so the cache index, the loader's dedup set and the tests all
// agree on one mixing function.
export struct ThumbKeyHash
{
	size_t operator()(const ThumbKey &k) const
	{
		size_t h = std::hash<std::wstring>()(k.canonicalPath);
		h        = h * 1315423911u + std::hash<uint64_t>()(k.mtimeTicks);
		h        = h * 1315423911u + std::hash<uint64_t>()(k.fileSize);
		h        = h * 1315423911u + std::hash<uint32_t>()(k.targetPx);
		return h;
	}
};

// Dual-capped LRU: at most `maxItems` entries AND at most `maxBytes` of
// pixel payload, whichever constraint bites first. Lookup promotes to MRU;
// insertion evicts from the LRU tail until both budgets hold — except that
// a single oversized entry may always exist (the cache must never spin
// forever trying to fit the un-fittable).
export class ThumbnailLruCache
{
public:
	ThumbnailLruCache(size_t maxItems = 256, size_t maxBytes = 48ull * 1024 * 1024)
		: maxItems_((std::max)(size_t(1), maxItems))
		, maxBytes_(maxBytes)
	{}

	const ThumbPayload *Find(const ThumbKey &key)
	{
		std::lock_guard lock(mutex_);
		auto            it = index_.find(key);
		if (it == index_.end()) return nullptr;
		// Promote to MRU front.
		items_.splice(items_.begin(), items_, it->second);
		return &it->second->second;
	}

	void Put(ThumbKey key, ThumbPayload payload)
	{
		std::lock_guard lock(mutex_);
		auto            it = index_.find(key);
		if (it != index_.end())
		{
			bytesUsed_         -= it->second->second.ApproxBytes();
			it->second->second = std::move(payload);
			bytesUsed_         += it->second->second.ApproxBytes();
			items_.splice(items_.begin(), items_, it->second);
		}
		else
		{
			items_.emplace_front(std::move(key), std::move(payload));
			index_[items_.front().first] = items_.begin();
			bytesUsed_                   += items_.front().second.ApproxBytes();
		}
		EvictToBudget();
	}

	// Drops every entry under a directory prefix (boundary-strict) plus the
	// exact path itself — a mutated directory invalidates its children's
	// thumbnails without touching sibling branches ("D:\a" spares "D:\ab").
	void InvalidatePathPrefix(std::wstring_view dirPrefix)
	{
		const std::wstring prefix = CanonicalizeThumbPath(dirPrefix);
		if (prefix.empty()) return;
		std::lock_guard lock(mutex_);
		for (auto it = items_.begin(); it != items_.end();)
		{
			const std::wstring &path   = it->first.canonicalPath;
			const bool          exact  = path == prefix;
			const bool          inside = path.size() > prefix.size() &&
					path[prefix.size()] == L'\\' &&
					path.compare(0, prefix.size(), prefix) == 0;
			if (exact || inside)
			{
				bytesUsed_ -= it->second.ApproxBytes();
				index_.erase(it->first);
				it = items_.erase(it);
			}
			else ++it;
		}
	}

	size_t Count() const
	{
		std::lock_guard lock(mutex_);
		return items_.size();
	}

	size_t BytesUsed() const
	{
		std::lock_guard lock(mutex_);
		return bytesUsed_;
	}

	void Clear()
	{
		std::lock_guard lock(mutex_);
		items_.clear();
		index_.clear();
		bytesUsed_ = 0;
	}

private:
	using KeyHash = ThumbKeyHash;

	void EvictToBudget()
	{
		while (items_.size() > 1 &&
			(items_.size() > maxItems_ || bytesUsed_ > maxBytes_))
		{
			auto &tail = items_.back();
			bytesUsed_ -= tail.second.ApproxBytes();
			index_.erase(tail.first);
			items_.pop_back();
		}
		// Even a single entry respects the count cap absolutely.
		while (items_.size() > maxItems_)
		{
			auto &tail = items_.back();
			bytesUsed_ -= tail.second.ApproxBytes();
			index_.erase(tail.first);
			items_.pop_back();
		}
	}

	using List = std::list<std::pair<ThumbKey, ThumbPayload> >;
	mutable std::mutex                                             mutex_;
	List                                                           items_;
	std::unordered_map<ThumbKey, typename List::iterator, KeyHash> index_;
	size_t                                                         maxItems_;
	size_t                                                         maxBytes_;
	size_t                                                         bytesUsed_{0};
};

// --- asynchronous backend ------------------------------------------------------

// Two STA workers consuming a LIFO queue: the freshest requests (whatever
// the viewport is showing RIGHT NOW) decode first, so fast scrolling never
// waits for a backlog of off-screen tiles. PruneOutsideViewport discards
// still-queued requests whose keys the caller no longer needs; in-flight
// decodes finish and harmlessly fill the cache.
export class ThumbnailLoader
{
public:
	ThumbnailLoader() = default;

	ThumbnailLoader(const ThumbnailLoader &) = delete;

	ThumbnailLoader &operator=(const ThumbnailLoader &) = delete;

	~ThumbnailLoader()
	{
		Stop();
	}

	void Start(HWND targetHwnd)
	{
		std::lock_guard lock(mutex_);
		targetHwnd_ = targetHwnd;
		if (workers_.empty())
		{
			stop_ = false;
			workers_.emplace_back(&ThumbnailLoader::ThreadMain, this);
			workers_.emplace_back(&ThumbnailLoader::ThreadMain, this);
		}
	}

	void Stop()
	{
		{
			std::lock_guard lock(mutex_);
			stop_ = true;
		}
		cv_.notify_all();
		for (auto &worker: workers_)
			if (worker.joinable()) worker.join();
		workers_.clear();
	}

	// Queues a decode unless the exact key is already pending or in flight.
	// Returns the sequence number the completion message will carry (0 when
	// deduplicated or rejected — the caller then simply waits for the first
	// request's completion, which fills the same cache entry).
	uint64_t Request(ThumbKey key, std::wstring fullPath)
	{
		std::lock_guard lock(mutex_);
		if (stop_) return 0;
		if (pendingKeys_.find(key) != pendingKeys_.end()) return 0;
		const uint64_t seq = nextSeq_++;
		pendingKeys_.insert(key);
		queue_.push_back({seq, std::move(key), std::move(fullPath)});
		cv_.notify_one();
		return seq;
	}

	// Drops queued (not yet started) requests outside the keep set. Keys are
	// compared on canonicalPath only: a re-scrolled viewport rebuilds keys
	// from the same directory entries, so mtime/size/px stay consistent.
	void PruneOutsideViewport(const std::unordered_set<std::wstring> &keepCanonicalPaths)
	{
		std::lock_guard lock(mutex_);
		for (auto it = queue_.begin(); it != queue_.end();)
		{
			if (keepCanonicalPaths.find(it->key.canonicalPath) == keepCanonicalPaths.
				end())
			{
				pendingKeys_.erase(it->key);
				it = queue_.erase(it);
			}
			else ++it;
		}
	}

	// Consumes one completion posted through WM_APP_FILES_THUMB_READY. The
	// payload itself is the cache's shared copy — callers render through the
	// pointer but never mutate it.
	bool TakeCompleted(uint64_t seq, ThumbKey &outKey, const ThumbPayload *&outPayload)
	{
		std::lock_guard lock(completedMutex_);
		auto            it = completed_.find(seq);
		if (it == completed_.end()) return false;
		outKey = it->second;
		completed_.erase(it);
		outPayload = cache_.Find(outKey);
		return outPayload != nullptr;
	}

	ThumbnailLruCache &Cache()
	{
		return cache_;
	}

private:
	struct WorkItem
	{
		uint64_t     seq{0};
		ThumbKey     key;
		std::wstring fullPath;
	};

	static void DecodeInto(const WorkItem &item, ThumbPayload &out)
	{
		out                          = ThumbPayload{};
		out.kind                     = ThumbKind::Failed;
		// View straight into the stable item string — substr() would dangle.
		const size_t            sep  = item.fullPath.find_last_of(L'\\');
		const std::wstring_view name = sep == std::wstring::npos
			                               ? std::wstring_view(item.fullPath)
			                               : std::wstring_view(item.fullPath).substr(
				                               sep + 1);

		if (IsSvgThumbnailName(name))
		{
			// Slurp the markup (1 MB cap); rasterization happens on the
			// render thread where the D2D device lives.
			HANDLE h = CreateFileW(
				item.fullPath.c_str(),
				GENERIC_READ,
				FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
				nullptr,
				OPEN_EXISTING,
				FILE_ATTRIBUTE_NORMAL,
				nullptr);
			if (h == INVALID_HANDLE_VALUE) return;
			std::vector<uint8_t> bytes;
			bytes.resize(1024 * 1024);
			DWORD totalRead = 0;
			while (totalRead < bytes.size())
			{
				DWORD       chunk = 0;
				const DWORD want  = static_cast<DWORD>((std::min)(
					bytes.size() - totalRead,
					size_t(65536)));
				if (!ReadFile(
					h,
					bytes.data() + totalRead,
					want,
					&chunk,
					nullptr) || chunk == 0)
					break;
				totalRead += chunk;
			}
			CloseHandle(h);
			if (totalRead == 0) return;
			out.svgXml.assign(reinterpret_cast<const char *>(bytes.data()), totalRead);
			out.kind = ThumbKind::SvgXml;
			return;
		}

		// Raster image: WIC decode → aspect-preserved Fant downscale capped
		// at targetPx on the long edge → premultiplied 32bpp BGRA.
		Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
		if (FAILED(
			CoCreateInstance(
				CLSID_WICImagingFactory,
				nullptr,
				CLSCTX_INPROC_SERVER,
				IID_PPV_ARGS(factory.GetAddressOf()))))
			return;
		Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
		if (FAILED(
			factory->CreateDecoderFromFilename(
				item.fullPath.c_str(),
				nullptr,
				GENERIC_READ,
				WICDecodeMetadataCacheOnDemand,
				decoder.GetAddressOf())))
			return;
		Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
		if (FAILED(decoder->GetFrame(0, frame.GetAddressOf()))) return;
		UINT srcW = 0, srcH = 0;
		frame->GetSize(&srcW, &srcH);
		if (!srcW || !srcH) return;

		Microsoft::WRL::ComPtr<IWICBitmapSource> source = frame;
		const uint32_t                           cap = (std::max)(1u, item.key.targetPx);
		const double                             scale = (std::min)(
			1.0,
			(std::min)(static_cast<double>(cap) / srcW, static_cast<double>(cap) / srcH));
		UINT targetW = srcW, targetH = srcH;
		if (scale < 1.0)
		{
			targetW = (std::max)(1u, static_cast<UINT>(srcW * scale));
			targetH = (std::max)(1u, static_cast<UINT>(srcH * scale));
			Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
			if (SUCCEEDED(factory->CreateBitmapScaler(scaler.GetAddressOf())) &&
				SUCCEEDED(
					scaler->Initialize(
						frame.Get(),
						targetW,
						targetH,
						WICBitmapInterpolationModeFant)))
				source = scaler;
		}

		Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
		if (FAILED(factory->CreateFormatConverter(converter.GetAddressOf())) ||
			FAILED(
				converter->Initialize(
					source.Get(),
					GUID_WICPixelFormat32bppPBGRA,
					WICBitmapDitherTypeNone,
					nullptr,
					0.0,
					WICBitmapPaletteTypeCustom)))
			return;

		const size_t stride = static_cast<size_t>(targetW) * 4;
		out.bgraPixels.resize(stride * targetH);
		if (FAILED(
			converter->CopyPixels(
				nullptr,
				static_cast<UINT>(stride),
				static_cast<UINT>(out.bgraPixels.size()),
				out.bgraPixels.data())))
		{
			out.bgraPixels.clear();
			return;
		}
		out.width  = targetW;
		out.height = targetH;
		out.kind   = ThumbKind::ImageBgra;
	}

	void ThreadMain()
	{
		const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
		for (;;)
		{
			WorkItem item{};
			{
				std::unique_lock lock(mutex_);
				cv_.wait(
					lock,
					[&]
					{
						return stop_ || !queue_.empty();
					});
				if (stop_) break;
				// LIFO: whatever the viewport asked for most recently is
				// almost certainly still on screen.
				item = std::move(queue_.back());
				queue_.pop_back();
			}

			ThumbPayload payload{};
			DecodeInto(item, payload);
			cache_.Put(item.key, std::move(payload));

			{
				std::lock_guard lock(mutex_);
				pendingKeys_.erase(item.key);
				if (stop_) break;
			}
			{
				std::lock_guard lock(completedMutex_);
				completed_[item.seq] = item.key;
				// Bound the completion log: unconsumed sequences die silently
				// (their cache entries remain valid and reusable).
				while (completed_.size() > 512)
					completed_.erase(completed_.begin());
			}
			// wParam 0 / lParam seq — bilateral contract with the consumer.
			PostMessageW(
				targetHwnd_,
				WM_APP_FILES_THUMB_READY,
				0,
				static_cast<LPARAM>(item.seq));
		}
		if (SUCCEEDED(comHr)) CoUninitialize();
	}

	std::mutex                                 mutex_;
	std::condition_variable                    cv_;
	std::deque<WorkItem>                       queue_;
	std::unordered_set<ThumbKey, ThumbKeyHash> pendingKeys_;
	std::vector<std::thread>                   workers_;
	HWND                                       targetHwnd_{nullptr};
	uint64_t                                   nextSeq_{1};
	bool                                       stop_{false};

	std::mutex                             completedMutex_;
	std::unordered_map<uint64_t, ThumbKey> completed_;
	ThumbnailLruCache                      cache_;
};
