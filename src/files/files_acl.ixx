module;
#include <Windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <lm.h>
#include <shellapi.h>
#include <ShlObj.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

export module files.acl;
import files.props_model;

// ---------------------------------------------------------------------------
// files.acl — NTFS security-descriptor engine for the M5 Properties window.
//
//   Load path : GetNamedSecurityInfoW → ACE parsing → merged tri-state rows
//               + exact self-relative SD snapshot feeding the undo stack.
//   Write path: every mutation is computed into a NEW self-relative blob in
//               memory first (canonical ACE order: explicit deny, explicit
//               allow, inherited deny, inherited allow), attempted in-process,
//               and only on ERROR_ACCESS_DENIED / ERROR_PRIVILEGE_NOT_HELD
//               serialized into a %TEMP% job file executed by an elevated
//               `UnderwayFiles.exe --acl-helper` child through ShellExecuteExW
//               "runas". UAC cancellation unwinds cleanly — the UI reverts.
//   Directory : NetUserEnum / NetLocalGroupEnum / well-known SIDs for the
//               zero-latency local principal list + async LookupAccountNameW
//               for DOMAIN\user queries.
// ---------------------------------------------------------------------------

export inline constexpr UINT WM_APP_FILES_PROPS_ACL        = WM_APP + 47;
export inline constexpr UINT WM_APP_FILES_PROPS_PRINCIPALS = WM_APP + 48;

// --- ACE model ------------------------------------------------------------------

export struct AceEntry
{
	std::wstring sidString;
	uint32_t     mask{0};
	bool         isDeny{false};
	bool         inherited{false};
	uint8_t      aceFlags{0}; // inheritance/propagation byte
};

export struct SecuritySnapshot
{
	bool ok{false};
	uint32_t errorCode{0};
	std::wstring errorText;
	std::wstring ownerSid;
	std::wstring ownerName;
	bool inheritFromParent{true}; // SE_DACL_PROTECTED cleared
	std::vector<AceEntry> aces; // canonical parse order preserved
	std::vector<PrincipalAccessRow> rows; // merged per-SID tri-state surface
	std::vector<uint8_t> selfRelativeBlob; // exact pre-image for the undo stack
	std::wstring selfSid; // current token user
	std::vector<std::wstring> selfGroupSids;
};

// Scope ↔ ACE flag mapping. Files never carry inheritance flags; directories
// map the five surface scopes onto CONTAINER/OBJECT inheritance combinations.
export inline uint8_t ScopeToAceFlags(AclScope scope)
{
	switch (scope)
	{
		case AclScope::ThisAndSubfoldersAndFiles:
			return CONTAINER_INHERIT_ACE | OBJECT_INHERIT_ACE;
		case AclScope::ThisAndSubfolders:
			return CONTAINER_INHERIT_ACE;
		case AclScope::ThisAndFiles:
			return OBJECT_INHERIT_ACE;
		case AclScope::SubfoldersAndFilesOnly:
			return CONTAINER_INHERIT_ACE | OBJECT_INHERIT_ACE | INHERIT_ONLY_ACE;
		case AclScope::ThisOnly:
		default:
			return 0;
	}
}

export inline AclScope AceFlagsToScope(uint8_t flags)
{
	const bool ci = (flags & CONTAINER_INHERIT_ACE) != 0;
	const bool oi = (flags & OBJECT_INHERIT_ACE) != 0;
	const bool io = (flags & INHERIT_ONLY_ACE) != 0;
	if (ci && oi) return io
		                     ? AclScope::SubfoldersAndFilesOnly
		                     : AclScope::ThisAndSubfoldersAndFiles;
	if (ci) return AclScope::ThisAndSubfolders;
	if (oi) return AclScope::ThisAndFiles;
	return AclScope::ThisOnly;
}

// Canonical Windows ordering: explicit deny, explicit allow, inherited deny,
// inherited allow — stable within each class. Non-canonical DACLs evaluate
// incorrectly in the kernel (order-dependent), so every rebuild sorts.
export inline std::vector<AceEntry> CanonicalAceSort(const std::vector<AceEntry> &in)
{
	std::vector<AceEntry> out;
	out.reserve(in.size());
	auto cls = [](const AceEntry &e)
	{
		if (!e.inherited && e.isDeny) return 0;
		if (!e.inherited && !e.isDeny) return 1;
		if (e.inherited && e.isDeny) return 2;
		return 3;
	};
	for (int c = 0; c < 4; ++c)
		for (const auto &e: in)
			if (cls(e) == c) out.push_back(e);
	return out;
}

// Hex codec for binary job payloads (self-relative SD blobs).
export inline std::wstring BytesToHex(const std::vector<uint8_t> &bytes)
{
	static constexpr wchar_t kHex[] = L"0123456789abcdef";
	std::wstring             out;
	out.reserve(bytes.size() * 2);
	for (uint8_t b: bytes)
	{
		out += kHex[b >> 4];
		out += kHex[b & 0xF];
	}
	return out;
}

export inline std::vector<uint8_t> HexToBytes(std::wstring_view hex)
{
	auto nib = [](wchar_t c) -> int
	{
		if (c >= L'0' && c <= L'9') return c - L'0';
		if (c >= L'a' && c <= L'f') return c - L'a' + 10;
		if (c >= L'A' && c <= L'F') return c - L'A' + 10;
		return -1;
	};
	std::vector<uint8_t> out;
	if (hex.size() % 2) return out;
	out.reserve(hex.size() / 2);
	for (size_t i = 0; i + 1 < hex.size(); i += 2)
	{
		const int hi = nib(hex[i]), lo = nib(hex[i + 1]);
		if (hi < 0 || lo < 0) return {};
		out.push_back(static_cast<uint8_t>((hi << 4) | lo));
	}
	return out;
}

// --- ACL job file (UAC helper contract) -------------------------------------------

export enum class AclJobOp : int
{
	TakeOwner     = 1, // seize ownership with the current user
	SetOwner      = 2, // set owner to `sid`
	SetDacl       = 3, // write blob DACL + protection state
	RestoreSd     = 4, // undo: blob owner+DACL, exact restoration
	SetAttributes = 5, // batch read-only/hidden write across `paths`
};

export struct AclJob
{
	AclJobOp op{AclJobOp::SetDacl};
	std::vector<std::wstring> paths; // op 1-4 use paths[0]; op 5 uses all
	std::wstring sid; // SetOwner target
	std::vector<uint8_t> blob; // SetDacl / RestoreSd payload
	bool recursive{false}; // SetOwner/TakeOwner: subcontainers
	bool daclProtected{false}; // protection bit to apply
	bool includeOwner{false}; // RestoreSd: restore owner too
	bool readOnly{false}, hidden{false};
	bool setReadOnly{false}, setHidden{false}; // which bits op 5 writes
};

// Line-based serialization — values never contain newlines (paths) or are
// hex (blob). UTF-8 on disk, one key per line, repeatable `path=`.
export inline std::string SerializeAclJob(const AclJob &job)
{
	auto utf8 = [](std::wstring_view w)
	{
		if (w.empty()) return std::string{};
		const int need = WideCharToMultiByte(
			CP_UTF8,
			0,
			w.data(),
			static_cast<int>(w.size()),
			nullptr,
			0,
			nullptr,
			nullptr);
		std::string out(static_cast<size_t>(need), '\0');
		WideCharToMultiByte(
			CP_UTF8,
			0,
			w.data(),
			static_cast<int>(w.size()),
			out.data(),
			need,
			nullptr,
			nullptr);
		return out;
	};
	std::string out;
	out += "op=" + std::to_string(static_cast<int>(job.op)) + "\n";
	for (const auto &p: job.paths)
	{
		out += "path=";
		out += utf8(p);
		out += '\n';
	}
	if (!job.sid.empty())
	{
		out += "sid=";
		out += utf8(job.sid);
		out += '\n';
	}
	if (!job.blob.empty())
	{
		out += "blob=";
		out += utf8(BytesToHex(job.blob));
		out += '\n';
	}
	out += std::string("recursive=") + (job.recursive ? "1" : "0") + "\n";
	out += std::string("protected=") + (job.daclProtected ? "1" : "0") + "\n";
	out += std::string("includeowner=") + (job.includeOwner ? "1" : "0") + "\n";
	out += std::string("readonly=") + (job.readOnly ? "1" : "0") + "\n";
	out += std::string("hidden=") + (job.hidden ? "1" : "0") + "\n";
	out += std::string("setreadonly=") + (job.setReadOnly ? "1" : "0") + "\n";
	out += std::string("sethidden=") + (job.setHidden ? "1" : "0") + "\n";
	return out;
}

export inline std::optional<AclJob> ParseAclJob(std::string_view text)
{
	auto wide = [](std::string_view s)
	{
		if (s.empty()) return std::wstring{};
		const int need = MultiByteToWideChar(
			CP_UTF8,
			0,
			s.data(),
			static_cast<int>(s.size()),
			nullptr,
			0);
		std::wstring out(static_cast<size_t>(need), L'\0');
		MultiByteToWideChar(
			CP_UTF8,
			0,
			s.data(),
			static_cast<int>(s.size()),
			out.data(),
			need);
		return out;
	};
	AclJob job;
	bool   sawOp = false;
	size_t pos   = 0;
	while (pos < text.size())
	{
		const size_t           end  = text.find('\n', pos);
		const std::string_view line = text.substr(
			pos,
			end == std::string_view::npos ? end : end - pos);
		pos             = end == std::string_view::npos ? text.size() : end + 1;
		const size_t eq = line.find('=');
		if (eq == std::string_view::npos) continue;
		const std::string_view key    = line.substr(0, eq);
		const std::string_view val    = line.substr(eq + 1);
		auto                   truthy = [&]
		{
			return val == "1";
		};
		if (key == "op")
		{
			job.op = static_cast<AclJobOp>(atoi(std::string(val).c_str()));
			sawOp  = true;
		}
		else if (key == "path") job.paths.push_back(wide(val));
		else if (key == "sid") job.sid = wide(val);
		else if (key == "blob") job.blob = HexToBytes(wide(val));
		else if (key == "recursive") job.recursive = truthy();
		else if (key == "protected") job.daclProtected = truthy();
		else if (key == "includeowner") job.includeOwner = truthy();
		else if (key == "readonly") job.readOnly = truthy();
		else if (key == "hidden") job.hidden = truthy();
		else if (key == "setreadonly") job.setReadOnly = truthy();
		else if (key == "sethidden") job.setHidden = truthy();
	}
	if (!sawOp || job.paths.empty()) return std::nullopt;
	return job;
}

// --- Win32 implementation layer ----------------------------------------------------

namespace acl_detail
{
	inline std::wstring SidToString(PSID sid)
	{
		wchar_t *str = nullptr;
		if (!ConvertSidToStringSidW(sid, &str)) return {};
		std::wstring out(str);
		LocalFree(str);
		return out;
	}

	inline std::vector<uint8_t> SidBytesFromString(const std::wstring &sidString)
	{
		PSID sid = nullptr;
		if (!ConvertStringSidToSidW(sidString.c_str(), &sid)) return {};
		const DWORD          len = GetLengthSid(sid);
		std::vector<uint8_t> out(len);
		memcpy(out.data(), sid, len);
		LocalFree(sid);
		return out;
	}

	// Resolve one SID to "DOMAIN\name" parts. Unknown SIDs surface as their
	// string form — the row must never go blank.
	inline void ResolveSid(
		PSID          sid,
		std::wstring &outName,
		std::wstring &outDomain,
		bool &        outIsGroup)
	{
		wchar_t      name[256]{}, domain[256]{};
		DWORD        nameLen = static_cast<DWORD>(std::size(name));
		DWORD        domLen  = static_cast<DWORD>(std::size(domain));
		SID_NAME_USE use{};
		if (LookupAccountSidW(nullptr, sid, name, &nameLen, domain, &domLen, &use))
		{
			outName    = name;
			outDomain  = domain;
			outIsGroup = use == SidTypeGroup || use == SidTypeWellKnownGroup || use ==
					SidTypeAlias;
		}
		else
		{
			outName = SidToString(sid);
			outDomain.clear();
			outIsGroup = false;
		}
	}

	inline bool EnablePrivilege(const wchar_t *name)
	{
		HANDLE token = nullptr;
		if (!OpenProcessToken(
			GetCurrentProcess(),
			TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY,
			&token))
			return false;
		LUID luid{};
		bool ok = LookupPrivilegeValueW(nullptr, name, &luid) != FALSE;
		if (ok)
		{
			TOKEN_PRIVILEGES tp{};
			tp.PrivilegeCount           = 1;
			tp.Privileges[0].Luid       = luid;
			tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
			ok                          = AdjustTokenPrivileges(
						token,
						FALSE,
						&tp,
						sizeof(tp),
						nullptr,
						nullptr) != FALSE &&
					GetLastError() == ERROR_SUCCESS;
		}
		CloseHandle(token);
		return ok;
	}
}

// Current token user SID + every group SID (incl. Everyone and the logon
// SID). Feeds the self-lockout guard.
export inline bool QueryCurrentUserSids(
	std::wstring &             userSid,
	std::vector<std::wstring> &groupSids)
{
	userSid.clear();
	groupSids.clear();
	HANDLE token = nullptr;
	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
	struct TokenGuard
	{
		HANDLE h;

		~TokenGuard()
		{
			CloseHandle(h);
		}
	} guard{token};

	DWORD need = 0;
	GetTokenInformation(token, TokenUser, nullptr, 0, &need);
	if (need == 0) return false;
	std::vector<uint8_t> buf(need);
	if (!GetTokenInformation(token, TokenUser, buf.data(), need, &need)) return false;
	userSid = acl_detail::SidToString(
		reinterpret_cast<TOKEN_USER *>(buf.data())->User.Sid);

	need = 0;
	GetTokenInformation(token, TokenGroups, nullptr, 0, &need);
	if (need)
	{
		std::vector<uint8_t> gbuf(need);
		if (GetTokenInformation(token, TokenGroups, gbuf.data(), need, &need))
		{
			const auto *groups = reinterpret_cast<TOKEN_GROUPS *>(gbuf.data());
			for (DWORD i = 0; i < groups->GroupCount; ++i)
			{
				std::wstring sid = acl_detail::SidToString(groups->Groups[i].Sid);
				if (!sid.empty()) groupSids.push_back(std::move(sid));
			}
		}
	}
	return !userSid.empty();
}

// Read owner + DACL (+ control) of one file-system object into a snapshot.
// Pure read — never prompts, never mutates.
export inline SecuritySnapshot LoadSecuritySnapshot(const std::wstring &path)
{
	SecuritySnapshot snap{};
	QueryCurrentUserSids(snap.selfSid, snap.selfGroupSids);

	PSID                 ownerSid = nullptr;
	PACL                 dacl     = nullptr;
	PSECURITY_DESCRIPTOR sd       = nullptr;
	const DWORD          rc       = GetNamedSecurityInfoW(
		path.c_str(),
		SE_FILE_OBJECT,
		OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
		&ownerSid,
		nullptr,
		&dacl,
		nullptr,
		&sd);
	if (rc != ERROR_SUCCESS || !sd)
	{
		snap.errorCode = rc;
		wchar_t *msg   = nullptr;
		FormatMessageW(
			FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM,
			nullptr,
			rc,
			0,
			reinterpret_cast<LPWSTR>(&msg),
			0,
			nullptr);
		snap.errorText = msg ? msg : L"Unable to read security information";
		if (msg) LocalFree(msg);
		while (!snap.errorText.empty() &&
			(snap.errorText.back() == L'\r' || snap.errorText.back() == L'\n'))
			snap.errorText.pop_back();
		return snap;
	}
	struct SdGuard
	{
		void *p;

		~SdGuard()
		{
			if (p) LocalFree(p);
		}
	} sdGuard{sd};

	// Exact self-relative pre-image for the undo stack. GetNamedSecurityInfo
	// already hands back a SELF-RELATIVE descriptor (the member pointers
	// address memory inside the sd allocation) — MakeSelfRelativeSD would
	// reject it with ERROR_SECURITY_DESCRIPTOR_INVALID, so the pre-image
	// is a straight byte copy of GetSecurityDescriptorLength bytes.
	{
		const DWORD len = GetSecurityDescriptorLength(sd);
		if (len)
		{
			const auto *bytes = reinterpret_cast<const uint8_t *>(sd);
			snap.selfRelativeBlob.assign(bytes, bytes + len);
		}
	}

	SECURITY_DESCRIPTOR_CONTROL control{};
	DWORD                       revision = 0;
	GetSecurityDescriptorControl(sd, &control, &revision);
	snap.inheritFromParent = (control & SE_DACL_PROTECTED) == 0;

	if (ownerSid)
	{
		snap.ownerSid = acl_detail::SidToString(ownerSid);
		std::wstring name, domain;
		bool         group = false;
		acl_detail::ResolveSid(ownerSid, name, domain, group);
		snap.ownerName = domain.empty() ? name : (name.empty() ? domain : name);
		// The spec surfaces bare account names ("SYSTEM"); domain prefixes
		// only appear inside the Add-principal list subtitles.
		if (snap.ownerName.empty()) snap.ownerName = snap.ownerSid;
	}

	if (dacl)
	{
		ACL_SIZE_INFORMATION sizeInfo{};
		if (GetAclInformation(dacl, &sizeInfo, sizeof(sizeInfo), AclSizeInformation))
		{
			for (DWORD i = 0; i < sizeInfo.AceCount; ++i)
			{
				void *acePtr = nullptr;
				if (!GetAce(dacl, i, &acePtr)) continue;
				const auto *header = static_cast<ACE_HEADER *>(acePtr);
				if (header->AceType != ACCESS_ALLOWED_ACE_TYPE &&
					header->AceType != ACCESS_DENIED_ACE_TYPE)
					continue;
				const bool  deny = header->AceType == ACCESS_DENIED_ACE_TYPE;
				const auto *ace  = static_cast<ACCESS_ALLOWED_ACE *>(acePtr);
				AceEntry    entry;
				entry.sidString = acl_detail::SidToString(
					const_cast<DWORD *>(&ace->SidStart));
				entry.mask      = ace->Mask;
				entry.isDeny    = deny;
				entry.inherited = (header->AceFlags & INHERITED_ACE) != 0;
				entry.aceFlags  = static_cast<uint8_t>(header->AceFlags & 0x0F);
				if (!entry.sidString.empty())
					snap.aces.push_back(std::move(entry));
			}
		}
	}

	// Merge ACEs into one effective row per SID.
	const bool isDir = (GetFileAttributesW(path.c_str()) & FILE_ATTRIBUTE_DIRECTORY) != 0;
	for (const auto &ace: snap.aces)
	{
		PrincipalAccessRow *row = nullptr;
		for (auto &cand: snap.rows)
			if (_wcsicmp(cand.sidString.c_str(), ace.sidString.c_str()) == 0)
			{
				row = &cand;
				break;
			}
		if (!row)
		{
			snap.rows.push_back({});
			row            = &snap.rows.back();
			row->sidString = ace.sidString;
			PSID sid       = nullptr;
			if (ConvertStringSidToSidW(ace.sidString.c_str(), &sid))
			{
				std::wstring name, domain;
				bool         group = false;
				acl_detail::ResolveSid(sid, name, domain, group);
				row->displayName = name;
				row->domain      = domain;
				row->isGroup     = group;
				LocalFree(sid);
			}
			row->scope = AceFlagsToScope(ace.aceFlags);
		}
	}
	// Accumulate masks per row index — the tri-state projection falls out of
	// the final allow/deny unions in one decode pass per principal.
	{
		std::vector<uint32_t> allowAcc(snap.rows.size(), 0), denyAcc(snap.rows.size(), 0);
		std::vector<uint32_t> inhAllowAcc(snap.rows.size(), 0);
		for (const auto &ace: snap.aces)
		{
			for (size_t r = 0; r < snap.rows.size(); ++r)
			{
				if (_wcsicmp(
					snap.rows[r].sidString.c_str(),
					ace.sidString.c_str()) != 0) continue;
				if (ace.isDeny) denyAcc[r] |= ace.mask;
				else allowAcc[r]           |= ace.mask;
				if (ace.inherited && !ace.isDeny) inhAllowAcc[r] |= ace.mask;
				break;
			}
		}
		for (size_t r = 0; r < snap.rows.size(); ++r)
		{
			snap.rows[r].rights  = DecodeAccessMasks(allowAcc[r], denyAcc[r], isDir);
			const auto inhRights = DecodeAccessMasks(inhAllowAcc[r], 0, isDir);
			for (size_t i = 0; i < kAclRightCount; ++i)
				snap.rows[r].inheritedAllow[i] = inhRights[i] == TriPerm::Allow;
		}
	}

	snap.ok = true;
	return snap;
}

// Build a NEW self-relative SD for `path`'s pending DACL edit.
//   originalBlob : the exact pre-image snapshot (undo source)
//   targetSid    : principal being edited (empty = no per-SID replacement)
//   newAllow/newDeny : explicit mask pair for targetSid (0/0 = strip explicit)
//   scope        : inheritance flags for the replacement ACEs
//   protect      : SE_DACL_PROTECTED state the write should establish
// The returned blob carries the original owner/group so RestoreSd can also
// undo ownership changes. Output is empty on any conversion failure.
export inline std::vector<uint8_t> BuildUpdatedSdBlob(
	const std::vector<uint8_t> &originalBlob,
	const std::wstring &        targetSid,
	uint32_t                    newAllow,
	uint32_t                    newDeny,
	AclScope                    scope,
	bool                        protect)
{
	if (originalBlob.size() < sizeof(SECURITY_DESCRIPTOR)) return {};
	auto *sd = reinterpret_cast<SECURITY_DESCRIPTOR *>(
		const_cast<uint8_t *>(originalBlob.data()));
	if (!IsValidSecurityDescriptor(sd)) return {};

	PSID owner   = nullptr, group     = nullptr;
	BOOL present = FALSE,   defaulted = FALSE;
	PACL dacl    = nullptr;
	GetSecurityDescriptorOwner(sd, &owner, &defaulted);
	GetSecurityDescriptorGroup(sd, &group, &defaulted);
	GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted);

	// Parse existing ACEs, then drop targetSid's EXPLICIT ones — inherited
	// ACEs pass through untouched (they remain inherited either way).
	std::vector<AceEntry> aces;
	if (present && dacl)
	{
		ACL_SIZE_INFORMATION sizeInfo{};
		if (GetAclInformation(dacl, &sizeInfo, sizeof(sizeInfo), AclSizeInformation))
		{
			for (DWORD i = 0; i < sizeInfo.AceCount; ++i)
			{
				void *acePtr = nullptr;
				if (!GetAce(dacl, i, &acePtr)) continue;
				const auto *header = static_cast<ACE_HEADER *>(acePtr);
				if (header->AceType != ACCESS_ALLOWED_ACE_TYPE &&
					header->AceType != ACCESS_DENIED_ACE_TYPE)
					continue;
				const auto *ace = static_cast<ACCESS_ALLOWED_ACE *>(acePtr);
				AceEntry    entry;
				entry.sidString = acl_detail::SidToString(
					const_cast<DWORD *>(&ace->SidStart));
				entry.mask      = ace->Mask;
				entry.isDeny    = header->AceType == ACCESS_DENIED_ACE_TYPE;
				entry.inherited = (header->AceFlags & INHERITED_ACE) != 0;
				entry.aceFlags  = static_cast<uint8_t>(header->AceFlags & 0x0F);
				const bool drop = !entry.inherited && !targetSid.empty() &&
						_wcsicmp(entry.sidString.c_str(), targetSid.c_str()) == 0;
				if (!drop && !entry.sidString.empty())
					aces.push_back(std::move(entry));
			}
		}
	}

	// Unprotecting the DACL converts inherited entries into real inherited
	// ACEs — Windows recomputes them from the parent at write time, so the
	// blob only carries the inherited entries it already had when protecting.
	if (!targetSid.empty() && (newAllow || newDeny))
	{
		const uint8_t flags = ScopeToAceFlags(scope);
		if (newDeny)
		{
			AceEntry e;
			e.sidString = targetSid;
			e.mask      = newDeny;
			e.isDeny    = true;
			e.aceFlags  = flags;
			aces.push_back(std::move(e));
		}
		if (newAllow)
		{
			AceEntry e;
			e.sidString = targetSid;
			e.mask      = newAllow;
			e.isDeny    = false;
			e.aceFlags  = flags;
			aces.push_back(std::move(e));
		}
	}
	aces = CanonicalAceSort(aces);

	// Compose the new DACL in memory.
	DWORD aclSize = sizeof(ACL);
	for (const auto &e: aces)
	{
		const std::vector<uint8_t> sidBytes = acl_detail::SidBytesFromString(e.sidString);
		if (sidBytes.empty()) return {};
		aclSize += sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD) +
				static_cast<DWORD>(sidBytes.size());
		aclSize = (aclSize + 3) & ~3u;
	}
	std::vector<uint8_t> aclBuf(aclSize + 8, 0);
	auto *               newAcl = reinterpret_cast<ACL *>(aclBuf.data());
	if (!InitializeAcl(
		newAcl,
		static_cast<DWORD>(aclBuf.size()),
		ACL_REVISION)) return {};
	for (const auto &e: aces)
	{
		const std::vector<uint8_t> sidBytes = acl_detail::SidBytesFromString(e.sidString);
		PSID                       sid      = nullptr;
		if (!ConvertStringSidToSidW(e.sidString.c_str(), &sid)) return {};
		const uint8_t flags = static_cast<uint8_t>(e.aceFlags | (e.inherited
			? INHERITED_ACE
			: 0));
		BOOL ok;
		if (e.isDeny)
			ok = AddAccessDeniedAceEx(newAcl, ACL_REVISION, flags, e.mask, sid);
		else
			ok = AddAccessAllowedAceEx(newAcl, ACL_REVISION, flags, e.mask, sid);
		LocalFree(sid);
		if (!ok) return {};
	}

	// Fresh absolute SD around the same owner/group + new DACL.
	uint8_t absBuf[4096]{};
	auto *  absSd = reinterpret_cast<SECURITY_DESCRIPTOR *>(absBuf);
	if (!InitializeSecurityDescriptor(absSd, SECURITY_DESCRIPTOR_REVISION)) return {};
	if (owner && !SetSecurityDescriptorOwner(absSd, owner, FALSE)) return {};
	if (group && !SetSecurityDescriptorGroup(absSd, group, FALSE)) return {};
	if (!SetSecurityDescriptorDacl(absSd, TRUE, newAcl, FALSE)) return {};

	DWORD len = 0;
	MakeSelfRelativeSD(absSd, nullptr, &len);
	if (!len || len > 1u << 20) return {};
	std::vector<uint8_t> out(len);
	if (!MakeSelfRelativeSD(absSd, out.data(), &len)) return {};
	(void) protect; // protection is applied through the write flags, not the blob
	return out;
}

// Direct in-process write of a self-relative blob.
//   includeOwner  — also write the owner embedded in the blob (undo only)
//   protect       — DACL protection state to establish
// Returns the Win32 error code (ERROR_SUCCESS on success).
export inline uint32_t WriteSdBlobDirect(
	const std::wstring &  path,
	std::vector<uint8_t> &blob,
	bool                  includeOwner,
	bool                  protect)
{
	if (blob.size() < sizeof(SECURITY_DESCRIPTOR)) return ERROR_INVALID_PARAMETER;
	auto *sd = reinterpret_cast<SECURITY_DESCRIPTOR *>(blob.data());
	if (!IsValidSecurityDescriptor(sd)) return ERROR_INVALID_PARAMETER;

	PSID owner   = nullptr;
	BOOL present = FALSE, defaulted = FALSE;
	PACL dacl    = nullptr;
	GetSecurityDescriptorOwner(sd, &owner, &defaulted);
	GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted);

	SECURITY_INFORMATION info = DACL_SECURITY_INFORMATION |
	(protect
		 ? PROTECTED_DACL_SECURITY_INFORMATION
		 : UNPROTECTED_DACL_SECURITY_INFORMATION);
	if (includeOwner) info |= OWNER_SECURITY_INFORMATION;
	if (includeOwner)
	{
		acl_detail::EnablePrivilege(SE_RESTORE_NAME);
		acl_detail::EnablePrivilege(SE_TAKE_OWNERSHIP_NAME);
	}
	return SetNamedSecurityInfoW(
		const_cast<wchar_t *>(path.c_str()),
		SE_FILE_OBJECT,
		info,
		includeOwner ? owner : nullptr,
		nullptr,
		dacl,
		nullptr);
}

// Direct owner write; `recursive` walks subcontainers skipping reparse
// points. Returns the first failing Win32 error or ERROR_SUCCESS.
export inline uint32_t SetOwnerOnPathDirect(
	const std::wstring &path,
	const std::wstring &sidString,
	bool                recursive)
{
	PSID sid = nullptr;
	if (!ConvertStringSidToSidW(sidString.c_str(), &sid)) return ERROR_INVALID_SID;
	struct SidGuard
	{
		PSID p;

		~SidGuard()
		{
			if (p) LocalFree(p);
		}
	} guard{sid};

	acl_detail::EnablePrivilege(SE_TAKE_OWNERSHIP_NAME);
	acl_detail::EnablePrivilege(SE_RESTORE_NAME);

	uint32_t firstError = ERROR_SUCCESS;
	auto     applyOne   = [&](const std::wstring &target) -> uint32_t
	{
		return SetNamedSecurityInfoW(
			const_cast<wchar_t *>(target.c_str()),
			SE_FILE_OBJECT,
			OWNER_SECURITY_INFORMATION,
			sid,
			nullptr,
			nullptr,
			nullptr);
	};
	firstError = applyOne(path);
	if (firstError == ERROR_SUCCESS && recursive &&
		(GetFileAttributesW(path.c_str()) & FILE_ATTRIBUTE_DIRECTORY))
	{
		// Depth-first walk; reparse points are never descended into.
		std::vector<std::wstring> stack{path};
		while (!stack.empty())
		{
			std::wstring dir = std::move(stack.back());
			stack.pop_back();
			WIN32_FIND_DATAW fd{};
			std::wstring     pattern = dir + L"\\*";
			HANDLE           h       = FindFirstFileExW(
				pattern.c_str(),
				FindExInfoBasic,
				&fd,
				FindExSearchNameMatch,
				nullptr,
				FIND_FIRST_EX_LARGE_FETCH);
			if (h == INVALID_HANDLE_VALUE) continue;
			do
			{
				if (fd.cFileName[0] == L'.' &&
					(fd.cFileName[1] == L'\0' ||
						(fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0')))
					continue;
				std::wstring   full = dir + L'\\' + fd.cFileName;
				const uint32_t rc   = applyOne(full);
				if (rc != ERROR_SUCCESS && firstError == ERROR_SUCCESS)
					firstError = rc;
				if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
					(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0)
					stack.push_back(std::move(full));
			} while (FindNextFileW(h, &fd));
			FindClose(h);
		}
	}
	return firstError;
}

// Direct attribute write across a batch of paths. Returns the first error.
export inline uint32_t SetAttributesDirect(
	const std::vector<std::wstring> &paths,
	bool                             setReadOnly,
	bool                             readOnly,
	bool                             setHidden,
	bool                             hidden)
{
	uint32_t firstError = ERROR_SUCCESS;
	for (const auto &path: paths)
	{
		DWORD attrs = GetFileAttributesW(path.c_str());
		if (attrs == INVALID_FILE_ATTRIBUTES)
		{
			if (firstError == ERROR_SUCCESS) firstError = GetLastError();
			continue;
		}
		DWORD next = attrs;
		if (setReadOnly)
			next = readOnly
				       ? (next | FILE_ATTRIBUTE_READONLY)
				       : (next & ~FILE_ATTRIBUTE_READONLY);
		if (setHidden)
			next = hidden
				       ? (next | FILE_ATTRIBUTE_HIDDEN)
				       : (next & ~FILE_ATTRIBUTE_HIDDEN);
		if (next == attrs) continue;
		if (!SetFileAttributesW(path.c_str(), next) && firstError == ERROR_SUCCESS)
			firstError = GetLastError();
	}
	return firstError;
}

// --- UAC elevation ------------------------------------------------------------

export struct ElevationResult
{
	bool     launched{false};     // the elevated child ran to completion
	bool     uacCancelled{false}; // user pressed No on the consent prompt
	uint32_t childExitCode{ERROR_SUCCESS};
	uint32_t launchError{0}; // ShellExecuteExW failure detail
};

// Write the job file with an owner-only DACL (the elevated child runs as a
// different principal — the file must not be world-readable either way).
inline bool WritePrivateJobFile(const std::wstring &path, const std::string &contents)
{
	HANDLE h = CreateFileW(
		path.c_str(),
		GENERIC_WRITE,
		0,
		nullptr,
		CREATE_ALWAYS,
		FILE_ATTRIBUTE_NORMAL,
		nullptr);
	if (h == INVALID_HANDLE_VALUE) return false;
	DWORD      written = 0;
	const bool ok      = WriteFile(
		h,
		contents.data(),
		static_cast<DWORD>(contents.size()),
		&written,
		nullptr) && written == contents.size();
	CloseHandle(h);
	if (!ok) return false;

	// Lock the file down to the current user: fresh DACL with a single
	// full-control ACE for the token user, protected against inheritance.
	std::wstring              userSid;
	std::vector<std::wstring> groups;
	if (QueryCurrentUserSids(userSid, groups))
	{
		PSID sid = nullptr;
		if (ConvertStringSidToSidW(userSid.c_str(), &sid))
		{
			uint8_t aclBuf[1024]{};
			auto *  acl = reinterpret_cast<ACL *>(aclBuf);
			if (InitializeAcl(acl, sizeof(aclBuf), ACL_REVISION) &&
				AddAccessAllowedAce(acl, ACL_REVISION, GENERIC_ALL, sid))
			{
				SetNamedSecurityInfoW(
					const_cast<wchar_t *>(path.c_str()),
					SE_FILE_OBJECT,
					DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
					nullptr,
					nullptr,
					acl,
					nullptr);
			}
			LocalFree(sid);
		}
	}
	return true;
}

// Serialize the job and launch the elevated helper, anchoring the UAC prompt
// to `anchorHwnd`. Waits for the child; the caller decides what a nonzero
// exit code means.
export inline ElevationResult RunElevatedAclJob(const AclJob &job, HWND anchorHwnd)
{
	ElevationResult result{};

	wchar_t     tempDir[MAX_PATH + 2]{};
	const DWORD len = GetTempPathW(static_cast<DWORD>(std::size(tempDir)), tempDir);
	if (!len)
	{
		result.launchError = GetLastError();
		return result;
	}
	static std::atomic<uint32_t> seq{0};
	wchar_t                      jobPath[MAX_PATH + 64]{};
	swprintf_s(
		jobPath,
		L"%lsunderway_acl_%lu_%lu.job",
		tempDir,
		static_cast<unsigned long>(GetCurrentProcessId()),
		static_cast<unsigned long>(seq.fetch_add(1)));

	if (!WritePrivateJobFile(jobPath, SerializeAclJob(job)))
	{
		result.launchError = GetLastError();
		return result;
	}

	wchar_t exePath[MAX_PATH + 2]{};
	GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
	std::wstring params = L"--acl-helper \"";
	params              += jobPath;
	params              += L'"';

	SHELLEXECUTEINFOW sei{sizeof(sei)};
	sei.fMask        = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
	sei.hwnd         = anchorHwnd;
	sei.lpVerb       = L"runas";
	sei.lpFile       = exePath;
	sei.lpParameters = params.c_str();
	sei.nShow        = SW_HIDE;
	if (!ShellExecuteExW(&sei))
	{
		const DWORD err = GetLastError();
		DeleteFileW(jobPath);
		if (err == ERROR_CANCELLED)
			result.uacCancelled = true;
		else
			result.launchError = err;
		return result;
	}
	WaitForSingleObject(sei.hProcess, INFINITE);
	DWORD exitCode = 0;
	GetExitCodeProcess(sei.hProcess, &exitCode);
	CloseHandle(sei.hProcess);
	DeleteFileW(jobPath); // idempotent — the helper also removes it
	result.launched      = true;
	result.childExitCode = exitCode;
	return result;
}

// Elevated-child entry point: parse the job, enable privileges, execute.
// Returns the Win32 error code (0 = success) — also the process exit code.
export inline int RunAclHelperJob(const std::wstring &jobPath)
{
	HANDLE h = CreateFileW(
		jobPath.c_str(),
		GENERIC_READ,
		FILE_SHARE_READ,
		nullptr,
		OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL,
		nullptr);
	if (h == INVALID_HANDLE_VALUE) return static_cast<int>(GetLastError());
	std::string text;
	char        buf[4096];
	DWORD       got = 0;
	while (ReadFile(h, buf, sizeof(buf), &got, nullptr) && got)
		text.append(buf, got);
	CloseHandle(h);

	const auto job = ParseAclJob(text);
	if (!job)
	{
		DeleteFileW(jobPath.c_str());
		return ERROR_INVALID_PARAMETER;
	}

	acl_detail::EnablePrivilege(SE_TAKE_OWNERSHIP_NAME);
	acl_detail::EnablePrivilege(SE_RESTORE_NAME);
	acl_detail::EnablePrivilege(SE_BACKUP_NAME);
	acl_detail::EnablePrivilege(SE_SECURITY_NAME);

	uint32_t rc = ERROR_SUCCESS;
	switch (job->op)
	{
		case AclJobOp::TakeOwner:
		{
			std::wstring              userSid;
			std::vector<std::wstring> groups;
			if (!QueryCurrentUserSids(userSid, groups))
			{
				rc = ERROR_ACCESS_DENIED;
				break;
			}
			rc = SetOwnerOnPathDirect(job->paths[0], userSid, job->recursive);
			break;
		}
		case AclJobOp::SetOwner:
			rc = SetOwnerOnPathDirect(job->paths[0], job->sid, job->recursive);
			break;
		case AclJobOp::SetDacl:
		{
			auto blob = job->blob;
			rc        = WriteSdBlobDirect(job->paths[0], blob, false, job->daclProtected);
			break;
		}
		case AclJobOp::RestoreSd:
		{
			auto blob = job->blob;
			rc        = WriteSdBlobDirect(
				job->paths[0],
				blob,
				job->includeOwner,
				job->daclProtected);
			break;
		}
		case AclJobOp::SetAttributes:
			rc = SetAttributesDirect(
				job->paths,
				job->setReadOnly,
				job->readOnly,
				job->setHidden,
				job->hidden);
			break;
		default:
			rc = ERROR_INVALID_PARAMETER;
			break;
	}
	DeleteFileW(jobPath.c_str());
	return static_cast<int>(rc);
}

// True when a direct-write failure should escalate to the UAC helper.
export inline bool IsElevationError(uint32_t error)
{
	return error == ERROR_ACCESS_DENIED || error == ERROR_PRIVILEGE_NOT_HELD;
}

// --- principal directory --------------------------------------------------------

namespace acl_detail
{
	struct WellKnownSeed
	{
		WELL_KNOWN_SID_TYPE type;
		const wchar_t *     fallbackSid;
		const wchar_t *     subtitle;
	};

	inline void AppendCandidate(std::vector<PrincipalCandidate> &out, PSID sid)
	{
		PrincipalCandidate cand;
		cand.sidString = SidToString(sid);
		if (cand.sidString.empty()) return;
		std::wstring name, domain;
		bool         group = false;
		ResolveSid(sid, name, domain, group);
		cand.name     = name;
		cand.isGroup  = group;
		cand.subtitle = domain.empty() ? name : (domain + L'\\' + name);
		for (const auto &existing: out)
			if (_wcsicmp(existing.sidString.c_str(), cand.sidString.c_str()) == 0) return;
		out.push_back(std::move(cand));
	}
}

// Instant local enumeration: NetUserEnum + NetLocalGroupEnum + the well-known
// security principals, deduplicated by SID. Runs in single-digit milliseconds
// on a workstation — the Add-principal page never shows a loading state.
export inline std::vector<PrincipalCandidate> EnumerateLocalPrincipals()
{
	using namespace acl_detail;
	std::vector<PrincipalCandidate> out;

	// Local users (level 0 = names; SID + type come from the lookup).
	{
		LPUSER_INFO_0 buf     = nullptr;
		DWORD         entries = 0, total = 0;
		if (NetUserEnum(
			nullptr,
			0,
			FILTER_NORMAL_ACCOUNT,
			reinterpret_cast<LPBYTE *>(&buf),
			MAX_PREFERRED_LENGTH,
			&entries,
			&total,
			nullptr) == NERR_Success && buf)
		{
			for (DWORD i = 0; i < entries; ++i)
			{
				wchar_t sidBuf[256]{};
				wchar_t domBuf[256]{};
				DWORD   sidLen = sizeof(sidBuf), domLen = static_cast<DWORD>(std::size(
					domBuf));
				SID_NAME_USE use{};
				if (LookupAccountNameW(
					nullptr,
					buf[i].usri0_name,
					sidBuf,
					&sidLen,
					domBuf,
					&domLen,
					&use))
					AppendCandidate(out, sidBuf);
			}
		}
		if (buf) NetApiBufferFree(buf);
	}
	// Local groups/aliases.
	{
		LPLOCALGROUP_INFO_0 buf     = nullptr;
		DWORD               entries = 0, total = 0;
		if (NetLocalGroupEnum(
			nullptr,
			0,
			reinterpret_cast<LPBYTE *>(&buf),
			MAX_PREFERRED_LENGTH,
			&entries,
			&total,
			nullptr) == NERR_Success && buf)
		{
			for (DWORD i = 0; i < entries; ++i)
			{
				wchar_t sidBuf[256]{};
				wchar_t domBuf[256]{};
				DWORD   sidLen = sizeof(sidBuf), domLen = static_cast<DWORD>(std::size(
					domBuf));
				SID_NAME_USE use{};
				if (LookupAccountNameW(
					nullptr,
					buf[i].lgrpi0_name,
					sidBuf,
					&sidLen,
					domBuf,
					&domLen,
					&use))
					AppendCandidate(out, sidBuf);
			}
		}
		if (buf) NetApiBufferFree(buf);
	}
	// Well-known principals every ACL editor offers.
	static constexpr WellKnownSeed kSeeds[] = {
		{WinWorldSid, L"S-1-1-0", L"Well-known group"},
		{WinAuthenticatedUserSid, L"S-1-5-11", L"Well-known group"},
		{WinLocalSystemSid, L"S-1-5-18", L"Well-known group"},
		{WinLocalServiceSid, L"S-1-5-19", L"Well-known group"},
		{WinNetworkServiceSid, L"S-1-5-20", L"Well-known group"},
		{WinCreatorOwnerSid, L"S-1-3-0", L"Well-known group"},
	};
	for (const auto &seed: kSeeds)
	{
		uint8_t sidBuf[SECURITY_MAX_SID_SIZE]{};
		DWORD   size = sizeof(sidBuf);
		if (CreateWellKnownSid(seed.type, nullptr, sidBuf, &size))
			AppendCandidate(out, sidBuf);
	}
	// TrustedInstaller has no WELL_KNOWN_SID_TYPE — add by literal SID.
	{
		PSID sid = nullptr;
		if (ConvertStringSidToSidW(
			L"S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464",
			&sid))
		{
			AppendCandidate(out, sid);
			LocalFree(sid);
		}
	}
	return out;
}

// Arbitrary DOMAIN\user / user@domain resolution for the debounced query.
export inline std::optional<PrincipalCandidate> LookupPrincipalByName(
	const std::wstring &query)
{
	if (query.empty()) return std::nullopt;
	uint8_t      sidBuf[SECURITY_MAX_SID_SIZE]{};
	DWORD        sidLen = sizeof(sidBuf);
	wchar_t      domBuf[256]{};
	DWORD        domLen = static_cast<DWORD>(std::size(domBuf));
	SID_NAME_USE use{};
	if (!LookupAccountNameW(
		nullptr,
		query.c_str(),
		sidBuf,
		&sidLen,
		domBuf,
		&domLen,
		&use))
		return std::nullopt;
	PrincipalCandidate cand;
	cand.sidString = acl_detail::SidToString(sidBuf);
	cand.name      = query;
	cand.isGroup   = use == SidTypeGroup || use == SidTypeWellKnownGroup || use ==
			SidTypeAlias;
	cand.subtitle       = domBuf[0] ? (std::wstring(domBuf) + L'\\' + query) : query;
	cand.isDomainResult = true;
	if (cand.sidString.empty()) return std::nullopt;
	return cand;
}

// Native Windows security-tab escape hatch.
export inline bool OpenWindowsSecurityDialog(HWND owner, const std::wstring &path)
{
	return SHObjectProperties(owner, SHOP_FILEPATH, path.c_str(), L"Security") != FALSE;
}

// --- async workers ----------------------------------------------------------------

export struct AclOpResult
{
	uint64_t         generation{0};
	int              opType{0}; // AclJobOp value, or 0 for a pure load
	bool             ok{false};
	bool             uacCancelled{false};
	uint32_t         errorCode{0};
	std::wstring     errorText;
	SecuritySnapshot snapshot; // fresh post-op state when available
};

// One pending operation in the worker queue. The DACL write carries its
// precomputed blob; the undo restore carries the exact pre-image.
export struct AclOp
{
	int                       opType{0}; // 0 = LoadSnapshot, else AclJobOp value
	std::vector<std::wstring> paths;
	std::wstring              sid;
	std::vector<uint8_t>      blob;
	bool                      recursive{false};
	bool                      daclProtected{false};
	bool                      includeOwner{false};
	bool                      readOnly{false},    hidden{false};
	bool                      setReadOnly{false}, setHidden{false};
};

export class AclWorker
{
public:
	AclWorker() = default;

	AclWorker(const AclWorker &) = delete;

	AclWorker &operator=(const AclWorker &) = delete;

	~AclWorker()
	{
		Stop();
	}

	void Start(HWND notifyHwnd)
	{
		std::lock_guard lock(mutex_);
		notifyHwnd_ = notifyHwnd;
		if (!thread_.joinable())
		{
			stopping_ = false;
			thread_   = std::thread(&AclWorker::ThreadMain, this);
		}
	}

	void Stop()
	{
		{
			std::lock_guard lock(mutex_);
			stopping_ = true;
		}
		cv_.notify_all();
		if (thread_.joinable()) thread_.join();
	}

	void Post(AclOp op, uint64_t gen)
	{
		{
			std::lock_guard lock(mutex_);
			queue_.push_back({std::move(op), gen});
		}
		cv_.notify_one();
	}

	AclOpResult TakeResult()
	{
		std::lock_guard lock(mutex_);
		return std::exchange(result_, {});
	}

	bool Busy() const
	{
		std::lock_guard lock(mutex_);
		return busy_ || !queue_.empty();
	}

private:
	void ThreadMain()
	{
		for (;;)
		{
			std::pair<AclOp, uint64_t> item;
			{
				std::unique_lock lock(mutex_);
				cv_.wait(
					lock,
					[&]
					{
						return stopping_ || !queue_.empty();
					});
				if (stopping_) return;
				item = std::move(queue_.front());
				queue_.pop_front();
				busy_ = true;
			}
			AclOpResult res;
			res.generation = item.second;
			res.opType     = item.first.opType;
			Execute(item.first, res);
			{
				std::lock_guard lock(mutex_);
				result_ = std::move(res);
				busy_   = false;
			}
			if (notifyHwnd_)
				PostMessageW(
					notifyHwnd_,
					WM_APP_FILES_PROPS_ACL,
					static_cast<WPARAM>(item.second & 0xFFFFFFFFu),
					0);
		}
	}

	void Execute(const AclOp &op, AclOpResult &res)
	{
		if (op.paths.empty())
		{
			res.errorCode = ERROR_INVALID_PARAMETER;
			return;
		}
		const std::wstring &path     = op.paths[0];
		uint32_t            rc       = ERROR_SUCCESS;
		bool                escalate = false;
		AclJob              job;
		job.paths         = op.paths;
		job.sid           = op.sid;
		job.blob          = op.blob;
		job.recursive     = op.recursive;
		job.daclProtected = op.daclProtected;
		job.includeOwner  = op.includeOwner;
		job.readOnly      = op.readOnly;
		job.hidden        = op.hidden;
		job.setReadOnly   = op.setReadOnly;
		job.setHidden     = op.setHidden;

		switch (op.opType)
		{
			case 0: // pure snapshot load
			{
				res.snapshot  = LoadSecuritySnapshot(path);
				res.ok        = res.snapshot.ok;
				res.errorCode = res.snapshot.errorCode;
				res.errorText = res.snapshot.errorText;
				return;
			}
			case static_cast<int>(AclJobOp::TakeOwner):
			{
				std::wstring              userSid;
				std::vector<std::wstring> groups;
				if (QueryCurrentUserSids(userSid, groups))
					rc = SetOwnerOnPathDirect(path, userSid, op.recursive);
				else
					rc = ERROR_ACCESS_DENIED;
				job.op   = AclJobOp::TakeOwner;
				escalate = IsElevationError(rc);
				break;
			}
			case static_cast<int>(AclJobOp::SetOwner):
				rc = SetOwnerOnPathDirect(path, op.sid, op.recursive);
				job.op   = AclJobOp::SetOwner;
				escalate = IsElevationError(rc);
				break;
			case static_cast<int>(AclJobOp::SetDacl):
			{
				auto blob = op.blob;
				rc        = WriteSdBlobDirect(path, blob, false, op.daclProtected);
				job.op    = AclJobOp::SetDacl;
				escalate  = IsElevationError(rc);
				break;
			}
			case static_cast<int>(AclJobOp::RestoreSd):
			{
				auto blob = op.blob;
				rc = WriteSdBlobDirect(path, blob, op.includeOwner, op.daclProtected);
				job.op = AclJobOp::RestoreSd;
				escalate = IsElevationError(rc);
				break;
			}
			case static_cast<int>(AclJobOp::SetAttributes):
				rc = SetAttributesDirect(
					op.paths,
					op.setReadOnly,
					op.readOnly,
					op.setHidden,
					op.hidden);
				job.op   = AclJobOp::SetAttributes;
				escalate = IsElevationError(rc);
				break;
			default:
				rc = ERROR_INVALID_PARAMETER;
				break;
		}

		if (escalate)
		{
			const ElevationResult elevation = RunElevatedAclJob(job, notifyHwnd_);
			if (elevation.uacCancelled)
			{
				res.uacCancelled = true;
				res.errorCode    = ERROR_CANCELLED;
				return;
			}
			if (!elevation.launched)
			{
				res.errorCode = elevation.launchError ? elevation.launchError : rc;
				return;
			}
			rc = elevation.childExitCode;
		}

		res.errorCode = rc;
		res.ok        = (rc == ERROR_SUCCESS);
		// Every mutation re-reads the truth — the window renders what the
		// filesystem says, never what the edit intended.
		res.snapshot  = LoadSecuritySnapshot(path);
		if (!res.ok)
		{
			wchar_t *msg = nullptr;
			FormatMessageW(
				FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM,
				nullptr,
				rc,
				0,
				reinterpret_cast<LPWSTR>(&msg),
				0,
				nullptr);
			res.errorText = msg ? msg : L"Operation failed";
			if (msg) LocalFree(msg);
			while (!res.errorText.empty() &&
				(res.errorText.back() == L'\r' || res.errorText.back() == L'\n'))
				res.errorText.pop_back();
		}
	}

	mutable std::mutex                      mutex_;
	std::condition_variable                 cv_;
	std::deque<std::pair<AclOp, uint64_t> > queue_;
	AclOpResult                             result_;
	HWND                                    notifyHwnd_{nullptr};
	bool                                    stopping_{false};
	bool                                    busy_{false};
	std::thread                             thread_;
};

// Async local-cache + debounced domain lookup for the Add-principal page.
export struct PrincipalDirectoryResult
{
	uint64_t                        generation{0};
	bool                            localReady{false};
	std::vector<PrincipalCandidate> local; // full local cache snapshot
	bool                            hasDomainResult{false};
	PrincipalCandidate              domainResult;
	std::wstring                    domainQuery;
};

export class PrincipalDirectoryWorker
{
public:
	PrincipalDirectoryWorker() = default;

	PrincipalDirectoryWorker(const PrincipalDirectoryWorker &) = delete;

	PrincipalDirectoryWorker &operator=(const PrincipalDirectoryWorker &) = delete;

	~PrincipalDirectoryWorker()
	{
		Stop();
	}

	void Start(HWND notifyHwnd)
	{
		std::lock_guard lock(mutex_);
		notifyHwnd_ = notifyHwnd;
		if (!thread_.joinable())
		{
			stopping_ = false;
			thread_   = std::thread(&PrincipalDirectoryWorker::ThreadMain, this);
		}
	}

	void Stop()
	{
		{
			std::lock_guard lock(mutex_);
			stopping_ = true;
		}
		cv_.notify_all();
		if (thread_.joinable()) thread_.join();
	}

	// Request 1: the instant local cache. Request 2+: a domain lookup,
	// generation-fenced so stale resolutions never overwrite fresher state.
	void LoadLocal(uint64_t gen)
	{
		{
			std::lock_guard lock(mutex_);
			localGen_  = gen;
			wantLocal_ = true;
		}
		cv_.notify_one();
	}

	void Lookup(uint64_t gen, std::wstring query)
	{
		{
			std::lock_guard lock(mutex_);
			lookupGen_   = gen;
			lookupQuery_ = std::move(query);
			lookupRev_   += 1;
		}
		cv_.notify_one();
	}

	PrincipalDirectoryResult TakeResult()
	{
		std::lock_guard lock(mutex_);
		return std::exchange(result_, {});
	}

private:
	void ThreadMain()
	{
		for (;;)
		{
			bool         doLocal = false, doLookup = false;
			uint64_t     gen     = 0,     rev      = 0;
			std::wstring query;
			{
				std::unique_lock lock(mutex_);
				cv_.wait(
					lock,
					[&]
					{
						return stopping_ || wantLocal_ || lookupRev_ != consumedRev_;
					});
				if (stopping_) return;
				if (wantLocal_)
				{
					doLocal    = true;
					gen        = localGen_;
					wantLocal_ = false;
				}
				else
				{
					doLookup     = true;
					gen          = lookupGen_;
					rev          = lookupRev_;
					query        = lookupQuery_;
					consumedRev_ = lookupRev_;
				}
			}

			PrincipalDirectoryResult res;
			res.generation = gen;
			if (doLocal)
			{
				res.local      = EnumerateLocalPrincipals();
				res.localReady = true;
			}
			else if (doLookup)
			{
				// Skip stale queries before hitting the network — a flood of
				// keystrokes only resolves the freshest one.
				bool stale = false;
				{
					std::lock_guard lock(mutex_);
					stale = rev != lookupRev_ || stopping_;
				}
				if (stale) continue;
				if (auto hit = LookupPrincipalByName(query))
				{
					res.hasDomainResult = true;
					res.domainResult    = *hit;
					res.domainQuery     = query;
				}
			}
			{
				std::lock_guard lock(mutex_);
				result_ = std::move(res);
			}
			if (notifyHwnd_)
				PostMessageW(
					notifyHwnd_,
					WM_APP_FILES_PROPS_PRINCIPALS,
					static_cast<WPARAM>(gen & 0xFFFFFFFFu),
					0);
		}
	}

	mutable std::mutex       mutex_;
	std::condition_variable  cv_;
	HWND                     notifyHwnd_{nullptr};
	bool                     stopping_{false};
	bool                     wantLocal_{false};
	uint64_t                 localGen_{0};
	uint64_t                 lookupGen_{0};
	uint64_t                 lookupRev_{0};
	uint64_t                 consumedRev_{0};
	std::wstring             lookupQuery_;
	PrincipalDirectoryResult result_;
	std::thread              thread_;
};
