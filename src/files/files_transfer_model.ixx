module;
#include <algorithm>
#include <cwctype>
#include <cwchar>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

export module files.transfer_model;

// ---------------------------------------------------------------------------
// files.transfer_model — pure transfer-queue logic for UnderwayFiles (M2).
// Zero Win32, zero disk I/O: every function is string/container math over
// injected inputs so the unit tests can pin every behaviour offline. The
// Win32 backend (files.transfer) consumes these primitives; the UI layer
// renders snapshots already formatted here — it never concatenates itself.
// ---------------------------------------------------------------------------

export enum class TransferKind { Copy, Move, Trash, PermanentDelete };

export enum class TransferStatus
{
	Queued, Scanning, Running, Paused, WaitingConflict, Completed, Canceled, Failed
};

export enum class ConflictChoice { Ask, Overwrite, Skip, KeepBoth };

export struct TransferTaskSnapshot
{
	uint64_t       id{0};
	TransferKind   kind{TransferKind::Copy};
	TransferStatus status{TransferStatus::Queued};
	std::wstring   headline; // model-formatted; the UI never stitches
	std::wstring   destinationDir;
	uint64_t       totalBytes{0}, doneBytes{0};
	uint32_t       totalItems{0}, doneItems{0};
	double         bytesPerSec{0.0};
	bool           hasConflict{false};
	std::wstring   conflictTargetName; // only meaningful while WaitingConflict
	std::wstring   errorText;          // only meaningful while Failed
};

export struct AggregateTransferState
{
	bool  hasAny{false};        // any undismissed task — drives transferBtn visibility
	bool  hasActive{false};     // Running/Scanning/Paused/WaitingConflict
	bool  hasConflict{false};   // any task waiting on a conflict decision
	float overallProgress{0.f}; // ΣdoneBytes / ΣtotalBytes clamped to [0,1]
};

// --- path shape analysis -------------------------------------------------------

namespace transfer_paths
{
	inline std::wstring NormalizeSlashes(std::wstring_view path)
	{
		std::wstring p(path);
		for (auto &ch: p)
			if (ch == L'/') ch = L'\\';
		while (p.size() > 1 && p.back() == L'\\') p.pop_back();
		return p;
	}

	inline bool EqualsNoCase(std::wstring_view a, std::wstring_view b)
	{
		if (a.size() != b.size()) return false;
		for (size_t i = 0; i < a.size(); ++i)
			if (std::towlower(a[i]) != std::towlower(b[i])) return false;
		return true;
	}

	// "\\server\share" root prefix of a UNC path, or empty when the input is
	// not a UNC path / is the bare "\\server" fragment.
	inline std::wstring UncRoot(std::wstring_view path)
	{
		if (path.size() < 4 || path[0] != L'\\' || path[1] != L'\\') return {};
		const size_t serverEnd = path.find(L'\\', 2);
		if (serverEnd == std::wstring_view::npos) return {};
		const size_t shareEnd = path.find(L'\\', serverEnd + 1);
		return std::wstring(
			shareEnd == std::wstring_view::npos ? path : path.substr(0, shareEnd));
	}

	inline bool IsDrivePath(std::wstring_view path)
	{
		return path.size() >= 2 && std::iswalpha(path[0]) && path[1] == L':';
	}
}

// Cheap string-level volume heuristic: two drive-letter paths match by their
// (case-insensitive) letter; two UNC paths match by their "\\server\share"
// root. Mixed or unrecognised shapes conservatively report false — the Win32
// backend re-verifies with GetVolumePathNameW inside the same-volume branch,
// so a false negative only costs the copy fallback, never correctness.
export inline bool ArePathsLikelySameVolume(std::wstring_view a, std::wstring_view b)
{
	const std::wstring na     = transfer_paths::NormalizeSlashes(a);
	const std::wstring nb     = transfer_paths::NormalizeSlashes(b);
	const bool         aDrive = transfer_paths::IsDrivePath(na);
	const bool         bDrive = transfer_paths::IsDrivePath(nb);
	if (aDrive && bDrive)
		return std::towlower(na[0]) == std::towlower(nb[0]);
	if (!aDrive && !bDrive)
	{
		const std::wstring ra = transfer_paths::UncRoot(na);
		const std::wstring rb = transfer_paths::UncRoot(nb);
		return !ra.empty() && !rb.empty() && transfer_paths::EqualsNoCase(ra, rb);
	}
	return false;
}

// True when dstDir IS src or lives inside it — the guard against copying a
// directory into one of its own descendants (an infinite-growth trap).
export inline bool IsSameOrDescendantPath(std::wstring_view src, std::wstring_view dstDir)
{
	const std::wstring s = transfer_paths::NormalizeSlashes(src);
	const std::wstring d = transfer_paths::NormalizeSlashes(dstDir);
	if (transfer_paths::EqualsNoCase(s, d)) return true;
	// Boundary-strict prefix: "D:\a" must NOT match "D:\ab".
	return d.size() > s.size() && d[s.size()] == L'\\' &&
			transfer_paths::EqualsNoCase(d.substr(0, s.size()), s);
}

// Parent directory of a normalized path, "" at roots (mirrors
// files.model::ParentDirectoryPath — kept local so this module stays
// independent of the navigation layer).
inline std::wstring TransferParentDir(std::wstring_view path)
{
	const std::wstring p = transfer_paths::NormalizeSlashes(path);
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

// True when srcPath's own parent IS dstDir — the same-folder self-paste case
// that silently auto-renames instead of asking about a conflict.
export inline bool IsSameParentDirectory(
	std::wstring_view srcPath,
	std::wstring_view dstDir)
{
	const std::wstring parent = TransferParentDir(srcPath);
	if (parent.empty()) return false;
	return transfer_paths::EqualsNoCase(parent, transfer_paths::NormalizeSlashes(dstDir));
}

// --- name generation / validation ---------------------------------------------

// Splits "archive.tar.gz" into stem "archive.tar" + extension ".gz" — ONLY
// the last dot suffix counts as the extension. A leading dot at position 0
// (".gitignore") is part of the stem, never an extension marker.
inline std::pair<std::wstring_view, std::wstring_view> SplitStemExtension(
	std::wstring_view name)
{
	const size_t dot = name.find_last_of(L'.');
	if (dot == std::wstring_view::npos || dot == 0)
		return {name, {}};
	return {name.substr(0, dot), name.substr(dot)};
}

// First collision-free variant of `desiredName` inside the directory the
// `exists` probe interrogates: files gain " (n)" before their extension,
// directories/bare names append it directly, counting up from 1.
export inline std::wstring GenerateUniqueName(
	std::wstring_view                             desiredName,
	bool                                          isDirectory,
	const std::function<bool(std::wstring_view)> &exists)
{
	if (!exists(desiredName)) return std::wstring(desiredName);
	const auto [stem, ext] = isDirectory
		                         ? std::pair<std::wstring_view, std::wstring_view>{
			                         desiredName,
			                         {}
		                         }
		                         : SplitStemExtension(desiredName);
	for (int n = 1; n < 10000; ++n)
	{
		std::wstring candidate(stem);
		candidate += L" (";
		candidate += std::to_wstring(n);
		candidate += L')';
		candidate += ext;
		if (!exists(candidate)) return candidate;
	}
	// Unreachable in practice; a defensive tail keeps the contract total.
	return std::wstring(desiredName);
}

// Windows filename legality. Empty/all-space names, lone dots, the seven
// shell-reserved characters, control characters, trailing dots/spaces and
// the DOS device names (with or without an extension) are all rejected.
export inline bool ValidateWindowsFileName(std::wstring_view name, std::wstring &outError)
{
	outError.clear();
	if (name.empty() || name.find_first_not_of(L' ') == std::wstring_view::npos)
	{
		outError = L"Name cannot be empty";
		return false;
	}
	if (name == L"." || name == L"..")
	{
		outError = L"Name cannot be a navigation dot";
		return false;
	}
	for (const wchar_t ch: name)
	{
		if (ch < 0x20)
		{
			outError = L"Name contains a control character";
			return false;
		}
		if (wcschr(L"<>\"/\\|?*", ch) != nullptr)
		{
			outError = L"A name can't contain <>\"/\\|?*";
			return false;
		}
	}
	if (name.back() == L'.' || name.back() == L' ')
	{
		outError = L"Name cannot end with a dot or space";
		return false;
	}
	// Reserved DOS devices: the check applies to the stem so "con.txt" is
	// just as illegal as "con".
	const auto [stem, ext] = SplitStemExtension(name);
	(void) ext;
	std::wstring upper(stem);
	for (auto &ch: upper) ch = static_cast<wchar_t>(std::towupper(ch));
	static const wchar_t *kDevices[] = {
		L"CON",
		L"PRN",
		L"AUX",
		L"NUL",
		L"COM1",
		L"COM2",
		L"COM3",
		L"COM4",
		L"COM5",
		L"COM6",
		L"COM7",
		L"COM8",
		L"COM9",
		L"LPT1",
		L"LPT2",
		L"LPT3",
		L"LPT4",
		L"LPT5",
		L"LPT6",
		L"LPT7",
		L"LPT8",
		L"LPT9",
	};
	for (const wchar_t *device: kDevices)
	{
		if (upper == device)
		{
			outError = L"That name is reserved by Windows";
			return false;
		}
	}
	return true;
}

// Initial selection for the inline rename editor, as UTF-16 code-unit
// (start, length). Directories and extension-less names select everything;
// dotfiles whose ONLY dot leads (".gitignore") also select everything;
// regular files select just the stem so typing keeps the extension.
export inline std::pair<size_t, size_t> InitialRenameSelectionRange(
	std::wstring_view name,
	bool              isDirectory)
{
	if (isDirectory) return {0, name.size()};
	const size_t dot = name.find_last_of(L'.');
	if (dot == std::wstring_view::npos || dot == 0) return {0, name.size()};
	return {0, dot};
}

// --- presentation strings -------------------------------------------------------

inline std::wstring FormatThousands(uint64_t value)
{
	std::wstring digits = std::to_wstring(value);
	for (ptrdiff_t i = static_cast<ptrdiff_t>(digits.size()) - 3; i > 0; i -= 3)
		digits.insert(static_cast<size_t>(i), 1, L',');
	return digits;
}

// Task row headline. Single item: the verb + the item's own name; several
// items collapse into a count — never a marketing word.
export inline std::wstring FormatTransferHeadline(
	TransferKind      kind,
	size_t            topLevelCount,
	std::wstring_view singleName)
{
	const wchar_t *verb = kind == TransferKind::Copy
		                      ? L"Copying"
		                      : kind == TransferKind::Move
			                        ? L"Moving"
			                        : L"Deleting";
	std::wstring out(verb);
	out += L' ';
	if (topLevelCount <= 1)
		out += singleName;
	else
	{
		out += FormatThousands(topLevelCount);
		out += L" items";
	}
	return out;
}

// Live transfer rate. Sub-MB rates keep one decimal mirroring FormatFileSize;
// MB/s is integer, GB/s keeps one decimal with trailing zeros stripped.
export inline std::wstring FormatTransferSpeed(double bytesPerSec)
{
	wchar_t buf[64]{};
	if (!(bytesPerSec > 0.0))
		return L"0 B/s";
	if (bytesPerSec >= 1024.0 * 1024.0 * 1024.0)
	{
		const double gb = bytesPerSec / (1024.0 * 1024.0 * 1024.0);
		// One decimal, trailing ".0" stripped ("2.0 GB/s" → "2 GB/s").
		swprintf_s(buf, L"%.1f", gb);
		std::wstring digits(buf);
		if (digits.size() >= 2 && digits.compare(digits.size() - 2, 2, L".0") == 0)
			digits.resize(digits.size() - 2);
		return digits + L" GB/s";
	}
	if (bytesPerSec >= 1024.0 * 1024.0)
	{
		swprintf_s(buf, L"%.0f MB/s", bytesPerSec / (1024.0 * 1024.0));
		return buf;
	}
	if (bytesPerSec >= 1024.0)
	{
		const double kb = bytesPerSec / 1024.0;
		if (kb >= 100.0) swprintf_s(buf, L"%.0f KB/s", kb);
		else swprintf_s(buf, L"%.1f KB/s", kb);
		return buf;
	}
	swprintf_s(buf, L"%.0f B/s", bytesPerSec);
	return buf;
}

// --- aggregation + rate estimation ------------------------------------------------

export inline AggregateTransferState ComputeAggregateTransfer(
	const std::vector<TransferTaskSnapshot> &tasks)
{
	AggregateTransferState agg{};
	uint64_t               totalBytes = 0, doneBytes = 0;
	for (const auto &task: tasks)
	{
		agg.hasAny = true;
		switch (task.status)
		{
			case TransferStatus::Scanning:
			case TransferStatus::Running:
			case TransferStatus::Paused:
			case TransferStatus::WaitingConflict:
				agg.hasActive = true;
				break;
			default:
				break;
		}
		if (task.status == TransferStatus::WaitingConflict) agg.hasConflict = true;
		// Canceled/failed work no longer counts toward the remaining bar.
		if (task.status == TransferStatus::Queued || task.status ==
			TransferStatus::Scanning ||
			task.status == TransferStatus::Running || task.status ==
			TransferStatus::Paused ||
			task.status == TransferStatus::WaitingConflict || task.status ==
			TransferStatus::Completed)
		{
			totalBytes += task.totalBytes;
			doneBytes  += task.doneBytes;
		}
	}
	if (totalBytes > 0)
	{
		const double ratio = static_cast<double>(doneBytes) / static_cast<double>(
			totalBytes);
		agg.overallProgress = static_cast<float>((std::clamp)(ratio, 0.0, 1.0));
	}
	return agg;
}

// Exponentially-smoothed byte-rate estimator. The caller feeds cumulative
// byte counters at a steady cadence; the first sample only primes the
// baseline (a rate needs two points in time), afterwards each sample blends
// into the EMA with alpha = 0.3 so a single bursty block never whipsaws the
// displayed rate.
export struct SpeedTracker
{
	void AddSample(uint64_t totalBytes, double secondsNow)
	{
		if (!primed_)
		{
			primed_      = true;
			lastBytes_   = totalBytes;
			lastSeconds_ = secondsNow;
			return;
		}
		const double dt = secondsNow - lastSeconds_;
		if (dt > 1e-6)
		{
			const double delta = totalBytes >= lastBytes_
				                     ? static_cast<double>(totalBytes - lastBytes_)
				                     : 0.0;
			const double instantaneous = delta / dt;
			ema_                       = emaInitialized_
				                             ? 0.3 * instantaneous + 0.7 * ema_
				                             : instantaneous;
			emaInitialized_ = true;
		}
		lastBytes_   = totalBytes;
		lastSeconds_ = secondsNow;
	}

	double SmoothedBytesPerSec() const
	{
		return emaInitialized_ ? ema_ : 0.0;
	}

	void Reset()
	{
		primed_         = false;
		emaInitialized_ = false;
		ema_            = 0.0;
		lastBytes_      = 0;
		lastSeconds_    = 0.0;
	}

private:
	bool     primed_{false};
	bool     emaInitialized_{false};
	double   ema_{0.0};
	uint64_t lastBytes_{0};
	double   lastSeconds_{0.0};
};
