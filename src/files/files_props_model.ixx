module;
#include <algorithm>
#include <array>
#include <cstdint>
#include <cwctype>
#include <string>
#include <string_view>
#include <vector>

export module files.props_model;
import shell.layout;
import files.model;

// ---------------------------------------------------------------------------
// files.props_model — pure state, NTFS bit contracts, layout geometry and
// hit-testing for the M5 Alt+Enter Properties window. Zero GPU, zero disk
// I/O: every function is container/string math over injected inputs so
// UnderwayTests pins every behaviour offline. files.props_wnd owns HWNDs and
// workers; files.props_ui paints exactly what ComputePropsLayout measures.
//
// Locked copy rule (M5 plan): zero U+00B7 interpuncts anywhere — subtitles
// and permission summaries always separate with ", ".
// ---------------------------------------------------------------------------

export enum class PropsPage : uint8_t { General, Access, AddPrincipal };

export enum class AddPrincipalMode : uint8_t { AddAccess, ChangeOwner };

export enum class TriPerm : uint8_t { Unset = 0, Allow = 1, Deny = 2 };

// Order matches the 2×3 permission grid: row 1 Full control | Modify,
// row 2 Read & execute | List folder contents, row 3 Read | Write.
export enum AclRight : size_t
{
	kAclFullControl = 0,
	kAclModify,
	kAclReadExecute,
	kAclListFolder,
	kAclRead,
	kAclWrite,
	kAclRightCount = 6,
};

export inline constexpr std::array<std::wstring_view, kAclRightCount> kAclRightNames = {
	L"Full control",
	L"Modify",
	L"Read & execute",
	L"List folder contents",
	L"Read",
	L"Write",
};

export enum class AclScope : uint8_t
{
	ThisAndSubfoldersAndFiles = 0,
	ThisAndSubfolders,
	ThisAndFiles,
	ThisOnly,
	SubfoldersAndFilesOnly,
};

export inline constexpr std::array<std::wstring_view, 5> kAclScopeNames = {
	L"This folder, subfolders & files",
	L"This folder & subfolders",
	L"This folder & files",
	L"This folder only",
	L"Subfolders & files only",
};

export struct PrincipalAccessRow
{
	std::wstring                        sidString;
	std::wstring                        displayName;
	std::wstring                        domain; // empty for well-known/unresolvable SIDs
	bool                                isGroup{false};
	std::array<TriPerm, kAclRightCount> rights{};
	// Per right: the effective Allow comes (at least partly) from an
	// inherited ACE. Inherited Deny folds straight into `rights` — the
	// tri-state surface never distinguishes a deny bit's origin.
	std::array<bool, kAclRightCount>    inheritedAllow{};
	AclScope                            scope{AclScope::ThisAndSubfoldersAndFiles};
	bool                                expanded{false};
};

export struct PrincipalCandidate
{
	std::wstring sidString;
	std::wstring name;
	std::wstring domain;
	std::wstring subtitle; // e.g. L"BUILTIN\\Administrators", L"Well-known group"
	bool         isGroup{false};
	bool         selected{false};
	bool         isDomainResult{false}; // resolved by the async lookup worker
};

export enum class Sha256State : uint8_t { Idle, Computing, Ready, Error };

export enum class InitialPerm : int
{
	ReadExecute = 0,
	ReadOnly,
	Modify,
	FullControl,
};

export inline constexpr std::array<std::wstring_view, 4> kInitialPermNames = {
	L"Read & execute",
	L"Read only",
	L"Modify",
	L"Full control",
};

// Rights seed applied to every principal batch-added through AddPrincipal.
export inline std::array<TriPerm, kAclRightCount> InitialPermRights(InitialPerm perm)
{
	std::array<TriPerm, kAclRightCount> r{};
	switch (perm)
	{
		case InitialPerm::ReadOnly:
			r[kAclReadExecute] = TriPerm::Allow;
			r[kAclListFolder] = TriPerm::Allow;
			r[kAclRead]       = TriPerm::Allow;
			break;
		case InitialPerm::Modify:
			r[kAclModify] = TriPerm::Allow;
			r[kAclReadExecute] = TriPerm::Allow;
			r[kAclListFolder]  = TriPerm::Allow;
			r[kAclRead]        = TriPerm::Allow;
			r[kAclWrite]       = TriPerm::Allow;
			break;
		case InitialPerm::FullControl:
			r.fill(TriPerm::Allow);
			break;
		case InitialPerm::ReadExecute:
		default:
			r[kAclReadExecute] = TriPerm::Allow;
			r[kAclListFolder] = TriPerm::Allow;
			r[kAclRead]       = TriPerm::Allow;
			break;
	}
	return r;
}

export struct PropertiesModel
{
	std::vector<std::wstring> targetPaths;
	bool                      isMulti{false};
	bool                      isSingleFile{false}; // exactly one regular file target
	bool                      isDirectory{false};  // single directory target

	// Hero + General metadata (window layer fills; displayName only singles).
	std::wstring displayName;
	std::wstring parentPath;
	uint64_t     mtimeUtc{0}; // FILETIME bit pattern, 0 = unknown
	uint64_t     ctimeUtc{0};

	// Attributes aggregated across every target: `readOnly`/`hidden` are the
	// applied value; `mixedX` marks a disagreeing selection (starts OFF and
	// the first toggle writes the bit to ALL targets).
	bool readOnly{false},      hidden{false};
	bool mixedReadOnly{false}, mixedHidden{false};

	// Size scan projection (progressive while scanning).
	uint64_t logicalBytes{0}, onDiskBytes{0};
	uint64_t fileCount{0},    folderCount{0};
	bool     sizeScanning{false};
	bool     sizeScanDone{false};
	bool     sizeScanUsedMft{false};

	// Single-file digest row.
	Sha256State  sha256State{Sha256State::Idle};
	std::wstring sha256Hex;               // full lowercase 64-char digest when Ready
	float        sha256Progress{0.f};     // 0..1 while Computing
	bool         sha256JustCopied{false}; // brief ✓ feedback after Copy

	// Access page state.
	std::wstring                    ownerSid;
	std::wstring                    ownerName; // display text, e.g. L"SYSTEM"
	bool                            replaceOwnerOnSubcontainers{false};
	bool                            inheritFromParent{true};
	std::vector<PrincipalAccessRow> principals;
	size_t                          undoDepth{0};
	bool                            lockoutConfirmPending{false};
	bool                            aclBusy{false};
	bool                            aclLoaded{false};
	std::wstring                    aclErrorText; // empty when healthy

	// AddPrincipal subpage state.
	AddPrincipalMode                addMode{AddPrincipalMode::AddAccess};
	std::wstring                    addQuery;
	std::vector<PrincipalCandidate> candidates;
	std::vector<size_t>             filteredCandidates; // indices into `candidates`
	InitialPerm                     initialPerm{InitialPerm::ReadExecute};
	bool                            principalLookupBusy{false};

	// Current-user identity for the self-lockout guard (window layer fills).
	std::wstring              selfSid;
	std::vector<std::wstring> selfGroupSids;
};

// --- NTFS access-mask bit contracts ------------------------------------------
//
// The six rights are exact masks over the FILE_* specific-access bits:
//   Full control          FILE_ALL_ACCESS                       0x1F01FF
//   Modify                FC minus WRITE_DAC/WRITE_OWNER/       0x1301BF
//                         DELETE_CHILD (keeps DELETE)
//   Read & execute        FILE_GENERIC_READ | FILE_GENERIC_EXECUTE 0x1200A9
//   List folder contents  same bits as R&E — Windows distinguishes
//                         them by ACE inheritance scope, never by bits
//   Read                  FILE_GENERIC_READ                     0x120089
//   Write                 FILE_GENERIC_WRITE                    0x120116
// Note the write generic mapping includes read attributes/EAs; overlap with
// the read mask is intentional and matches how Windows composes them.

export inline constexpr uint32_t kBitsFullControl = 0x001F01FFu;
export inline constexpr uint32_t kBitsModify      = 0x001301BFu;
export inline constexpr uint32_t kBitsReadExecute = 0x001200A9u;
export inline constexpr uint32_t kBitsListFolder  = 0x001200A9u;
export inline constexpr uint32_t kBitsRead        = 0x00120089u;
export inline constexpr uint32_t kBitsWrite       = 0x00120116u;

export inline constexpr std::array<uint32_t, kAclRightCount> kAclRightBits = {
	kBitsFullControl,
	kBitsModify,
	kBitsReadExecute,
	kBitsListFolder,
	kBitsRead,
	kBitsWrite,
};

inline bool MaskCovers(uint32_t mask, uint32_t bits)
{
	return (mask & bits) == bits;
}

// Collapse an ACE pair into the tri-state surface. Deny wins over Allow —
// mirroring NTFS effective-access precedence. `isDirectory` is part of the
// contract even though the bit sets are scope-independent today.
export inline std::array<TriPerm, kAclRightCount> DecodeAccessMasks(
	uint32_t allowMask,
	uint32_t denyMask,
	bool     isDirectory)
{
	(void) isDirectory;
	std::array<TriPerm, kAclRightCount> out{};
	for (size_t i = 0; i < kAclRightCount; ++i)
	{
		const uint32_t bits = kAclRightBits[i];
		if (MaskCovers(denyMask, bits)) out[i] = TriPerm::Deny;
		else if (MaskCovers(allowMask, bits)) out[i] = TriPerm::Allow;
	}
	return out;
}

// Inverse projection: explicit allow/deny bit union. Rights whose state is
// Unset contribute nothing; narrower subsets of an allowed wider right are
// naturally covered twice, which is harmless for a bitmask.
export inline std::pair<uint32_t, uint32_t> EncodeTriPermToMasks(
	const std::array<TriPerm, kAclRightCount> &rights,
	bool                                       isDirectory)
{
	(void) isDirectory;
	uint32_t allow = 0, deny = 0;
	for (size_t i = 0; i < kAclRightCount; ++i)
	{
		if (rights[i] == TriPerm::Allow) allow |= kAclRightBits[i];
		else if (rights[i] == TriPerm::Deny) deny |= kAclRightBits[i];
	}
	return {allow, deny};
}

// Apply one segment click and re-normalize the coherence implications:
//   Full control = Allow  forces every right Allow;  = Deny forces all Deny.
//   Modify = Allow        forces R&E/List/Read/Write Allow.
//   Any right dropping out of Allow drops Full control / Modify out of Allow.
// Clicking the ACTIVE segment unsets the right (caller passes the target).
export inline void ApplyTriPermToggle(
	std::array<TriPerm, kAclRightCount> &rights,
	AclRight                             idx,
	TriPerm                              target)
{
	rights[idx] = target;

	if (idx == kAclFullControl && target == TriPerm::Allow)
		rights.fill(TriPerm::Allow);
	else if (idx == kAclFullControl && target == TriPerm::Deny)
		rights.fill(TriPerm::Deny);
	else if (idx == kAclModify && target == TriPerm::Allow)
	{
		rights[kAclReadExecute] = TriPerm::Allow;
		rights[kAclListFolder]  = TriPerm::Allow;
		rights[kAclRead]        = TriPerm::Allow;
		rights[kAclWrite]       = TriPerm::Allow;
	}

	// Downward-only coherence — the native security editor's exact rule:
	// breaking an implied right degrades the aggregate to Unset, but
	// re-allowing the last missing leaf NEVER lights it back up. An upward
	// projection is impossible in principle: Full control and Modify share
	// the same leaf family in this surface (their real difference lives in
	// metadata bits no row exposes), so any upward rule would collapse the
	// two into one indistinguishable state.
	//   FC=Allow     survives only while every other right is Allow.
	//   FC=Deny      survives only while every other right is Deny
	//                (a true total lockout — anything less is a mixed surface).
	//   Modify=Allow survives only while its four leaves are all Allow;
	//   Modify=Deny  symmetrically requires all four Deny.
	{
		bool allAllow = true, allDeny = true;
		for (size_t i = 1; i < kAclRightCount; ++i)
		{
			if (rights[i] != TriPerm::Allow) allAllow = false;
			if (rights[i] != TriPerm::Deny) allDeny = false;
		}
		if (rights[kAclFullControl] == TriPerm::Allow && !allAllow)
			rights[kAclFullControl] = TriPerm::Unset;
		if (rights[kAclFullControl] == TriPerm::Deny && !allDeny)
			rights[kAclFullControl] = TriPerm::Unset;
	}
	{
		bool familyAllow = true, familyDeny = true;
		for (AclRight leaf: {kAclReadExecute, kAclListFolder, kAclRead, kAclWrite})
		{
			if (rights[leaf] != TriPerm::Allow) familyAllow = false;
			if (rights[leaf] != TriPerm::Deny) familyDeny = false;
		}
		if (rights[kAclModify] == TriPerm::Allow && !familyAllow)
			rights[kAclModify] = TriPerm::Unset;
		if (rights[kAclModify] == TriPerm::Deny && !familyDeny)
			rights[kAclModify] = TriPerm::Unset;
	}
}

// Compact comma-separated summary — the expander row's right-hand label.
// Canonical order: Full control, Modify, Read, List, Read & execute, Deny…
// "Read & execute" merges into "Read" whenever both share a state (the
// execute bit rides along with the read family in the compact phrasing).
// Zero U+00B7 anywhere; empty surface reads "No access".
export inline std::wstring SummarizePrincipalRights(const PrincipalAccessRow &row)
{
	if (row.rights[kAclFullControl] == TriPerm::Allow)
		return L"Full control";

	struct Part
	{
		std::wstring_view name;
		TriPerm           state;
	};
	std::vector<Part> parts;
	auto              push = [&](AclRight idx)
	{
		const TriPerm st = row.rights[idx];
		if (st == TriPerm::Unset) return;
		// Read absorbs Read & execute at equal state.
		if (idx == kAclReadExecute && row.rights[kAclRead] == st) return;
		std::wstring_view name = kAclRightNames[idx];
		if (idx == kAclListFolder) name = L"List";
		if (idx == kAclReadExecute) name = L"Read & execute";
		parts.push_back({name, st});
	};
	push(kAclModify);
	// An allowed Modify already narrates its whole leaf family — echoing
	// "Modify, Read, List, Write" reads as redundant noise. The leaves only
	// surface when Modify itself is not the covering grant (partial grants
	// and deny compositions spell out per-leaf).
	if (row.rights[kAclModify] != TriPerm::Allow)
	{
		push(kAclRead);
		push(kAclListFolder);
		push(kAclReadExecute);
		push(kAclWrite);
	}

	if (parts.empty()) return L"No access";
	std::wstring out;
	for (size_t i = 0; i < parts.size(); ++i)
	{
		if (i) out += L", ";
		if (parts[i].state == TriPerm::Deny) out += L"Deny ";
		out += parts[i].name;
	}
	return out;
}

// --- formatting helpers --------------------------------------------------------

namespace props_detail
{
	inline std::wstring Thousands(uint64_t value)
	{
		std::wstring digits = std::to_wstring(value);
		for (ptrdiff_t i = static_cast<ptrdiff_t>(digits.size()) - 3; i > 0; i -= 3)
			digits.insert(static_cast<size_t>(i), 1, L',');
		return digits;
	}
}

// Hero subtitle: aggregated counts, singular/plural aware, zero interpuncts.
// multiCount >= 2 yields the compact "N items selected" form; a single file
// carries no count subtitle at all.
export inline std::wstring FormatPropsItemSubtitle(
	uint64_t files,
	uint64_t folders,
	bool     isDir,
	bool     scanning,
	size_t   multiCount)
{
	if (multiCount >= 2)
		return props_detail::Thousands(multiCount) + L" items selected";
	if (!isDir)
		return {};
	std::wstring out = props_detail::Thousands(files) + (
		files == 1 ? L" file" : L" files");
	out += L", ";
	out += props_detail::Thousands(folders) + (folders == 1 ? L" folder" : L" folders");
	if (scanning) out += L"…";
	return out;
}

// Compact digest for the SHA-256 row: first 8 + ellipsis + last 8.
// The copy button always copies the full 64-char hex digest.
export inline std::wstring FormatShortSha256(std::wstring_view fullHex)
{
	if (fullHex.size() <= 19) return std::wstring(fullHex);
	std::wstring out(fullHex.substr(0, 8));
	out += L"…";
	out += fullHex.substr(fullHex.size() - 8);
	return out;
}

// --- self-lockout guard ---------------------------------------------------------

inline bool SidEqualsNoCase(std::wstring_view a, std::wstring_view b)
{
	if (a.size() != b.size()) return false;
	for (size_t i = 0; i < a.size(); ++i)
		if (std::towlower(a[i]) != std::towlower(b[i])) return false;
	return true;
}

// True when the pending edit would strip the current user (or every group
// they belong to) of ALL access: either an explicit Deny lands on the user
// themselves, or — with inheritance already off — no remaining row grants
// the user or any of their groups anything at all. Owner rights never save
// anyone here: WriteOwner without read access is exactly the lockout trap
// this guard exists for.
export inline bool WouldSelfLockout(
	const std::wstring &                   selfSid,
	const std::vector<std::wstring> &      selfGroupSids,
	const std::vector<PrincipalAccessRow> &rows,
	bool                                   inheritFromParent)
{
	if (selfSid.empty()) return false;
	auto isSelf = [&](std::wstring_view sid)
	{
		return SidEqualsNoCase(sid, selfSid);
	};
	auto isSelfGroup = [&](std::wstring_view sid)
	{
		for (const auto &g: selfGroupSids)
			if (SidEqualsNoCase(sid, g)) return true;
		return false;
	};

	bool anyAllowForSelf = false;
	for (const auto &row: rows)
	{
		const bool mine = isSelf(row.sidString) || isSelfGroup(row.sidString);
		if (!mine) continue;
		for (size_t i = 0; i < kAclRightCount; ++i)
		{
			// A deny pinned on the USER'S OWN SID is fatal no matter what
			// the groups still allow — NTFS evaluates user denials first.
			if (row.rights[i] == TriPerm::Deny && isSelf(row.sidString))
				return true;
			if (row.rights[i] == TriPerm::Allow)
				anyAllowForSelf = true;
		}
	}
	if (!anyAllowForSelf && !inheritFromParent) return true;
	return false;
}

// --- principal filtering ---------------------------------------------------------

inline bool StartsWithNoCase(std::wstring_view text, std::wstring_view prefix)
{
	if (prefix.size() > text.size()) return false;
	for (size_t i = 0; i < prefix.size(); ++i)
		if (std::towlower(text[i]) != std::towlower(prefix[i])) return false;
	return true;
}

inline bool ContainsNoCase(std::wstring_view text, std::wstring_view needle)
{
	if (needle.empty()) return true;
	if (needle.size() > text.size()) return false;
	for (size_t start = 0; start + needle.size() <= text.size(); ++start)
	{
		bool match = true;
		for (size_t i = 0; i < needle.size(); ++i)
			if (std::towlower(text[start + i]) != std::towlower(needle[i]))
			{
				match = false;
				break;
			}
		if (match) return true;
	}
	return false;
}

// Case-insensitive filter over name and subtitle with prefix-first ranking:
// group 0 = name-prefix hits, group 1 = any other substring hit. Existing
// principals (excludeSids) never appear. Returns indices into `all`,
// stable within each group.
export inline std::vector<size_t> FilterPrincipalCandidates(
	const std::vector<PrincipalCandidate> &all,
	std::wstring_view                      query,
	const std::vector<std::wstring> &      excludeSids)
{
	std::vector<size_t> prefix, substring;
	for (size_t i = 0; i < all.size(); ++i)
	{
		const PrincipalCandidate &c        = all[i];
		bool                      excluded = false;
		for (const auto &sid: excludeSids)
			if (!c.sidString.empty() && SidEqualsNoCase(c.sidString, sid))
			{
				excluded = true;
				break;
			}
		if (excluded) continue;

		if (query.empty())
		{
			prefix.push_back(i);
			continue;
		}
		if (StartsWithNoCase(c.name, query))
			prefix.push_back(i);
		else if (ContainsNoCase(c.name, query) || ContainsNoCase(c.subtitle, query) ||
			StartsWithNoCase(c.subtitle, query))
			substring.push_back(i);
	}
	prefix.insert(prefix.end(), substring.begin(), substring.end());
	return prefix;
}

// --- layout & hit-testing ---------------------------------------------------------
//
// Geometry is measured in window-local DIPs straight off the two locked M5
// SVG specs (448×512 client, 46px CSD header). Page content scrolls inside a
// viewport below the header; the footer strip on Access is pinned.

export inline constexpr float kPropsWinW    = 448.f;
export inline constexpr float kPropsWinH    = 512.f;
export inline constexpr float kPropsHeaderH = 46.f;

namespace props_geom
{
	inline constexpr float kPadX        = 20.f;  // boxed-list margin
	inline constexpr float kListW       = 408.f; // 448 - 2*20
	inline constexpr float kTextInsetX  = 16.f;  // label inset inside a list
	inline constexpr float kValueInsetX = 12.f;  // value right inset

	// General page rows
	inline constexpr float kRowH       = 38.f;
	inline constexpr float kActionRowH = 44.f;

	// Access page rows
	inline constexpr float kAclRowH            = 36.f;
	inline constexpr float kAclExpandedHeaderH = 34.f;
	inline constexpr float kAclGridPitch       = 36.f; // 28px cell + 8px gap
	inline constexpr float kAclCellW           = 182.f;
	inline constexpr float kAclCellH           = 28.f;
	inline constexpr float kAclCellGapX        = 12.f;
	inline constexpr float kAclAppliesH        = 40.f;
	inline constexpr float kAclPillW           = 60.f;
	inline constexpr float kAclPillH           = 20.f;
	inline constexpr float kAclSegW            = 20.f;
}

export inline float PropsExpandedRowHeight(bool isDirectory)
{
	// Directories: 34px header + 3×36px grid rows + 32px applies-to strip = 174
	// (measured off the locked spec). Files drop both the meaningless
	// "List folder contents" cell AND the applies-to strip — ACE scopes are
	// a directory concept — leaving 34 + 2×36 + 12 trailing pad = 118.
	return isDirectory ? 174.f : 118.f;
}

export struct PropsTriCellLayout
{
	Rect cell;
	Rect pill;
	Rect seg[3]; // 0 deny, 1 neutral, 2 allow — in pill order
};

export struct PropsPrincipalRowLayout
{
	int                index{-1}; // row index inside PropertiesModel::principals
	Rect               header;    // clickable expander header
	Rect               chevron;
	Rect               expandedBox; // h == 0 when collapsed
	PropsTriCellLayout cells[kAclRightCount];
	bool               cellVisible[kAclRightCount]{};
	Rect               appliesCombo; // inside expandedBox, h == 0 for files
};

export struct PropsLayout
{
	// Header
	Rect closeBtn;
	Rect switcher; // h == 0 on multi-selection (no Access page)
	Rect segGeneral, segAccess;

	// Shared scroll viewport below the header (y = 46 .. 512 or .. 478 on Access)
	Rect viewport;
	Rect footerBand; // Access only: pinned strip above the bottom edge

	// General page
	Rect  heroIcon,      heroTitle, heroSubtitle;
	Rect  rowParent,     parentCopyBtn;
	Rect  rowSize,       rowOnDisk, rowModified, rowCreated;
	Rect  rowSha256,     sha256Action; // Calculate pill / Copy icon seat
	Rect  rowAttributes, readOnlySwitch, hiddenSwitch;
	Rect  rowOwner;       // General-owner echo (single targets)
	Rect  rowPermissions; // "Permissions >" link row (singles only)
	float generalContentH{0.f};

	// Access page
	Rect                                 ownerRow,        takeBtn, changeBtn;
	Rect                                 replaceOwnerRow, replaceOwnerSwitch;
	Rect                                 inheritRow,      inheritSwitch;
	Rect                                 principalsBox,   principalsClip;
	std::vector<PropsPrincipalRowLayout> principalRows;
	Rect                                 addRow;
	Rect                                 systemDialogBtn, undoBtn;
	float                                accessContentH{0.f};

	// Lockout confirmation strip (overlays the footer band when pending)
	Rect lockoutStrip, lockoutYes, lockoutNo;

	// AddPrincipal page
	Rect              backBtn, headerAction;
	Rect              searchEntry;
	Rect              candidateBox, candidateClip;
	std::vector<Rect> candidateRows; // parallel to filteredCandidates
	std::vector<Rect> candidateChecks;
	Rect              initialPermRow, initialPermCombo; // h == 0 in ChangeOwner mode
	float             addContentH{0.f};
};

// Viewport geometry shared by every page.
inline Rect PropsViewport(bool accessFooter)
{
	// Access pins a 34px footer band (buttons at y 474..498, 14px bottom pad).
	const float bottom = accessFooter ? (kPropsWinH - 34.f) : kPropsWinH;
	return {0.f, kPropsHeaderH, kPropsWinW, bottom - kPropsHeaderH};
}

// Compute every rect for one page. `model` supplies the row set and modes;
// `scrollDip` is the page's own scroll offset. Costs microseconds — the
// renderer recomputes per frame, hit-testing recomputes per event.
export inline PropsLayout ComputePropsLayout(
	const PropertiesModel &model,
	PropsPage              page,
	float                  scrollDip,
	float (*               expandT)(void *, size_t) = nullptr,
	void *                 expandCtx                = nullptr)
{
	PropsLayout L{};
	using namespace props_geom;

	// --- header chrome ---
	L.closeBtn = {kPropsWinW - 13.f - 22.f, 12.f, 22.f, 22.f}; // circle cx 424 cy 23
	if (!model.isMulti)
	{
		L.switcher   = {kPropsWinW * 0.5f - 80.f, 9.f, 160.f, 28.f};
		L.segGeneral = {kPropsWinW * 0.5f - 80.f, 9.f, 80.f, 28.f};
		L.segAccess  = {kPropsWinW * 0.5f, 9.f, 80.f, 28.f};
	}
	const bool accessFooter = (page == PropsPage::Access);
	L.viewport              = PropsViewport(accessFooter);
	L.footerBand            = {0.f, kPropsWinH - 34.f, kPropsWinW, 34.f};

	if (page == PropsPage::General)
	{
		const float sy = kPropsHeaderH - scrollDip; // scrolled content origin

		// Hero: 48px icon centered at x 224, top at content +20.
		L.heroIcon     = {kPropsWinW * 0.5f - 24.f, sy + 20.f, 48.f, 48.f};
		L.heroTitle    = {kPadX, sy + 80.f, kListW, 22.f};  // baseline ~+115
		L.heroSubtitle = {kPadX, sy + 104.f, kListW, 18.f}; // baseline ~+133

		float      y      = sy + 152.f;
		const bool single = !model.isMulti;

		// Boxed list 1 — Parent/Size/On disk/Modified/Created (+SHA-256).
		auto nextRow = [&](Rect &out)
		{
			out = {kPadX, y, kListW, kRowH};
			y   += kRowH;
		};
		if (single)
		{
			nextRow(L.rowParent);
			L.parentCopyBtn = {
				L.rowParent.x + kListW - 15.f - 21.f,
				L.rowParent.y + (kRowH - 21.f) * 0.5f,
				21.f,
				21.f
			};
		}
		nextRow(L.rowSize);
		nextRow(L.rowOnDisk);
		nextRow(L.rowModified);
		nextRow(L.rowCreated);
		if (model.isSingleFile)
		{
			nextRow(L.rowSha256);
			// State-dependent right-side seat: Idle/Error carry the Calculate/
			// Retry pill, Ready carries only the small copy circle (the hash
			// text itself is inert), Computing has no action at all.
			if (model.sha256State == Sha256State::Ready)
				L.sha256Action = {
					L.rowSha256.x + kListW - 15.f - 21.f,
					L.rowSha256.y + (kRowH - 21.f) * 0.5f,
					21.f,
					21.f
				};
			else if (model.sha256State == Sha256State::Idle || model.sha256State ==
				Sha256State::Error)
				L.sha256Action = {
					L.rowSha256.x + kListW - kValueInsetX - 76.f,
					L.rowSha256.y + (kRowH - 24.f) * 0.5f,
					76.f,
					24.f
				};
		}
		y += 14.f; // gap to boxed list 2

		// Boxed list 2 — Attributes (+Owner echo for single targets).
		const float attrY = y;
		L.rowAttributes   = {kPadX, y, kListW, kRowH};
		L.readOnlySwitch  = {kPadX + 268.f, y + 10.f, 32.f, 18.f};
		L.hiddenSwitch    = {kPadX + 360.f, y + 10.f, 32.f, 18.f};
		y                 += kRowH;
		if (single)
		{
			L.rowOwner = {kPadX, y, kListW, kRowH};
			y          += kRowH;
		}
		(void) attrY;
		y += 14.f; // gap to the action link row

		if (single)
		{
			L.rowPermissions = {kPadX, y, kListW, kActionRowH};
			y                += kActionRowH;
		}
		L.generalContentH = (y - sy) + 12.f; // trailing bottom pad
	}
	else if (page == PropsPage::Access)
	{
		// Boxed list 1 — owner / replace / inherit, 36px rows. This block is
		// PINNED: only the principals list scrolls (inside its own box), so
		// `scrollDip` never enters the static geometry.
		float y              = kPropsHeaderH + 14.f;
		L.ownerRow           = {kPadX, y, kListW, kAclRowH};
		L.takeBtn            = {kPadX + 276.f, y + 6.f, 48.f, 24.f};
		L.changeBtn          = {kPadX + 330.f, y + 6.f, 58.f, 24.f};
		y                    += kAclRowH;
		L.replaceOwnerRow    = {kPadX, y, kListW, kAclRowH};
		L.replaceOwnerSwitch = {kPadX + 360.f, y + 9.f, 32.f, 18.f};
		y                    += kAclRowH;
		L.inheritRow         = {kPadX, y, kListW, kAclRowH};
		L.inheritSwitch      = {kPadX + 360.f, y + 9.f, 32.f, 18.f};
		y                    += kAclRowH;
		y                    += 12.f;

		// Boxed list 2 — principals. The box fills down to the footer band
		// (buttons at 474..498 → box bottom 462, 12px gap); rows scroll
		// INSIDE it, clipped by principalsClip, never pushing the footer.
		const float boxTop = y;
		const float boxBottom = kPropsWinH - 50.f;
		L.principalsBox = {kPadX, boxTop, kListW, (std::max)(60.f, boxBottom - boxTop)};
		L.principalsClip = L.principalsBox;

		float rowY = boxTop - scrollDip;
		float x    = kPadX;
		for (size_t i = 0; i < model.principals.size(); ++i)
		{
			const PrincipalAccessRow &row = model.principals[i];
			PropsPrincipalRowLayout rl{};
			rl.index = static_cast<int>(i);
			rl.header = {x, rowY, kListW, kAclRowH};
			rl.chevron = {x + kListW - 26.f, rowY + (kAclRowH - 12.f) * 0.5f, 12.f, 12.f};
			rowY += kAclRowH;
			const float t = expandT ? expandT(expandCtx, i) : (row.expanded ? 1.f : 0.f);
			if (t > 0.001f)
			{
				const float eh       = PropsExpandedRowHeight(model.isDirectory);
				rl.expandedBox       = {x, rowY, kListW, eh * t};
				const float gy       = rowY + kAclExpandedHeaderH;
				const float gridRows = model.isDirectory ? 3.f : 2.f;
				for (size_t r = 0; r < kAclRightCount; ++r)
				{
					// files: the List-folder cell is meaningless — collapse it
					// and pull the remaining cells up one row slot.
					const bool skip = !model.isDirectory && r == kAclListFolder;
					if (skip)
					{
						rl.cellVisible[r] = false;
						continue;
					}
					const size_t visualIdx = (!model.isDirectory && r > kAclListFolder)
						                         ? r - 1
						                         : r;
					const float cx = x + kTextInsetX + (visualIdx % 2) * (kAclCellW +
						kAclCellGapX);
					const float         cy   = gy + (visualIdx / 2) * kAclGridPitch;
					PropsTriCellLayout &cell = rl.cells[r];
					cell.cell                = {cx, cy, kAclCellW, kAclCellH};
					cell.pill                = {
						cx + kAclCellW - 4.f - kAclPillW,
						cy + (kAclCellH - kAclPillH) * 0.5f,
						kAclPillW,
						kAclPillH
					};
					for (int sgi = 0; sgi < 3; ++sgi)
						cell.seg[sgi] = {
							cell.pill.x + sgi * kAclSegW,
							cell.pill.y,
							kAclSegW,
							kAclPillH
						};
					rl.cellVisible[r] = true;
				}
				if (model.isDirectory)
					rl.appliesCombo = {
						x + 200.f,
						rowY + kAclExpandedHeaderH + gridRows * kAclGridPitch + 4.f,
						192.f,
						24.f
					};
			}
			if (t > 0.f) rowY += PropsExpandedRowHeight(model.isDirectory) * t;
			L.principalRows.push_back(rl);
		}
		// "+ Add user or group…" closing row (scrolls with the list).
		L.addRow         = {x, rowY, kListW, kAclRowH};
		rowY             += kAclRowH;
		// Scrollable content height measured from the box top: rows + add row.
		L.accessContentH = (rowY - (boxTop - scrollDip)) + 6.f;

		// Footer strip (pinned, unscrolled coordinates).
		L.systemDialogBtn = {kPadX, kPropsWinH - 38.f, 112.f, 24.f};
		L.undoBtn         = {kPropsWinW - kPadX - 60.f, kPropsWinH - 38.f, 60.f, 24.f};

		// Self-lockout confirmation strip overlays the footer band.
		L.lockoutStrip = {kPadX, kPropsWinH - 42.f, kListW, 32.f};
		L.lockoutYes   = {
			kPadX + kListW - 12.f - 56.f - 8.f - 60.f,
			kPropsWinH - 38.f,
			60.f,
			24.f
		};
		L.lockoutNo = {kPadX + kListW - 12.f - 56.f, kPropsWinH - 38.f, 56.f, 24.f};
	}
	else // PropsPage::AddPrincipal
	{
		L.backBtn      = {14.f, 10.f, 28.f, 26.f};
		L.headerAction = {kPropsWinW - kPadX - 22.f - 52.f, 10.f, 52.f, 26.f};

		const float sy = kPropsHeaderH - scrollDip;
		L.searchEntry  = {kPadX, sy + 14.f, kListW, 36.f};

		float       y = kPropsHeaderH + 14.f + 36.f + 12.f;
		// Candidate rows: 50px each inside a boxed list that stretches down to
		// the pinned initial-permissions row (spec: box 108..408, row at 422).
		// In ChangeOwner mode the box owns the freed vertical space instead.
		const bool  showInitial = (model.addMode == AddPrincipalMode::AddAccess);
		const float boxTop = y;
		const float boxBottom = showInitial ? 408.f : (kPropsWinH - 12.f);
		L.candidateBox = {kPadX, boxTop, kListW, (std::max)(50.f, boxBottom - boxTop)};
		L.candidateClip = L.candidateBox;

		float rowY = boxTop - scrollDip;
		for (size_t i = 0; i < model.filteredCandidates.size(); ++i)
		{
			Rect row{kPadX, rowY, kListW, 50.f};
			L.candidateRows.push_back(row);
			L.candidateChecks.push_back(
				{kPadX + kListW - 33.f, rowY + (50.f - 18.f) * 0.5f, 18.f, 18.f});
			rowY += 50.f;
		}
		// Scrollable height: rows only, measured inside the box.
		L.addContentH = (rowY - (boxTop - scrollDip));

		if (showInitial)
		{
			L.initialPermRow   = {kPadX, 422.f, kListW, 46.f};
			// The combo seat is the right half of the row; the popup anchors there.
			L.initialPermCombo = {
				kPadX + kListW * 0.5f,
				422.f + 11.f,
				kListW * 0.5f - 16.f,
				24.f
			};
		}
	}
	return L;
}

export enum class PropsHitKind
{
	None,
	// header
	CloseButton, SwitcherGeneral, SwitcherAccess, BackButton, HeaderAction,
	// General page
	ParentCopy, Sha256Action, ReadOnlySwitch, HiddenSwitch, PermissionsLink,
	// Access page
	TakeButton, ChangeButton, ReplaceOwnerSwitch, InheritSwitch,
	PrincipalHeader, PrincipalSegment, AppliesCombo, AddPrincipalRow,
	SystemDialogButton, UndoButton, LockoutYes, LockoutNo,
	// AddPrincipal page
	SearchEntry, CandidateRow, CandidateCheck, InitialPermCombo,
};

export struct PropsHit
{
	PropsHitKind kind{PropsHitKind::None};
	int          index{-1};   // principal row / candidate row index
	int          right{-1};   // AclRight for PrincipalSegment
	int          segment{-1}; // 0 deny, 1 neutral, 2 allow
};

// Hit-test the freshly computed layout. Content hits are clipped to their
// scroll viewport first — partially visible rows remain clickable, anything
// scrolled out of sight is dead.
export inline PropsHit HitTestPropsUi(
	const PropsLayout &    L,
	const PropertiesModel &model,
	PropsPage              page,
	float                  x,
	float                  y)
{
	PropsHit hit{};
	auto     inside = [](Rect r, float px, float py)
	{
		return r.w > 0.f && r.Contains(px, py);
	};

	// Header chrome is always live.
	if (inside(L.closeBtn, x, y))
	{
		hit.kind = PropsHitKind::CloseButton;
		return hit;
	}
	if (page == PropsPage::AddPrincipal)
	{
		if (inside(L.backBtn, x, y))
		{
			hit.kind = PropsHitKind::BackButton;
			return hit;
		}
		if (inside(L.headerAction, x, y))
		{
			hit.kind = PropsHitKind::HeaderAction;
			return hit;
		}
	}
	else if (!model.isMulti)
	{
		if (inside(L.segGeneral, x, y))
		{
			hit.kind = PropsHitKind::SwitcherGeneral;
			return hit;
		}
		if (inside(L.segAccess, x, y))
		{
			hit.kind = PropsHitKind::SwitcherAccess;
			return hit;
		}
	}
	if (y < kPropsHeaderH) return hit;

	if (page == PropsPage::General)
	{
		if (!L.viewport.Contains(x, y)) return hit;
		if (inside(L.parentCopyBtn, x, y))
		{
			hit.kind = PropsHitKind::ParentCopy;
			return hit;
		}
		if (inside(L.sha256Action, x, y) && model.isSingleFile)
		{
			hit.kind = PropsHitKind::Sha256Action;
			return hit;
		}
		if (inside(L.readOnlySwitch, x, y))
		{
			hit.kind = PropsHitKind::ReadOnlySwitch;
			return hit;
		}
		if (inside(L.hiddenSwitch, x, y))
		{
			hit.kind = PropsHitKind::HiddenSwitch;
			return hit;
		}
		if (inside(L.rowPermissions, x, y))
		{
			hit.kind = PropsHitKind::PermissionsLink;
			return hit;
		}
		return hit;
	}

	if (page == PropsPage::Access)
	{
		// Lockout strip swallows every footer hit while pending.
		if (model.lockoutConfirmPending)
		{
			if (inside(L.lockoutYes, x, y))
			{
				hit.kind = PropsHitKind::LockoutYes;
				return hit;
			}
			if (inside(L.lockoutNo, x, y))
			{
				hit.kind = PropsHitKind::LockoutNo;
				return hit;
			}
			if (inside(L.lockoutStrip, x, y)) return hit; // swallow
		}
		else
		{
			if (inside(L.systemDialogBtn, x, y))
			{
				hit.kind = PropsHitKind::SystemDialogButton;
				return hit;
			}
			if (inside(L.undoBtn, x, y) && model.undoDepth > 0)
			{
				hit.kind = PropsHitKind::UndoButton;
				return hit;
			}
		}

		if (!L.viewport.Contains(x, y)) return hit;
		if (inside(L.takeBtn, x, y))
		{
			hit.kind = PropsHitKind::TakeButton;
			return hit;
		}
		if (inside(L.changeBtn, x, y))
		{
			hit.kind = PropsHitKind::ChangeButton;
			return hit;
		}
		if (inside(L.replaceOwnerSwitch, x, y))
		{
			hit.kind = PropsHitKind::ReplaceOwnerSwitch;
			return hit;
		}
		if (inside(L.inheritSwitch, x, y))
		{
			hit.kind = PropsHitKind::InheritSwitch;
			return hit;
		}
		if (L.principalsClip.Contains(x, y) && inside(L.addRow, x, y))
		{
			hit.kind = PropsHitKind::AddPrincipalRow;
			return hit;
		}

		for (const auto &rl: L.principalRows)
		{
			if (!L.principalsClip.Contains(x, y)) break;
			if (inside(rl.expandedBox, x, y) && inside(rl.appliesCombo, x, y))
			{
				hit.kind  = PropsHitKind::AppliesCombo;
				hit.index = rl.index;
				return hit;
			}
			for (size_t r = 0; r < kAclRightCount; ++r)
			{
				if (!rl.cellVisible[r] || !inside(rl.expandedBox, x, y)) continue;
				for (int sg = 0; sg < 3; ++sg)
					if (inside(rl.cells[r].seg[sg], x, y))
					{
						hit.kind    = PropsHitKind::PrincipalSegment;
						hit.index   = rl.index;
						hit.right   = static_cast<int>(r);
						hit.segment = sg;
						return hit;
					}
			}
			if (inside(rl.header, x, y))
			{
				hit.kind  = PropsHitKind::PrincipalHeader;
				hit.index = rl.index;
				return hit;
			}
		}
		return hit;
	}

	// PropsPage::AddPrincipal — search entry and initial-permissions row are
	// pinned chrome; candidate rows live strictly inside their clip box.
	if (inside(L.initialPermCombo, x, y))
	{
		hit.kind = PropsHitKind::InitialPermCombo;
		return hit;
	}
	if (inside(L.searchEntry, x, y))
	{
		hit.kind = PropsHitKind::SearchEntry;
		return hit;
	}
	if (!L.candidateClip.Contains(x, y)) return hit;
	for (size_t i = 0; i < L.candidateRows.size(); ++i)
	{
		if (!inside(L.candidateRows[i], x, y)) continue;
		hit.kind = inside(L.candidateChecks[i], x, y)
			           ? PropsHitKind::CandidateCheck
			           : PropsHitKind::CandidateRow;
		hit.index = static_cast<int>(i);
		return hit;
	}
	return hit;
}

// Scroll clamp helpers — content taller than the viewport scrolls, shorter
// content pins at zero.
export inline float PropsMaxScroll(float contentH, float viewportH)
{
	return (std::max)(0.f, contentH - viewportH);
}

export inline float ClampPropsScroll(float scroll, float contentH, float viewportH)
{
	return (std::clamp)(scroll, 0.f, PropsMaxScroll(contentH, viewportH));
}
