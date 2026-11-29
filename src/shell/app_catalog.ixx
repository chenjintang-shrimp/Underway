module;
#include <Windows.h>
#include <KnownFolders.h>
#include <ShObjIdl.h>
#include <ShlObj.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

export module shell.catalog;
import shell.apps;

export enum class AppSourceKind
{
	PinnedDefault,
	StartMenu,
	Custom,
	RunningWindow,
	File,
	Folder,
};

export struct RunningWindowInfo
{
	HWND         hwnd{nullptr};
	std::wstring title;
	std::wstring exePath;
	RECT         boundsPx{};      // DWM visible frame rect in screen pixels
	bool         active{false};
	bool         minimized{false};
};

export struct AppItem
{
	std::wstring  id;
	std::wstring  title;
	std::wstring  keywords;
	std::wstring  exePath;
	std::wstring  args;
	std::wstring  workingDir;
	std::wstring  iconPath;
	int           iconIndex{0};
	AppSourceKind kind{AppSourceKind::Custom};
	HWND          windowHwnd{nullptr};
	bool          useConhost{false};
	bool          useBestTerminal{false};
	bool          pinnedToDash{false};
	std::wstring  subtitle;           // secondary line, only File/Folder results fill it

	std::wstring_view EffectiveIconPath() const
	{
		return iconPath.empty() ? std::wstring_view(exePath) : std::wstring_view(iconPath);
	}
};

export struct AppSearchResult
{
	AppItem item;
	int     score{0};
	bool    isRunning{false};
};

// Abstract application provider interface. New sources (e.g. UWP AppsFolder,
// PATH tools, bookmarks) implement Collect() and register into AppCatalog.
export struct IAppSource
{
	virtual ~IAppSource() = default;
	virtual std::wstring_view Name() const = 0;
	virtual void Collect(std::vector<AppItem>& out) = 0;
};

export class PinnedDefaultsSource final : public IAppSource
{
public:
	std::wstring_view Name() const override { return L"PinnedDefaults"; }
	void Collect(std::vector<AppItem>& out) override;
};

export class StartMenuAppSource final : public IAppSource
{
public:
	std::wstring_view Name() const override { return L"StartMenu"; }
	void Collect(std::vector<AppItem>& out) override;
};

export class CustomAppSource final : public IAppSource
{
public:
	std::wstring_view Name() const override { return L"CustomConfig"; }
	void Collect(std::vector<AppItem>& out) override;
};

export class AppCatalog
{
public:
	void AddSource(std::unique_ptr<IAppSource> source);
	void Reload();

	const std::vector<AppItem>& AllItems() const { return items_; }
	const std::vector<AppItem>& DashItems() const { return dashItems_; }

	std::vector<AppSearchResult> Query(
		std::wstring_view query,
		const std::vector<RunningWindowInfo>& runningWindows = {},
		size_t maxResults = 32) const;

	static void Launch(const AppItem& item);

private:
	std::vector<std::unique_ptr<IAppSource>> sources_;
	std::vector<AppItem>                     items_;
	std::vector<AppItem>                     dashItems_;
};

module :private;

namespace
{
std::wstring ToLower(std::wstring_view text)
{
	std::wstring out(text);
	for (auto& ch : out)
		ch = static_cast<wchar_t>(std::towlower(ch));
	return out;
}

std::wstring Trim(std::wstring_view text)
{
	size_t start = 0;
	while (start < text.size() && std::iswspace(text[start])) ++start;
	size_t end = text.size();
	while (end > start && std::iswspace(text[end - 1])) --end;
	return std::wstring(text.substr(start, end - start));
}

std::wstring ExpandEnv(std::wstring_view input)
{
	if (input.empty()) return {};
	std::wstring src(input);
	DWORD needed = ExpandEnvironmentStringsW(src.c_str(), nullptr, 0);
	if (needed == 0) return src;
	std::wstring dst(needed, L'\0');
	DWORD written = ExpandEnvironmentStringsW(src.c_str(), dst.data(), needed);
	if (written == 0 || written > needed) return src;
	if (!dst.empty() && dst.back() == L'\0') dst.pop_back();
	return dst;
}

bool ContainsCI(std::wstring_view haystack, std::wstring_view needle)
{
	if (needle.empty()) return true;
	auto it = std::search(
		haystack.begin(), haystack.end(),
		needle.begin(), needle.end(),
		[](wchar_t a, wchar_t b) { return std::towlower(a) == std::towlower(b); });
	return it != haystack.end();
}

int MatchScore(const AppItem& item, std::wstring_view lowerQuery)
{
	if (lowerQuery.empty()) return 1;
	std::wstring title = ToLower(item.title);
	if (title == lowerQuery) return 1000;
	if (title.starts_with(lowerQuery)) return 800;

	// Word-boundary prefix match (e.g. "code" matching "Visual Studio Code")
	for (size_t i = 1; i < title.size(); ++i)
	{
		if ((title[i - 1] == L' ' || title[i - 1] == L'-' || title[i - 1] == L'_') &&
			title.substr(i).starts_with(lowerQuery))
		{
			return 650;
		}
	}
	if (title.find(lowerQuery) != std::wstring::npos) return 500;

	std::wstring keywords = ToLower(item.keywords);
	if (keywords.find(lowerQuery) != std::wstring::npos) return 320;

	std::wstring exeName = ToLower(std::filesystem::path(item.exePath).stem().wstring());
	if (exeName.starts_with(lowerQuery)) return 260;
	if (exeName.find(lowerQuery) != std::wstring::npos) return 200;
	return 0;
}

std::wstring NormalizeKey(std::wstring_view exePath, std::wstring_view args)
{
	std::error_code ec;
	std::filesystem::path p(exePath);
	auto canon = std::filesystem::weakly_canonical(p, ec);
	std::wstring normExe = ToLower(ec ? p.wstring() : canon.wstring());
	std::wstring normArgs = Trim(args);
	return normExe + L"|" + normArgs;
}

bool IsIgnoredShortcutName(std::wstring_view lowerStem)
{
	static constexpr std::array<std::wstring_view, 9> kNoise = {
		L"uninstall", L"卸载", L"readme", L"read me", L"release notes",
		L"help", L"帮助", L"website", L"license"
	};
	for (auto token : kNoise)
	{
		if (lowerStem.find(token) != std::wstring_view::npos) return true;
	}
	return false;
}

bool HasLaunchableExtension(const std::filesystem::path& path)
{
	std::wstring ext = ToLower(path.extension().wstring());
	return ext == L".exe" || ext == L".com" || ext == L".bat" || ext == L".cmd" || ext == L".msc";
}

std::wstring Utf8ToWide(std::string_view utf8)
{
	if (utf8.empty()) return {};
	int len = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
	if (len <= 0) return {};
	std::wstring out(static_cast<size_t>(len), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), len);
	return out;
}

std::filesystem::path CustomConfigPath()
{
	wchar_t local[32768]{};
	DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, static_cast<DWORD>(std::size(local)));
	if (!n || n >= std::size(local)) return {};
	return std::filesystem::path(local) / L"Underway" / L"apps.cfg";
}

void EnsureCustomConfigTemplate(const std::filesystem::path& path)
{
	std::error_code ec;
	if (std::filesystem::exists(path, ec)) return;
	std::filesystem::create_directories(path.parent_path(), ec);
	std::ofstream out(path, std::ios::binary);
	if (!out) return;
	out << "# Underway custom application entries (UTF-8)\n"
		<< "# Format: title | exePath | args | workingDir | keywords | iconPath | pin(0 or 1)\n"
		<< "# Example:\n"
		<< "# Calculator | C:\\Windows\\System32\\calc.exe | | | calc 计算器 | | 0\n";
}

void CollectShortcutDirectory(
	const std::filesystem::path& dir,
	IShellLinkW* shellLink,
	IPersistFile* persistFile,
	std::vector<AppItem>& out)
{
	std::error_code ec;
	if (dir.empty() || !std::filesystem::exists(dir, ec)) return;

	std::filesystem::recursive_directory_iterator it(
		dir, std::filesystem::directory_options::skip_permission_denied, ec);
	std::filesystem::recursive_directory_iterator end;
	for (; it != end; it.increment(ec))
	{
		if (ec) continue;
		if (!it->is_regular_file(ec)) continue;
		const auto& lnkPath = it->path();
		if (ToLower(lnkPath.extension().wstring()) != L".lnk") continue;

		std::wstring stem = lnkPath.stem().wstring();
		if (stem.empty() || IsIgnoredShortcutName(ToLower(stem))) continue;

		if (FAILED(persistFile->Load(lnkPath.c_str(), STGM_READ))) continue;

		wchar_t rawTarget[32768]{};
		if (FAILED(shellLink->GetPath(rawTarget, static_cast<int>(std::size(rawTarget)), nullptr, SLGP_RAWPATH)))
			continue;

		std::wstring exePath = ExpandEnv(rawTarget);
		if (exePath.empty()) continue;
		std::filesystem::path targetPath(exePath);
		if (!HasLaunchableExtension(targetPath)) continue;
		DWORD attrs = GetFileAttributesW(exePath.c_str());
		if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY)) continue;

		wchar_t argsBuf[4096]{};
		wchar_t workBuf[4096]{};
		wchar_t iconBuf[4096]{};
		wchar_t descBuf[1024]{};
		int     iconIndex = 0;

		shellLink->GetArguments(argsBuf, static_cast<int>(std::size(argsBuf)));
		shellLink->GetWorkingDirectory(workBuf, static_cast<int>(std::size(workBuf)));
		shellLink->GetIconLocation(iconBuf, static_cast<int>(std::size(iconBuf)), &iconIndex);
		shellLink->GetDescription(descBuf, static_cast<int>(std::size(descBuf)));

		std::wstring iconPath = ExpandEnv(iconBuf);
		if (!iconPath.empty() && GetFileAttributesW(iconPath.c_str()) == INVALID_FILE_ATTRIBUTES)
		{
			iconPath.clear();
			iconIndex = 0;
		}

		std::wstring keywords = lnkPath.parent_path().filename().wstring();
		keywords += L' ';
		keywords += targetPath.stem().wstring();
		if (descBuf[0] != L'\0')
		{
			keywords += L' ';
			keywords += descBuf;
		}

		AppItem item{};
		item.id         = NormalizeKey(exePath, argsBuf);
		item.title      = std::move(stem);
		item.keywords   = std::move(keywords);
		item.exePath    = std::move(exePath);
		item.args       = argsBuf;
		item.workingDir = ExpandEnv(workBuf);
		item.iconPath   = std::move(iconPath);
		item.iconIndex  = iconIndex;
		item.kind       = AppSourceKind::StartMenu;
		out.push_back(std::move(item));
	}
}
} // namespace

void PinnedDefaultsSource::Collect(std::vector<AppItem>& out)
{
	struct CoreEntry
	{
		const wchar_t* title;
		const wchar_t* relExe;
		const wchar_t* keywords;
		bool           useBestTerminal;
		bool           useConhost;
	};
	static constexpr std::array<CoreEntry, 4> kCore = {{
		{L"Notepad",      L"notepad.exe",                              L"记事本",                   false, false},
		{L"Terminal",     L"cmd.exe",                                  L"终端 命令行 wezterm cmd",   true,  false},
		{L"PowerShell",   L"WindowsPowerShell\\v1.0\\powershell.exe",  L"终端 命令行 ps",           false, true},
		{L"Task Manager", L"taskmgr.exe",                              L"任务管理器 taskmgr",       false, false},
	}};

	for (const auto& entry : kCore)
	{
		AppItem item{};
		item.title           = entry.title;
		item.keywords        = entry.keywords;
		item.exePath         = entry.useBestTerminal ? ResolveBestTerminal() : ResolveSystemBinary(entry.relExe);
		item.useBestTerminal = entry.useBestTerminal;
		item.useConhost      = entry.useConhost;
		item.pinnedToDash    = true;
		item.kind            = AppSourceKind::PinnedDefault;
		item.id              = std::wstring(L"pinned:") + entry.title;
		out.push_back(std::move(item));
	}
}

void StartMenuAppSource::Collect(std::vector<AppItem>& out)
{
	Microsoft::WRL::ComPtr<IShellLinkW>  shellLink;
	Microsoft::WRL::ComPtr<IPersistFile> persistFile;
	if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&shellLink))))
		return;
	if (FAILED(shellLink.As(&persistFile)))
		return;

	for (REFKNOWNFOLDERID folderId : {FOLDERID_CommonPrograms, FOLDERID_Programs})
	{
		PWSTR rawPath = nullptr;
		if (SUCCEEDED(SHGetKnownFolderPath(folderId, 0, nullptr, &rawPath)) && rawPath)
		{
			std::filesystem::path dir(rawPath);
			CoTaskMemFree(rawPath);
			CollectShortcutDirectory(dir, shellLink.Get(), persistFile.Get(), out);
		}
	}
}

void CustomAppSource::Collect(std::vector<AppItem>& out)
{
	auto path = CustomConfigPath();
	if (path.empty()) return;
	EnsureCustomConfigTemplate(path);

	std::ifstream in(path, std::ios::binary);
	if (!in) return;

	std::string line;
	while (std::getline(in, line))
	{
		std::wstring wline = Trim(Utf8ToWide(line));
		if (wline.empty() || wline[0] == L'#') continue;

		std::vector<std::wstring> parts;
		std::wstringstream        ss(wline);
		std::wstring              token;
		while (std::getline(ss, token, L'|'))
			parts.push_back(Trim(token));
		if (parts.size() < 2 || parts[0].empty() || parts[1].empty()) continue;

		std::wstring exe = ExpandEnv(parts[1]);
		if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) continue;

		AppItem item{};
		item.title        = parts[0];
		item.exePath      = std::move(exe);
		item.args         = parts.size() > 2 ? parts[2] : L"";
		item.workingDir   = parts.size() > 3 ? ExpandEnv(parts[3]) : L"";
		item.keywords     = parts.size() > 4 ? parts[4] : L"";
		item.iconPath     = parts.size() > 5 ? ExpandEnv(parts[5]) : L"";
		item.pinnedToDash = parts.size() > 6 && (parts[6] == L"1" || ToLower(parts[6]) == L"true");
		item.kind         = AppSourceKind::Custom;
		item.id           = NormalizeKey(item.exePath, item.args);
		out.push_back(std::move(item));
	}
}

void AppCatalog::AddSource(std::unique_ptr<IAppSource> source)
{
	if (source) sources_.push_back(std::move(source));
}

void AppCatalog::Reload()
{
	items_.clear();
	dashItems_.clear();

	std::vector<AppItem> collected;
	for (auto& src : sources_)
		src->Collect(collected);

	std::unordered_map<std::wstring, size_t> keyToIndex;
	std::unordered_set<std::wstring>         seenTitles;

	for (auto& item : collected)
	{
		std::wstring key = NormalizeKey(item.exePath, item.args);
		std::wstring titleKey = ToLower(item.title);

		if (auto it = keyToIndex.find(key); it != keyToIndex.end())
		{
			AppItem& existing = items_[it->second];
			if (!item.keywords.empty())
			{
				if (!existing.keywords.empty()) existing.keywords += L' ';
				existing.keywords += item.keywords;
			}
			if (existing.iconPath.empty() && !item.iconPath.empty())
			{
				existing.iconPath  = item.iconPath;
				existing.iconIndex = item.iconIndex;
			}
			existing.pinnedToDash = existing.pinnedToDash || item.pinnedToDash;
			continue;
		}
		if (seenTitles.contains(titleKey) && item.kind == AppSourceKind::StartMenu)
			continue;

		keyToIndex[key] = items_.size();
		seenTitles.insert(std::move(titleKey));
		items_.push_back(std::move(item));
	}

	for (const auto& item : items_)
	{
		if (item.pinnedToDash)
			dashItems_.push_back(item);
	}
}

std::vector<AppSearchResult> AppCatalog::Query(
	std::wstring_view query,
	const std::vector<RunningWindowInfo>& runningWindows,
	size_t maxResults) const
{
	std::wstring lowerQ = ToLower(Trim(query));
	std::unordered_set<std::wstring> runningExeKeys;
	for (const auto& win : runningWindows)
	{
		if (!win.exePath.empty())
			runningExeKeys.insert(ToLower(win.exePath));
	}

	std::vector<AppSearchResult> results;
	results.reserve(runningWindows.size() + items_.size());

	// 1. Live open windows (switch directly on Enter)
	for (const auto& win : runningWindows)
	{
		AppItem item{};
		item.id         = L"win:" + std::to_wstring(reinterpret_cast<uintptr_t>(win.hwnd));
		item.title      = win.title;
		item.exePath    = win.exePath;
		item.keywords   = std::filesystem::path(win.exePath).stem().wstring();
		item.kind       = AppSourceKind::RunningWindow;
		item.windowHwnd = win.hwnd;

		int score = lowerQ.empty() ? (win.active ? 50 : 120) : MatchScore(item, lowerQ);
		if (score > 0)
			results.push_back({std::move(item), score + 40, true});
	}

	// 2. Static catalog entries (PinnedDefaults + StartMenu + Custom)
	for (const auto& item : items_)
	{
		int score = MatchScore(item, lowerQ);
		if (score <= 0) continue;

		if (lowerQ.empty() && item.pinnedToDash)
			score += 80;
		bool running = !item.exePath.empty() && runningExeKeys.contains(ToLower(item.exePath));
		if (running) score += 20;
		results.push_back({item, score, running});
	}

	std::stable_sort(results.begin(), results.end(), [](const AppSearchResult& a, const AppSearchResult& b) {
		if (a.score != b.score) return a.score > b.score;
		return _wcsicmp(a.item.title.c_str(), b.item.title.c_str()) < 0;
	});

	if (results.size() > maxResults)
		results.resize(maxResults);
	return results;
}

void AppCatalog::Launch(const AppItem& item)
{
	if (item.kind == AppSourceKind::File || item.kind == AppSourceKind::Folder)
	{
		LaunchFileOrFolderOnDesktop(item.exePath, false);
		return;
	}
	if (item.kind == AppSourceKind::RunningWindow && item.windowHwnd)
	{
		ActivateWindow(item.windowHwnd);
		return;
	}
	if (item.useBestTerminal)
		LaunchTerminal();
	else if (item.useConhost)
		LaunchConhostApp(item.exePath);
	else
		LaunchAppWithDiagnostics(item.exePath, item.args, 0, item.workingDir);
}
