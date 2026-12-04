module;
#include <Windows.h>
#include <algorithm>
#include <cwchar>
#include <string>
#include <string_view>
#include <vector>

export module shell.ime_model;
import shell.layout;
import shell.sys_status;
import shell.popup_menu;

// ---------------------------------------------------------------------------
// shell.ime_model — the pure model layer of the TSF / InputSwitch language
// indicator: input-source identity strings, capsule labels, the dropdown
// menu item list and the Win+Space switcher OSD layout. No window, no COM,
// no GPU — everything here is unit tested in UnderwayTests.
//
// Wire-facing facts (empirical probe, Windows 11 26H2 Build 26300.9974):
//   - TSF profile identity strings take the shape "0804:{CLSID}{PROFILEGUID}"
//     (uppercase, braces included) for TF_PROFILETYPE_INPUTPROCESSOR text
//     services and "0804:00000804" (langid:layouthex) for keyboard layouts —
//     exactly what IInputSwitchControl::ActivateInputProfile consumes.
//   - EnumProfiles reports every registered profile; only entries with
//     TF_IPP_FLAG_ENABLED and a non-zero langid are user-selectable input
//     sources (the transitory handwriting/speech items carry langid 0).
// ---------------------------------------------------------------------------

export struct InputSourceItem
{
	std::wstring tipId; // "XXXX:{CLSID}{PROFILE}" or "XXXX:YYYYYYYY"
	LANGID       langId{0};
	CLSID        clsid{};
	GUID         guidProfile{};
	HKL          hkl{nullptr};
	DWORD        profileType{0}; // TF_PROFILETYPE_INPUTPROCESSOR / KEYBOARDLAYOUT
	bool         isTextService{false};
	std::wstring shortCode;    // capsule glyph: "中" / "EN" / ISO2
	std::wstring languageName; // "中文 (简体)" / "English (United States)"
	std::wstring displayName;  // "小狼毫" / "US" — per-profile label
};

export struct ImeSnapshot
{
	ImeIndicatorState indicatorState{ImeIndicatorState::Unknown};
	std::wstring shortLabel; // the 40 DIP capsule text
	std::wstring activeTipId;
	std::wstring activeDisplayName;
	std::wstring activeLanguageName;
	bool hasImeModeToggle{false}; // active source carries a C/E mode item
	bool isNativeMode{false}; // native (中) vs alphanumeric (英)
	std::wstring modeTooltip;
	std::vector<InputSourceItem> sources;
	int activeIndex{-1}; // index into sources, -1 unknown
};

export inline constexpr int kImeMenuSourceBase = 1000;
export inline constexpr int kImeMenuToggleMode = 2000;

// The TSF activation-string shapes. Keyboard layouts resolve their effective
// hex id from the HKL's low dword when no override was captured at
// enumeration time (substituted layouts carry their real layout hex there).
export inline std::wstring FormatTipId(
	LANGID            langId,
	const CLSID &     clsid,
	const GUID &      guidProfile,
	HKL               hkl,
	DWORD             profileType,
	std::wstring_view resolvedLayoutHex = {})
{
	wchar_t         buf[128]{};
	constexpr DWORD kProfileTypeInputProcessor = 0x0001;
	if (profileType == kProfileTypeInputProcessor)
	{
		swprintf_s(
			buf,
			L"%04X:{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
			langId,
			clsid.Data1,
			clsid.Data2,
			clsid.Data3,
			clsid.Data4[0],
			clsid.Data4[1],
			clsid.Data4[2],
			clsid.Data4[3],
			clsid.Data4[4],
			clsid.Data4[5],
			clsid.Data4[6],
			clsid.Data4[7],
			guidProfile.Data1,
			guidProfile.Data2,
			guidProfile.Data3,
			guidProfile.Data4[0],
			guidProfile.Data4[1],
			guidProfile.Data4[2],
			guidProfile.Data4[3],
			guidProfile.Data4[4],
			guidProfile.Data4[5],
			guidProfile.Data4[6],
			guidProfile.Data4[7]);
		return buf;
	}
	// Keyboard layout: "langid:layouthex" — eight uppercase hex digits.
	unsigned layoutValue = static_cast<unsigned>(reinterpret_cast<UINT_PTR>(hkl) &
		0xFFFFFFFFu);
	if (!resolvedLayoutHex.empty())
	{
		swprintf_s(buf, L"%04X:%s", langId, std::wstring(resolvedLayoutHex).c_str());
		return buf;
	}
	swprintf_s(buf, L"%04X:%08X", langId, layoutValue);
	return buf;
}

// Capsule glyph derivation: Chinese-family input methods show 中 in native
// mode and EN in their alphanumeric mode; plain English always EN; every
// other language falls back to its uppercase two-letter ISO code.
export inline std::wstring DeriveImeShortLabel(
	LANGID                langId,
	[[maybe_unused]] bool isTextService,
	bool                  hasMode,
	bool                  isNativeMode,
	std::wstring_view     fallbackIso2)
{
	const UINT primary = PRIMARYLANGID(langId);
	if (primary == LANG_CHINESE)
	{
		if (!hasMode || isNativeMode) return L"中";
		return L"EN";
	}
	if (primary == LANG_ENGLISH)
		return L"EN";
	std::wstring iso{fallbackIso2};
	for (auto &ch: iso)
		ch = static_cast<wchar_t>(ch >= L'a' && ch <= L'z' ? ch - 32 : ch);
	if (iso.size() > 2) iso.resize(2);
	return iso.empty() ? L"??" : iso;
}

// Segoe Fluent glyph classification for INPUT_SWITCH_IDL_IME_MODE_ITEM_DATA:
// U+E97E is the Latin "A" (alphanumeric mode); U+E986 / U+E987 and a literal
// 中 mark the native mode. Returns false when the glyph is absent or
// unrecognized — the caller then falls back to the IMM32 conversion-mode
// probe instead of guessing (third-party TIPs like Weasel sometimes report
// a null glyph, verified on Build 26300 with 豆包输入法).
export inline bool ClassifyImeModeGlyph(
	std::wstring_view glyph,
	std::wstring_view tooltip,
	bool &            outIsNative)
{
	for (wchar_t ch: glyph)
	{
		if (ch == 0xE97E || ch == L'A')
		{
			outIsNative = false;
			return true;
		}
		if (ch == 0xE986 || ch == 0xE987 || ch == 0x4E2D)
		{
			outIsNative = true;
			return true;
		}
	}
	// Some IMEs report no glyph at all but a tooltip that names the mode.
	// This is strictly weaker evidence: CJK-only matching, never latin text.
	for (wchar_t ch: tooltip)
	{
		if (ch == 0x4E2D)
		{
			outIsNative = true;
			return true;
		} // 中
		if (ch == 0x82F1)
		{
			outIsNative = false;
			return true;
		} // 英
	}
	return false;
}

// GNOME 48 input-source dropdown: one checkable row per source ("语言, 配置"
// labels joined with a comma — NEVER the interpunct '·'), optionally a
// separator plus the Chinese/English mode toggle of the active IME. An empty
// source list degrades to a single disabled row so PopupMenuWindow::Show
// (which refuses empty menus) never leaves the capsule dead.
export inline std::vector<PopupMenuItem> BuildImeDropdownMenuItems(
	const ImeSnapshot &snap)
{
	std::vector<PopupMenuItem> items;
	if (snap.sources.empty())
	{
		items.push_back({0, L"No input sources", false, false});
		return items;
	}

	items.reserve(snap.sources.size() + 2);
	for (size_t i = 0; i < snap.sources.size(); ++i)
	{
		const auto & src = snap.sources[i];
		std::wstring label;
		if (src.languageName.empty() ||
			src.displayName.find(src.languageName) != std::wstring::npos ||
			src.languageName.find(src.displayName) != std::wstring::npos)
		{
			label = src.displayName.empty() ? src.languageName : src.displayName;
		}
		else
		{
			label = src.languageName + L", " + src.displayName;
		}
		PopupMenuItem item{};
		item.id        = kImeMenuSourceBase + static_cast<int>(i);
		item.label     = std::move(label);
		item.enabled   = true;
		item.checked   = static_cast<int>(i) == snap.activeIndex;
		item.checkable = true;
		items.push_back(std::move(item));
	}

	if (snap.hasImeModeToggle)
	{
		items.push_back({0, {}, true, false}); // separator
		PopupMenuItem toggle{};
		toggle.id    = kImeMenuToggleMode;
		toggle.label = snap.isNativeMode
			               ? L"Switch to English mode"
			               : L"Switch to Chinese mode";
		toggle.enabled = true;
		items.push_back(std::move(toggle));
	}
	return items;
}

// Modular stepping with wraparound; -1 when there is nothing to step through.
export inline int StepInputSourceIndex(int currentIndex, int count, int delta)
{
	if (count <= 0) return -1;
	if (currentIndex < 0) currentIndex = delta >= 0 ? -1 : 0;
	const long long c    = count;
	long long       next = (static_cast<long long>(currentIndex) + delta) % c;
	if (next < 0) next += c;
	return static_cast<int>(next);
}

// Win+Space switcher OSD: one horizontal strip of up to six 116×76 DIP tiles
// (8 DIP gaps, 14 DIP padding). Beyond six sources the tile window slides so
// the selection stays visible — the selection itself is always inside the
// emitted tile list.
export struct ImeSwitcherOsdLayout
{
	Rect              card;
	std::vector<Rect> tileRects;
	int               windowStart{0}; // index of tileRects.front() inside the source list
	int               visibleCount{0};
};

export inline constexpr float kImeOsdTileW      = 116.f;
export inline constexpr float kImeOsdTileH      = 76.f;
export inline constexpr float kImeOsdGap        = 8.f;
export inline constexpr float kImeOsdPadding    = 14.f;
export inline constexpr int   kImeOsdMaxVisible = 6;

export inline ImeSwitcherOsdLayout ComputeImeSwitcherOsdLayout(
	int count,
	int selectedIndex)
{
	ImeSwitcherOsdLayout L{};
	if (count <= 0)
	{
		L.card = Rect::FromSize(2.f * kImeOsdPadding, 2.f * kImeOsdPadding);
		return L;
	}
	const int visible = (std::min)(count, kImeOsdMaxVisible);
	int       start   = 0;
	if (count > visible)
	{
		start = selectedIndex - visible / 2;
		start = (std::clamp)(start, 0, count - visible);
	}
	L.windowStart  = start;
	L.visibleCount = visible;

	const float width = visible * kImeOsdTileW + (visible - 1) * kImeOsdGap + 2.f *
			kImeOsdPadding;
	const float height = kImeOsdTileH + 2.f * kImeOsdPadding;
	L.card             = Rect::FromSize(width, height);

	L.tileRects.reserve(visible);
	for (int i = 0; i < visible; ++i)
	{
		L.tileRects.push_back(
			Rect{
				kImeOsdPadding + i * (kImeOsdTileW + kImeOsdGap),
				kImeOsdPadding,
				kImeOsdTileW,
				kImeOsdTileH
			});
	}
	return L;
}
