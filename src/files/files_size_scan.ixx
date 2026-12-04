module;
#include <Windows.h>
#include <winioctl.h>
#include <bcrypt.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

export module files.size_scan;

// ---------------------------------------------------------------------------
// files.size_scan — dual-tier subtree size scanner + on-demand bcrypt SHA-256
// for the M5 Properties window.
//
//   Tier 1 (elevated only): raw sequential $MFT scan. Opens \\.\X: readonly,
//   which fails with ERROR_ACCESS_DENIED for non-elevated processes — the
//   scanner then silently falls through to Tier 2 (zero UAC, by contract).
//   Tier 2: clamp(hwConcurrency, 2, 8)-thread work-stealing scanner over
//   FindFirstFileExW(FindExInfoBasic | FIND_FIRST_EX_LARGE_FETCH) that never
//   descends into reparse points.
//
// Both tiers feed one SizeScanProgress snapshot the UI thread pulls after
// WM_APP_FILES_PROPS_SIZE wakeups; completion is a single done=true post.
// ---------------------------------------------------------------------------

export inline constexpr UINT WM_APP_FILES_PROPS_SIZE = WM_APP + 46;
export inline constexpr UINT WM_APP_FILES_PROPS_HASH = WM_APP + 49;

export struct SizeScanProgress
{
	uint64_t generation{0};
	uint64_t logicalBytes{0};
	uint64_t onDiskBytes{0};
	uint64_t fileCount{0};
	uint64_t folderCount{0};
	bool     done{false};
	bool     usedMft{false};
};

export struct Sha256Progress
{
	uint64_t     generation{0};
	float        fraction{0.f}; // 0..1
	bool         done{false};
	bool         error{false};
	std::wstring hexDigest; // lowercase 64-char, valid when done && !error
};

namespace sscan_detail
{
	// Cluster-unaware alignment helper: sizes round UP to whole clusters.
	inline uint64_t AlignUp(uint64_t value, uint64_t unit)
	{
		if (unit <= 1) return value;
		return (value + unit - 1) / unit * unit;
	}

	// "\\.\C:" volume root for a drive-letter path; empty for anything else
	// (UNC paths never take the MFT path).
	inline std::wstring VolumeRootForDrivePath(const std::wstring &path)
	{
		if (path.size() >= 2 && ((path[0] >= L'A' && path[0] <= L'Z') ||
			(path[0] >= L'a' && path[0] <= L'z')) && path[1] == L':')
		{
			std::wstring root = L"\\\\.\\X:";
			root[4]           = static_cast<wchar_t>(std::towupper(path[0]));
			return root;
		}
		return {};
	}

	inline std::wstring VolumeDosRootForDrivePath(const std::wstring &path)
	{
		if (path.size() >= 2 && path[1] == L':')
		{
			std::wstring root = L"X:\\";
			root[0]           = static_cast<wchar_t>(std::towupper(path[0]));
			return root;
		}
		return {};
	}

	// --- NTFS on-disk structures (packed, read-only interpretations) -----------
	#pragma pack(push, 1)
	struct NtfsBootSector
	{
		uint8_t  jmp[3];
		uint8_t  oemId[8];
		uint16_t bytesPerSector;    // 0x0B
		uint8_t  sectorsPerCluster; // 0x0D
		uint8_t  reserved1[26];
		uint64_t totalSectors;          // 0x28
		uint64_t mftLcn;                // 0x30
		uint64_t mftMirrLcn;            // 0x38
		int8_t   clustersPerFileRecord; // 0x40 — negative: size = 1 << -v
		uint8_t  reserved2[3];
		int8_t   clustersPerIndexRecord;
		uint8_t  reserved3[3];
		uint64_t volumeSerial; // 0x48
	};

	struct FileRecordHeader
	{
		uint32_t magic; // 'FILE'
		uint16_t usaOffset;
		uint16_t usaCount;
		uint64_t lsn;
		uint16_t sequenceNumber;
		uint16_t hardLinkCount;
		uint16_t firstAttributeOffset;
		uint16_t flags; // 1 = in use, 2 = directory
		uint32_t bytesInUse;
		uint32_t bytesAllocated;
		uint64_t baseFileRecord;
		uint16_t nextAttributeId;
	};

	struct AttributeHeader
	{
		uint32_t type;
		uint32_t length;
		uint8_t  nonResident;
		uint8_t  nameLength;
		uint16_t nameOffset;
		uint16_t flags;
		uint16_t attributeId;
	};

	struct ResidentAttribute
	{
		uint32_t valueLength;
		uint16_t valueOffset;
		uint8_t  indexedFlag;
		uint8_t  padding;
	};

	struct FileNameAttr
	{
		uint64_t parentFrn; // low 48 bits = file reference number
		uint64_t creationTime;
		uint64_t modificationTime;
		uint64_t mftModificationTime;
		uint64_t accessTime;
		uint64_t allocatedSize;
		uint64_t realSize;
		uint32_t flags;
		uint32_t eaReparse;
		uint8_t  nameLength;
		uint8_t  namespaceType;
		wchar_t  name[1];
	};
	#pragma pack(pop)

	struct MftEntryInfo
	{
		uint64_t parentFrn{0};
		uint64_t dataSize{0};  // unnamed $DATA real size (files)
		uint64_t allocSize{0}; // unnamed $DATA allocated size
		bool     valid{false};
		bool     inUse{false};
		bool     isDirectory{false};
		bool     hasReparse{false};
		bool     hasFileName{false};
	};

	// Decode one fixup-corrected MFT record. Returns false on any structural
	// anomaly — the caller treats that as "abandon Tier 1", never as data.
	inline bool ParseFileRecord(
		const uint8_t *rec,
		uint32_t       recordSize,
		MftEntryInfo & out)
	{
		if (recordSize < sizeof(FileRecordHeader) + 16) return false;
		const auto *hdr = reinterpret_cast<const FileRecordHeader *>(rec);
		if (hdr->magic != 0x454C4946u) return false; // 'FILE'
		out.valid       = true;
		out.inUse       = (hdr->flags & 1u) != 0;
		out.isDirectory = (hdr->flags & 2u) != 0;
		if (!out.inUse) return true;

		uint32_t       offset  = hdr->firstAttributeOffset;
		const uint32_t limit   = (std::min)(recordSize, hdr->bytesInUse);
		bool           sawData = false;
		for (int guard = 0; guard < 512 && offset + sizeof(AttributeHeader) + sizeof(
			     ResidentAttribute) <= limit; ++guard)
		{
			const auto *attr = reinterpret_cast<const AttributeHeader *>(rec + offset);
			if (attr->type == 0xFFFFFFFFu) break;
			if (attr->length < sizeof(AttributeHeader) + sizeof(ResidentAttribute) ||
				offset + attr->length > recordSize)
				return false; // corrupt chain — bail the whole tier
			if (attr->type == 0x30u && !attr->nonResident) // $FILE_NAME
			{
				const auto *res = reinterpret_cast<const ResidentAttribute *>(rec + offset
					+ sizeof(AttributeHeader));
				if (res->valueLength >= 66 && offset + sizeof(AttributeHeader) + res->
					valueOffset + 66 <= recordSize)
				{
					const auto *fn = reinterpret_cast<const FileNameAttr *>(rec + offset +
						sizeof(AttributeHeader) + res->valueOffset);
					out.parentFrn   = fn->parentFrn & 0x0000FFFFFFFFFFFFull;
					out.hasFileName = true;
					out.hasReparse  = (fn->flags & 0x400u) != 0;
				}
			}
			else if (attr->type == 0x80u && !attr->nonResident) // $DATA
			{
				const auto *res = reinterpret_cast<const ResidentAttribute *>(rec + offset
					+ sizeof(AttributeHeader));
				// Only the UNNAMED stream counts toward the file payload.
				if (attr->nameLength == 0 && !sawData)
				{
					out.dataSize  = res->valueLength;
					out.allocSize = AlignUp(res->valueLength, 1);
					// cluster rounding applied by caller
					sawData       = true;
				}
			}
			else if (attr->type == 0x80u && attr->nonResident && attr->nameLength == 0 &&
				!sawData)
			{
				// Non-resident unnamed $DATA: real + allocated sizes sit at
				// fixed offsets inside the non-resident header.
				const uint8_t *nr = rec + offset;
				if (attr->length >= 64)
				{
					uint64_t realSize  = *reinterpret_cast<const uint64_t *>(nr + 0x30);
					uint64_t allocSize = *reinterpret_cast<const uint64_t *>(nr + 0x28);
					out.dataSize       = realSize;
					out.allocSize      = allocSize;
					sawData            = true;
				}
			}
			else if (attr->type == 0xC0u) // $REPARSE_POINT
			{
				out.hasReparse = true;
			}
			offset += attr->length;
		}
		return true;
	}

	// Apply the Update Sequence Array fixup in-place. Returns false on a
	// mismatch — the record is corrupt or the read was torn.
	inline bool ApplyUsaFixup(
		uint8_t *rec,
		uint32_t recordSize,
		uint16_t usaOffset,
		uint16_t usaCount)
	{
		if (usaCount == 0) return true;
		const uint32_t bytesPerSector = 512; // NTFS fixups are always sector-sized
		if (usaOffset + usaCount * 2 > recordSize) return false;
		const uint16_t *usa = reinterpret_cast<const uint16_t *>(rec + usaOffset);
		const uint16_t  seq = usa[0];
		for (uint16_t i = 1; i < usaCount; ++i)
		{
			const uint32_t tailOffset = i * bytesPerSector - 2;
			if (tailOffset + 2 > recordSize) return false;
			uint16_t *tail = reinterpret_cast<uint16_t *>(rec + tailOffset);
			if (*tail != seq) return false;
			*tail = usa[i];
		}
		return true;
	}
}

export class SizeScanWorker
{
public:
	SizeScanWorker() = default;

	SizeScanWorker(const SizeScanWorker &) = delete;

	SizeScanWorker &operator=(const SizeScanWorker &) = delete;

	~SizeScanWorker()
	{
		Cancel();
	}

	// Start an asynchronous scan. `paths` are the property targets; notifyHwnd
	// receives WM_APP_FILES_PROPS_SIZE (wParam = generation low bits) on every
	// throttled update and once with done=true at the end. Pass notifyHwnd =
	// nullptr for a purely polled scan (tests drive ScanSynchronously instead).
	void Start(HWND notifyHwnd, uint64_t gen, std::vector<std::wstring> paths)
	{
		Cancel();
		{
			std::lock_guard lock(mutex_);
			snapshot_            = {};
			snapshot_.generation = gen;
			paths_               = std::move(paths);
			notifyHwnd_          = notifyHwnd;
			cancelled_           = false;
		}
		thread_ = std::thread(&SizeScanWorker::Run, this, gen);
	}

	// Synchronous scan for tests/verification: same engine, no messages.
	// Returns the final snapshot (never touches notifyHwnd).
	SizeScanProgress ScanSynchronously(std::vector<std::wstring> paths)
	{
		{
			std::lock_guard lock(mutex_);
			snapshot_            = {};
			snapshot_.generation = 0;
			paths_               = std::move(paths);
			notifyHwnd_          = nullptr;
			cancelled_           = false;
		}
		Run(0);
		std::lock_guard lock(mutex_);
		return snapshot_;
	}

	void Cancel()
	{
		{
			std::lock_guard lock(mutex_);
			cancelled_ = true;
		}
		cv_.notify_all();
		if (thread_.joinable()) thread_.join();
	}

	SizeScanProgress Snapshot() const
	{
		std::lock_guard lock(mutex_);
		return snapshot_;
	}

	bool Cancelled() const
	{
		std::lock_guard lock(mutex_);
		return cancelled_;
	}

private:
	// --- shared accumulation ----------------------------------------------------
	void AddProgress(uint64_t logical, uint64_t onDisk, uint64_t files, uint64_t folders)
	{
		std::lock_guard lock(mutex_);
		snapshot_.logicalBytes += logical;
		snapshot_.onDiskBytes  += onDisk;
		snapshot_.fileCount    += files;
		snapshot_.folderCount  += folders;
	}

	void PublishThrottled(uint64_t gen, bool force)
	{
		if (!notifyHwnd_) return;
		const uint64_t now = GetTickCount64();
		if (!force && now - lastPost_ < 60) return;
		lastPost_ = now;
		PostMessageW(
			notifyHwnd_,
			WM_APP_FILES_PROPS_SIZE,
			static_cast<WPARAM>(gen & 0xFFFFFFFFu),
			0);
	}

	void Finish(uint64_t gen, bool usedMft)
	{
		{
			std::lock_guard lock(mutex_);
			snapshot_.done    = true;
			snapshot_.usedMft = usedMft;
		}
		if (notifyHwnd_)
			PostMessageW(
				notifyHwnd_,
				WM_APP_FILES_PROPS_SIZE,
				static_cast<WPARAM>(gen & 0xFFFFFFFFu),
				1);
	}

	void Run(uint64_t gen)
	{
		// Single directory target on a local NTFS volume → try Tier 1 first.
		bool                      mftOk = false;
		std::vector<std::wstring> targets;
		{
			std::lock_guard lock(mutex_);
			targets = paths_;
		}
		if (targets.size() == 1)
		{
			const DWORD attrs = GetFileAttributesW(targets[0].c_str());
			if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY))
				mftOk = TryScanSubtreeViaMft(targets[0], gen);
		}
		if (!mftOk && !Cancelled())
			ScanViaParallelLargeFetch(targets, gen);
		if (!Cancelled())
			Finish(gen, mftOk);
	}

	// --- Tier 1: raw $MFT scan --------------------------------------------------
	bool TryScanSubtreeViaMft(const std::wstring &dirPath, uint64_t gen)
	{
		using namespace sscan_detail;

		const std::wstring volRoot = VolumeRootForDrivePath(dirPath);
		if (volRoot.empty()) return false;

		// NTFS-only fast path.
		wchar_t            fsName[16]{};
		const std::wstring dosRoot = VolumeDosRootForDrivePath(dirPath);
		if (!GetVolumeInformationW(
				dosRoot.c_str(),
				nullptr,
				0,
				nullptr,
				nullptr,
				nullptr,
				fsName,
				static_cast<DWORD>(std::size(fsName))) ||
			lstrcmpiW(fsName, L"NTFS") != 0)
			return false;

		// Non-elevated processes get ERROR_ACCESS_DENIED here — that is the
		// designed silent fallthrough, never a UAC prompt.
		HANDLE vol = CreateFileW(
			volRoot.c_str(),
			GENERIC_READ,
			FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			nullptr,
			OPEN_EXISTING,
			0,
			nullptr);
		if (vol == INVALID_HANDLE_VALUE) return false;
		struct VolGuard
		{
			HANDLE h;

			~VolGuard()
			{
				CloseHandle(h);
			}
		} volGuard{vol};

		// Resolve the target directory's 48-bit FRN.
		HANDLE dir = CreateFileW(
			dirPath.c_str(),
			0,
			FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			nullptr,
			OPEN_EXISTING,
			FILE_FLAG_BACKUP_SEMANTICS,
			nullptr);
		if (dir == INVALID_HANDLE_VALUE) return false;
		FILE_ID_INFO idInfo{};
		const BOOL   idOk = GetFileInformationByHandleEx(
			dir,
			FileIdInfo,
			&idInfo,
			sizeof(idInfo));
		CloseHandle(dir);
		if (!idOk) return false;
		// NTFS file references live in the low 8 bytes of the 128-bit id;
		// the FRN itself is the low 48 bits of that.
		uint64_t rawId = 0;
		memcpy(&rawId, idInfo.FileId.Identifier, sizeof(rawId));
		const uint64_t targetFrn = rawId & 0x0000FFFFFFFFFFFFull;

		// Read the boot sector for geometry.
		NtfsBootSector boot{};
		DWORD          bytesRead = 0;
		LARGE_INTEGER  zero{};
		if (!SetFilePointerEx(vol, zero, nullptr, FILE_BEGIN) ||
			!ReadFile(vol, &boot, sizeof(boot), &bytesRead, nullptr) || bytesRead !=
			sizeof(boot))
			return false;
		if (boot.bytesPerSector == 0 || boot.sectorsPerCluster == 0) return false;
		const uint64_t clusterSize = static_cast<uint64_t>(boot.bytesPerSector) * boot.
				sectorsPerCluster;
		const uint32_t recordSize = boot.clustersPerFileRecord < 0
			                            ? (1u << static_cast<uint8_t>(-boot.
				                            clustersPerFileRecord))
			                            : static_cast<uint32_t>(boot.
				                            clustersPerFileRecord) * static_cast<uint32_t>
			                            (clusterSize);
		if (recordSize < 512 || recordSize > 65536) return false;

		// $MFT stream extents via retrieval pointers (fragmentation-safe).
		HANDLE mft = CreateFileW(
			(dosRoot + L"$MFT").c_str(),
			0,
			FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			nullptr,
			OPEN_EXISTING,
			0,
			nullptr);
		if (mft == INVALID_HANDLE_VALUE) return false;
		struct MftGuard
		{
			HANDLE h;

			~MftGuard()
			{
				CloseHandle(h);
			}
		} mftGuard{mft};

		uint8_t                   rpBuf[sizeof(RETRIEVAL_POINTERS_BUFFER) + 4096]{};
		STARTING_VCN_INPUT_BUFFER vcn{};
		DWORD                     rpBytes = 0;
		if (!DeviceIoControl(
			mft,
			FSCTL_GET_RETRIEVAL_POINTERS,
			&vcn,
			sizeof(vcn),
			rpBuf,
			sizeof(rpBuf),
			&rpBytes,
			nullptr))
			return false;
		const auto *rp = reinterpret_cast<const RETRIEVAL_POINTERS_BUFFER *>(rpBuf);
		if (rp->ExtentCount == 0 || rp->ExtentCount > 512) return false;

		NTFS_VOLUME_DATA_BUFFER volData{};
		DWORD                   vdBytes = 0;
		if (!DeviceIoControl(
			mft,
			FSCTL_GET_NTFS_VOLUME_DATA,
			nullptr,
			0,
			&volData,
			sizeof(volData),
			&vdBytes,
			nullptr))
			return false;
		const uint64_t mftFileSize = static_cast<uint64_t>(volData.MftValidDataLength.
			QuadPart);

		// Streaming pass: walk every record in MFT order.
		std::unordered_map<uint64_t, MftEntryInfo> entries;
		entries.reserve(1 << 16);
		std::vector<uint8_t> recBuf(recordSize);
		uint64_t             frn       = 0;
		uint64_t             consumed  = 0; // bytes of $MFT consumed so far
		const uint64_t       chunkSize = 4ull * 1024 * 1024;
		std::vector<uint8_t> chunk(static_cast<size_t>(chunkSize));

		// Extent table in byte units, precomputed once: extent e covers file
		// bytes [baseBytes[e], endBytes[e]) at volume offset
		// lcnBytes[e] + (fileOffset - baseBytes[e]). Reads must NEVER cross an
		// extent boundary — bytes beyond it live at a different LCN.
		struct ExtentBytes
		{
			uint64_t base, end, lcn;
		};
		std::vector<ExtentBytes> extents;
		{
			uint64_t base       = 0;
			bool     contiguous = true;
			for (DWORD e = 0; e < rp->ExtentCount; ++e)
			{
				const int64_t nextVcn = rp->Extents[e].NextVcn.QuadPart;
				const int64_t lcn     = rp->Extents[e].Lcn.QuadPart;
				if (nextVcn < 0 || lcn < 0)
				{
					contiguous = false;
					break;
				}
				const uint64_t end = static_cast<uint64_t>(nextVcn) * clusterSize;
				extents.push_back({base, end, static_cast<uint64_t>(lcn) * clusterSize});
				base = end;
			}
			if (!contiguous || extents.empty()) return false;
		}

		bool ok = true;
		while (consumed < mftFileSize && !Cancelled())
		{
			const ExtentBytes *ext = nullptr;
			for (const auto &cand: extents)
				if (consumed >= cand.base && consumed < cand.end)
				{
					ext = &cand;
					break;
				}
			if (!ext) break;

			const uint64_t volumeOffset = ext->lcn + (consumed - ext->base);
			// Clamp to record alignment, the extent end AND the stream end.
			uint64_t       toRead       = chunkSize - (chunkSize % recordSize);
			toRead                      = (std::min)(toRead, ext->end - consumed);
			toRead                      = (std::min)(toRead, mftFileSize - consumed);
			toRead                      -= toRead % recordSize;
			if (toRead < recordSize) break;

			LARGE_INTEGER pos{};
			pos.QuadPart = static_cast<LONGLONG>(volumeOffset);
			if (!SetFilePointerEx(vol, pos, nullptr, FILE_BEGIN))
			{
				ok = false;
				break;
			}
			DWORD got = 0;
			if (!ReadFile(
				vol,
				chunk.data(),
				static_cast<DWORD>(toRead),
				&got,
				nullptr) || got < recordSize)
			{
				ok = false;
				break;
			}
			const uint64_t records = got / recordSize;
			for (uint64_t r = 0; r < records; ++r, ++frn)
			{
				uint8_t *   rec = chunk.data() + r * recordSize;
				const auto *hdr = reinterpret_cast<const FileRecordHeader *>(rec);
				if (hdr->magic != 0x454C4946u)
				{
					// Unused tail records are zeroed; holes inside the MFT are
					// normal. A non-FILE magic is not fatal per-record: skip.
					continue;
				}
				memcpy(recBuf.data(), rec, recordSize);
				if (!ApplyUsaFixup(
					recBuf.data(),
					recordSize,
					hdr->usaOffset,
					hdr->usaCount))
					continue;
				MftEntryInfo info{};
				if (!ParseFileRecord(recBuf.data(), recordSize, info))
				{
					ok = false;
					break;
				}
				if (info.valid && info.inUse)
					entries.emplace(frn, info);
			}
			if (!ok) break;
			consumed += records * recordSize;
			if (records == 0) break;
			PublishThrottled(gen, false);
		}
		if (!ok || Cancelled()) return false;

		// Memoized ancestry resolution: IN subtree / OUT of subtree.
		//   IN  := the record IS the target or its parent chain reaches the
		//          target WITHOUT crossing a reparse-point directory.
		//   OUT := everything else, including junction contents whose outer
		//          parent chain re-enters the target (Tier-2 parity: Tier 2
		//          counts the junction shell but never its payload).
		std::unordered_map<uint64_t, uint8_t> memo; // 1 = in, 2 = out
		std::vector<uint64_t>                 chain;
		chain.reserve(64);
		auto resolve = [&](uint64_t node) -> bool
		{
			chain.clear();
			bool     outcome = false;
			uint64_t cur     = node;
			for (int depth = 0; depth < 512; ++depth)
			{
				if (cur == targetFrn)
				{
					outcome = true;
					break;
				}
				auto memoIt = memo.find(cur);
				if (memoIt != memo.end())
				{
					outcome = memoIt->second == 1;
					break;
				}
				auto it = entries.find(cur);
				if (it == entries.end() || !it->second.hasFileName) break;
				chain.push_back(cur);
				// Crossing a reparse point on the way up means the scan start
				// lived INSIDE a junction subtree — invisible to Tier 2.
				if (it->second.hasReparse && cur != node) break;
				cur = it->second.parentFrn;
			}
			for (uint64_t n: chain)
				memo.emplace(n, outcome ? 1 : 2);
			return outcome;
		};

		uint64_t logical = 0, onDisk = 0, files = 0, folders = 0;
		for (const auto &[id, info]: entries)
		{
			if (!info.inUse) continue;
			const bool isTarget = (id == targetFrn);
			bool       in       = isTarget;
			if (!in)
			{
				// Reparse-point directories themselves count as shell folders
				// when they sit inside the target — only their payload is cut.
				in = resolve(id);
			}
			if (!in) continue;
			// Junction/symlink directories count as a folder shell but never
			// contribute contents — same rule as Tier 2.
			if (info.isDirectory)
			{
				++folders;
				logical += info.dataSize;
				onDisk  += AlignUp(info.dataSize, clusterSize);
			}
			else
			{
				++files;
				logical += info.dataSize;
				onDisk  += info.allocSize
					           ? info.allocSize
					           : AlignUp(info.dataSize, clusterSize);
			}
		}
		// Sanity fence: an FRN that isn't even a directory in the table means
		// the scan drifted — refuse to publish garbage.
		auto targetIt = entries.find(targetFrn);
		if (targetIt == entries.end() || !targetIt->second.isDirectory) return false;

		AddProgress(logical, onDisk, files, folders);
		PublishThrottled(gen, true);
		return true;
	}

	// --- Tier 2: parallel work-stealing scanner -----------------------------------
	void ScanViaParallelLargeFetch(const std::vector<std::wstring> &roots, uint64_t gen)
	{
		struct WorkItem
		{
			std::wstring dir;
		};
		std::deque<WorkItem>    queue;
		std::mutex              qMutex;
		std::condition_variable qCv;
		std::atomic<uint64_t>   pending{0};
		std::atomic<bool>       failed{false};

		// Per-volume cluster-size cache (paths in one scan usually share it).
		std::mutex clusterMutex;
		std::unordered_map<std::wstring, uint64_t> clusterCache;
		auto clusterSizeFor = [&](const std::wstring &path) -> uint64_t
		{
			wchar_t volume[MAX_PATH + 8]{};
			if (!GetVolumePathNameW(
				path.c_str(),
				volume,
				static_cast<DWORD>(std::size(volume))))
				return 4096;
			std::wstring    key(volume);
			std::lock_guard lock(clusterMutex);
			auto            it = clusterCache.find(key);
			if (it != clusterCache.end()) return it->second;
			DWORD sectorsPerCluster = 0, bytesPerSector = 0, freeClusters = 0,
					totalClusters   = 0;
			uint64_t size           = 4096;
			if (GetDiskFreeSpaceW(
				key.c_str(),
				&sectorsPerCluster,
				&bytesPerSector,
				&freeClusters,
				&totalClusters) && sectorsPerCluster && bytesPerSector)
				size = static_cast<uint64_t>(sectorsPerCluster) * bytesPerSector;
			clusterCache.emplace(std::move(key), size);
			return size;
		};

		auto onDiskFor = [&](
			const WIN32_FIND_DATAW &fd,
			const std::wstring &    fullPath,
			uint64_t                cluster) -> uint64_t
		{
			const uint64_t logical = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.
					nFileSizeLow;
			// Compressed/sparse files need the real on-disk footprint; the
			// extra syscall only fires for those rare entries.
			if (fd.dwFileAttributes & (FILE_ATTRIBUTE_COMPRESSED |
				FILE_ATTRIBUTE_SPARSE_FILE))
			{
				DWORD       high = 0;
				const DWORD low  = GetCompressedFileSizeW(fullPath.c_str(), &high);
				if (low != INVALID_FILE_SIZE || GetLastError() == NO_ERROR)
					return (static_cast<uint64_t>(high) << 32) | low;
			}
			// NTFS residents smaller than one cluster still occupy one unit of
			// allocation granularity — except tiny resident files which live
			// inside the MFT itself. The shell's "size on disk" reports the
			// cluster-rounded figure for non-resident and 0..cluster for
			// resident; the cluster round is the pragmatic approximation.
			return sscan_detail::AlignUp(logical, cluster);
		};

		auto worker = [&]()
		{
			for (;;)
			{
				WorkItem item;
				{
					std::unique_lock lock(qMutex);
					qCv.wait(
						lock,
						[&]
						{
							return queue.empty() == false || pending.load() == 0;
						});
					if (queue.empty()) return; // pending == 0 → scan complete
					item = std::move(queue.front());
					queue.pop_front();
				}

				uint64_t       logical = 0, onDisk = 0, files = 0, folders = 0;
				const uint64_t cluster = clusterSizeFor(item.dir);
				std::wstring   pattern = item.dir;
				if (!pattern.empty() && pattern.back() != L'\\') pattern += L'\\';
				pattern += L'*';

				WIN32_FIND_DATAW fd{};
				HANDLE           h = FindFirstFileExW(
					pattern.c_str(),
					FindExInfoBasic,
					&fd,
					FindExSearchNameMatch,
					nullptr,
					FIND_FIRST_EX_LARGE_FETCH);
				if (h != INVALID_HANDLE_VALUE)
				{
					do
					{
						if (Cancelled())
						{
							FindClose(h);
							return;
						}
						if (fd.cFileName[0] == L'.' &&
							(fd.cFileName[1] == L'\0' ||
								(fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0')))
							continue;
						std::wstring full = item.dir;
						if (!full.empty() && full.back() != L'\\') full += L'\\';
						full += fd.cFileName;

						const uint64_t size = (static_cast<uint64_t>(fd.nFileSizeHigh) <<
							32) | fd.nFileSizeLow;
						if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
						{
							++folders;
							logical += size;
							onDisk  += sscan_detail::AlignUp(size, cluster);
							// Reparse points are folder shells — never descend.
							if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0)
							{
								std::lock_guard lock(qMutex);
								queue.push_back({std::move(full)});
								pending.fetch_add(1);
								qCv.notify_one();
							}
						}
						else
						{
							++files;
							logical += size;
							onDisk  += onDiskFor(fd, full, cluster);
						}
					} while (FindNextFileW(h, &fd));
					FindClose(h);
				}
				// ACCESS_DENIED / not-found directories are silently skipped —
				// the scan reports what it can see, mirroring GNOME.

				AddProgress(logical, onDisk, files, folders);
				PublishThrottled(gen, false);
				if (pending.fetch_sub(1) == 1)
					qCv.notify_all();
			}
		};

		// Seed the queue: each root directory is one unit of work; root FILES
		// (multi-selection may include them) fold in directly. The root
		// directory ITSELF is never counted — folder/file counts describe the
		// CONTENT of the scan targets, not the targets' own shells.
		uint64_t seedLogical = 0, seedOnDisk = 0, seedFiles = 0, seedFolders = 0;
		for (const auto &root: roots)
		{
			WIN32_FILE_ATTRIBUTE_DATA attrs{};
			if (!GetFileAttributesExW(root.c_str(), GetFileExInfoStandard, &attrs))
				continue;
			const uint64_t size = (static_cast<uint64_t>(attrs.nFileSizeHigh) << 32) |
					attrs.nFileSizeLow;
			if (attrs.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
			{
				if ((attrs.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0)
				{
					std::lock_guard lock(qMutex);
					queue.push_back({root});
					pending.fetch_add(1);
				}
				else
				{
					// A reparse-point ROOT is a leaf shell: its own size only.
					seedLogical += size;
					seedOnDisk  += sscan_detail::AlignUp(size, clusterSizeFor(root));
				}
			}
			else
			{
				++seedFiles;
				seedLogical            += size;
				const uint64_t cluster = clusterSizeFor(root);
				uint64_t       disk    = sscan_detail::AlignUp(size, cluster);
				if (attrs.dwFileAttributes & (FILE_ATTRIBUTE_COMPRESSED |
					FILE_ATTRIBUTE_SPARSE_FILE))
				{
					DWORD       high = 0;
					const DWORD low  = GetCompressedFileSizeW(root.c_str(), &high);
					if (low != INVALID_FILE_SIZE || GetLastError() == NO_ERROR)
						disk = (static_cast<uint64_t>(high) << 32) | low;
				}
				seedOnDisk += disk;
			}
		}
		AddProgress(seedLogical, seedOnDisk, seedFiles, seedFolders);

		const unsigned           hw      = std::thread::hardware_concurrency();
		const unsigned           threads = (std::clamp)(hw, 2u, 8u);
		std::vector<std::thread> pool;
		pool.reserve(threads);
		for (unsigned i = 0; i < threads; ++i)
			pool.emplace_back(worker);
		for (auto &t: pool) t.join();
	}

	mutable std::mutex        mutex_;
	SizeScanProgress          snapshot_;
	std::vector<std::wstring> paths_;
	HWND                      notifyHwnd_{nullptr};
	bool                      cancelled_{false};
	std::thread               thread_;
	std::condition_variable   cv_;
	uint64_t                  lastPost_{0};
};

// ---------------------------------------------------------------------------
// FileHashWorker — single-file SHA-256 over the builtin CNG provider
// (bcrypt.dll, zero third-party dependencies). Streams 1 MiB chunks with
// FILE_FLAG_SEQUENTIAL_SCAN and publishes a lowercase hex digest.
// ---------------------------------------------------------------------------

export class FileHashWorker
{
public:
	FileHashWorker() = default;

	FileHashWorker(const FileHashWorker &) = delete;

	FileHashWorker &operator=(const FileHashWorker &) = delete;

	~FileHashWorker()
	{
		Cancel();
	}

	void StartSha256(HWND notifyHwnd, uint64_t gen, std::wstring filePath)
	{
		Cancel();
		{
			std::lock_guard lock(mutex_);
			snapshot_            = {};
			snapshot_.generation = gen;
			path_                = std::move(filePath);
			notifyHwnd_          = notifyHwnd;
			cancelled_           = false;
		}
		thread_ = std::thread(&FileHashWorker::Run, this, gen);
	}

	// Synchronous digest for tests — no messages, returns the final snapshot.
	Sha256Progress ComputeSha256Synchronously(const std::wstring &filePath)
	{
		{
			std::lock_guard lock(mutex_);
			snapshot_   = {};
			path_       = filePath;
			notifyHwnd_ = nullptr;
			cancelled_  = false;
		}
		Run(0);
		std::lock_guard lock(mutex_);
		return snapshot_;
	}

	void Cancel()
	{
		{
			std::lock_guard lock(mutex_);
			cancelled_ = true;
		}
		if (thread_.joinable()) thread_.join();
	}

	Sha256Progress Snapshot() const
	{
		std::lock_guard lock(mutex_);
		return snapshot_;
	}

private:
	bool Cancelled() const
	{
		std::lock_guard lock(mutex_);
		return cancelled_;
	}

	void Run(uint64_t gen)
	{
		BCRYPT_ALG_HANDLE  alg     = nullptr;
		BCRYPT_HASH_HANDLE hash    = nullptr;
		HANDLE             file    = INVALID_HANDLE_VALUE;
		auto               cleanup = [&]
		{
			if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
			if (hash) BCryptDestroyHash(hash);
			if (alg) BCryptCloseAlgorithmProvider(alg, 0);
		};

		bool         error = true;
		std::wstring hex;
		do
		{
			if (BCryptOpenAlgorithmProvider(
				&alg,
				BCRYPT_SHA256_ALGORITHM,
				nullptr,
				0) != 0) break;
			DWORD objLen = 0, hashLen = 0, cb = 0;
			if (BCryptGetProperty(
				alg,
				BCRYPT_OBJECT_LENGTH,
				reinterpret_cast<PUCHAR>(&objLen),
				sizeof(objLen),
				&cb,
				0) != 0)
				break;
			if (BCryptGetProperty(
				alg,
				BCRYPT_HASH_LENGTH,
				reinterpret_cast<PUCHAR>(&hashLen),
				sizeof(hashLen),
				&cb,
				0) != 0)
				break;
			std::vector<uint8_t> obj(objLen), digest(hashLen);
			if (BCryptCreateHash(
				alg,
				&hash,
				obj.data(),
				objLen,
				nullptr,
				0,
				0) != 0) break;

			std::wstring path;
			{
				std::lock_guard lock(mutex_);
				path = path_;
			}
			file = CreateFileW(
				path.c_str(),
				GENERIC_READ,
				FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
				nullptr,
				OPEN_EXISTING,
				FILE_FLAG_SEQUENTIAL_SCAN,
				nullptr);
			if (file == INVALID_HANDLE_VALUE) break;

			LARGE_INTEGER total{};
			if (!GetFileSizeEx(file, &total)) break;
			std::vector<uint8_t> buf(1u << 20);
			uint64_t             done = 0;
			for (;;)
			{
				if (Cancelled())
				{
					cleanup();
					return;
				}
				DWORD got = 0;
				if (!ReadFile(
					file,
					buf.data(),
					static_cast<DWORD>(buf.size()),
					&got,
					nullptr)) break;
				if (got == 0)
				{
					error = false;
					break; // EOF
				}
				if (BCryptHashData(hash, buf.data(), got, 0) != 0) break;
				done += got;
				{
					std::lock_guard lock(mutex_);
					snapshot_.fraction = total.QuadPart > 0
						                     ? (std::min)(
							                     1.f,
							                     static_cast<float>(static_cast<double>(
									                     done) /
								                     static_cast<double>(total.QuadPart)))
						                     : 1.f;
				}
				if (notifyHwnd_)
				{
					const uint64_t now = GetTickCount64();
					if (now - lastPost_ >= 80)
					{
						lastPost_ = now;
						PostMessageW(
							notifyHwnd_,
							WM_APP_FILES_PROPS_HASH,
							static_cast<WPARAM>(gen & 0xFFFFFFFFu),
							0);
					}
				}
			}
			if (error) break;
			if (BCryptFinishHash(
				hash,
				digest.data(),
				static_cast<ULONG>(digest.size()),
				0) != 0)
			{
				error = true;
				break;
			}
			static constexpr wchar_t kHex[] = L"0123456789abcdef";
			hex.reserve(digest.size() * 2);
			for (uint8_t b: digest)
			{
				hex += kHex[b >> 4];
				hex += kHex[b & 0xF];
			}
		} while (false);
		cleanup();

		{
			std::lock_guard lock(mutex_);
			snapshot_.done      = true;
			snapshot_.error     = error;
			snapshot_.hexDigest = error ? std::wstring{} : hex;
			if (!error) snapshot_.fraction = 1.f;
		}
		if (notifyHwnd_)
			PostMessageW(
				notifyHwnd_,
				WM_APP_FILES_PROPS_HASH,
				static_cast<WPARAM>(gen & 0xFFFFFFFFu),
				1);
	}

	mutable std::mutex mutex_;
	Sha256Progress     snapshot_;
	std::wstring       path_;
	HWND               notifyHwnd_{nullptr};
	bool               cancelled_{false};
	std::thread        thread_;
	uint64_t           lastPost_{0};
};
