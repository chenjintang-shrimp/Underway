module;
#include <Windows.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>
#include <string>

export module shell.tray_wire;
import shell.layout;

// ---------------------------------------------------------------------------
// shell.tray_wire — the WM_COPYDATA wire protocol of Shell_NotifyIcon /
// Shell_NotifyIconGetRect / SHAppBarMessage, plus the panel tray-strip layout
// math. Pure logic: no window, no GPU, no COM — everything here is unit
// tested in UnderwayTests.
//
// Every constant in this file was captured empirically on Windows 11 26H2
// Build 26300.9974 (2026-12-04, uw_probe_tray_ime on a throwaway
// UnderwayProbeDesk desktop) and cross-checked against martinmine/NeoShell's
// Ghidra-verified research of explorer.exe/Taskbar.dll on 25H2/26200:
//
//   SHELLTRAYDATA (dwData == 1), same layout from 32- and 64-bit callers:
//     +0x00 signature 0x34753423
//     +0x04 dwMessage (NIM_ADD 0 / NIM_MODIFY 1 / NIM_DELETE 2 /
//                      NIM_SETFOCUS 3 / NIM_SETVERSION 4)
//     +0x08 wire NOTIFYICONDATA — handles travel as 32-bit values:
//       +0x000 cbSize        (956 = 0x3BC on Win11; wire is padded BEYOND it:
//                             cbData 1484 for a 956-byte struct — always clamp
//                             reads to min(cbSize, cbData-8), never to cbData)
//       +0x004 hWnd32        +0x008 uID           +0x00C uFlags
//       +0x010 uCallbackMsg  +0x014 hIcon32       +0x018 szTip[128]
//       +0x118 dwState       +0x11C dwStateMask   +0x320 uTimeoutOrVersion
//       +0x3A8 guidItem
//
//   WINNOTIFYICONIDENTIFIER (dwData == 3), 40 bytes:
//     +0x00 signature  +0x04 message (2 = size query FIRST, 1 = corner query
//     SECOND — observed order on 26300)  +0x08 cbSize field (32, NOT 40)
//     +0x10 hWnd32  +0x14 uID  +0x18 guidItem
//     Reply semantics PROVEN by feeding controlled replies into the real
//     shell32: message 1 = MAKELONG(left, top) — the top-left CORNER —
//     message 2 = MAKELONG(width, height) — the SIZE — each coordinate
//     truncated to int16 and sign-extended back by shell32 (verified with
//     the negative multi-monitor corner (-200, 300)). Neither the "corners"
//     (l,t / r,b) nor the "axes" (l,r / t,b) packings sometimes circulated
//     in reverse-engineering notes: corner + size, corner second.
//
//   APPBARDATA3264 (dwData == 0), cbData 0x40 on 26300 x64:
//     +0x00 cbSize field (0x28)  +0x04 hWnd32  +0x08 uCallbackMessage
//     +0x0C uEdge  +0x10 rc (16 bytes)  +0x20 lParam (64-bit)
//     +0x28 dwMessage (ABM_*)  +0x30 hShared (64-bit)  +0x38 sourcePid
//     — the pid of the Shell_TrayWnd OWNER (shell32 reads it off the tray
//     window); SHLockShared(hShared, sourcePid) therefore always uses the
//     host shell's own pid. For ABM_GETTASKBARPOS the reply travels inside
//     that shared memory: uEdge@+0x0C, rc@+0x10 of the APPBARDATA3264 blob
//     (probe-verified end to end: caller's APPBARDATA comes back with the
//     exact edge+rect written). The legacy Vista shape (cbData 0x38) carries
//     hShared as a 32-bit handle at +0x2C and the pid at +0x30.
// ---------------------------------------------------------------------------

export inline constexpr std::uint32_t kNotifyIconSignature = 0x34753423u;
export inline constexpr ULONG_PTR     kCopyDataAppBar      = 0;
export inline constexpr ULONG_PTR     kCopyDataNotifyIcon  = 1;
export inline constexpr ULONG_PTR     kCopyDataIconRect    = 3;

// NIM_* wire message ids (shellapi.h values, duplicated here so the pure
// module never needs the header).
export inline constexpr std::uint32_t kNimAdd        = 0;
export inline constexpr std::uint32_t kNimModify     = 1;
export inline constexpr std::uint32_t kNimDelete     = 2;
export inline constexpr std::uint32_t kNimSetFocus   = 3;
export inline constexpr std::uint32_t kNimSetVersion = 4;

// NIF_* uFlags bits.
export inline constexpr std::uint32_t kNifMessage = 0x01;
export inline constexpr std::uint32_t kNifIcon    = 0x02;
export inline constexpr std::uint32_t kNifTip     = 0x04;
export inline constexpr std::uint32_t kNifState   = 0x08;
export inline constexpr std::uint32_t kNifInfo    = 0x10;
export inline constexpr std::uint32_t kNifGuid    = 0x20;

// NIS_* dwState bits.
export inline constexpr std::uint32_t kNisHidden = 0x1;

// NOTIFYICONDATA wire sizes (the cbSize version ladder).
export inline constexpr std::uint32_t kWireNotifyIconV1Size = 152; // szTip[64]
export inline constexpr std::uint32_t kWireNotifyIconV2Size = 936;
// +state/balloon/version, szTip[128]
export inline constexpr std::uint32_t kWireNotifyIconV3Size = 952; // +guidItem
export inline constexpr std::uint32_t kWireNotifyIconV4Size = 956; // +hBalloonIcon

// NOTIFYICON_VERSION_4: Vista+ callback encoding.
export inline constexpr std::uint32_t kNotifyIconVersion4 = 4;

export struct TrayIconKey
{
	std::uint32_t hwnd32{0};
	std::uint32_t uid{0};
	GUID          guid{};
	bool          hasGuid{false};

	bool Matches(const TrayIconKey &other) const
	{
		// A GUID-keyed icon is identified by its guid alone — the owning
		// window may be recreated between registrations (Explorer rule,
		// NeoShell-verified). Once any side of the comparison carries a
		// guid the guid IS the identity: either it matches or nothing does.
		// Only when neither side uses a guid does the (hWnd, uID) pair rule.
		if (hasGuid || other.hasGuid)
			return memcmp(&guid, &other.guid, sizeof(GUID)) == 0;
		return hwnd32 == other.hwnd32 && uid == other.uid;
	}

	bool operator==(const TrayIconKey &other) const
	{
		return Matches(other);
	}
};

// 32-bit wire handles are sign-extended to pointer size, exactly as Windows
// does for interprocess HWND/HICON marshalling.
export inline HWND SignExtendHandle32(std::uint32_t raw)
{
	return reinterpret_cast<HWND>(static_cast<intptr_t>(static_cast<std::int32_t>(raw)));
}

namespace tray_wire_detail
{
	inline std::uint32_t ReadU32(const unsigned char *data, size_t offset)
	{
		std::uint32_t v;
		memcpy(&v, data + offset, sizeof(v));
		return v;
	}

	inline std::wstring ReadWireString(const unsigned char *field, size_t byteLen)
	{
		const size_t   cap  = byteLen / sizeof(wchar_t);
		const wchar_t *text = reinterpret_cast<const wchar_t *>(field);
		size_t         len  = 0;
		while (len < cap && text[len] != L'\0') ++len;
		return std::wstring(text, len);
	}
}

export struct ParsedNotifyIcon
{
	std::uint32_t message{0}; // NIM_*
	TrayIconKey   key{};
	HWND          ownerHwnd{nullptr};
	std::uint32_t flags{0}; // NIF_*
	std::uint32_t callbackMsg{0};
	HICON         icon{nullptr};
	std::wstring  tip;
	bool          hidden{false}; // meaningful only when hiddenValid
	bool          hiddenValid{false};
	std::uint32_t version{0}; // uTimeoutOrVersion (meaningful for NIM_SETVERSION)
	std::uint32_t cbSize{0};
};

// Parses one dwData == 1 payload. Returns false for hostile/truncated
// buffers; every field read is gated on both the declared cbSize (clamped to
// the real wire length) and the NIF_* flags, so out-of-bounds reads are
// impossible by construction.
export inline bool ParseNotifyIconCopyData(
	const void *      data,
	size_t            len,
	ParsedNotifyIcon &out)
{
	if (!data || len < 8 + kWireNotifyIconV1Size) return false;
	const auto *bytes = static_cast<const unsigned char *>(data);
	if (tray_wire_detail::ReadU32(bytes, 0) != kNotifyIconSignature) return false;

	const unsigned char *nid      = bytes + 8;
	const size_t         wireLen  = len - 8;
	const std::uint32_t  declared = tray_wire_detail::ReadU32(nid, 0);
	const size_t         size     = (std::min)(static_cast<size_t>(declared), wireLen);
	if (size < kWireNotifyIconV1Size) return false;

	out             = {};
	out.message     = tray_wire_detail::ReadU32(bytes, 4);
	out.cbSize      = declared;
	out.key.hwnd32  = tray_wire_detail::ReadU32(nid, 4);
	out.key.uid     = tray_wire_detail::ReadU32(nid, 8);
	out.ownerHwnd   = SignExtendHandle32(out.key.hwnd32);
	out.flags       = tray_wire_detail::ReadU32(nid, 0x0C);
	out.callbackMsg = tray_wire_detail::ReadU32(nid, 0x10);
	out.icon        = reinterpret_cast<HICON>(static_cast<intptr_t>(
		static_cast<std::int32_t>(tray_wire_detail::ReadU32(nid, 0x14))));

	const size_t tipBytes = size >= kWireNotifyIconV2Size ? 256 : 128;
	if ((out.flags & kNifTip) && size >= 0x18 + tipBytes)
		out.tip = tray_wire_detail::ReadWireString(nid + 0x18, tipBytes);

	if (size >= kWireNotifyIconV2Size)
	{
		if (out.flags & kNifState)
		{
			const std::uint32_t state     = tray_wire_detail::ReadU32(nid, 0x118);
			const std::uint32_t stateMask = tray_wire_detail::ReadU32(nid, 0x11C);
			if (stateMask & kNisHidden)
			{
				out.hidden      = (state & kNisHidden) != 0;
				out.hiddenValid = true;
			}
		}
		out.version = tray_wire_detail::ReadU32(nid, 0x320);
	}
	if (size >= kWireNotifyIconV3Size && (out.flags & kNifGuid))
	{
		memcpy(&out.key.guid, nid + 0x3A8, sizeof(GUID));
		static constexpr GUID zero{};
		out.key.hasGuid = memcmp(&out.key.guid, &zero, sizeof(GUID)) != 0;
	}
	return true;
}

export struct ParsedIconRectQuery
{
	std::uint32_t message{0}; // 1 = corner query, 2 = size query
	TrayIconKey   key{};
	bool          wantsSize{false};
};

// Parses one dwData == 3 payload (40 bytes on the wire).
export inline bool ParseIconRectCopyData(
	const void *         data,
	size_t               len,
	ParsedIconRectQuery &out)
{
	if (!data || len < 40) return false;
	const auto *bytes = static_cast<const unsigned char *>(data);
	if (tray_wire_detail::ReadU32(bytes, 0) != kNotifyIconSignature) return false;

	out            = {};
	out.message    = tray_wire_detail::ReadU32(bytes, 4);
	out.key.hwnd32 = tray_wire_detail::ReadU32(bytes, 0x10);
	out.key.uid    = tray_wire_detail::ReadU32(bytes, 0x14);
	memcpy(&out.key.guid, bytes + 0x18, sizeof(GUID));
	static constexpr GUID zero{};
	out.key.hasGuid = memcmp(&out.key.guid, &zero, sizeof(GUID)) != 0;
	out.wantsSize   = out.message == 2;
	return true;
}

// Packs the host's reply to one icon-rect query: corner+size semantics as
// proven on Build 26300.9974 — message 1 answers MAKELONG(left, top),
// message 2 answers MAKELONG(width, height). shell32 truncates each axis to
// int16 and sign-extends it back, so legitimate negative multi-monitor
// coordinates survive; anything beyond the int16 range would corrupt the
// caller's rect and is refused with 0 (Explorer never answers with garbage
// either — offscreen overflow icons are queried at the chevron instead).
export inline LRESULT PackIconRectReply(int message, const RECT &rcPx)
{
	const long first  = message == 2 ? (rcPx.right - rcPx.left) : rcPx.left;
	const long second = message == 2 ? (rcPx.bottom - rcPx.top) : rcPx.top;
	if (first < -32768 || first > 32767 || second < -32768 || second > 32767)
		return 0;
	const auto lo = static_cast<WORD>(static_cast<short>(first));
	const auto hi = static_cast<WORD>(static_cast<short>(second));
	return static_cast<LRESULT>(static_cast<LONG_PTR>(static_cast<LONG>(
		MAKELONG(lo, hi))));
}

export struct ParsedAppBarCopyData
{
	std::uint32_t dwMessage{0};
	HWND          hwnd{nullptr};
	std::uint32_t callbackMsg{0};
	std::uint32_t edge{0};
	RECT          rc{};
	LONG_PTR      lParam{0};
	HANDLE        hShared{nullptr};
	std::uint32_t sourcePid{0};
	bool          vistaLayout{false}; // 32-bit-handle variant (cbData < 0x40)
};

// Parses one dwData == 0 payload. Handles both the modern 0x40 shape
// (probe-verified on 26300) and the legacy Vista 0x38 shape with a 32-bit
// shared-memory handle.
export inline bool ParseAppBarCopyData(
	const void *          data,
	size_t                len,
	ParsedAppBarCopyData &out)
{
	if (!data || len < 0x34) return false;
	const auto *bytes = static_cast<const unsigned char *>(data);

	out             = {};
	out.hwnd        = SignExtendHandle32(tray_wire_detail::ReadU32(bytes, 4));
	out.callbackMsg = tray_wire_detail::ReadU32(bytes, 8);
	out.edge        = tray_wire_detail::ReadU32(bytes, 0x0C);
	memcpy(&out.rc, bytes + 0x10, sizeof(RECT));
	LONG_PTR lp = 0;
	memcpy(&lp, bytes + 0x20, sizeof(LONG_PTR));
	out.lParam    = lp;
	out.dwMessage = tray_wire_detail::ReadU32(bytes, 0x28);

	if (len >= 0x40)
	{
		HANDLE shared = nullptr;
		memcpy(&shared, bytes + 0x30, sizeof(HANDLE));
		out.hShared   = shared;
		out.sourcePid = tray_wire_detail::ReadU32(bytes, 0x38);
	}
	else
	{
		out.vistaLayout = true;
		out.hShared     = reinterpret_cast<HANDLE>(static_cast<intptr_t>(
			static_cast<std::int32_t>(tray_wire_detail::ReadU32(bytes, 0x2C))));
		out.sourcePid = tray_wire_detail::ReadU32(bytes, 0x30);
	}
	return true;
}

// ABM_* ids the host answers (shellapi.h values).
export inline constexpr std::uint32_t kAbmNew              = 0;
export inline constexpr std::uint32_t kAbmRemove           = 1;
export inline constexpr std::uint32_t kAbmQueryPos         = 2;
export inline constexpr std::uint32_t kAbmSetPos           = 3;
export inline constexpr std::uint32_t kAbmGetState         = 4;
export inline constexpr std::uint32_t kAbmGetTaskbarPos    = 5;
export inline constexpr std::uint32_t kAbmActivate         = 6;
export inline constexpr std::uint32_t kAbmGetAutoHideBar   = 7;
export inline constexpr std::uint32_t kAbmSetState         = 10;
export inline constexpr std::uint32_t kAbmWindowPosChanged = 9;

// Writes the ABM_GETTASKBARPOS reply into the caller's shared-memory blob
// (APPBARDATA3264 layout: uEdge@+0x0C, rc@+0x10). The blob must already be
// locked by the caller (SHLockShared).
export inline void WriteTaskbarPosToSharedMemory(
	void *      sharedBlob,
	unsigned    edge,
	const RECT &rcPx)
{
	if (!sharedBlob) return;
	auto *              bytes  = static_cast<unsigned char *>(sharedBlob);
	const std::uint32_t edge32 = edge;
	memcpy(bytes + 0x0C, &edge32, sizeof(edge32));
	memcpy(bytes + 0x10, &rcPx, sizeof(RECT));
}

// ---------------------------------------------------------------------------
// Mouse forwarding. Semantics verified against NeoShell's Ghidra-read of
// explorer.exe 26200 + the 25H2 Taskbar.dll:
//   version < 4:  wParam = uID, lParam = mouse message.
//   version >= 4: wParam = MAKEWPARAM(int16 x, int16 y) anchor point,
//                 lParam = MAKELPARAM(message, LOWORD uID).
// Since version 3 a completed left click also carries NIN_SELECT and a right
// click WM_CONTEXTMENU — the messages apps actually act on. A double click
// is the physical second click of the pair: DBLCLK then the trailing UP.
// ---------------------------------------------------------------------------

export enum class TrayMouseEvent
{
	LeftClick,
	DoubleClick,
	RightClick,
	MiddleClick,
	HoverMove,
};

export struct TrayCallbackMsg
{
	WPARAM wParam{0};
	LPARAM lParam{0};
};

export inline constexpr std::uint32_t kWinMouseMove     = 0x0200;
export inline constexpr std::uint32_t kWinLButtonDown   = 0x0201;
export inline constexpr std::uint32_t kWinLButtonUp     = 0x0202;
export inline constexpr std::uint32_t kWinLButtonDblClk = 0x0203;
export inline constexpr std::uint32_t kWinRButtonDown   = 0x0204;
export inline constexpr std::uint32_t kWinRButtonUp     = 0x0205;
export inline constexpr std::uint32_t kWinMButtonDown   = 0x0207;
export inline constexpr std::uint32_t kWinMButtonUp     = 0x0208;
export inline constexpr std::uint32_t kWinContextMenu   = 0x007B;
export inline constexpr std::uint32_t kNinSelect        = 0x0400;
export inline constexpr std::uint32_t kNinPopupOpen     = 0x0406;
export inline constexpr std::uint32_t kNinPopupClose    = 0x0407;

export inline std::vector<TrayCallbackMsg> BuildTrayMouseCallbacks(
	std::uint32_t  uid,
	std::uint32_t  version,
	TrayMouseEvent ev,
	POINT          screenPtPx)
{
	std::vector<std::uint32_t> messages;
	const bool                 v3plus = version >= 3;
	switch (ev)
	{
		case TrayMouseEvent::LeftClick:
			messages.push_back(kWinLButtonDown);
			messages.push_back(kWinLButtonUp);
			if (v3plus) messages.push_back(kNinSelect);
			break;
		case TrayMouseEvent::DoubleClick:
			messages.push_back(kWinLButtonDblClk);
			messages.push_back(kWinLButtonUp);
			if (v3plus) messages.push_back(kNinSelect);
			break;
		case TrayMouseEvent::RightClick:
			messages.push_back(kWinRButtonDown);
			messages.push_back(kWinRButtonUp);
			if (v3plus) messages.push_back(kWinContextMenu);
			break;
		case TrayMouseEvent::MiddleClick:
			messages.push_back(kWinMButtonDown);
			messages.push_back(kWinMButtonUp);
			break;
		case TrayMouseEvent::HoverMove:
			messages.push_back(kWinMouseMove);
			break;
	}

	std::vector<TrayCallbackMsg> out;
	out.reserve(messages.size());
	for (const std::uint32_t msg: messages)
	{
		TrayCallbackMsg m{};
		if (version >= kNotifyIconVersion4)
		{
			m.wParam = static_cast<WPARAM>(MAKEWPARAM(
				static_cast<WORD>(static_cast<short>(screenPtPx.x)),
				static_cast<WORD>(static_cast<short>(screenPtPx.y))));
			m.lParam = static_cast<LPARAM>(static_cast<LONG_PTR>(static_cast<LONG>(
				MAKELPARAM(static_cast<WORD>(msg), static_cast<WORD>(uid & 0xFFFF)))));
		}
		else
		{
			m.wParam = static_cast<WPARAM>(uid);
			m.lParam = static_cast<LPARAM>(static_cast<LONG_PTR>(static_cast<LONG>(msg)));
		}
		out.push_back(m);
	}
	return out;
}

// CPU-owned copy of one tray icon: the source HICON is rasterized at
// registration time so the owning app may destroy it freely afterwards.
// Every window that draws the icon uploads its own device bitmap from these
// pixels (keyed by iconGen so a replaced icon re-uploads exactly once).
export struct TrayIconSnapshot
{
	TrayIconKey               key{};
	std::wstring              tip;
	bool                      hidden{false};
	std::uint32_t             callbackMsg{0};
	std::uint32_t             version{0};
	std::uint32_t             iconWidth{0};
	std::uint32_t             iconHeight{0};
	std::uint64_t             iconGen{0};
	std::vector<std::uint8_t> bgraPixels; // 32bpp PBGRA, iconWidth*iconHeight*4
};

// ---------------------------------------------------------------------------
// Panel tray-strip layout (DIP space). The strip hugs the left edge of the
// search pill; inline icons right-align inside [minLeftDip, maxRightDip] and
// the overflow chevron — when any icon spills — sits at the strip's LEFT end
// (nearest the clock), exactly where Windows puts it next to the taskbar
// centre. Width starvation degrades deterministically: icons drop first, the
// chevron last, and below 24 DIP of room nothing draws at all so the strip
// can never overlap the centred clock pill.
// ---------------------------------------------------------------------------

export struct TrayStripLayout
{
	std::vector<Rect> inlineIconRects; // left-to-right, right-aligned as a group
	Rect              overflowPill{};
	bool              hasOverflow{false};
	size_t            inlineCount{0};
};

export inline constexpr float kTrayIconPillDip = 24.f;
export inline constexpr float kTrayIconGapDip  = 2.f;

export inline TrayStripLayout ComputeTrayStripLayout(
	float  minLeftDip,
	float  maxRightDip,
	float  rowYDip,
	float  rowHDip,
	size_t visibleIconCount,
	size_t maxInline = 4)
{
	TrayStripLayout L{};
	const float     available = maxRightDip - minLeftDip;
	const float     slot      = kTrayIconPillDip + kTrayIconGapDip; // 26

	if (visibleIconCount == 0 || available < kTrayIconPillDip)
		return L; // nothing fits — the strip vanishes instead of overlapping the clock

	// Without a chevron every slot is icon+gap; the trailing gap is free.
	const size_t fitNoChevron = static_cast<size_t>((std::max)(
		0.f,
		(available + kTrayIconGapDip) / slot));
	if (visibleIconCount <= (std::min)(maxInline, fitNoChevron))
	{
		L.inlineCount = visibleIconCount;
		L.hasOverflow = false;
	}
	else
	{
		// The chevron consumes one slot of its own; even zero inline icons is
		// a legal answer (chevron-only strip) as long as its 24 DIP fit.
		const size_t fitWithChevron = static_cast<size_t>((std::max)(
			0.f,
			(available - kTrayIconPillDip + kTrayIconGapDip) / slot));
		L.inlineCount = (std::min)(
			visibleIconCount,
			(std::min)(maxInline, fitWithChevron));
		// At least one icon must hide for the chevron to mean anything.
		L.hasOverflow = L.inlineCount < visibleIconCount;
	}

	// Geometry: right-aligned group; chevron at the left end when present.
	// The trailing gap after the rightmost icon is free: the caller hands us
	// maxRightDip already inset by the wanted distance to the search pill.
	size_t slots = L.inlineCount + (L.hasOverflow ? 1 : 0);
	if (slots == 0) return L;
	const float width = slots * kTrayIconPillDip + (slots - 1) * kTrayIconGapDip;
	float       x     = (std::max)(minLeftDip, maxRightDip - width);
	if (L.hasOverflow)
	{
		L.overflowPill = Rect{x, rowYDip, kTrayIconPillDip, rowHDip};
		x              += kTrayIconPillDip + kTrayIconGapDip;
	}
	L.inlineIconRects.reserve(L.inlineCount);
	for (size_t i = 0; i < L.inlineCount; ++i)
	{
		L.inlineIconRects.push_back(Rect{x, rowYDip, kTrayIconPillDip, rowHDip});
		x += kTrayIconPillDip + kTrayIconGapDip;
	}
	return L;
}

// GNOME 48 overflow popover: a dark card of 36×36 DIP tiles, 4 per row at
// most, 4 DIP gaps inside a 10 DIP padding ring.
export struct TrayOverflowLayout
{
	Rect              card;
	std::vector<Rect> tileRects;
};

export inline constexpr float  kTrayOverflowTileDip    = 36.f;
export inline constexpr float  kTrayOverflowGapDip     = 4.f;
export inline constexpr float  kTrayOverflowPaddingDip = 10.f;
export inline constexpr size_t kTrayOverflowMaxCols    = 4;

export inline TrayOverflowLayout ComputeTrayOverflowLayout(size_t overflowCount)
{
	TrayOverflowLayout L{};
	const size_t       count = (std::max)(size_t{1}, overflowCount);
	const size_t       cols  = (std::min)(kTrayOverflowMaxCols, count);
	const size_t       rows  = (count + cols - 1) / cols;

	const float contentW = cols * kTrayOverflowTileDip + (cols - 1) * kTrayOverflowGapDip;
	const float contentH = rows * kTrayOverflowTileDip + (rows - 1) * kTrayOverflowGapDip;
	L.card               = Rect{
		0.f,
		0.f,
		contentW + 2.f * kTrayOverflowPaddingDip,
		contentH + 2.f * kTrayOverflowPaddingDip
	};

	L.tileRects.reserve(count);
	for (size_t i = 0; i < count; ++i)
	{
		const size_t col = i % cols;
		const size_t row = i / cols;
		L.tileRects.push_back(
			Rect{
				kTrayOverflowPaddingDip + col * (kTrayOverflowTileDip +
					kTrayOverflowGapDip),
				kTrayOverflowPaddingDip + row * (kTrayOverflowTileDip +
					kTrayOverflowGapDip),
				kTrayOverflowTileDip,
				kTrayOverflowTileDip
			});
	}
	return L;
}
