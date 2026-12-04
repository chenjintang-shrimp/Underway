module;
#include <Windows.h>
#include <shlobj.h>
#include <ole2.h>
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

export module files.ole_dnd;
import files.model;

// ---------------------------------------------------------------------------
// files.ole_dnd — standard Win32 OLE drag & drop for UnderwayFiles (M4).
// Hand-rolled compact COM objects, no MFC/ATL:
//   FilesDataObject  — exports CF_HDROP for DoDragDrop (and future clipboard
//                      reuse); every GetData synthesizes a fresh HGLOBAL so
//                      OLE ownership rules never alias.
//   FilesDropSource  — escape cancels, left-button release drops, system
//                      default drag cursors carry the copy/move badge.
//   FilesDropTarget  — window-level target driving app callbacks; CF_HDROP
//                      is unwrapped ONCE on DragEnter so DragOver stays a
//                      cheap hit-test instead of a global-lock loop.
// ---------------------------------------------------------------------------

// Parse the DROPFILES payload of a CF_HDROP block into individual paths.
// Pure byte math — the verify harness pins the exact round-trip against
// FilesDataObject::GetData without any OLE session.
export inline std::vector<std::wstring> ParseHDropPaths(const void *data, size_t byteSize)
{
	std::vector<std::wstring> out;
	if (!data || byteSize < sizeof(DROPFILES)) return out;
	const auto *drop = static_cast<const DROPFILES *>(data);
	if (!drop->fWide) return out;
	// ANSI drops are not produced here; refuse to guess codepages
	const auto *cursor = reinterpret_cast<const wchar_t *>(
		static_cast<const uint8_t *>(data) + drop->pFiles);
	const wchar_t *end = reinterpret_cast<const wchar_t *>(
		static_cast<const uint8_t *>(data) + byteSize);
	while (cursor < end)
	{
		size_t len = 0;
		while (cursor + len < end && cursor[len] != L'\0') ++len;
		if (len == 0) break; // double-NUL terminator
		out.emplace_back(cursor, len);
		cursor += len + 1;
	}
	return out;
}

// Serialize paths into one freshly-allocated HGLOBAL carrying DROPFILES.
// Returns nullptr for empty input or allocation failure.
export inline HGLOBAL AllocHDropBlock(const std::vector<std::wstring> &paths)
{
	if (paths.empty()) return nullptr;
	size_t chars = 1; // final extra NUL
	for (const auto &p: paths) chars += p.size() + 1;
	const size_t byteSize = sizeof(DROPFILES) + chars * sizeof(wchar_t);
	HGLOBAL      block    = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, byteSize);
	if (!block) return nullptr;
	void *raw = GlobalLock(block);
	if (!raw)
	{
		GlobalFree(block);
		return nullptr;
	}
	auto *drop      = static_cast<DROPFILES *>(raw);
	drop->pFiles    = sizeof(DROPFILES);
	drop->pt.x      = 0;
	drop->pt.y      = 0;
	drop->fNC       = FALSE;
	drop->fWide     = TRUE;
	wchar_t *cursor = reinterpret_cast<wchar_t *>(
		static_cast<uint8_t *>(raw) + sizeof(DROPFILES));
	for (const auto &p: paths)
	{
		memcpy(cursor, p.c_str(), p.size() * sizeof(wchar_t));
		cursor += p.size() + 1;
	}
	GlobalUnlock(block);
	return block;
}

namespace ole_dnd_detail
{
	inline bool MatchesHDropFormat(const FORMATETC &fmt)
	{
		return fmt.cfFormat == CF_HDROP &&
				(fmt.tymed & TYMED_HGLOBAL) != 0 &&
				fmt.dwAspect == DVASPECT_CONTENT &&
				fmt.lindex == -1;
	}

	// Minimal forward-only IEnumFORMATETC over a fixed two-format table.
	class EnumFormatEtc final : public IEnumFORMATETC
	{
	public:
		EnumFormatEtc() = default;

		STDMETHODIMP QueryInterface(REFIID riid, void **ppv) override
		{
			if (!ppv) return E_POINTER;
			if (riid == IID_IUnknown || riid == IID_IEnumFORMATETC)
			{
				*ppv = static_cast<IEnumFORMATETC *>(this);
				AddRef();
				return S_OK;
			}
			*ppv = nullptr;
			return E_NOINTERFACE;
		}

		STDMETHODIMP_ (ULONG) AddRef() override
		{
			return ++refs_;
		}

		STDMETHODIMP_ (ULONG) Release() override
		{
			const ULONG left = --refs_;
			if (left == 0) delete this;
			return left;
		}

		STDMETHODIMP Next(ULONG count, FORMATETC *out, ULONG *fetched) override
		{
			if (!out) return E_POINTER;
			ULONG produced = 0;
			while (produced < count && index_ < 1)
			{
				out[produced].cfFormat = CF_HDROP;
				out[produced].ptd      = nullptr;
				out[produced].dwAspect = DVASPECT_CONTENT;
				out[produced].lindex   = -1;
				out[produced].tymed    = TYMED_HGLOBAL;
				++produced;
				++index_;
			}
			if (fetched) *fetched = produced;
			return produced == count ? S_OK : S_FALSE;
		}

		STDMETHODIMP Skip(ULONG count) override
		{
			index_ += count;
			return index_ <= 1 ? S_OK : S_FALSE;
		}

		STDMETHODIMP Reset() override
		{
			index_ = 0;
			return S_OK;
		}

		STDMETHODIMP Clone(IEnumFORMATETC **ppv) override
		{
			if (!ppv) return E_POINTER;
			auto *copy   = new EnumFormatEtc();
			copy->index_ = index_;
			*ppv         = copy;
			return S_OK;
		}

	private:
		std::atomic<ULONG> refs_{1};
		ULONG              index_{0};
	};
}

// IDataObject exporting CF_HDROP. SetData accepts a replacement CF_HDROP
// payload so the same class serves future clipboard/proffered formats
// without surgery; everything else reports E_NOTIMPL honestly.
export class FilesDataObject final : public IDataObject
{
public:
	explicit FilesDataObject(std::vector<std::wstring> paths)
		: paths_(std::move(paths))
	{}

	const std::vector<std::wstring> &Paths() const
	{
		return paths_;
	}

	STDMETHODIMP QueryInterface(REFIID riid, void **ppv) override
	{
		if (!ppv) return E_POINTER;
		if (riid == IID_IUnknown || riid == IID_IDataObject)
		{
			*ppv = static_cast<IDataObject *>(this);
			AddRef();
			return S_OK;
		}
		*ppv = nullptr;
		return E_NOINTERFACE;
	}

	STDMETHODIMP_ (ULONG) AddRef() override
	{
		return ++refs_;
	}

	STDMETHODIMP_ (ULONG) Release() override
	{
		const ULONG left = --refs_;
		if (left == 0) delete this;
		return left;
	}

	STDMETHODIMP GetData(FORMATETC *fmt, STGMEDIUM *medium) override
	{
		if (!fmt || !medium) return E_POINTER;
		if (!ole_dnd_detail::MatchesHDropFormat(*fmt)) return DV_E_FORMATETC;
		HGLOBAL block = AllocHDropBlock(paths_);
		if (!block) return E_OUTOFMEMORY;
		medium->tymed          = TYMED_HGLOBAL;
		medium->hGlobal        = block;
		medium->pUnkForRelease = nullptr;
		return S_OK;
	}

	STDMETHODIMP GetDataHere(FORMATETC *fmt, STGMEDIUM *medium) override
	{
		if (!fmt || !medium) return E_POINTER;
		if (!ole_dnd_detail::MatchesHDropFormat(*fmt)) return DV_E_FORMATETC;
		if (medium->tymed != TYMED_HGLOBAL || !medium->hGlobal) return DV_E_TYMED;
		HGLOBAL fresh = AllocHDropBlock(paths_);
		if (!fresh) return E_OUTOFMEMORY;
		const SIZE_T need = GlobalSize(fresh);
		void *       dst  = GlobalLock(medium->hGlobal);
		void *       src  = GlobalLock(fresh);
		const bool   fits = dst && src && GlobalSize(medium->hGlobal) >= need;
		if (fits) memcpy(dst, src, need);
		if (dst) GlobalUnlock(medium->hGlobal);
		if (src) GlobalUnlock(fresh);
		GlobalFree(fresh);
		return fits ? S_OK : E_FAIL;
	}

	STDMETHODIMP QueryGetData(FORMATETC *fmt) override
	{
		if (!fmt) return E_POINTER;
		return ole_dnd_detail::MatchesHDropFormat(*fmt) ? S_OK : DV_E_FORMATETC;
	}

	STDMETHODIMP GetCanonicalFormatEtc(FORMATETC *fmtIn, FORMATETC *fmtOut) override
	{
		if (!fmtIn || !fmtOut) return E_POINTER;
		if (!ole_dnd_detail::MatchesHDropFormat(*fmtIn)) return DV_E_FORMATETC;
		*fmtOut     = *fmtIn;
		fmtOut->ptd = nullptr;
		return DATA_S_SAMEFORMATETC;
	}

	STDMETHODIMP SetData(FORMATETC *fmt, STGMEDIUM *medium, BOOL release) override
	{
		if (!fmt || !medium) return E_POINTER;
		if (!ole_dnd_detail::MatchesHDropFormat(*fmt)) return DV_E_FORMATETC;
		std::vector<std::wstring> replacement;
		if (medium->hGlobal)
		{
			void *raw = GlobalLock(medium->hGlobal);
			if (raw)
			{
				replacement = ParseHDropPaths(raw, GlobalSize(medium->hGlobal));
				GlobalUnlock(medium->hGlobal);
			}
		}
		if (release && medium->tymed == TYMED_HGLOBAL && medium->hGlobal)
			GlobalFree(medium->hGlobal);
		if (replacement.empty()) return E_FAIL;
		paths_ = std::move(replacement);
		return S_OK;
	}

	STDMETHODIMP EnumFormatEtc(DWORD direction, IEnumFORMATETC **ppv) override
	{
		if (!ppv) return E_POINTER;
		if (direction != DATADIR_GET) return E_NOTIMPL;
		*ppv = new ole_dnd_detail::EnumFormatEtc();
		return S_OK;
	}

	STDMETHODIMP DAdvise(FORMATETC *, DWORD, IAdviseSink *, DWORD *) override
	{
		return E_NOTIMPL;
	}

	STDMETHODIMP DUnadvise(DWORD) override
	{
		return E_NOTIMPL;
	}

	STDMETHODIMP EnumDAdvise(IEnumSTATDATA **) override
	{
		return E_NOTIMPL;
	}

private:
	std::atomic<ULONG>        refs_{1};
	std::vector<std::wstring> paths_;
};

// IDropSource: Escape cancels, releasing the left button drops, everything
// else continues. The system default cursors carry the copy/move/no-drop
// badge — no custom artwork, no advertising banners (design red line).
export class FilesDropSource final : public IDropSource
{
public:
	STDMETHODIMP QueryInterface(REFIID riid, void **ppv) override
	{
		if (!ppv) return E_POINTER;
		if (riid == IID_IUnknown || riid == IID_IDropSource)
		{
			*ppv = static_cast<IDropSource *>(this);
			AddRef();
			return S_OK;
		}
		*ppv = nullptr;
		return E_NOINTERFACE;
	}

	STDMETHODIMP_ (ULONG) AddRef() override
	{
		return ++refs_;
	}

	STDMETHODIMP_ (ULONG) Release() override
	{
		const ULONG left = --refs_;
		if (left == 0) delete this;
		return left;
	}

	STDMETHODIMP QueryContinueDrag(BOOL escapePressed, DWORD keyState) override
	{
		if (escapePressed) return DRAGDROP_S_CANCEL;
		if ((keyState & MK_LBUTTON) == 0) return DRAGDROP_S_DROP;
		return S_OK;
	}

	STDMETHODIMP GiveFeedback(DWORD) override
	{
		return DRAGDROP_S_USEDEFAULTCURSORS;
	}

private:
	std::atomic<ULONG> refs_{1};
};

// Starts the modal OLE drag loop for a set of file paths. The caller must
// have released mouse capture BEFORE invoking (capture fights the drag
// loop's own input routing). Returns whatever DoDragDrop reported; the
// performed effect lands in outEffect (DROPEFFECT_NONE when cancelled).
export inline HRESULT StartOleFileDrag(
	const std::vector<std::wstring> &paths,
	DWORD                            allowedEffects,
	DWORD &                          outEffect)
{
	outEffect = DROPEFFECT_NONE;
	if (paths.empty()) return E_INVALIDARG;
	auto *        data   = new FilesDataObject(paths);
	auto *        source = new FilesDropSource();
	DWORD         effect = DROPEFFECT_NONE;
	const HRESULT hr     = DoDragDrop(data, source, allowedEffects, &effect);
	outEffect            = effect;
	source->Release();
	data->Release();
	return hr;
}

// Drop-target callback surface. All coordinates arrive in window DIP.
export struct FilesDropTargetCallbacks
{
	// Resolves the drop destination directory under the cursor. Empty =
	// no valid target here (the effect collapses to DROPEFFECT_NONE).
	// `keyState` is the raw OLE grfKeyState (MK_CONTROL/MK_SHIFT bits).
	std::function<std::wstring(
float xDip,
 float yDip,
		DWORD keyState,
		DWORD allowedEffects,
	const std::vector<std::wstring> &paths
	)
	>
	resolveTarget;
	// Hover destination changed (empty = nothing highlighted).
	std::function<void(const std::wstring & hoverDestDir)> onHoverChanged;
	// Final drop: the app enqueues the real transfer. isMove = effect
	// resolution chose DROPEFFECT_MOVE over COPY.
	std::function<void(
const std::wstring & destDir,
		std::vector<std::wstring> paths,
 bool isMove)>            onDrop;
	std::function<void()> onDragLeave;
};

// IDropTarget for the main window. CF_HDROP is unwrapped exactly once per
// drag session (DragEnter); DragOver then costs one hit-test + effect
// resolution instead of a global-lock parse every mouse move.
export class FilesDropTarget final : public IDropTarget
{
public:
	FilesDropTarget(HWND hwnd, FilesDropTargetCallbacks callbacks)
		: hwnd_(hwnd)
		, callbacks_(std::move(callbacks))
	{}

	void SetCallbacks(FilesDropTargetCallbacks callbacks)
	{
		callbacks_ = std::move(callbacks);
	}

	STDMETHODIMP QueryInterface(REFIID riid, void **ppv) override
	{
		if (!ppv) return E_POINTER;
		if (riid == IID_IUnknown || riid == IID_IDropTarget)
		{
			*ppv = static_cast<IDropTarget *>(this);
			AddRef();
			return S_OK;
		}
		*ppv = nullptr;
		return E_NOINTERFACE;
	}

	STDMETHODIMP_ (ULONG) AddRef() override
	{
		return ++refs_;
	}

	STDMETHODIMP_ (ULONG) Release() override
	{
		const ULONG left = --refs_;
		if (left == 0) delete this;
		return left;
	}

	STDMETHODIMP DragEnter(
		IDataObject *data,
		DWORD        keyState,
		POINTL       pt,
		DWORD *      effect) override
	{
		dragPaths_.clear();
		hoverValid_ = false;
		if (data)
		{
			FORMATETC fmt{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
			STGMEDIUM medium{};
			if (SUCCEEDED(data->GetData(&fmt, &medium)) && medium.hGlobal)
			{
				void *raw = GlobalLock(medium.hGlobal);
				if (raw)
				{
					dragPaths_ = ParseHDropPaths(raw, GlobalSize(medium.hGlobal));
					GlobalUnlock(medium.hGlobal);
				}
				ReleaseStgMedium(&medium);
			}
		}
		return ResolveAndReport(keyState, pt, effect, *effect);
	}

	STDMETHODIMP DragOver(DWORD keyState, POINTL pt, DWORD *effect) override
	{
		return ResolveAndReport(keyState, pt, effect, *effect);
	}

	STDMETHODIMP DragLeave() override
	{
		dragPaths_.clear();
		hoverValid_ = false;
		if (callbacks_.onDragLeave) callbacks_.onDragLeave();
		return S_OK;
	}

	STDMETHODIMP Drop(IDataObject *, DWORD keyState, POINTL pt, DWORD *effect) override
	{
		// The drag paths were already unwrapped on DragEnter — the data
		// object argument is intentionally redundant here.
		const DWORD        allowed = effect ? *effect : DROPEFFECT_NONE;
		const std::wstring dest    = Resolve(pt, keyState, allowed);
		if (effect) *effect = ComputeEffect(keyState, allowed, dest);
		const bool isMove = effect && (*effect & DROPEFFECT_MOVE) != 0;
		if (!dest.empty() && !dragPaths_.empty() && callbacks_.onDrop)
			callbacks_.onDrop(dest, dragPaths_, isMove);
		dragPaths_.clear();
		hoverValid_ = false;
		if (callbacks_.onDragLeave) callbacks_.onDragLeave();
		return S_OK;
	}

private:
	std::wstring Resolve(POINTL pt, DWORD keyState, DWORD allowedEffects)
	{
		if (dragPaths_.empty() || !callbacks_.resolveTarget) return {};
		POINT client{pt.x, pt.y};
		ScreenToClient(hwnd_, &client);
		const UINT  dpi = GetDpiForWindow(hwnd_);
		const float dip = dpi > 0 ? 96.f / static_cast<float>(dpi) : 1.f;
		return callbacks_.resolveTarget(
			static_cast<float>(client.x) * dip,
			static_cast<float>(client.y) * dip,
			keyState,
			allowedEffects,
			dragPaths_);
	}

	DWORD ComputeEffect(DWORD keyState, DWORD allowedEffects, const std::wstring &dest)
	{
		if (dest.empty()) return DROPEFFECT_NONE;
		const bool       ctrl  = (keyState & MK_CONTROL) != 0;
		const bool       shift = (keyState & MK_SHIFT) != 0;
		const DropOpKind op    = ComputeDefaultDropOp(
			dragPaths_.empty()
				? std::wstring_view{}
				: std::wstring_view(dragPaths_.front()),
			dest,
			ctrl,
			shift,
			(allowedEffects & DROPEFFECT_COPY) != 0,
			(allowedEffects & DROPEFFECT_MOVE) != 0);
		if (op == DropOpKind::Copy) return DROPEFFECT_COPY;
		if (op == DropOpKind::Move) return DROPEFFECT_MOVE;
		return DROPEFFECT_NONE;
	}

	HRESULT ResolveAndReport(
		DWORD  keyState,
		POINTL pt,
		DWORD *effect,
		DWORD  allowedEffects)
	{
		const std::wstring dest = Resolve(pt, keyState, allowedEffects);
		if (effect) *effect = ComputeEffect(keyState, allowedEffects, dest);
		const bool valid = !dest.empty() && effect && *effect != DROPEFFECT_NONE;
		if (valid != hoverValid_ || dest != lastHover_)
		{
			hoverValid_ = valid;
			lastHover_  = valid ? dest : std::wstring{};
			if (callbacks_.onHoverChanged) callbacks_.onHoverChanged(lastHover_);
		}
		return S_OK;
	}

	std::atomic<ULONG>        refs_{1};
	HWND                      hwnd_{nullptr};
	FilesDropTargetCallbacks  callbacks_;
	std::vector<std::wstring> dragPaths_;
	bool                      hoverValid_{false};
	std::wstring              lastHover_;
};
