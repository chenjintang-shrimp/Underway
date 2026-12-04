//
// shell.file_search — pure path/assoc logic plus the asynchronous Windows
// Search (WSearch / SystemIndex) worker thread backing the Spotlight file
// results. Everything Windows/OLE-DB lives in the global module fragment;
// GUIDs are defined as anonymous-namespace constexpr literals because
// INITGUID breaks under clang modules (duplicate/missing symbols).
//
module;
#include <Windows.h>
#include <cwctype>
#include <cwchar>
#include <string>
#include <string_view>
#include <vector>
#include <cstdint>
#include <filesystem>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <system_error>
#include <oledb.h>
#include <msdasc.h>
#include <searchapi.h>
#include <wrl/client.h>

export module shell.file_search;
import shell.log;

export inline constexpr UINT WM_APP_SEARCH_RESULTS = WM_APP + 10;

export struct FileSearchEntry
{
	std::wstring name;      // file or folder name
	std::wstring fullPath;  // full physical path
	std::wstring parentDir; // parent directory path
	std::wstring extension;
	// lowercase extension incl. dot (L".pdf"); empty for directories
	bool         isDirectory{false};
	bool         fromIndex{false}; // true = Windows Search, false = Path Browse
};

// True for drive-letter paths (D:\, c:/Users) and home shortcuts (~, ~\...).
// Bare UNC (\\server) is deliberately excluded: enumerating SMB shares on the
// UI thread can stall input for seconds.
export bool IsPathQuery(std::wstring_view query);

// Trims whitespace, expands a leading ~ to USERPROFILE, normalizes / to \.
export std::wstring ExpandUserPath(std::wstring_view query);

// Lists and fuzzy-filters the direct children of the directory implied by
// `query` (synchronous, scan-capped, meant for the UI thread).
export std::vector<FileSearchEntry> QueryPathDirectory(
	std::wstring_view query,
	size_t            maxResults = 32);

// Collapses USERPROFILE to ~ and ellipsizes the middle of overlong paths.
export std::wstring ShortenDisplayPath(std::wstring_view fullPath, size_t maxChars = 46);

// Expands a shell association command template ("%1"/%1/%L/%V/%* semantics)
// into a concrete exe + argument string for CreateProcess.
export bool ExpandAssocCommand(
	std::wstring_view commandTemplate,
	std::wstring_view filePath,
	std::wstring &    outExe,
	std::wstring &    outArgs);

// Fallback SQL for the SystemIndex when ISearchQueryHelper is unavailable.
export std::wstring BuildWindowsSearchSql(
	std::wstring_view query,
	size_t            maxResults = 12);

// Pure string construction of a SystemIndex SQL query scoped to a directory
// subtree: "D:\sectl\GoingThrough" -> SCOPE='file:D:/sectl/GoingThrough'.
// Backslashes become forward slashes, single quotes are doubled, control
// characters are stripped.
export std::wstring BuildScopedWindowsSearchSql(
	std::wstring_view rootDir,
	std::wstring_view query,
	size_t            maxResults = 100);

// Runs one synchronous scoped SystemIndex OLE DB query; the caller must invoke
// it on a worker thread in STA. Returns false when Windows Search is
// unavailable, the connection fails or the query errors out — the caller then
// falls back to a filesystem scan. On success `out` receives the hits.
export bool QueryScopedWindowsSearch(
	std::wstring_view             rootDir,
	std::wstring_view             query,
	std::vector<FileSearchEntry> &out,
	size_t                        maxResults = 100);

// Background STA worker querying the Windows Search index with a 120ms
// debounce; results are posted back as WM_APP_SEARCH_RESULTS(generation).
export class WindowsSearchWorker
{
public:
	~WindowsSearchWorker();

	void Start(HWND targetHwnd);

	void Stop();

	void Request(uint64_t generation, std::wstring query);

	// empty query = cancel in-flight
	// Thread-safe fetch of the latest completed batch; true only when the
	// completed generation equals expectedGen.
	bool TakeResults(uint64_t expectedGen, std::vector<FileSearchEntry> &out);

private:
	void ThreadMain();

	void EnsureConnection();

	std::vector<FileSearchEntry> RunQuery(const std::wstring &query);

	std::mutex                   mutex_;
	std::condition_variable      cv_;
	HWND                         targetHwnd_{nullptr};
	std::thread                  thread_;
	uint64_t                     pendingGen_{0};
	uint64_t                     consumedGen_{0};
	uint64_t                     readyGen_{0};
	std::wstring                 pendingQuery_;
	std::vector<FileSearchEntry> readyResults_;
	bool                         stop_{false};
	bool                         degraded_{false};
	bool                         loggedFailure_{false};
};

module :private;

namespace
{
	// --- GUID literals verified against the 10.0.26100.0 SDK headers -----------
	// (msdasc.h, oledb.h trailing IID table, searchapi.h MIDL_INTERFACE/DECLSPEC_UUID)
	constexpr GUID kClsIdMsdainitialize = {
		0x2206cdb0,
		0x19c1,
		0x11d1,
		{0x89, 0xe0, 0x00, 0xc0, 0x4f, 0xd7, 0xa8, 0x29}
	};
	constexpr GUID kIidIDataInitialize = {
		0x2206ccb1,
		0x19c1,
		0x11d1,
		{0x89, 0xe0, 0x00, 0xc0, 0x4f, 0xd7, 0xa8, 0x29}
	};
	constexpr GUID kDbGuidDefault = {
		0xc8b521fb,
		0x5cf3,
		0x11ce,
		{0xad, 0xe5, 0x00, 0xaa, 0x00, 0x44, 0x77, 0x3d}
	};
	constexpr GUID kIidIDBInitialize = {
		0x0c733a8b,
		0x2a1c,
		0x11ce,
		{0xad, 0xe5, 0x00, 0xaa, 0x00, 0x44, 0x77, 0x3d}
	};
	constexpr GUID kIidIDBCreateSession = {
		0x0c733a5d,
		0x2a1c,
		0x11ce,
		{0xad, 0xe5, 0x00, 0xaa, 0x00, 0x44, 0x77, 0x3d}
	};
	constexpr GUID kIidIDBCreateCommand = {
		0x0c733a1d,
		0x2a1c,
		0x11ce,
		{0xad, 0xe5, 0x00, 0xaa, 0x00, 0x44, 0x77, 0x3d}
	};
	constexpr GUID kIidICommandText = {
		0x0c733a27,
		0x2a1c,
		0x11ce,
		{0xad, 0xe5, 0x00, 0xaa, 0x00, 0x44, 0x77, 0x3d}
	};
	constexpr GUID kIidIAccessor = {
		0x0c733a8c,
		0x2a1c,
		0x11ce,
		{0xad, 0xe5, 0x00, 0xaa, 0x00, 0x44, 0x77, 0x3d}
	};
	constexpr GUID kIidIRowset = {
		0x0c733a7c,
		0x2a1c,
		0x11ce,
		{0xad, 0xe5, 0x00, 0xaa, 0x00, 0x44, 0x77, 0x3d}
	};
	constexpr GUID kClsIdCSearchManager = {
		0x7d096c5f,
		0xac08,
		0x4f1f,
		{0xbe, 0xb7, 0x5c, 0x22, 0xc5, 0x17, 0xce, 0x39}
	};
	constexpr GUID kIidISearchManager = {
		0xab310581,
		0xac80,
		0x11d1,
		{0x8d, 0xf3, 0x00, 0xc0, 0x4f, 0xb6, 0xef, 0x69}
	};
	constexpr GUID kIidISearchCatalogManager = {
		0xab310581,
		0xac80,
		0x11d1,
		{0x8d, 0xf3, 0x00, 0xc0, 0x4f, 0xb6, 0xef, 0x50}
	};
	constexpr GUID kIidISearchQueryHelper = {
		0xab310581,
		0xac80,
		0x11d1,
		{0x8d, 0xf3, 0x00, 0xc0, 0x4f, 0xb6, 0xef, 0x63}
	};

	// Generic COM query helper: the classic OLE DB interfaces carry no uuid
	// attribute, so IID_PPV_ARGS/__uuidof cannot be used for them.
	template<typename T>
	bool FsQueryInterface(IUnknown *src, const GUID &iid, Microsoft::WRL::ComPtr<T> &out)
	{
		out.Reset();
		if (!src) return false;
		void *raw = nullptr;
		if (FAILED(src->QueryInterface(iid, &raw)) || !raw) return false;
		out.Attach(static_cast<T *>(raw));
		return true;
	}

	std::wstring FsLower(std::wstring_view text)
	{
		std::wstring out(text);
		for (auto &ch: out)
			ch = static_cast<wchar_t>(std::towlower(ch));
		return out;
	}

	bool FsStartsWithCI(std::wstring_view text, std::wstring_view prefix)
	{
		if (prefix.size() > text.size()) return false;
		for (size_t i = 0; i < prefix.size(); ++i)
			if (std::towlower(text[i]) != std::towlower(prefix[i])) return false;
		return true;
	}

	bool FsContainsCI(std::wstring_view haystack, std::wstring_view needle)
	{
		if (needle.empty()) return true;
		if (needle.size() > haystack.size()) return false;
		for (size_t i = 0; i + needle.size() <= haystack.size(); ++i)
		{
			bool match = true;
			for (size_t j = 0; j < needle.size(); ++j)
			{
				if (std::towlower(haystack[i + j]) != std::towlower(needle[j]))
				{
					match = false;
					break;
				}
			}
			if (match) return true;
		}
		return false;
	}

	// Case-insensitively replaces every occurrence of `token` in `text`.
	void FsReplaceAllCI(
		std::wstring &    text,
		std::wstring_view token,
		std::wstring_view replacement)
	{
		if (token.empty()) return;
		std::wstring lowerText  = FsLower(text);
		std::wstring lowerToken = FsLower(token);
		size_t       pos        = 0;
		while ((pos = lowerText.find(lowerToken, pos)) != std::wstring::npos)
		{
			text.replace(pos, token.size(), replacement);
			lowerText.replace(pos, token.size(), replacement);
			pos += replacement.size();
		}
	}

	std::wstring FsExpandEnv(std::wstring_view input)
	{
		if (input.empty()) return {};
		std::wstring src(input);
		DWORD        needed = ExpandEnvironmentStringsW(src.c_str(), nullptr, 0);
		if (needed == 0) return src;
		std::wstring dst(needed, L'\0');
		DWORD        written = ExpandEnvironmentStringsW(src.c_str(), dst.data(), needed);
		if (written == 0 || written > needed) return src;
		if (!dst.empty() && dst.back() == L'\0') dst.pop_back();
		return dst;
	}

	struct FsScored
	{
		FileSearchEntry entry;
		int             score{0};
	};
} // namespace

bool IsPathQuery(std::wstring_view query)
{
	size_t start = 0;
	while (start < query.size() && std::iswspace(query[start])) ++start;
	auto q = query.substr(start);
	if (q.size() >= 2 && std::iswalpha(q[0]) && q[1] == L':') return true;
	if (q == L"~" || q.starts_with(L"~\\") || q.starts_with(L"~/")) return true;
	return false;
}

std::wstring ExpandUserPath(std::wstring_view query)
{
	size_t start = 0;
	while (start < query.size() && std::iswspace(query[start])) ++start;
	size_t end = query.size();
	while (end > start && std::iswspace(query[end - 1])) --end;

	std::wstring out(query.substr(start, end - start));
	if (!out.empty() && out[0] == L'~')
	{
		wchar_t profile[32768]{};
		DWORD   n = GetEnvironmentVariableW(
			L"USERPROFILE",
			profile,
			static_cast<DWORD>(std::size(profile)));
		if (n && n < std::size(profile))
		{
			std::wstring rest = out.size() > 1 ? out.substr(1) : std::wstring{};
			out               = std::wstring(profile) + rest;
		}
	}
	for (auto &ch: out)
		if (ch == L'/') ch = L'\\';
	return out;
}

std::vector<FileSearchEntry> QueryPathDirectory(
	std::wstring_view query,
	size_t            maxResults)
{
	std::vector<FileSearchEntry> out;
	std::wstring                 expanded = ExpandUserPath(query);
	if (expanded.empty()) return out;

	// A bare drive letter ("D:") means the drive root, not the drive-relative
	// cwd — the user typing a path never wants the latter.
	if (expanded.size() == 2 && std::iswalpha(expanded[0]) && expanded[1] == L':')
		expanded += L'\\';

	std::error_code       ec;
	std::filesystem::path baseDir;
	std::wstring          filter;
	bool                  trailingSlash = !expanded.empty() && expanded.back() == L'\\';
	if (trailingSlash || std::filesystem::is_directory(
		std::filesystem::path(expanded),
		ec))
	{
		baseDir = expanded;
	}
	else
	{
		std::filesystem::path p(expanded);
		baseDir = p.parent_path();
		filter  = p.filename().wstring();
	}
	if (baseDir.empty() || !std::filesystem::is_directory(baseDir, ec)) return out;

	// The scan cap guards giant directories (system32-sized) on the UI thread.
	std::vector<FsScored> scored;
	scored.reserve(64);
	std::filesystem::directory_iterator it(
		baseDir,
		std::filesystem::directory_options::skip_permission_denied,
		ec);
	std::filesystem::directory_iterator endIt;
	int                                 scanned = 0;
	for (; it != endIt && scanned < 2000; it.increment(ec))
	{
		if (ec)
		{
			ec.clear();
			continue;
		}
		++scanned;
		const auto & entry = *it;
		std::wstring name  = entry.path().filename().wstring();
		if (name.empty()) continue;

		bool isDir = entry.is_directory(ec);
		ec.clear();
		DWORD attrs  = GetFileAttributesW(entry.path().c_str());
		bool  demote = attrs != INVALID_FILE_ATTRIBUTES &&
				(attrs & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0;

		int score = 0;
		if (filter.empty())
			score = 100;
		else if (FsStartsWithCI(name, filter))
			score = 200;
		else if (FsContainsCI(name, filter))
			score = 100;
		else
			continue;
		if (demote) score -= 50;
		if (isDir) score += 30;

		FileSearchEntry fe{};
		fe.name        = name;
		fe.fullPath    = entry.path().wstring();
		fe.parentDir   = baseDir.wstring();
		fe.isDirectory = isDir;
		fe.fromIndex   = false;
		if (!isDir)
			fe.extension = FsLower(entry.path().extension().wstring());
		scored.push_back({std::move(fe), score});
	}

	std::sort(
		scored.begin(),
		scored.end(),
		[](const FsScored &a, const FsScored &b)
		{
			if (a.score != b.score) return a.score > b.score;
			return _wcsicmp(a.entry.name.c_str(), b.entry.name.c_str()) < 0;
		});
	if (scored.size() > maxResults)
		scored.resize(maxResults);
	out.reserve(scored.size());
	for (auto &s: scored)
		out.push_back(std::move(s.entry));
	return out;
}

std::wstring ShortenDisplayPath(std::wstring_view fullPath, size_t maxChars)
{
	std::wstring path(fullPath);

	// Home collapse: C:\Users\jimmy\... -> ~\...
	wchar_t profile[32768]{};
	DWORD   n = GetEnvironmentVariableW(
		L"USERPROFILE",
		profile,
		static_cast<DWORD>(std::size(profile)));
	if (n && n < std::size(profile) && FsStartsWithCI(path, profile))
	{
		std::wstring rest = path.substr(n);
		if (!rest.empty() && rest[0] == L'\\')
			path = L"~" + rest;
		else if (rest.empty())
			path = L"~";
	}
	if (path.size() <= maxChars) return path;

	// Ellipsize: keep the root prefix and the trailing 1-2 components,
	// fold everything in between into "...".
	size_t rootLen = 0;
	if (path.size() >= 3 && std::iswalpha(path[0]) && path[1] == L':' && path[2] == L'\\')
		rootLen = 3;
	else if (path.size() >= 2 && path[0] == L'~' && path[1] == L'\\')
		rootLen = 2;
	else if (!path.empty() && path[0] == L'\\')
		rootLen = 1;

	std::wstring root = path.substr(0, rootLen);
	std::wstring body = path.substr(rootLen);
	while (!body.empty() && body.back() == L'\\') body.pop_back();

	std::vector<std::wstring> comps;
	size_t                    pos = 0;
	while (pos < body.size())
	{
		size_t sep = body.find(L'\\', pos);
		if (sep == std::wstring::npos)
		{
			comps.push_back(body.substr(pos));
			break;
		}
		comps.push_back(body.substr(pos, sep - pos));
		pos = sep + 1;
	}
	if (comps.empty()) return path.substr(0, maxChars);

	std::wstring tail = comps.back();
	if (comps.size() >= 2)
	{
		std::wstring two = comps[comps.size() - 2] + L"\\" + comps.back();
		// Prefer two trailing components when the budget tolerates them.
		if (root.size() + 5 + two.size() <= maxChars)
			tail = two;
	}
	std::wstring result = root + L"...\\" + tail;
	if (result.size() <= maxChars) return result;

	// Last resort: truncate the tail itself so the cap is a hard invariant.
	size_t budget = maxChars > root.size() + 5 ? maxChars - root.size() - 5 : 0;
	if (budget == 0) return result.substr(0, maxChars);
	return root + L"...\\" + tail.substr(0, budget);
}

bool ExpandAssocCommand(
	std::wstring_view commandTemplate,
	std::wstring_view filePath,
	std::wstring &    outExe,
	std::wstring &    outArgs)
{
	outExe.clear();
	outArgs.clear();
	std::wstring tmpl = FsExpandEnv(commandTemplate);

	// Split off the executable. Quoted form: everything inside the first
	// pair of quotes. Bare form: up to the first space — with a second-chance
	// correction for unquoted registry entries whose exe path itself contains
	// spaces (split right after the first .exe boundary instead).
	std::wstring rest;
	if (!tmpl.empty() && tmpl[0] == L'"')
	{
		size_t close = tmpl.find(L'"', 1);
		if (close == std::wstring::npos) return false;
		outExe = tmpl.substr(1, close - 1);
		rest   = tmpl.substr(close + 1);
	}
	else
	{
		size_t space = tmpl.find(L' ');
		if (space == std::wstring::npos)
		{
			outExe = tmpl;
		}
		else
		{
			std::wstring first = tmpl.substr(0, space);
			if (std::filesystem::path(first).has_extension())
			{
				outExe = first;
				rest   = tmpl.substr(space);
			}
			else
			{
				std::wstring lower  = FsLower(tmpl);
				size_t       exePos = lower.find(L".exe");
				if (exePos != std::wstring::npos)
				{
					outExe = tmpl.substr(0, exePos + 4);
					rest   = tmpl.substr(exePos + 4);
				}
				else
				{
					outExe = first;
					rest   = tmpl.substr(space);
				}
			}
		}
	}

	while (!outExe.empty() && outExe.back() == L' ') outExe.pop_back();
	if (outExe.size() >= 2 && outExe.front() == L'"' && outExe.back() == L'"')
		outExe = outExe.substr(1, outExe.size() - 2);

	std::wstring args = rest;
	while (!args.empty() && args.front() == L' ') args.erase(args.begin());

	const std::wstring quotedFile = L"\"" + std::wstring(filePath) + L"\"";

	// Placeholder substitution: quoted variants first (the template's own
	// quotes are consumed, so the result never double-quotes), then bare
	// ones. Case-insensitive for the letter forms. %* (multi-file semantics)
	// is meaningless for a single-file open and is dropped.
	bool substituted = false;
	for (const wchar_t *token: {L"\"%1\"", L"\"%l\"", L"\"%v\""})
	{
		if (FsContainsCI(args, token))
		{
			FsReplaceAllCI(args, token, quotedFile);
			substituted = true;
		}
	}
	for (const wchar_t *token: {L"%1", L"%l", L"%v"})
	{
		if (FsContainsCI(args, token))
		{
			FsReplaceAllCI(args, token, quotedFile);
			substituted = true;
		}
	}
	FsReplaceAllCI(args, L"%*", L"");

	// Collapse whitespace runs left behind by removed placeholders.
	std::wstring cleaned;
	cleaned.reserve(args.size());
	bool pendingSpace = false;
	for (wchar_t ch: args)
	{
		if (ch == L' ' || ch == L'\t')
		{
			pendingSpace = !cleaned.empty();
			continue;
		}
		if (pendingSpace) cleaned += L' ';
		pendingSpace = false;
		cleaned      += ch;
	}
	args = std::move(cleaned);

	if (!substituted)
	{
		if (!args.empty()) args += L' ';
		args += quotedFile;
	}
	outArgs = args;
	return !outExe.empty();
}

std::wstring BuildWindowsSearchSql(std::wstring_view query, size_t maxResults)
{
	std::wstring escaped;
	escaped.reserve(query.size() + 8);
	for (wchar_t ch: query)
	{
		if (ch < 32) continue;             // strip control characters
		if (ch == L'\'') escaped += L"''"; // SQL quote escaping
		else escaped             += ch;
	}
	std::wstring sql = L"SELECT TOP " + std::to_wstring(maxResults)
			+ L" System.ItemNameDisplay, System.ItemPathDisplay, System.ItemType"
			+ L" FROM SystemIndex"
			+ L" WHERE System.ItemNameDisplay LIKE '%" + escaped + L"%'"
			+ L" AND System.ItemPathDisplay IS NOT NULL"
			+ L" ORDER BY System.DateModified DESC";
	return sql;
}

std::wstring BuildScopedWindowsSearchSql(
	std::wstring_view rootDir,
	std::wstring_view query,
	size_t            maxResults)
{
	auto sanitize = [](std::wstring_view input, bool pathChars)
	{
		std::wstring out;
		out.reserve(input.size() + 8);
		for (wchar_t ch: input)
		{
			if (ch < 32) continue; // strip control characters
			if (ch == L'\'')
			{
				out += L"''";
				continue;
			}
			if (pathChars && ch == L'\\')
			{
				out += L'/';
				continue;
			}
			out += ch;
		}
		return out;
	};
	std::wstring scope = sanitize(rootDir, true);
	while (scope.size() > 3 && scope.back() == L'/') scope.pop_back();
	std::wstring escaped = sanitize(query, false);

	std::wstring sql = L"SELECT TOP " + std::to_wstring(maxResults)
			+ L" System.ItemNameDisplay, System.ItemPathDisplay, System.ItemType"
			+ L" FROM SystemIndex"
			+ L" WHERE SCOPE='file:" + scope + L"'"
			+ L" AND System.ItemNameDisplay LIKE '%" + escaped + L"%'"
			+ L" AND System.ItemPathDisplay IS NOT NULL"
			+ L" ORDER BY System.DateModified DESC";
	return sql;
}

bool QueryScopedWindowsSearch(
	std::wstring_view             rootDir,
	std::wstring_view             query,
	std::vector<FileSearchEntry> &out,
	size_t                        maxResults)
{
	out.clear();
	if (rootDir.empty() || query.empty()) return false;

	// One-shot OLE DB connection to SystemIndex, mirroring the Spotlight
	// worker's inline chain verbatim — only the SQL source differs (scoped).
	Microsoft::WRL::ComPtr<IDBCreateCommand> commandFactory;
	{
		Microsoft::WRL::ComPtr<IDataInitialize> dataInit;
		HRESULT                                 hr = CoCreateInstance(
			kClsIdMsdainitialize,
			nullptr,
			CLSCTX_INPROC_SERVER,
			kIidIDataInitialize,
			reinterpret_cast<void **>(dataInit.GetAddressOf()));
		if (FAILED(hr) || !dataInit) return false;
		Microsoft::WRL::ComPtr<IUnknown> dsRaw;
		hr = dataInit->GetDataSource(
			nullptr,
			CLSCTX_INPROC_SERVER,
			const_cast<LPOLESTR>(
				L"Provider=Search.CollatorDSO;Extended Properties='Application=Windows'"),
			kIidIDBInitialize,
			dsRaw.GetAddressOf());
		Microsoft::WRL::ComPtr<IDBInitialize> ds;
		if (FAILED(hr) || !dsRaw ||
			!FsQueryInterface(dsRaw.Get(), kIidIDBInitialize, ds) || !ds)
			return false;
		if (FAILED(ds->Initialize())) return false;
		Microsoft::WRL::ComPtr<IDBCreateSession> session;
		if (!FsQueryInterface(ds.Get(), kIidIDBCreateSession, session) || !session)
			return false;
		Microsoft::WRL::ComPtr<IUnknown> cfRaw;
		hr = session->CreateSession(nullptr, kIidIDBCreateCommand, cfRaw.GetAddressOf());
		if (FAILED(hr) || !cfRaw ||
			!FsQueryInterface(
				cfRaw.Get(),
				kIidIDBCreateCommand,
				commandFactory) || !commandFactory)
			return false;
	}

	std::wstring sql = BuildScopedWindowsSearchSql(rootDir, query, maxResults);

	// Row retrieval over a fixed-size row buffer, copied from
	// WindowsSearchWorker::ThreadMain with the recursion-scope SQL.
	struct SearchRowBuffer
	{
		DBSTATUS nameStatus;
		DBSTATUS pathStatus;
		DBSTATUS typeStatus;
		wchar_t  name[260];
		wchar_t  path[1024];
		wchar_t  type[64];
	};

	bool                             executed = false;
	Microsoft::WRL::ComPtr<IUnknown> cmdRaw;
	if (FAILED(
		commandFactory->CreateCommand(
			nullptr,
			IID_IUnknown,
			cmdRaw.GetAddressOf())) || !cmdRaw)
		return false;
	Microsoft::WRL::ComPtr<ICommandText> commandText;
	if (!FsQueryInterface(cmdRaw.Get(), kIidICommandText, commandText) ||
		FAILED(commandText->SetCommandText(kDbGuidDefault, sql.c_str())))
		return false;
	Microsoft::WRL::ComPtr<IAccessor> accessor;
	HACCESSOR                         hAccessor = DB_NULL_HACCESSOR;
	if (!FsQueryInterface(commandText.Get(), kIidIAccessor, accessor))
		return false;

	SearchRowBuffer rowBuf{};
	DBBINDING       bindings[3]{};
	for (int i = 0; i < 3; ++i)
	{
		bindings[i].dwPart     = DBPART_VALUE | DBPART_STATUS;
		bindings[i].eParamIO   = DBPARAMIO_NOTPARAM;
		bindings[i].iOrdinal   = static_cast<DBORDINAL>(i + 1);
		bindings[i].wType      = DBTYPE_WSTR;
		bindings[i].pTypeInfo  = nullptr;
		bindings[i].pObject    = nullptr;
		bindings[i].pBindExt   = nullptr;
		bindings[i].dwMemOwner = DBMEMOWNER_CLIENTOWNED;
		bindings[i].bPrecision = 0;
		bindings[i].bScale     = 0;
	}
	bindings[0].obValue  = offsetof(SearchRowBuffer, name);
	bindings[0].obStatus = offsetof(SearchRowBuffer, nameStatus);
	bindings[0].cbMaxLen = sizeof(rowBuf.name);
	bindings[1].obValue  = offsetof(SearchRowBuffer, path);
	bindings[1].obStatus = offsetof(SearchRowBuffer, pathStatus);
	bindings[1].cbMaxLen = sizeof(rowBuf.path);
	bindings[2].obValue  = offsetof(SearchRowBuffer, type);
	bindings[2].obStatus = offsetof(SearchRowBuffer, typeStatus);
	bindings[2].cbMaxLen = sizeof(rowBuf.type);

	if (FAILED(
		accessor->CreateAccessor(
			DBACCESSOR_ROWDATA,
			3,
			bindings,
			sizeof(SearchRowBuffer),
			&hAccessor,
			nullptr)))
		return false;

	Microsoft::WRL::ComPtr<IUnknown> rowsetRaw;
	Microsoft::WRL::ComPtr<IRowset>  rowset;
	if (SUCCEEDED(
			commandText->Execute(
				nullptr,
				kIidIRowset,
				nullptr,
				nullptr,
				rowsetRaw.GetAddressOf())) && rowsetRaw &&
		FsQueryInterface(rowsetRaw.Get(), kIidIRowset, rowset))
	{
		executed = true;
		for (;;)
		{
			HROW        hRow     = 0;
			HROW *      pRows    = &hRow;
			DBCOUNTITEM obtained = 0;
			HRESULT     hrRows   = rowset->GetNextRows(
				DB_NULL_HCHAPTER,
				0,
				1,
				&obtained,
				&pRows);
			if (FAILED(hrRows) || obtained == 0 || !hRow) break;

			memset(&rowBuf, 0, sizeof(rowBuf));
			if (SUCCEEDED(rowset->GetData(hRow, hAccessor, &rowBuf)) &&
				rowBuf.pathStatus == DBSTATUS_S_OK)
			{
				rowBuf.name[259]  = L'\0';
				rowBuf.path[1023] = L'\0';
				rowBuf.type[63]   = L'\0';
				std::wstring path = rowBuf.path;
				std::wstring name = rowBuf.nameStatus == DBSTATUS_S_OK
					                    ? rowBuf.name
					                    : L"";
				std::wstring type = rowBuf.typeStatus == DBSTATUS_S_OK
					                    ? rowBuf.type
					                    : L"";

				bool skip = path.empty() || FsContainsCI(path, L"$Recycle.Bin");
				std::error_code ec;
				if (!skip && !std::filesystem::exists(std::filesystem::path(path), ec))
					skip = true;

				if (!skip)
				{
					FileSearchEntry       fe{};
					std::filesystem::path p(path);
					if (name.empty()) name = p.filename().wstring();
					bool isDir = FsContainsCI(type, L"Directory") ||
							std::filesystem::is_directory(p, ec);
					ec.clear();
					fe.name        = std::move(name);
					fe.fullPath    = path;
					fe.parentDir   = p.parent_path().wstring();
					fe.isDirectory = isDir;
					fe.fromIndex   = true;
					if (!isDir)
						fe.extension = FsLower(p.extension().wstring());
					out.push_back(std::move(fe));
				}
			}
			rowset->ReleaseRows(1, &hRow, nullptr, nullptr, nullptr);
		}
	}
	accessor->ReleaseAccessor(hAccessor, nullptr);
	return executed;
}

// ---------------------------------------------------------------------------
// WindowsSearchWorker
// ---------------------------------------------------------------------------

WindowsSearchWorker::~WindowsSearchWorker()
{
	Stop();
}

void WindowsSearchWorker::Start(HWND targetHwnd)
{
	if (thread_.joinable()) return;
	targetHwnd_ = targetHwnd;
	stop_       = false;
	try
	{
		thread_ = std::thread(
			[this]
			{
				ThreadMain();
			});
	} catch (const std::system_error &)
	{
		degraded_ = true;
	}
}

void WindowsSearchWorker::Stop()
{
	{
		std::lock_guard lock(mutex_);
		stop_ = true;
	}
	cv_.notify_all();
	if (thread_.joinable())
		thread_.join();
}

void WindowsSearchWorker::Request(uint64_t generation, std::wstring query)
{
	{
		std::lock_guard lock(mutex_);
		pendingGen_   = generation;
		pendingQuery_ = std::move(query);
		// An empty query never gets executed: advancing pendingGen_ alone is
		// enough to invalidate whatever batch is currently in flight.
	}
	cv_.notify_all();
}

bool WindowsSearchWorker::TakeResults(
	uint64_t                      expectedGen,
	std::vector<FileSearchEntry> &out)
{
	std::lock_guard lock(mutex_);
	if (readyGen_ == 0 || readyGen_ != expectedGen) return false;
	out = std::move(readyResults_);
	readyResults_.clear();
	readyGen_ = 0;
	return true;
}

void WindowsSearchWorker::ThreadMain()
{
	const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	if (FAILED(comHr)) degraded_ = true;

	Microsoft::WRL::ComPtr<IDBInitialize>    dataSource;
	Microsoft::WRL::ComPtr<IDBCreateCommand> commandFactory;

	auto releaseCom = [&]
	{
		commandFactory.Reset();
		dataSource.Reset();
	};

	while (true)
	{
		uint64_t     gen = 0;
		std::wstring query;
		{
			std::unique_lock lock(mutex_);
			cv_.wait(
				lock,
				[&]
				{
					return stop_ || pendingGen_ != consumedGen_;
				});
			if (stop_) break;
			gen          = pendingGen_;
			query        = pendingQuery_;
			consumedGen_ = gen;
		}

		if (query.empty())
			continue; // cancellation generation — nothing to execute

		// 120ms debounce: wake early only when superseded or stopping.
		bool superseded = false;
		{
			std::unique_lock lock(mutex_);
			cv_.wait_for(
				lock,
				std::chrono::milliseconds(120),
				[&]
				{
					return stop_ || pendingGen_ != gen;
				});
			superseded = stop_ || pendingGen_ != gen;
		}
		if (superseded)
		{
			if (stop_) break;
			continue;
		}

		std::vector<FileSearchEntry> results;
		if (!degraded_)
		{
			if (!dataSource)
			{
				// One-shot connection setup; failure degrades the worker for
				// the rest of the session instead of stalling every keystroke.
				Microsoft::WRL::ComPtr<IDataInitialize> dataInit;
				HRESULT                                 hr = CoCreateInstance(
					kClsIdMsdainitialize,
					nullptr,
					CLSCTX_INPROC_SERVER,
					kIidIDataInitialize,
					reinterpret_cast<void **>(dataInit.GetAddressOf()));
				if (SUCCEEDED(hr))
				{
					Microsoft::WRL::ComPtr<IUnknown> dsRaw;
					hr = dataInit->GetDataSource(
						nullptr,
						CLSCTX_INPROC_SERVER,
						const_cast<LPOLESTR>(
							L"Provider=Search.CollatorDSO;Extended Properties='Application=Windows'"),
						kIidIDBInitialize,
						dsRaw.GetAddressOf());
					Microsoft::WRL::ComPtr<IDBInitialize> ds;
					if (SUCCEEDED(hr) && dsRaw)
						FsQueryInterface(dsRaw.Get(), kIidIDBInitialize, ds);
					if (SUCCEEDED(hr) && ds)
					{
						hr = ds->Initialize();
						if (SUCCEEDED(hr))
						{
							Microsoft::WRL::ComPtr<IDBCreateSession> session;
							if (FsQueryInterface(ds.Get(), kIidIDBCreateSession, session))
							{
								Microsoft::WRL::ComPtr<IUnknown>         cfRaw;
								Microsoft::WRL::ComPtr<IDBCreateCommand> cf;
								hr = session->CreateSession(
									nullptr,
									kIidIDBCreateCommand,
									cfRaw.GetAddressOf());
								if (SUCCEEDED(hr) && cfRaw)
									FsQueryInterface(
										cfRaw.Get(),
										kIidIDBCreateCommand,
										cf);
								if (cf)
								{
									dataSource     = ds;
									commandFactory = cf;
								}
							}
						}
					}
				}
				if (!commandFactory)
				{
					degraded_ = true;
					if (!loggedFailure_)
					{
						loggedFailure_ = true;
						LogShellDiagnostic(
							L"windows search unavailable: OLE DB connection failed, file search degraded");
					}
				}
			}

			if (commandFactory)
			{
				// Prefer the Search query helper (proper FREETEXT semantics);
				// fall back to the hand-built LIKE query when any part of the
				// helper chain is missing.
				std::wstring                           sql;
				Microsoft::WRL::ComPtr<ISearchManager> manager;
				HRESULT                                hr = CoCreateInstance(
					kClsIdCSearchManager,
					nullptr,
					CLSCTX_INPROC_SERVER,
					kIidISearchManager,
					reinterpret_cast<void **>(manager.GetAddressOf()));
				Microsoft::WRL::ComPtr<ISearchCatalogManager> catalog;
				Microsoft::WRL::ComPtr<ISearchQueryHelper>    helper;
				if (SUCCEEDED(hr) && manager)
					hr = manager->GetCatalog(L"SystemIndex", catalog.GetAddressOf());
				if (SUCCEEDED(hr) && catalog)
					hr = catalog->GetQueryHelper(helper.GetAddressOf());
				if (SUCCEEDED(hr) && helper)
				{
					helper->put_QuerySelectColumns(
						L"System.ItemNameDisplay, System.ItemPathDisplay, System.ItemType");
					helper->put_QueryMaxResults(12);
					helper->put_QuerySorting(L"System.DateModified DESC");
					LPWSTR sqlRaw = nullptr;
					if (SUCCEEDED(
							helper->GenerateSQLFromUserQuery(query.c_str(), &sqlRaw)) &&
						sqlRaw)
					{
						sql = sqlRaw;
						CoTaskMemFree(sqlRaw);
					}
				}
				if (sql.empty())
					sql = BuildWindowsSearchSql(query, 12);

				// --- OLE DB row retrieval over a fixed-size row buffer ---
				struct SearchRowBuffer
				{
					DBSTATUS nameStatus;
					DBSTATUS pathStatus;
					DBSTATUS typeStatus;
					wchar_t  name[260];
					wchar_t  path[1024];
					wchar_t  type[64];
				};

				Microsoft::WRL::ComPtr<IUnknown> cmdRaw;
				if (SUCCEEDED(
					commandFactory->CreateCommand(
						nullptr,
						IID_IUnknown,
						cmdRaw.GetAddressOf())) && cmdRaw)
				{
					Microsoft::WRL::ComPtr<ICommandText> commandText;
					if (FsQueryInterface(cmdRaw.Get(), kIidICommandText, commandText) &&
						SUCCEEDED(
							commandText->SetCommandText(kDbGuidDefault, sql.c_str())))
					{
						Microsoft::WRL::ComPtr<IAccessor> accessor;
						HACCESSOR                         hAccessor = DB_NULL_HACCESSOR;
						if (FsQueryInterface(commandText.Get(), kIidIAccessor, accessor))
						{
							SearchRowBuffer rowBuf{};
							DBBINDING       bindings[3]{};
							for (int i = 0; i < 3; ++i)
							{
								bindings[i].dwPart     = DBPART_VALUE | DBPART_STATUS;
								bindings[i].eParamIO   = DBPARAMIO_NOTPARAM;
								bindings[i].iOrdinal   = static_cast<DBORDINAL>(i + 1);
								bindings[i].wType      = DBTYPE_WSTR;
								bindings[i].pTypeInfo  = nullptr;
								bindings[i].pObject    = nullptr;
								bindings[i].pBindExt   = nullptr;
								bindings[i].dwMemOwner = DBMEMOWNER_CLIENTOWNED;
								bindings[i].bPrecision = 0;
								bindings[i].bScale     = 0;
							}
							bindings[0].obValue  = offsetof(SearchRowBuffer, name);
							bindings[0].obStatus = offsetof(SearchRowBuffer, nameStatus);
							bindings[0].cbMaxLen = sizeof(rowBuf.name);
							bindings[1].obValue  = offsetof(SearchRowBuffer, path);
							bindings[1].obStatus = offsetof(SearchRowBuffer, pathStatus);
							bindings[1].cbMaxLen = sizeof(rowBuf.path);
							bindings[2].obValue  = offsetof(SearchRowBuffer, type);
							bindings[2].obStatus = offsetof(SearchRowBuffer, typeStatus);
							bindings[2].cbMaxLen = sizeof(rowBuf.type);

							if (SUCCEEDED(
								accessor->CreateAccessor(
									DBACCESSOR_ROWDATA,
									3,
									bindings,
									sizeof(SearchRowBuffer),
									&hAccessor,
									nullptr)))
							{
								Microsoft::WRL::ComPtr<IUnknown> rowsetRaw;
								Microsoft::WRL::ComPtr<IRowset>  rowset;
								if (SUCCEEDED(
										commandText->Execute(
											nullptr,
											kIidIRowset,
											nullptr,
											nullptr,
											rowsetRaw.GetAddressOf())) && rowsetRaw &&
									FsQueryInterface(
										rowsetRaw.Get(),
										kIidIRowset,
										rowset))
								{
									for (;;)
									{
										HROW        hRow     = 0;
										HROW *      pRows    = &hRow;
										DBCOUNTITEM obtained = 0;
										HRESULT     hrRows   = rowset->GetNextRows(
											DB_NULL_HCHAPTER,
											0,
											1,
											&obtained,
											&pRows);
										if (FAILED(hrRows) || obtained == 0 || !hRow)
											break;

										memset(&rowBuf, 0, sizeof(rowBuf));
										if (SUCCEEDED(
												rowset->GetData(
													hRow,
													hAccessor,
													&rowBuf)) &&
											rowBuf.pathStatus == DBSTATUS_S_OK)
										{
											rowBuf.name[259]  = L'\0';
											rowBuf.path[1023] = L'\0';
											rowBuf.type[63]   = L'\0';
											std::wstring path = rowBuf.path;
											std::wstring name =
													rowBuf.nameStatus == DBSTATUS_S_OK
														? rowBuf.name
														: L"";
											std::wstring type =
													rowBuf.typeStatus == DBSTATUS_S_OK
														? rowBuf.type
														: L"";

											bool skip = path.empty() || FsContainsCI(
												path,
												L"$Recycle.Bin");
											std::error_code ec;
											if (!skip && !std::filesystem::exists(
												std::filesystem::path(path),
												ec))
												skip = true;

											if (!skip)
											{
												FileSearchEntry       fe{};
												std::filesystem::path p(path);
												if (name.empty()) name = p.filename().
														wstring();
												bool isDir = FsContainsCI(
															type,
															L"Directory") ||
														std::filesystem::is_directory(
															p,
															ec);
												ec.clear();
												fe.name = std::move(name);
												fe.fullPath = path;
												fe.parentDir = p.parent_path().wstring();
												fe.isDirectory = isDir;
												fe.fromIndex = true;
												if (!isDir)
													fe.extension = FsLower(
														p.extension().wstring());
												results.push_back(std::move(fe));
											}
										}
										rowset->ReleaseRows(
											1,
											&hRow,
											nullptr,
											nullptr,
											nullptr);
									}
								}
								accessor->ReleaseAccessor(hAccessor, nullptr);
							}
						}
					}
				}
			}
		}

		// Only publish when this batch is still the newest request; anything
		// stale dies silently so outdated hits never flash into the list.
		{
			std::lock_guard lock(mutex_);
			if (stop_) break;
			if (gen != pendingGen_) continue;
			readyResults_ = std::move(results);
			readyGen_     = gen;
		}
		PostMessageW(targetHwnd_, WM_APP_SEARCH_RESULTS, static_cast<WPARAM>(gen), 0);
	}

	// COM pointers must die before CoUninitialize.
	releaseCom();
	if (SUCCEEDED(comHr)) CoUninitialize();
}
