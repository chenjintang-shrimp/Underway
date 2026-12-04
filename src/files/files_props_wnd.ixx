module;
#include <Windows.h>
#include <WindowsX.h>
#include <dwmapi.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

export module files.props_wnd;
import shell.layout;
import shell.color;
import shell.d2d;
import shell.anim;
import shell.ui_core;
import shell.popup_menu;
import shell.ime;
import files.model;
import files.backend;
import files.transfer;
import files.props_model;
import files.props_ui;
import files.size_scan;
import files.acl;

// ---------------------------------------------------------------------------
// files.props_wnd — the standalone Alt+Enter Properties window. Multiple
// concurrent instances are supported side by side; each owns its D2D surface,
// workers, IME controller and popup. The main window is notified of mutations
// through WM_APP_FILES_MUTATED with directories funnelled through the shared
// TakePropsMutatedDirectories() drain.
// ---------------------------------------------------------------------------

export constexpr wchar_t kPropsWndClassName[] = L"UnderwayFilesPropsWnd";

namespace propswnd_detail
{
	struct UndoEntry
	{
		std::vector<uint8_t> blob;
		bool                 daclProtected{false};
	};

	enum class PopupMode { None, Scope, InitialPerm };

	struct PropsWindowInstance
	{
		HWND             hwnd{nullptr};
		HWND             ownerHwnd{nullptr};
		PropertiesModel  model;
		PropsRenderState rs;
		PropsPage        page{PropsPage::General};
		uint64_t         generation{1};

		D2DContext d2d;
		Animator   anim;
		FrameClock clock;
		UiInput    input;
		bool       trackingMouse{false};
		float      frameW{448.f}, frameH{512.f};

		ImeController ime;
		size_t        searchCaret{0};
		float         caretTime{0.f};

		PopupMenuWindow popup;
		bool            popupCreated{false};
		PopupMode       popupMode{PopupMode::None};
		int             popupRowIndex{-1};

		SizeScanWorker           sizeScan;
		FileHashWorker           hashWorker;
		AclWorker                acl;
		PrincipalDirectoryWorker principals;

		std::vector<UndoEntry> undoStack;
		bool                   parentJustCopied{false};
		float                  copyFeedbackTime{0.f};
		bool                   shaCopied{false};
		float                  shaCopyTime{0.f};

		// Press/release symmetry capture.
		PropsHitKind pressKind{PropsHitKind::None};
		int          pressIndex{-1}, pressRight{-1}, pressSegment{-1};
		bool         mouseCapture{false};
	};
}

namespace propswnd_detail
{
	inline std::mutex &RegistryMutex()
	{
		static std::mutex m;
		return m;
	}

	inline std::unordered_map<HWND, std::unique_ptr<PropsWindowInstance> > &Registry()
	{
		static std::unordered_map<HWND, std::unique_ptr<PropsWindowInstance> > r;
		return r;
	}

	inline std::mutex &MutationMutex()
	{
		static std::mutex m;
		return m;
	}

	inline std::vector<std::wstring> &MutationDirs()
	{
		static std::vector<std::wstring> v;
		return v;
	}

	inline float DipScale(HWND hwnd)
	{
		const UINT dpi = GetDpiForWindow(hwnd);
		return 96.f / (dpi ? static_cast<float>(dpi) : 96.f);
	}

	inline float MouseXDip(HWND hwnd, LPARAM lParam)
	{
		return static_cast<float>(GET_X_LPARAM(lParam)) * DipScale(hwnd);
	}

	inline float MouseYDip(HWND hwnd, LPARAM lParam)
	{
		return static_cast<float>(GET_Y_LPARAM(lParam)) * DipScale(hwnd);
	}

	inline std::wstring ParentDir(std::wstring_view path)
	{
		std::wstring p(path);
		while (p.size() > 1 && p.back() == L'\\') p.pop_back();
		const size_t sep = p.find_last_of(L'\\');
		if (sep == std::wstring::npos || sep == 0) return {};
		if (sep == 2 && p[1] == L':') return p.substr(0, 3);
		return p.substr(0, sep);
	}

	inline std::wstring BaseName(std::wstring_view path)
	{
		std::wstring p(path);
		while (p.size() > 1 && p.back() == L'\\') p.pop_back();
		const size_t sep = p.find_last_of(L'\\');
		return sep == std::wstring::npos ? p : p.substr(sep + 1);
	}
}

// Drain accumulated mutation directories — the main window's
// WM_APP_FILES_MUTATED handler folds these into its reload pass.
export std::vector<std::wstring> TakePropsMutatedDirectories()
{
	std::lock_guard lock(propswnd_detail::MutationMutex());
	return std::exchange(propswnd_detail::MutationDirs(), {});
}

namespace propswnd_detail
{
	inline void NotifyMutated(const std::vector<std::wstring> &paths)
	{
		std::lock_guard lock(MutationMutex());
		auto &          dirs = MutationDirs();
		for (const auto &p: paths)
		{
			std::wstring dir = ParentDir(p);
			if (dir.empty()) dir = p;
			bool seen = false;
			for (const auto &d: dirs)
				if (_wcsicmp(d.c_str(), dir.c_str()) == 0)
				{
					seen = true;
					break;
				}
			if (!seen) dirs.push_back(std::move(dir));
		}
	}

	// --- forward decls ---
	void RenderProps(PropsWindowInstance &w);

	void ReloadAcl(PropsWindowInstance &w, bool forceReload = false);

	void PostAclOp(PropsWindowInstance &w, AclOp op);

	void ApplyAclResult(PropsWindowInstance &w);

	// --- model bootstrapping -----------------------------------------------------

	inline void RefreshTargetMetadata(PropsWindowInstance &w)
	{
		auto &m          = w.model;
		m.mtimeUtc       = m.ctimeUtc    = 0;
		m.readOnly       = m.hidden      = false;
		m.mixedReadOnly  = m.mixedHidden = false;
		bool first       = true;
		bool anyReadOnly = false, allReadOnly = true;
		bool anyHidden   = false, allHidden   = true;
		for (const auto &path: m.targetPaths)
		{
			WIN32_FILE_ATTRIBUTE_DATA attrs{};
			if (!GetFileAttributesExW(
				path.c_str(),
				GetFileExInfoStandard,
				&attrs)) continue;
			if (first)
			{
				m.mtimeUtc = (static_cast<uint64_t>(attrs.ftLastWriteTime.dwHighDateTime)
							<< 32) |
						attrs.ftLastWriteTime.dwLowDateTime;
				m.ctimeUtc = (static_cast<uint64_t>(attrs.ftCreationTime.dwHighDateTime)
							<< 32) |
						attrs.ftCreationTime.dwLowDateTime;
				first = false;
			}
			const bool ro = (attrs.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0;
			const bool hi = (attrs.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) != 0;
			anyReadOnly   |= ro;
			allReadOnly   &= ro;
			anyHidden     |= hi;
			allHidden     &= hi;
		}
		m.readOnly      = anyReadOnly;
		m.hidden        = anyHidden;
		m.mixedReadOnly = anyReadOnly != allReadOnly;
		m.mixedHidden   = anyHidden != allHidden;
		if (m.isMulti)
		{
			// multi: single-value switches stay OFF on mixed state.
			if (m.mixedReadOnly) m.readOnly = false;
			if (m.mixedHidden) m.hidden = false;
		}
	}

	inline void StartSizeScan(PropsWindowInstance &w)
	{
		w.model.sizeScanning = true;
		w.model.sizeScanDone = false;
		w.model.logicalBytes = w.model.onDiskBytes = 0;
		w.model.fileCount    = w.model.folderCount = 0;
		w.sizeScan.Start(w.hwnd, w.generation, w.model.targetPaths);
	}

	// --- ACL write plumbing ------------------------------------------------------

	// Push the exact pre-image onto the undo stack, then post the op.
	inline void PostAclOpWithUndo(
		PropsWindowInstance &       w,
		AclOp                       op,
		const std::vector<uint8_t> &preImage,
		bool                        preProtected)
	{
		if (!preImage.empty())
			w.undoStack.push_back({preImage, preProtected});
		PostAclOp(w, std::move(op));
	}

	inline void PostAclOp(PropsWindowInstance &w, AclOp op)
	{
		w.model.aclBusy = true;
		w.acl.Post(std::move(op), w.generation);
		InvalidateRect(w.hwnd, nullptr, FALSE);
	}

	inline void ReloadAcl(PropsWindowInstance &w, bool forceReload)
	{
		(void) forceReload;
		if (w.model.isMulti) return; // no Access page for multi-selection
		AclOp op;
		op.opType       = 0;
		op.paths        = {w.model.targetPaths[0]};
		w.model.aclBusy = true;
		w.acl.Post(std::move(op), w.generation);
	}

	// Fold a freshly loaded snapshot into the model, preserving UI state
	// (expansion) by SID.
	inline void AdoptSnapshot(PropsWindowInstance &w, const SecuritySnapshot &snap)
	{
		auto &                    m = w.model;
		std::vector<std::wstring> expandedSids;
		for (const auto &row: m.principals)
			if (row.expanded) expandedSids.push_back(row.sidString);
		m.ownerSid          = snap.ownerSid;
		m.ownerName         = snap.ownerName;
		m.inheritFromParent = snap.inheritFromParent;
		m.principals        = snap.rows;
		for (auto &row: m.principals)
			for (const auto &sid: expandedSids)
				if (_wcsicmp(row.sidString.c_str(), sid.c_str()) == 0)
					row.expanded = true;
		m.aclLoaded    = snap.ok;
		m.aclErrorText = snap.ok ? std::wstring{} : snap.errorText;
		m.undoDepth    = w.undoStack.size();
	}

	inline void ApplyAclResult(PropsWindowInstance &w)
	{
		AclOpResult res = w.acl.TakeResult();
		if (res.generation != w.generation) return;
		w.model.aclBusy = false;
		if (res.uacCancelled)
		{
			// Clean revert: state reloads from disk — toggles fall back.
			ReloadAcl(w);
			RefreshTargetMetadata(w);
			InvalidateRect(w.hwnd, nullptr, FALSE);
			return;
		}
		if (res.snapshot.ok)
			AdoptSnapshot(w, res.snapshot);
		else if (!res.ok)
			w.model.aclErrorText = res.errorText;
		else
			w.model.aclErrorText.clear();

		if (res.opType != 0 && res.ok)
		{
			// Successful mutation: refresh attributes + notify the main window.
			RefreshTargetMetadata(w);
			NotifyMutated(w.model.targetPaths);
			if (w.ownerHwnd)
				PostMessageW(w.ownerHwnd, WM_APP_FILES_MUTATED, 0, 0);
		}
		InvalidateRect(w.hwnd, nullptr, FALSE);
	}

	// Translate the current rows into a DACL write for ONE principal.
	//   protectNow — protection state the write must establish.
	inline void RequestRowWrite(
		PropsWindowInstance &w,
		size_t               rowIndex,
		bool                 confirmLockout)
	{
		(void) confirmLockout;
		auto &m = w.model;
		if (rowIndex >= m.principals.size() || m.targetPaths.empty()) return;
		const PrincipalAccessRow &row = m.principals[rowIndex];

		const auto [allow, deny] = EncodeTriPermToMasks(row.rights, m.isDirectory);
		const auto preSnap = LoadSecuritySnapshot(m.targetPaths[0]);
		std::vector<uint8_t> blob = BuildUpdatedSdBlob(
			preSnap.selfRelativeBlob,
			row.sidString,
			allow,
			deny,
			row.scope,
			!m.inheritFromParent);
		if (blob.empty() || preSnap.selfRelativeBlob.empty())
		{
			m.aclErrorText = L"Unable to compose the security descriptor";
			InvalidateRect(w.hwnd, nullptr, FALSE);
			return;
		}
		AclOp op;
		op.opType        = static_cast<int>(AclJobOp::SetDacl);
		op.paths         = {m.targetPaths[0]};
		op.blob          = blob;
		op.daclProtected = !m.inheritFromParent;
		PostAclOpWithUndo(
			w,
			std::move(op),
			preSnap.selfRelativeBlob,
			!preSnap.inheritFromParent);
	}

	// --- rendering ----------------------------------------------------------------

	inline float ExpandTFor(void *ctx, size_t row)
	{
		auto &      w         = *static_cast<PropsWindowInstance *>(ctx);
		const auto &principal = w.model.principals[row];
		return w.anim.TweenFloat(
			AnimId::MakeKey("props.expand", AnimId::HashWide(principal.sidString)),
			principal.expanded ? 1.f : 0.f,
			0.20f,
			ease::GnomeStandard);
	}

	inline void RenderProps(PropsWindowInstance &w)
	{
		if (!w.d2d.BeginFrame(w.hwnd)) return;
		RECT rc{};
		GetClientRect(w.hwnd, &rc);
		w.frameW = static_cast<float>(rc.right - rc.left) * DipScale(w.hwnd);
		w.frameH = static_cast<float>(rc.bottom - rc.top) * DipScale(w.hwnd);

		const float dt = w.clock.Tick();
		w.anim.BeginFrame(dt);
		auto stepScroll = [&](float &scroll, float &velocity, float target)
		{
			if (!w.anim.AnimationsEnabled())
			{
				scroll   = target;
				velocity = 0.f;
			}
			else if (scroll != target || velocity != 0.f) SpringStep(
				scroll,
				velocity,
				target,
				kScrollSpring,
				dt);
		};
		stepScroll(w.rs.generalScroll, w.rs.generalScrollVel, w.rs.generalScrollTarget);
		stepScroll(w.rs.accessScroll, w.rs.accessScrollVel, w.rs.accessScrollTarget);
		stepScroll(w.rs.addScroll, w.rs.addScrollVel, w.rs.addScrollTarget);
		const auto general = ComputePropsLayout(
			w.model,
			PropsPage::General,
			w.rs.generalScroll,
			ExpandTFor,
			&w);
		const auto access = ComputePropsLayout(
			w.model,
			PropsPage::Access,
			w.rs.accessScroll,
			ExpandTFor,
			&w);
		const auto add = ComputePropsLayout(
			w.model,
			PropsPage::AddPrincipal,
			w.rs.addScroll,
			ExpandTFor,
			&w);
		w.rs.generalScrollTarget = ClampPropsScroll(
			w.rs.generalScrollTarget,
			general.generalContentH,
			general.viewport.h);
		w.rs.accessScrollTarget = ClampPropsScroll(
			w.rs.accessScrollTarget,
			access.accessContentH,
			access.principalsClip.h);
		w.rs.addScrollTarget = ClampPropsScroll(
			w.rs.addScrollTarget,
			add.addContentH,
			add.candidateClip.h);
		w.caretTime += dt;
		if (w.parentJustCopied)
		{
			w.copyFeedbackTime += dt;
			if (w.copyFeedbackTime > 1.2f)
			{
				w.parentJustCopied = false;
				w.copyFeedbackTime = 0.f;
			}
		}
		if (w.shaCopied)
		{
			w.shaCopyTime += dt;
			if (w.shaCopyTime > 1.2f)
			{
				w.shaCopied   = false;
				w.shaCopyTime = 0.f;
			}
		}
		w.model.sha256JustCopied = w.shaCopied;

		UiContext ui{w.d2d, w.anim, w.input};
		w.rs.spinPhase       = std::fmod(w.rs.spinPhase + dt * 1.4f, 1.f);
		w.rs.searchPreedit   = w.ime.preedit;
		w.rs.searchCaret     = w.searchCaret;
		w.rs.searchCaretTime = w.caretTime;
		RenderPropsFrame(ui, w.model, w.page, w.rs);
		w.anim.EndFrame();
		w.input.clicked = false;
		w.d2d.EndFrame();
	}

	inline bool NeedsFramePump(const PropsWindowInstance &w)
	{
		return w.anim.HasActiveAnimations() || w.model.aclBusy ||
				(w.page == PropsPage::AddPrincipal && w.rs.searchFocused) ||
				w.rs.generalScroll != w.rs.generalScrollTarget || w.rs.generalScrollVel !=
				0.f ||
				w.rs.accessScroll != w.rs.accessScrollTarget || w.rs.accessScrollVel !=
				0.f ||
				w.rs.addScroll != w.rs.addScrollTarget || w.rs.addScrollVel != 0.f;
	}

	// --- popup plumbing -----------------------------------------------------------

	inline void OpenScopePopup(PropsWindowInstance &w, int rowIndex, Rect anchorDip)
	{
		auto &m = w.model;
		if (!w.popupCreated || rowIndex < 0 || rowIndex >= static_cast<int>(m.principals.
			size()))
			return;
		std::vector<PopupMenuItem> items;
		const AclScope current = m.principals[static_cast<size_t>(rowIndex)].scope;
		for (size_t i = 0; i < kAclScopeNames.size(); ++i)
		{
			PopupMenuItem item;
			item.id        = static_cast<int>(i);
			item.label     = std::wstring(kAclScopeNames[i]);
			item.checkable = true;
			item.checked   = static_cast<size_t>(current) == i;
			items.push_back(std::move(item));
		}
		w.popupMode     = PopupMode::Scope;
		w.popupRowIndex = rowIndex;
		POINT pt{
			static_cast<LONG>((anchorDip.x + anchorDip.w * 0.5f) / DipScale(w.hwnd)),
			static_cast<LONG>((anchorDip.y + anchorDip.h) / DipScale(w.hwnd))
		};
		ClientToScreen(w.hwnd, &pt);
		w.popup.Show(std::move(items), pt.x, pt.y);
	}

	inline void OpenInitialPermPopup(PropsWindowInstance &w, Rect anchorDip)
	{
		if (!w.popupCreated) return;
		std::vector<PopupMenuItem> items;
		for (size_t i = 0; i < kInitialPermNames.size(); ++i)
		{
			PopupMenuItem item;
			item.id        = static_cast<int>(i);
			item.label     = std::wstring(kInitialPermNames[i]);
			item.checkable = true;
			item.checked   = static_cast<size_t>(w.model.initialPerm) == i;
			items.push_back(std::move(item));
		}
		w.popupMode = PopupMode::InitialPerm;
		POINT pt{
			static_cast<LONG>((anchorDip.x + anchorDip.w * 0.5f) / DipScale(w.hwnd)),
			static_cast<LONG>((anchorDip.y + anchorDip.h) / DipScale(w.hwnd))
		};
		ClientToScreen(w.hwnd, &pt);
		w.popup.Show(std::move(items), pt.x, pt.y);
	}

	inline void ApplyPopupSelection(PropsWindowInstance &w, int id)
	{
		if (w.popupMode == PopupMode::Scope && w.popupRowIndex >= 0 &&
			w.popupRowIndex < static_cast<int>(w.model.principals.size()))
		{
			auto &         row = w.model.principals[static_cast<size_t>(w.popupRowIndex)];
			const AclScope next = static_cast<AclScope>(id);
			if (next != row.scope)
			{
				row.scope = next;
				RequestRowWrite(w, static_cast<size_t>(w.popupRowIndex), false);
			}
		}
		else if (w.popupMode == PopupMode::InitialPerm)
		{
			w.model.initialPerm = static_cast<InitialPerm>(id);
		}
		w.popupMode     = PopupMode::None;
		w.popupRowIndex = -1;
		InvalidateRect(w.hwnd, nullptr, FALSE);
	}

	// --- Add-principal flow ---------------------------------------------------------

	inline void RefilterCandidates(PropsWindowInstance &w)
	{
		std::vector<std::wstring> exclude;
		for (const auto &row: w.model.principals)
			exclude.push_back(row.sidString);
		w.model.filteredCandidates =
				FilterPrincipalCandidates(w.model.candidates, w.model.addQuery, exclude);
	}

	inline void EnterAddPrincipal(PropsWindowInstance &w, AddPrincipalMode mode)
	{
		w.page          = PropsPage::AddPrincipal;
		w.model.addMode = mode;
		w.model.addQuery.clear();
		w.searchCaret = 0;
		w.ime.ClearPreedit();
		for (auto &c: w.model.candidates) c.selected = false;
		RefilterCandidates(w);
		w.rs.addScroll     = w.rs.addScrollTarget = w.rs.addScrollVel = 0.f;
		w.rs.searchFocused = true;
		if (w.model.candidates.empty())
			w.principals.LoadLocal(w.generation);
		InvalidateRect(w.hwnd, nullptr, FALSE);
	}

	// Batch-add the selected candidates with the chosen initial rights.
	inline void CommitAddPrincipals(PropsWindowInstance &w)
	{
		auto &              m = w.model;
		std::vector<size_t> chosen;
		for (size_t i = 0; i < m.candidates.size(); ++i)
			if (m.candidates[i].selected) chosen.push_back(i);
		if (chosen.empty()) return;

		if (m.addMode == AddPrincipalMode::ChangeOwner)
		{
			// Single-select: write ownership (+ optional recursion), then leave.
			const auto &cand = m.candidates[chosen.front()];
			AclOp       op;
			op.opType          = static_cast<int>(AclJobOp::SetOwner);
			op.paths           = {m.targetPaths[0]};
			op.sid             = cand.sidString;
			op.recursive       = m.replaceOwnerOnSubcontainers;
			const auto preSnap = LoadSecuritySnapshot(m.targetPaths[0]);
			PostAclOpWithUndo(
				w,
				std::move(op),
				preSnap.selfRelativeBlob,
				!preSnap.inheritFromParent);
			w.page = PropsPage::Access;
			return;
		}

		// AddAccess: seed rows and issue ONE DACL rewrite carrying every new
		// principal's initial rights.
		const auto initial = InitialPermRights(m.initialPerm);
		for (size_t idx: chosen)
		{
			const auto &       cand = m.candidates[idx];
			PrincipalAccessRow row;
			row.sidString   = cand.sidString;
			row.displayName = cand.name;
			row.domain      = cand.domain;
			row.isGroup     = cand.isGroup;
			row.rights      = initial;
			row.scope       = AclScope::ThisAndSubfoldersAndFiles;
			m.principals.push_back(row);
		}
		// Compose one blob replacing/adding every chosen SID at once: fold
		// each into a merged mask union keyed off the model rows.
		const auto           preSnap = LoadSecuritySnapshot(m.targetPaths[0]);
		std::vector<uint8_t> blob    = preSnap.selfRelativeBlob;
		for (size_t idx: chosen)
		{
			const auto &cand          = m.candidates[idx];
			const auto  [allow, deny] = EncodeTriPermToMasks(initial, m.isDirectory);
			blob                      = BuildUpdatedSdBlob(
				blob,
				cand.sidString,
				allow,
				deny,
				AclScope::ThisAndSubfoldersAndFiles,
				!m.inheritFromParent);
			if (blob.empty()) break;
		}
		if (!blob.empty())
		{
			AclOp op;
			op.opType        = static_cast<int>(AclJobOp::SetDacl);
			op.paths         = {m.targetPaths[0]};
			op.blob          = blob;
			op.daclProtected = !m.inheritFromParent;
			PostAclOpWithUndo(
				w,
				std::move(op),
				preSnap.selfRelativeBlob,
				!preSnap.inheritFromParent);
		}
		w.page = PropsPage::Access;
		InvalidateRect(w.hwnd, nullptr, FALSE);
	}

	// --- tri-state segment interaction -----------------------------------------------

	inline void HandleSegmentClick(
		PropsWindowInstance &w,
		int                  rowIndex,
		int                  right,
		int                  segment)
	{
		auto &m = w.model;
		if (rowIndex < 0 || rowIndex >= static_cast<int>(m.principals.size())) return;
		auto &row = m.principals[static_cast<size_t>(rowIndex)];
		if (right < 0 || right >= static_cast<int>(kAclRightCount)) return;
		const TriPerm target = segment == 0
			                       ? TriPerm::Deny
			                       : segment == 1
				                         ? TriPerm::Unset
				                         : TriPerm::Allow;
		// Clicking the ACTIVE segment unsets the right.
		const TriPerm applied = row.rights[right] == target ? TriPerm::Unset : target;
		ApplyTriPermToggle(row.rights, static_cast<AclRight>(right), applied);

		// Self-lockout guard: raise the inline strip instead of writing.
		if (!WouldSelfLockout(
			m.selfSid,
			m.selfGroupSids,
			m.principals,
			m.inheritFromParent))
		{
			RequestRowWrite(w, static_cast<size_t>(rowIndex), false);
		}
		else
		{
			m.lockoutConfirmPending = true;
		}
		InvalidateRect(w.hwnd, nullptr, FALSE);
	}

	// --- window procedure ------------------------------------------------------------

	LRESULT CALLBACK PropsWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
	{
		auto lookup = [&]() -> PropsWindowInstance *
		{
			std::lock_guard lock(RegistryMutex());
			auto            it = Registry().find(hwnd);
			return it == Registry().end() ? nullptr : it->second.get();
		};

		switch (msg)
		{
			case WM_NCCALCSIZE:
				if (wParam) return 0;
				break;

			case WM_NCHITTEST:
			{
				POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
				ScreenToClient(hwnd, &pt);
				const float scale = DipScale(hwnd);
				const float x     = static_cast<float>(pt.x) * scale;
				const float y     = static_cast<float>(pt.y) * scale;
				if (y < kPropsHeaderH)
				{
					// Interactive chrome stays client; empty header pixels drag.
					if (auto *w = lookup())
					{
						const PropsLayout L = ComputePropsLayout(
							w->model,
							w->page,
							0.f,
							ExpandTFor,
							w);
						if (L.closeBtn.Contains(x, y) || L.segGeneral.Contains(x, y) ||
							L.segAccess.Contains(x, y) || L.backBtn.Contains(x, y) ||
							L.headerAction.Contains(x, y))
							return HTCLIENT;
					}
					return HTCAPTION;
				}
				return HTCLIENT;
			}

			case WM_ERASEBKGND:
				return 1;

			case WM_PAINT:
			{
				PAINTSTRUCT ps{};
				BeginPaint(hwnd, &ps);
				if (auto *w = lookup()) RenderProps(*w);
				EndPaint(hwnd, &ps);
				return 0;
			}

			case WM_SIZE:
				if (auto *w = lookup())
				{
					w->d2d.Resize(LOWORD(lParam), HIWORD(lParam));
					InvalidateRect(hwnd, nullptr, FALSE);
				}
				return 0;

			case WM_DPICHANGED:
				if (auto *w = lookup())
				{
					w->d2d.SetDpi(static_cast<float>(HIWORD(wParam)));
					const RECT *suggested = reinterpret_cast<const RECT *>(lParam);
					SetWindowPos(
						hwnd,
						nullptr,
						suggested->left,
						suggested->top,
						suggested->right - suggested->left,
						suggested->bottom - suggested->top,
						SWP_NOZORDER | SWP_NOACTIVATE);
					InvalidateRect(hwnd, nullptr, FALSE);
				}
				return 0;

			case WM_MOUSEMOVE:
				if (auto *w = lookup())
				{
					if (!w->trackingMouse)
					{
						TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
						TrackMouseEvent(&tme);
						w->trackingMouse = true;
					}
					w->input.mouseX = MouseXDip(hwnd, lParam);
					w->input.mouseY = MouseYDip(hwnd, lParam);
					InvalidateRect(hwnd, nullptr, FALSE);
				}
				return 0;

			case WM_MOUSELEAVE:
				if (auto *w = lookup())
				{
					w->trackingMouse = false;
					w->input.mouseX  = w->input.mouseY = -1.f;
					InvalidateRect(hwnd, nullptr, FALSE);
				}
				return 0;

			case WM_MOUSEWHEEL:
				if (auto *w = lookup())
				{
					POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
					ScreenToClient(hwnd, &pt);
					const float scale = DipScale(hwnd);
					const float x     = static_cast<float>(pt.x) * scale;
					const float y     = static_cast<float>(pt.y) * scale;
					const float delta = static_cast<float>(GET_WHEEL_DELTA_WPARAM(wParam))
							/ WHEEL_DELTA * 36.f;
					if (w->page == PropsPage::General)
					{
						const PropsLayout L = ComputePropsLayout(
							w->model,
							w->page,
							w->rs.generalScroll,
							ExpandTFor,
							w);
						w->rs.generalScrollTarget = ClampPropsScroll(
							w->rs.generalScrollTarget - delta,
							L.generalContentH,
							L.viewport.h);
					}
					else if (w->page == PropsPage::Access)
					{
						const PropsLayout L = ComputePropsLayout(
							w->model,
							w->page,
							w->rs.accessScroll,
							ExpandTFor,
							w);
						w->rs.accessScrollTarget = ClampPropsScroll(
							w->rs.accessScrollTarget - delta,
							L.accessContentH,
							L.principalsClip.h);
					}
					else
					{
						const PropsLayout L = ComputePropsLayout(
							w->model,
							w->page,
							w->rs.addScroll,
							ExpandTFor,
							w);
						w->rs.addScrollTarget = ClampPropsScroll(
							w->rs.addScrollTarget - delta,
							L.addContentH,
							L.candidateClip.h);
					}
					(void) x;
					(void) y;
					InvalidateRect(hwnd, nullptr, FALSE);
				}
				return 0;

			case WM_LBUTTONDOWN:
				if (auto *w = lookup())
				{
					SetCapture(hwnd);
					w->mouseCapture    = true;
					const float x      = MouseXDip(hwnd, lParam);
					const float y      = MouseYDip(hwnd, lParam);
					w->input.mouseX    = x;
					w->input.mouseY    = y;
					w->input.mouseDown = true;
					w->input.pressX    = x;
					w->input.pressY    = y;
					const float scroll = w->page == PropsPage::General
						                     ? w->rs.generalScroll
						                     : w->page == PropsPage::Access
							                       ? w->rs.accessScroll
							                       : w->rs.addScroll;
					const PropsLayout L = ComputePropsLayout(
						w->model,
						w->page,
						scroll,
						ExpandTFor,
						w);
					const PropsHit hit = HitTestPropsUi(L, w->model, w->page, x, y);
					w->pressKind       = hit.kind;
					w->pressIndex      = hit.index;
					w->pressRight      = hit.right;
					w->pressSegment    = hit.segment;
					// Focus contract: anything on the subpage keeps the search
					// entry hot (list interactions never steal IME focus there);
					// the other two pages defocus it entirely.
					if (w->page == PropsPage::AddPrincipal)
						w->rs.searchFocused = hit.kind != PropsHitKind::BackButton &&
								hit.kind != PropsHitKind::CloseButton;
					else
						w->rs.searchFocused = false;
					InvalidateRect(hwnd, nullptr, FALSE);
				}
				return 0;

			case WM_LBUTTONUP:
				if (auto *w = lookup())
				{
					if (w->mouseCapture)
					{
						ReleaseCapture();
						w->mouseCapture = false;
					}
					w->input.mouseDown = false;
					const float x      = MouseXDip(hwnd, lParam);
					const float y      = MouseYDip(hwnd, lParam);
					w->input.mouseX    = x;
					w->input.mouseY    = y;
					const float scroll = w->page == PropsPage::General
						                     ? w->rs.generalScroll
						                     : w->page == PropsPage::Access
							                       ? w->rs.accessScroll
							                       : w->rs.addScroll;
					const PropsLayout L = ComputePropsLayout(
						w->model,
						w->page,
						scroll,
						ExpandTFor,
						w);
					const PropsHit hit   = HitTestPropsUi(L, w->model, w->page, x, y);
					const bool     match = hit.kind == w->pressKind && hit.index == w->
							pressIndex &&
							hit.right == w->pressRight && hit.segment == w->pressSegment
							&&
							hit.kind != PropsHitKind::None;
					w->pressKind = PropsHitKind::None;
					if (!match)
					{
						InvalidateRect(hwnd, nullptr, FALSE);
						return 0;
					}
					auto &m = w->model;
					switch (hit.kind)
					{
						case PropsHitKind::CloseButton:
							DestroyWindow(hwnd);
							return 0;
						case PropsHitKind::SwitcherGeneral:
							w->page = PropsPage::General;
							break;
						case PropsHitKind::SwitcherAccess:
							w->page = PropsPage::Access;
							if (!m.aclLoaded && !m.aclBusy) ReloadAcl(*w);
							break;
						case PropsHitKind::PermissionsLink:
							w->page = PropsPage::Access;
							if (!m.aclLoaded && !m.aclBusy) ReloadAcl(*w);
							break;
						case PropsHitKind::BackButton:
							w->page = PropsPage::Access;
							break;
						case PropsHitKind::HeaderAction:
							CommitAddPrincipals(*w);
							break;
						case PropsHitKind::ParentCopy:
							if (CopyTextToClipboard(hwnd, m.parentPath))
							{
								w->parentJustCopied = true;
								w->copyFeedbackTime = 0.f;
							}
							break;
						case PropsHitKind::Sha256Action:
							if (m.sha256State == Sha256State::Ready)
							{
								if (CopyTextToClipboard(hwnd, m.sha256Hex))
								{
									w->shaCopied   = true;
									w->shaCopyTime = 0.f;
								}
							}
							else if (m.sha256State == Sha256State::Idle || m.sha256State
								== Sha256State::Error)
							{
								m.sha256State    = Sha256State::Computing;
								m.sha256Progress = 0.f;
								w->hashWorker.StartSha256(
									hwnd,
									w->generation,
									m.targetPaths[0]);
							}
							break;
						case PropsHitKind::ReadOnlySwitch:
						case PropsHitKind::HiddenSwitch:
						{
							const bool targetReadOnly = hit.kind ==
							                            PropsHitKind::ReadOnlySwitch
								                            ? !m.readOnly
								                            : m.readOnly;
							const bool targetHidden = hit.kind ==
							                          PropsHitKind::HiddenSwitch
								                          ? !m.hidden
								                          : m.hidden;
							AclOp op;
							op.opType      = static_cast<int>(AclJobOp::SetAttributes);
							op.paths       = m.targetPaths;
							op.setReadOnly = hit.kind == PropsHitKind::ReadOnlySwitch;
							op.readOnly    = targetReadOnly;
							op.setHidden   = hit.kind == PropsHitKind::HiddenSwitch;
							op.hidden      = targetHidden;
							// Optimistic flip — the post-op metadata refresh confirms.
							if (op.setReadOnly)
							{
								m.readOnly      = targetReadOnly;
								m.mixedReadOnly = false;
							}
							if (op.setHidden)
							{
								m.hidden      = targetHidden;
								m.mixedHidden = false;
							}
							PostAclOp(*w, std::move(op));
							break;
						}
						case PropsHitKind::TakeButton:
						{
							AclOp op;
							op.opType          = static_cast<int>(AclJobOp::TakeOwner);
							op.paths           = {m.targetPaths[0]};
							op.recursive       = m.replaceOwnerOnSubcontainers;
							const auto preSnap = LoadSecuritySnapshot(m.targetPaths[0]);
							PostAclOpWithUndo(
								*w,
								std::move(op),
								preSnap.selfRelativeBlob,
								!preSnap.inheritFromParent);
							break;
						}
						case PropsHitKind::ChangeButton:
							EnterAddPrincipal(*w, AddPrincipalMode::ChangeOwner);
							break;
						case PropsHitKind::ReplaceOwnerSwitch:
							m.replaceOwnerOnSubcontainers = !m.
									replaceOwnerOnSubcontainers;
							break;
						case PropsHitKind::InheritSwitch:
						{
							m.inheritFromParent = !m.inheritFromParent;
							// Pure protection-bit write: targetSid empty preserves ACEs.
							const auto preSnap = LoadSecuritySnapshot(m.targetPaths[0]);
							std::vector<uint8_t> blob = BuildUpdatedSdBlob(
								preSnap.selfRelativeBlob,
								L"",
								0,
								0,
								AclScope::ThisOnly,
								!m.inheritFromParent);
							if (!blob.empty() && !preSnap.selfRelativeBlob.empty())
							{
								AclOp op;
								op.opType        = static_cast<int>(AclJobOp::SetDacl);
								op.paths         = {m.targetPaths[0]};
								op.blob          = blob;
								op.daclProtected = !m.inheritFromParent;
								PostAclOpWithUndo(
									*w,
									std::move(op),
									preSnap.selfRelativeBlob,
									!preSnap.inheritFromParent);
							}
							else
							{
								m.inheritFromParent = !m.inheritFromParent; // revert
								m.aclErrorText      =
										L"Unable to compose the security descriptor";
							}
							break;
						}
						case PropsHitKind::PrincipalHeader:
							if (hit.index >= 0 && hit.index < static_cast<int>(m.
								principals.size()))
							{
								auto &row = m.principals[static_cast<size_t>(hit.index)];
								row.expanded = !row.expanded;
								// Clamp scroll after the geometry shift.
								const PropsLayout fresh = ComputePropsLayout(
									m,
									w->page,
									w->rs.accessScroll,
									ExpandTFor,
									w);
								w->rs.accessScrollTarget = ClampPropsScroll(
									w->rs.accessScrollTarget,
									fresh.accessContentH,
									fresh.principalsClip.h);
							}
							break;
						case PropsHitKind::PrincipalSegment:
							HandleSegmentClick(*w, hit.index, hit.right, hit.segment);
							break;
						case PropsHitKind::AppliesCombo:
						{
							const auto &rl = L.principalRows[static_cast<size_t>(hit.
								index)];
							OpenScopePopup(*w, hit.index, rl.appliesCombo);
							break;
						}
						case PropsHitKind::AddPrincipalRow:
							EnterAddPrincipal(*w, AddPrincipalMode::AddAccess);
							break;
						case PropsHitKind::SystemDialogButton:
							if (!m.targetPaths.empty())
								OpenWindowsSecurityDialog(hwnd, m.targetPaths[0]);
							break;
						case PropsHitKind::UndoButton:
							if (!w->undoStack.empty() && !m.aclBusy)
							{
								const UndoEntry entry = w->undoStack.back();
								w->undoStack.pop_back();
								AclOp op;
								op.opType        = static_cast<int>(AclJobOp::RestoreSd);
								op.paths         = {m.targetPaths[0]};
								op.blob          = entry.blob;
								op.includeOwner  = true;
								op.daclProtected = entry.daclProtected;
								m.undoDepth      = w->undoStack.size();
								// Restore is NOT itself undoable — the stack unwinds.
								PostAclOp(*w, std::move(op));
							}
							break;
						case PropsHitKind::LockoutYes:
							m.lockoutConfirmPending = false;
							// Apply the pending rows as-is.
							for (size_t i = 0; i < m.principals.size(); ++i)
							{
								RequestRowWrite(*w, i, true);
								break; // one write covers the whole pending DACL state
							}
							break;
						case PropsHitKind::LockoutNo:
							m.lockoutConfirmPending = false;
							ReloadAcl(*w, true); // revert the visual edit from disk
							break;
						case PropsHitKind::SearchEntry:
							w->rs.searchFocused = true;
							break;
						case PropsHitKind::CandidateRow:
						case PropsHitKind::CandidateCheck:
							if (hit.index >= 0 && hit.index < static_cast<int>(m.
								filteredCandidates.size()))
							{
								const size_t candIdx = m.filteredCandidates[static_cast<
									size_t>(hit.index)];
								auto &cand = m.candidates[candIdx];
								if (m.addMode == AddPrincipalMode::ChangeOwner)
								{
									// radio behaviour
									for (auto &c: m.candidates) c.selected = false;
									cand.selected = true;
								}
								else
								{
									cand.selected = !cand.selected;
								}
							}
							break;
						case PropsHitKind::InitialPermCombo:
							OpenInitialPermPopup(*w, L.initialPermCombo);
							break;
						default:
							break;
					}
					InvalidateRect(hwnd, nullptr, FALSE);
				}
				return 0;

			case WM_KEYDOWN:
				if (auto *w = lookup())
				{
					auto &m = w->model;
					if (wParam == VK_ESCAPE)
					{
						if (w->page == PropsPage::AddPrincipal) w->page =
								PropsPage::Access;
						else if (m.lockoutConfirmPending)
						{
							m.lockoutConfirmPending = false;
							ReloadAcl(*w, true);
						}
						else DestroyWindow(hwnd);
						InvalidateRect(hwnd, nullptr, FALSE);
						return 0;
					}
					if (wParam == L'Z' && (GetKeyState(VK_CONTROL) & 0x8000) != 0 &&
						w->page == PropsPage::Access)
					{
						// Reuse the undo button path.
						if (!w->undoStack.empty() && !m.aclBusy)
						{
							const UndoEntry entry = w->undoStack.back();
							w->undoStack.pop_back();
							AclOp op;
							op.opType        = static_cast<int>(AclJobOp::RestoreSd);
							op.paths         = {m.targetPaths[0]};
							op.blob          = entry.blob;
							op.includeOwner  = true;
							op.daclProtected = entry.daclProtected;
							m.undoDepth      = w->undoStack.size();
							PostAclOp(*w, std::move(op));
						}
						return 0;
					}
					if (wParam == VK_RETURN && w->page == PropsPage::AddPrincipal)
					{
						CommitAddPrincipals(*w);
						return 0;
					}
					// Search-field editing keys.
					if (w->page == PropsPage::AddPrincipal)
					{
						bool    handled = true;
						size_t &caret   = w->searchCaret;
						auto &  query   = m.addQuery;
						switch (wParam)
						{
							case VK_BACK:
								if (caret > 0)
								{
									query.erase(caret - 1, 1);
									--caret;
								}
								break;
							case VK_DELETE:
								if (caret < query.size()) query.erase(caret, 1);
								break;
							case VK_LEFT:
								caret = caret ? caret - 1 : 0;
								break;
							case VK_RIGHT:
								caret = (std::min)(caret + 1, query.size());
								break;
							case VK_HOME:
								caret = 0;
								break;
							case VK_END:
								caret = query.size();
								break;
							default:
								handled = false;
								break;
						}
						if (handled)
						{
							RefilterCandidates(*w);
							if (!query.empty())
								w->principals.Lookup(w->generation, query);
							InvalidateRect(hwnd, nullptr, FALSE);
							return 0;
						}
					}
				}
				return 0;

			case WM_CHAR:
				if (auto *w = lookup())
				{
					if (w->page == PropsPage::AddPrincipal && wParam >= 0x20 && wParam !=
						0x7F)
					{
						auto &        query = w->model.addQuery;
						const wchar_t ch    = static_cast<wchar_t>(wParam);
						query.insert(
							query.begin() + static_cast<ptrdiff_t>(w->searchCaret),
							ch);
						++w->searchCaret;
						w->caretTime = 0.f;
						RefilterCandidates(*w);
						w->principals.Lookup(w->generation, query);
						InvalidateRect(hwnd, nullptr, FALSE);
					}
				}
				return 0;

			case WM_IME_STARTCOMPOSITION:
			case WM_SETFOCUS:
				if (auto *w = lookup())
					if (w->page == PropsPage::AddPrincipal)
					{
						const PropsLayout L = ComputePropsLayout(
							w->model,
							w->page,
							w->rs.addScroll,
							ExpandTFor,
							w);
						const float caretW = w->d2d.MeasureTextWidth(
							std::wstring_view(w->model.addQuery).
							substr(0, w->searchCaret),
							12.5f);
						w->ime.UpdateAnchor(hwnd, L.searchEntry, 36.f + caretW, 20.f);
					}
				return 0;

			case WM_IME_COMPOSITION:
				if (auto *w = lookup())
				{
					if (w->page == PropsPage::AddPrincipal)
					{
						auto ev = w->ime.HandleComposition(hwnd, lParam);
						if (ev.hasCommit)
						{
							auto &query = w->model.addQuery;
							query.insert(
								query.begin() + static_cast<ptrdiff_t>(w->searchCaret),
								ev.committed.begin(),
								ev.committed.end());
							w->searchCaret += ev.committed.size();
							RefilterCandidates(*w);
						}
						const PropsLayout L = ComputePropsLayout(
							w->model,
							w->page,
							w->rs.addScroll,
							ExpandTFor,
							w);
						const float caretW = w->d2d.MeasureTextWidth(
							std::wstring_view(w->model.addQuery).
							substr(0, w->searchCaret),
							12.5f);
						w->ime.UpdateAnchor(hwnd, L.searchEntry, 36.f + caretW, 20.f);
						InvalidateRect(hwnd, nullptr, FALSE);
					}
					return 0;
				}
				break;

			case WM_IME_ENDCOMPOSITION:
				if (auto *w = lookup())
				{
					w->ime.ClearPreedit();
					InvalidateRect(hwnd, nullptr, FALSE);
				}
				return 0;

			case WM_APP_FILES_PROPS_SIZE:
				if (auto *w = lookup())
				{
					const auto snap = w->sizeScan.Snapshot();
					if (snap.generation == w->generation)
					{
						w->model.logicalBytes    = snap.logicalBytes;
						w->model.onDiskBytes     = snap.onDiskBytes;
						w->model.fileCount       = snap.fileCount;
						w->model.folderCount     = snap.folderCount;
						w->model.sizeScanning    = !snap.done;
						w->model.sizeScanDone    = snap.done;
						w->model.sizeScanUsedMft = snap.usedMft;
						InvalidateRect(hwnd, nullptr, FALSE);
					}
				}
				return 0;

			case WM_APP_FILES_PROPS_HASH:
				if (auto *w = lookup())
				{
					const auto snap = w->hashWorker.Snapshot();
					if (snap.generation == w->generation)
					{
						w->model.sha256Progress = snap.fraction;
						if (snap.done)
						{
							w->model.sha256State = snap.error
								                       ? Sha256State::Error
								                       : Sha256State::Ready;
							if (!snap.error) w->model.sha256Hex = snap.hexDigest;
						}
						InvalidateRect(hwnd, nullptr, FALSE);
					}
				}
				return 0;

			case WM_APP_FILES_PROPS_ACL:
				if (auto *w = lookup())
					ApplyAclResult(*w);
				return 0;

			case WM_APP_FILES_PROPS_PRINCIPALS:
				if (auto *w = lookup())
				{
					auto res = w->principals.TakeResult();
					if (res.localReady)
					{
						// Merge into the cache, preserving per-candidate selection.
						for (auto &fresh: res.local)
						{
							bool found = false;
							for (auto &existing: w->model.candidates)
								if (_wcsicmp(
									existing.sidString.c_str(),
									fresh.sidString.c_str()) == 0)
								{
									existing.name     = fresh.name;
									existing.domain   = fresh.domain;
									existing.subtitle = fresh.subtitle;
									existing.isGroup  = fresh.isGroup;
									found             = true;
									break;
								}
							if (!found) w->model.candidates.push_back(std::move(fresh));
						}
						RefilterCandidates(*w);
						InvalidateRect(hwnd, nullptr, FALSE);
					}
					if (res.hasDomainResult)
					{
						bool found = false;
						for (auto &existing: w->model.candidates)
							if (_wcsicmp(
								existing.sidString.c_str(),
								res.domainResult.sidString.c_str()) == 0)
								found = true;
						if (!found)
						{
							w->model.candidates.insert(
								w->model.candidates.begin(),
								res.domainResult);
							RefilterCandidates(*w);
						}
						w->model.principalLookupBusy = false;
						InvalidateRect(hwnd, nullptr, FALSE);
					}
				}
				return 0;

			case WM_CLOSE:
				DestroyWindow(hwnd);
				return 0;

			case WM_DESTROY:
			{
				std::unique_ptr<PropsWindowInstance> victim;
				{
					std::lock_guard lock(RegistryMutex());
					auto            it = Registry().find(hwnd);
					if (it != Registry().end())
					{
						victim = std::move(it->second);
						Registry().erase(it);
					}
				}
				// Workers join here, off the registry lock — teardown after the
				// final paint is the only safe join point.
				if (victim)
				{
					victim->sizeScan.Cancel();
					victim->hashWorker.Cancel();
					victim->acl.Stop();
					victim->principals.Stop();
					victim->popup.Destroy();
				}
				return 0;
			}
		}
		return DefWindowProcW(hwnd, msg, wParam, lParam);
	}

	inline void RegisterPropsClassOnce(HINSTANCE hInstance)
	{
		static bool registered = false;
		if (registered) return;
		WNDCLASSEXW wc{sizeof(wc)};
		wc.style         = CS_HREDRAW | CS_VREDRAW;
		wc.lpfnWndProc   = PropsWndProc;
		wc.hInstance     = hInstance;
		wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
		wc.hbrBackground = nullptr;
		wc.lpszClassName = kPropsWndClassName;
		// Allow duplicate-registration races silently.
		if (RegisterClassExW(&wc) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS)
			registered = true;
	}
}

export bool AnyPropsWindowNeedsFrame()
{
	std::lock_guard lock(propswnd_detail::RegistryMutex());
	for (const auto &[hwnd, inst]: propswnd_detail::Registry())
		if (!IsIconic(hwnd) && propswnd_detail::NeedsFramePump(*inst)) return true;
	return false;
}

export void PumpPropsWindows()
{
	std::lock_guard lock(propswnd_detail::RegistryMutex());
	for (const auto &[hwnd, inst]: propswnd_detail::Registry())
		if (!IsIconic(hwnd) && propswnd_detail::NeedsFramePump(*inst))
		{
			propswnd_detail::RenderProps(*inst);
			ValidateRect(hwnd, nullptr);
		}
}

// Open (or focus) a Properties window for `paths`. `ownerHwnd` receives
// WM_APP_FILES_MUTATED notifications after attribute/ACL writes.
export HWND OpenPropertiesWindow(HWND ownerHwnd, std::vector<std::wstring> paths)
{
	using namespace propswnd_detail;
	if (paths.empty()) return nullptr;

	HINSTANCE hInstance = GetModuleHandleW(nullptr);
	RegisterPropsClassOnce(hInstance);

	// Focus an existing window for the identical target set.
	{
		std::lock_guard lock(RegistryMutex());
		for (const auto &[hwnd, inst]: Registry())
		{
			if (inst->model.targetPaths == paths)
			{
				SetForegroundWindow(hwnd);
				return hwnd;
			}
		}
	}

	auto inst = std::make_unique<PropsWindowInstance>();
	inst->anim.Seed(AnimId::Make("props.enter", 0), 0.f);
	BOOL enabled = TRUE;
	SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0);
	inst->anim.SetAnimationsEnabled(enabled != FALSE);
	inst->rs.expandT        = ExpandTFor;
	inst->rs.expandCtx      = inst.get();
	inst->ownerHwnd         = ownerHwnd;
	inst->model.targetPaths = paths;
	inst->model.isMulti     = paths.size() >= 2;

	// Target shape analysis.
	bool firstSingle = false;
	bool dirAttrs    = false, fileAttrs = false;
	for (const auto &p: paths)
	{
		const DWORD attrs = GetFileAttributesW(p.c_str());
		if (attrs == INVALID_FILE_ATTRIBUTES) continue;
		if (attrs & FILE_ATTRIBUTE_DIRECTORY) dirAttrs = true;
		else fileAttrs                                 = true;
	}
	inst->model.isSingleFile = paths.size() == 1 && fileAttrs && !dirAttrs;
	inst->model.isDirectory  = paths.size() == 1 && dirAttrs;
	if (paths.size() == 1)
	{
		inst->model.displayName = BaseName(paths[0]);
		if (inst->model.displayName.empty()) inst->model.displayName = paths[0];
		inst->model.parentPath = ParentDir(paths[0]);
	}
	QueryCurrentUserSids(inst->model.selfSid, inst->model.selfGroupSids);
	RefreshTargetMetadata(*inst);

	// DPI-aware sizing: the logical client is 448×512 DIP.
	const UINT  dpi     = ownerHwnd ? GetDpiForWindow(ownerHwnd) : 96;
	const float pxScale = (dpi ? static_cast<float>(dpi) : 96.f) / 96.f;
	const int   pxW     = static_cast<int>(kPropsWinW * pxScale + 0.5f);
	const int   pxH     = static_cast<int>(kPropsWinH * pxScale + 0.5f);

	// Centre on the owner window (or the primary work area).
	RECT anchor{};
	if (ownerHwnd) GetWindowRect(ownerHwnd, &anchor);
	else SystemParametersInfoW(SPI_GETWORKAREA, 0, &anchor, 0);
	const int ax = anchor.left + ((anchor.right - anchor.left) - pxW) / 2;
	const int ay = anchor.top + ((anchor.bottom - anchor.top) - pxH) / 2;

	HWND hwnd = CreateWindowExW(
		WS_EX_TOOLWINDOW,
		kPropsWndClassName,
		L"Properties",
		WS_POPUP,
		ax,
		ay,
		pxW,
		pxH,
		nullptr,
		nullptr,
		hInstance,
		nullptr);
	if (!hwnd) return nullptr;

	// GNOME dark frame + rounded corners, matching the main window.
	BOOL dark = TRUE;
	DwmSetWindowAttribute(hwnd, static_cast<DWMWINDOWATTRIBUTE>(20), &dark, sizeof(dark));
	int corner = 2; // DWMWCP_ROUND
	DwmSetWindowAttribute(
		hwnd,
		static_cast<DWMWINDOWATTRIBUTE>(33),
		&corner,
		sizeof(corner));

	inst->hwnd = hwnd;
	inst->d2d.InitIndependent(false, false);
	inst->d2d.SetDpi(static_cast<float>(dpi));
	if (inst->popup.Create(hInstance, false))
	{
		inst->popupCreated   = true;
		HWND captured        = hwnd;
		inst->popup.onSelect = [captured](int id)
		{
			std::lock_guard lock(RegistryMutex());
			auto            it = Registry().find(captured);
			if (it != Registry().end())
				ApplyPopupSelection(*it->second, id);
		};
	}

	{
		std::lock_guard lock(RegistryMutex());
		Registry()[hwnd] = std::move(inst);
	}
	PropsWindowInstance *w = nullptr;
	{
		std::lock_guard lock(RegistryMutex());
		w = Registry()[hwnd].get();
	}

	// Kick the asynchronous pipelines.
	w->acl.Start(hwnd);
	w->principals.Start(hwnd);
	w->principals.LoadLocal(w->generation);
	StartSizeScan(*w);
	if (!w->model.isMulti)
		ReloadAcl(*w);

	RenderProps(*w);
	ShowWindow(hwnd, SW_SHOW);
	UpdateWindow(hwnd);
	return hwnd;
}

// Destroy every open Properties window — main-window shutdown path.
export void CloseAllPropertiesWindows()
{
	std::vector<HWND> handles;
	{
		std::lock_guard lock(propswnd_detail::RegistryMutex());
		for (const auto &[hwnd, inst]: propswnd_detail::Registry())
			handles.push_back(hwnd);
	}
	for (HWND hwnd: handles)
		if (IsWindow(hwnd)) DestroyWindow(hwnd);
}

// True while at least one Properties window is alive.
export bool AnyPropertiesWindowOpen()
{
	std::lock_guard lock(propswnd_detail::RegistryMutex());
	return !propswnd_detail::Registry().empty();
}
