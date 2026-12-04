module;
#include <Windows.h>
#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstdint>
#include <cwctype>
#include <cwchar>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <condition_variable>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

export module files.preview;
import files.model;

// ---------------------------------------------------------------------------
// files.preview — Quick Look content pipeline: pure kind classification and
// text decoding rules (unit-testable, zero Win32) plus the asynchronous
// PreviewLoader worker that decodes images through WIC, slurps SVG markup
// verbatim, decodes text and counts folder children on a background thread.
// ---------------------------------------------------------------------------

// wParam = 0, lParam = generation.
export inline constexpr UINT WM_APP_FILES_PREVIEW_READY = WM_APP + 44;

export enum class PreviewKind { None, Loading, Image, Svg, Text, Folder, Binary, Error };

// Extension-table classification; comparisons are case-insensitive. A file
// WITHOUT any extension classifies as Text (README-style files are far more
// common than extension-less binaries in day-to-day browsing).
export inline PreviewKind ClassifyPreviewExtension(
	std::wstring_view fileName,
	bool              isDirectory)
{
	if (isDirectory) return PreviewKind::Folder;

	std::wstring_view ext;
	const size_t      dot = fileName.find_last_of(L'.');
	if (dot != std::wstring_view::npos && dot + 1 < fileName.size())
		ext = fileName.substr(dot + 1);
	else
		return PreviewKind::Text; // extension-less: treat as text

	auto equalsCI = [](std::wstring_view a, const wchar_t *b)
	{
		const size_t len = wcslen(b);
		if (a.size() != len) return false;
		for (size_t i = 0; i < len; ++i)
			if (std::towlower(a[i]) != std::towlower(b[i])) return false;
		return true;
	};

	static constexpr const wchar_t *kImage[] = {
		L"png",
		L"jpg",
		L"jpeg",
		L"bmp",
		L"gif",
		L"webp",
		L"ico",
		L"tif",
		L"tiff"
	};
	for (const wchar_t *e: kImage)
		if (equalsCI(ext, e)) return PreviewKind::Image;

	if (equalsCI(ext, L"svg")) return PreviewKind::Svg;

	static constexpr const wchar_t *kText[] = {
		L"cpp",
		L"cc",
		L"c",
		L"h",
		L"hpp",
		L"ixx",
		L"lua",
		L"md",
		L"txt",
		L"json",
		L"jsonc",
		L"toml",
		L"yaml",
		L"yml",
		L"xml",
		L"ini",
		L"cfg",
		L"py",
		L"rs",
		L"js",
		L"ts",
		L"tsx",
		L"jsx",
		L"css",
		L"html",
		L"ps1",
		L"sh",
		L"bat",
		L"cmake",
		L"gitignore",
		L"log",
		L"csv"
	};
	for (const wchar_t *e: kText)
		if (equalsCI(ext, e)) return PreviewKind::Text;

	return PreviewKind::Binary;
}

// Decodes a raw buffer into display lines for the text preview:
//   - UTF-8/UTF-16LE/UTF-16BE BOMs select their encoding (BOM skipped)
//   - otherwise the buffer is treated as UTF-8
//   - a NUL byte inside the first 4096 bytes marks the content binary
//   - \r\n / \r / \n all split lines, tabs expand to 4 spaces
//   - lines truncate at 512 characters; exceeding maxLines sets outTruncated
export inline void DecodeTextPreviewBuffer(
	std::string_view           rawBytes,
	size_t                     maxLines,
	std::vector<std::wstring> &outLines,
	bool &                     outIsBinary,
	bool &                     outTruncated)
{
	outLines.clear();
	outIsBinary  = false;
	outTruncated = false;

	// NUL sniffing runs on the RAW bytes regardless of encoding: meaningful
	// binary formats virtually always carry one early on.
	const size_t sniffLen = (std::min)(rawBytes.size(), size_t(4096));
	for (size_t i = 0; i < sniffLen; ++i)
	{
		if (rawBytes[i] == '\0')
		{
			outIsBinary = true;
			return;
		}
	}

	std::wstring wide;
	const auto * bytes = reinterpret_cast<const unsigned char *>(rawBytes.data());
	const size_t size  = rawBytes.size();
	if (size >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF)
	{
		// UTF-8 with BOM: strip the BOM and decode the remainder.
		const std::string_view body = rawBytes.substr(3);
		if (!body.empty())
		{
			const int len = MultiByteToWideChar(
				CP_UTF8,
				0,
				body.data(),
				static_cast<int>(body.size()),
				nullptr,
				0);
			if (len > 0)
			{
				wide.resize(static_cast<size_t>(len));
				MultiByteToWideChar(
					CP_UTF8,
					0,
					body.data(),
					static_cast<int>(body.size()),
					wide.data(),
					len);
			}
		}
	}
	else if (size >= 2 && ((bytes[0] == 0xFF && bytes[1] == 0xFE) || (bytes[0] == 0xFE &&
		bytes[1] == 0xFF)))
	{
		// UTF-16 with BOM; a dangling tail byte is dropped.
		const bool   littleEndian = bytes[0] == 0xFF;
		const size_t bodyBytes    = size - 2;
		const size_t units        = bodyBytes / 2;
		wide.reserve(units);
		for (size_t i = 0; i < units; ++i)
		{
			const unsigned lo = bytes[2 + i * 2];
			const unsigned hi = bytes[2 + i * 2 + 1];
			const wchar_t  ch = littleEndian
				                    ? static_cast<wchar_t>(lo | (hi << 8))
				                    : static_cast<wchar_t>(hi | (lo << 8));
			wide.push_back(ch);
		}
	}
	else
	{
		if (!rawBytes.empty())
		{
			const int len = MultiByteToWideChar(
				CP_UTF8,
				0,
				rawBytes.data(),
				static_cast<int>(rawBytes.size()),
				nullptr,
				0);
			if (len > 0)
			{
				wide.resize(static_cast<size_t>(len));
				MultiByteToWideChar(
					CP_UTF8,
					0,
					rawBytes.data(),
					static_cast<int>(rawBytes.size()),
					wide.data(),
					len);
			}
		}
	}

	// Split lines: \r\n / \r / \n all terminate, a trailing newline does not
	// spawn a phantom empty final row.
	std::wstring current;
	current.reserve(256);
	auto pushLine = [&]
	{
		if (outLines.size() >= maxLines)
		{
			outTruncated = true;
			return false;
		}
		if (current.size() > 512) current.resize(512);
		outLines.push_back(current);
		current.clear();
		return true;
	};
	bool pendingCR = false;
	for (wchar_t ch: wide)
	{
		if (ch == L'\r')
		{
			if (!pushLine()) return;
			pendingCR = true;
			continue;
		}
		if (ch == L'\n')
		{
			if (!pendingCR)
			{
				if (!pushLine()) return;
			}
			pendingCR = false;
			continue;
		}
		pendingCR = false;
		if (ch == L'\t')
			current += L"    ";
		else
			current.push_back(ch);
	}
	// A trailing newline leaves `current` empty — which correctly produces no
	// phantom row — while a genuine empty final line has already been pushed.
	if (!current.empty() || (!wide.empty() && wide.back() != L'\n' && wide.back() !=
		L'\r'))
	{
		if (outLines.size() >= maxLines)
			outTruncated = true;
		else
		{
			if (current.size() > 512) current.resize(512);
			outLines.push_back(current);
		}
	}
}

export struct PreviewData
{
	PreviewKind               kind{PreviewKind::None};
	std::wstring              fileName;
	std::wstring              fullPath;
	uint64_t                  fileSize{0};
	FILETIME                  mtimeUtc{};
	// Image
	uint32_t                  nativeW{0}, nativeH{0}; // original resolution (subtitle)
	uint32_t                  pixelsW{0}, pixelsH{0}; // post-downscale dimensions
	std::vector<uint8_t>      bgraPixels;             // 32bppPBGRA
	// Svg
	std::string               svgXml;
	float                     svgVbW{0.f}, svgVbH{0.f}; // back-filled on the UI thread
	// Text
	std::vector<std::wstring> textLines;
	bool                      textTruncated{false};
	// Folder / Binary
	uint64_t                  childCount{0};
	bool                      childCountCapped{false};
	std::wstring              errorText;
};

inline std::wstring ThousandsGrouped(uint64_t value)
{
	std::wstring digits = std::to_wstring(value);
	for (ptrdiff_t i = static_cast<ptrdiff_t>(digits.size()) - 3; i > 0; i -= 3)
		digits.insert(static_cast<size_t>(i), 1, L',');
	return digits;
}

// Real information only — never marketing copy (design red line).
export inline std::wstring FormatPreviewSubtitle(const PreviewData &data)
{
	switch (data.kind)
	{
		case PreviewKind::Image:
			return ThousandsGrouped(data.nativeW) + L" × " + ThousandsGrouped(
						data.nativeH)
					+ L"  ·  " + FormatFileSize(data.fileSize);
		case PreviewKind::Text:
		{
			std::wstring lines = std::to_wstring(data.textLines.size());
			if (data.textTruncated) lines += L'+';
			return lines + L" lines  ·  " + FormatFileSize(data.fileSize);
		}
		case PreviewKind::Folder:
		{
			std::wstring count = data.childCountCapped
				                     ? ThousandsGrouped(data.childCount) + L'+'
				                     : ThousandsGrouped(data.childCount);
			return count + (data.childCount == 1 && !data.childCountCapped
				                ? L" item"
				                : L" items");
		}
		case PreviewKind::Binary:
			return FormatFileSize(data.fileSize);
		default:
			return {};
	}
}

// ---------------------------------------------------------------------------
// PreviewLoader — one background STA worker. No debounce: every new request
// immediately invalidates the in-flight generation (Quick Look navigation is
// generation-keyed; the newest one always wins).
// ---------------------------------------------------------------------------
export class PreviewLoader
{
public:
	~PreviewLoader()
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
			thread_ = std::thread(&PreviewLoader::ThreadMain, this);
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

	void Request(HWND hwnd, uint64_t generation, FileEntry entry)
	{
		{
			std::lock_guard lock(mutex_);
			pendingHwnd_  = hwnd;
			pendingGen_   = generation;
			pendingEntry_ = std::move(entry);
		}
		cv_.notify_all();
	}

	bool TakeCompleted(uint64_t expectedGen, PreviewData &out)
	{
		std::lock_guard lock(mutex_);
		if (!hasCompleted_ || completedGen_ != expectedGen) return false;
		out           = std::move(completed_);
		completed_    = PreviewData{};
		hasCompleted_ = false;
		completedGen_ = 0;
		return true;
	}

private:
	// Reads up to `cap` bytes of a file; a completely unreadable file yields
	// false. Uses Win32 handles so sharing semantics match Explorer's.
	static bool ReadFileBytes(
		const std::wstring &  path,
		size_t                cap,
		std::vector<uint8_t> &out)
	{
		out.clear();
		HANDLE h = CreateFileW(
			path.c_str(),
			GENERIC_READ,
			FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			nullptr,
			OPEN_EXISTING,
			FILE_ATTRIBUTE_NORMAL,
			nullptr);
		if (h == INVALID_HANDLE_VALUE) return false;
		out.resize(cap);
		DWORD totalRead = 0;
		while (totalRead < cap)
		{
			DWORD       chunk = 0;
			const DWORD want  = static_cast<DWORD>((std::min)(
				cap - totalRead,
				size_t(65536)));
			if (!ReadFile(h, out.data() + totalRead, want, &chunk, nullptr) || chunk == 0)
				break;
			totalRead += chunk;
		}
		CloseHandle(h);
		out.resize(totalRead);
		return totalRead > 0;
	}

	static void DecodeImageInto(PreviewData &data)
	{
		Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
		if (FAILED(
			CoCreateInstance(
				CLSID_WICImagingFactory,
				nullptr,
				CLSCTX_INPROC_SERVER,
				IID_PPV_ARGS(factory.GetAddressOf()))))
		{
			data.kind      = PreviewKind::Error;
			data.errorText = L"WIC unavailable";
			return;
		}
		Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
		if (FAILED(
			factory->CreateDecoderFromFilename(
				data.fullPath.c_str(),
				nullptr,
				GENERIC_READ,
				WICDecodeMetadataCacheOnDemand,
				decoder.GetAddressOf())))
		{
			data.kind      = PreviewKind::Error;
			data.errorText = L"Unable to decode this image";
			return;
		}
		Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
		if (FAILED(decoder->GetFrame(0, frame.GetAddressOf())))
		{
			data.kind      = PreviewKind::Error;
			data.errorText = L"Unable to decode this image";
			return;
		}
		UINT srcW = 0, srcH = 0;
		frame->GetSize(&srcW, &srcH);
		if (!srcW || !srcH)
		{
			data.kind      = PreviewKind::Error;
			data.errorText = L"Empty image";
			return;
		}
		data.nativeW = srcW;
		data.nativeH = srcH;

		Microsoft::WRL::ComPtr<IWICBitmapSource> source = frame;
		// Downscale anything beyond 1600x1200 (aspect-preserving) through the
		// highest-quality Fant scaler.
		const double                             scale  = (std::min)(
			1.0,
			(std::min)(1600.0 / srcW, 1200.0 / srcH));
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
		{
			data.kind      = PreviewKind::Error;
			data.errorText = L"Unable to convert this image";
			return;
		}

		const size_t stride = static_cast<size_t>(targetW) * 4;
		data.pixelsW        = targetW;
		data.pixelsH        = targetH;
		data.bgraPixels.resize(stride * targetH);
		if (FAILED(
			converter->CopyPixels(
				nullptr,
				static_cast<UINT>(stride),
				static_cast<UINT>(data.bgraPixels.size()),
				data.bgraPixels.data())))
		{
			data.bgraPixels.clear();
			data.kind      = PreviewKind::Error;
			data.errorText = L"Unable to read this image";
			return;
		}
		data.kind = PreviewKind::Image;
	}

	// Shared text slurp: reads the head of the file and runs the pure
	// decoder. `byteCap` bounds the read; hitting the cap exactly marks the
	// preview truncated when the file itself is larger.
	static void DecodeTextInto(PreviewData &data, size_t byteCap, size_t maxLines)
	{
		std::vector<uint8_t> bytes;
		if (!ReadFileBytes(data.fullPath, byteCap, bytes))
		{
			data.kind      = PreviewKind::Error;
			data.errorText = L"Unable to read this file";
			return;
		}
		bool isBinary = false, truncated = false;
		DecodeTextPreviewBuffer(
			std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size()),
			maxLines,
			data.textLines,
			isBinary,
			truncated);
		if (isBinary)
		{
			data.textLines.clear();
			data.kind = PreviewKind::Binary;
			return;
		}
		data.textTruncated = truncated || bytes.size() < data.fileSize;
		data.kind          = PreviewKind::Text;
	}

	static void LoadInto(PreviewData &data, const FileEntry &entry)
	{
		data.fileName = entry.name;
		data.fullPath = entry.fullPath;
		data.fileSize = entry.size;
		data.mtimeUtc = entry.mtimeUtc;

		switch (data.kind)
		{
			case PreviewKind::Folder:
			{
				// One-level child count, capped at 10000; unreadable folders
				// simply count what is reachable instead of erroring.
				std::wstring pattern = entry.fullPath;
				if (!pattern.empty() && pattern.back() != L'\\') pattern += L'\\';
				pattern += L'*';
				WIN32_FIND_DATAW find{};
				HANDLE           h = FindFirstFileExW(
					pattern.c_str(),
					FindExInfoBasic,
					&find,
					FindExSearchNameMatch,
					nullptr,
					FIND_FIRST_EX_LARGE_FETCH);
				uint64_t count = 0;
				if (h != INVALID_HANDLE_VALUE)
				{
					do
					{
						if (wcscmp(find.cFileName, L".") == 0 || wcscmp(
							find.cFileName,
							L"..") == 0)
							continue;
						++count;
						if (count >= 10000) break;
					} while (FindNextFileW(h, &find));
					FindClose(h);
				}
				data.childCount       = count;
				data.childCountCapped = count >= 10000;
				break;
			}
			case PreviewKind::Image:
				DecodeImageInto(data);
				break;
			case PreviewKind::Svg:
			{
				std::vector<uint8_t> bytes;
				if (!ReadFileBytes(data.fullPath, 2 * 1024 * 1024, bytes))
				{
					data.kind      = PreviewKind::Error;
					data.errorText = L"Unable to read this file";
					break;
				}
				data.svgXml.assign(
					reinterpret_cast<const char *>(bytes.data()),
					bytes.size());
				break;
			}
			case PreviewKind::Text:
				DecodeTextInto(data, 64 * 1024, 400);
				break;
			case PreviewKind::Binary:
			{
				// Small binaries get a second chance: no NUL in the first
				// 4096 bytes plus a fully valid UTF-8 head means the content
				// is effectively text (extension-less scripts et al).
				if (data.fileSize <= 256 * 1024)
				{
					std::vector<uint8_t> head;
					if (ReadFileBytes(data.fullPath, 4096, head) && !head.empty())
					{
						bool hasNul = false;
						for (uint8_t byte: head)
							if (byte == 0)
							{
								hasNul = true;
								break;
							}
						bool validUtf8 = !hasNul;
						if (validUtf8)
						{
							const int len = MultiByteToWideChar(
								CP_UTF8,
								MB_ERR_INVALID_CHARS,
								reinterpret_cast<const char *>(head.data()),
								static_cast<int>(head.size()),
								nullptr,
								0);
							validUtf8 = len > 0;
						}
						if (validUtf8)
						{
							DecodeTextInto(data, 64 * 1024, 400);
							break;
						}
					}
				}
				break; // stays Binary — the stage renders the summary card
			}
			default:
				break;
		}
	}

	bool GenerationCurrent(uint64_t gen)
	{
		std::lock_guard lock(mutex_);
		return gen == pendingGen_;
	}

	void ThreadMain()
	{
		const HRESULT comHr       = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
		uint64_t      consumedGen = 0;
		for (;;)
		{
			HWND      hwnd = nullptr;
			uint64_t  gen  = 0;
			FileEntry entry{};
			{
				std::unique_lock lock(mutex_);
				cv_.wait(
					lock,
					[&]
					{
						return stop_ || pendingGen_ != consumedGen;
					});
				if (stop_) break;
				hwnd        = pendingHwnd_;
				gen         = pendingGen_;
				entry       = pendingEntry_;
				consumedGen = gen;
			}

			PreviewData data{};
			data.kind = ClassifyPreviewExtension(entry.name, entry.isDirectory);
			LoadInto(data, entry);

			// Stale generations die silently: arrow-key navigation must never
			// see the previous file's payload flash in.
			{
				std::lock_guard lock(mutex_);
				if (stop_) break;
				if (gen != pendingGen_) continue;
				completed_    = std::move(data);
				completedGen_ = gen;
				hasCompleted_ = true;
			}
			PostMessageW(hwnd, WM_APP_FILES_PREVIEW_READY, 0, static_cast<LPARAM>(gen));
		}
		if (SUCCEEDED(comHr)) CoUninitialize();
	}

	std::mutex              mutex_;
	std::condition_variable cv_;
	HWND                    targetHwnd_{nullptr};
	HWND                    pendingHwnd_{nullptr};
	uint64_t                pendingGen_{0};
	uint64_t                completedGen_{0};
	FileEntry               pendingEntry_{};
	PreviewData             completed_;
	bool                    hasCompleted_{false};
	std::thread             thread_;
	bool                    stop_{false};
};
