module;
#include <Windows.h>
#include <imm.h>
#include <string>

export module shell.ime;
import shell.layout;

export struct ImeEvent
{
	std::wstring committed,        preedit;
	bool         hasCommit{false}, preeditChanged{false};
};

export struct ImeController
{
	std::wstring preedit;

	void UpdateAnchor(
		HWND  hwnd,
		Rect  entryDip,
		float caretOffsetDip,
		float lineHeightDip = 20.f) const;

	bool HandleCharPositionRequest(
		HWND   hwnd,
		LPARAM lParam,
		Rect   entryDip,
		float  charOffsetDip,
		float  lineHeightDip = 20.f) const;

	ImeEvent HandleComposition(HWND hwnd, LPARAM flags);

	void ClearPreedit()
	{
		preedit.clear();
	}
};

module :private;

void ImeController::UpdateAnchor(
	HWND  hwnd,
	Rect  entryDip,
	float caretOffsetDip,
	float lineHeightDip) const
{
	HIMC context = ImmGetContext(hwnd);
	if (!context) return;

	float scale      = static_cast<float>(GetDpiForWindow(hwnd)) / 96.f;
	float textTopDip = entryDip.y + (entryDip.h - lineHeightDip) * 0.5f;

	POINT caretTopPx{
		static_cast<LONG>((entryDip.x + caretOffsetDip) * scale + 0.5f),
		static_cast<LONG>(textTopDip * scale + 0.5f)
	};
	RECT excludePx{
		static_cast<LONG>(entryDip.x * scale + 0.5f),
		static_cast<LONG>(entryDip.y * scale + 0.5f),
		static_cast<LONG>(entryDip.Right() * scale + 0.5f),
		static_cast<LONG>(entryDip.Bottom() * scale + 0.5f)
	};

	COMPOSITIONFORM composition{};
	composition.dwStyle      = CFS_POINT;
	composition.ptCurrentPos = caretTopPx;

	CANDIDATEFORM candidate{};
	candidate.dwStyle      = CFS_EXCLUDE;
	candidate.ptCurrentPos = POINT{caretTopPx.x, excludePx.bottom};
	candidate.rcArea       = excludePx;

	ImmSetCompositionWindow(context, &composition);
	ImmSetCandidateWindow(context, &candidate);
	ImmReleaseContext(hwnd, context);
}

bool ImeController::HandleCharPositionRequest(
	HWND   hwnd,
	LPARAM lParam,
	Rect   entryDip,
	float  charOffsetDip,
	float  lineHeightDip) const
{
	auto *pos = reinterpret_cast<IMECHARPOSITION *>(lParam);
	if (!pos || pos->dwSize < sizeof(IMECHARPOSITION)) return false;

	float scale      = static_cast<float>(GetDpiForWindow(hwnd)) / 96.f;
	float textTopDip = entryDip.y + (entryDip.h - lineHeightDip) * 0.5f;

	POINT pt{
		static_cast<LONG>((entryDip.x + charOffsetDip) * scale + 0.5f),
		static_cast<LONG>(textTopDip * scale + 0.5f)
	};
	ClientToScreen(hwnd, &pt);

	RECT doc{
		static_cast<LONG>(entryDip.x * scale + 0.5f),
		static_cast<LONG>(entryDip.y * scale + 0.5f),
		static_cast<LONG>(entryDip.Right() * scale + 0.5f),
		static_cast<LONG>(entryDip.Bottom() * scale + 0.5f)
	};
	MapWindowPoints(hwnd, nullptr, reinterpret_cast<LPPOINT>(&doc), 2);

	pos->pt          = pt;
	pos->cLineHeight = static_cast<UINT>(lineHeightDip * scale + 0.5f);
	pos->rcDocument  = doc;
	return true;
}

ImeEvent ImeController::HandleComposition(HWND hwnd, LPARAM flags)
{
	ImeEvent event;
	HIMC     context = ImmGetContext(hwnd);
	if (!context) return event;

	auto read = [context](DWORD type)
	{
		LONG         bytes = ImmGetCompositionStringW(context, type, nullptr, 0);
		std::wstring text;
		if (bytes > 0 && bytes % sizeof(wchar_t) == 0)
		{
			text.resize(static_cast<size_t>(bytes) / sizeof(wchar_t));
			LONG actual = ImmGetCompositionStringW(
				context,
				type,
				text.data(),
				static_cast<DWORD>(bytes));
			if (actual < 0) text.clear();
			else text.resize(static_cast<size_t>(actual) / sizeof(wchar_t));
		}
		return text;
	};

	if (flags & GCS_RESULTSTR)
	{
		event.committed = read(GCS_RESULTSTR);
		event.hasCommit = !event.committed.empty();
	}
	if (flags & GCS_COMPSTR)
	{
		preedit              = read(GCS_COMPSTR);
		event.preedit        = preedit;
		event.preeditChanged = true;
	}
	else if (flags & GCS_RESULTSTR)
	{
		preedit.clear();
		event.preeditChanged = true;
	}

	ImmReleaseContext(hwnd, context);
	return event;
}
