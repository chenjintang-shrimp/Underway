module;
#include <Windows.h>
#include <imm.h>
#include <shlwapi.h>
#include <algorithm>
#include <atomic>
#include <cwchar>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

export module shell.ime_service;
import shell.ime_model;
import shell.sys_status;
import shell.log;

// ---------------------------------------------------------------------------
// shell.ime_service — TSF / IInputSwitchControl language-bar provider.
//
// Primary path: the undocumeted-in-public-but-reverse-engineered
// IInputSwitchControl COM object (the very object explorer's taskbar uses),
// initialized as DesktopXamlClient(7) — probe-verified on Windows 11 26H2
// Build 26300.9974: Init(7) = S_OK, GetProfileCount = S_OK count=3,
// GetCurrentProfile writes exactly 0x70 bytes, GetCurrentImeModeItem 0x28.
//
// Fallback path (no InputSwitchControl, or Init fails — e.g. a missing
// ctfmon.exe session): ITfInputProcessorProfileMgr + IMM32. The IME capsule
// dropdown and Win+Space OSD work identically on both paths.
//
// Every GUID and vtable slot below is hand-declared (clang modules must
// never see INITGUID / msctf.h MIDL decorations) and verified byte-for-byte
// against the 10.0.26100.0 SDK + the Step-0 probe capture.
// ---------------------------------------------------------------------------

// --- GUID literals (SDK-verified) ------------------------------------------
namespace
{
	constexpr GUID kClsIdInputSwitchControl = {
		0xb9bc2a50,
		0x43c3,
		0x41aa,
		{0xa0, 0x86, 0x5d, 0xb1, 0x4e, 0x18, 0x4b, 0xae}
	};
	constexpr GUID kIidIInputSwitchControl = {
		0xb9bc2a50,
		0x43c3,
		0x41aa,
		{0xa0, 0x82, 0x5d, 0xb1, 0x4e, 0x18, 0x4b, 0xae}
	};
	constexpr GUID kIidIInputSwitchCallback = {
		0xb9bc2a50,
		0x43c3,
		0x41aa,
		{0xa0, 0x83, 0x5d, 0xb1, 0x4e, 0x18, 0x4b, 0xae}
	};
	constexpr GUID kClsIdTfInputProcessorProfiles = {
		0x33c53a50,
		0xf456,
		0x4884,
		{0xb0, 0x49, 0x85, 0xfd, 0x64, 0x3e, 0xcf, 0xed}
	};
	constexpr GUID kIidITfInputProcessorProfileMgr = {
		0x71c6e74c,
		0x0f28,
		0x11d8,
		{0xa8, 0x2a, 0x00, 0x06, 0x5b, 0x84, 0x43, 0x5c}
	};
	constexpr GUID kIidITfInputProcessorProfiles = {
		0x1f02b6c5,
		0x7842,
		0x4ee6,
		{0x8a, 0x0b, 0x9a, 0x24, 0x18, 0x3a, 0x95, 0xca}
	};
	constexpr GUID kIidIEnumTfInputProcessorProfiles = {
		0x71c6e74d,
		0x0f28,
		0x11d8,
		{0xa8, 0x2a, 0x00, 0x06, 0x5b, 0x84, 0x43, 0x5c}
	};
	constexpr GUID kClsIdTfLangBarMgr = {
		0xebb08c45,
		0x6c4a,
		0x4fdc,
		{0xae, 0x53, 0x4e, 0xb8, 0xc4, 0xc7, 0xdb, 0x8e}
	};
	constexpr GUID kIidITfLangBarMgr = {
		0x87955690,
		0xe627,
		0x11d2,
		{0x8d, 0xdb, 0x00, 0x10, 0x5a, 0x27, 0x99, 0xb5}
	};
	constexpr GUID kGuidTfCatTipKeyboard = {
		0x34745c63,
		0xb2f0,
		0x4784,
		{0x8b, 0x67, 0x5e, 0x12, 0xc8, 0x70, 0x1a, 0x31}
	};

	constexpr DWORD  kTfProfileTypeInputProcessor = 1;
	constexpr DWORD  kTfProfileTypeKeyboardLayout = 2;
	constexpr DWORD  kTfIppFlagEnabled            = 0x00000002;
	constexpr DWORD  kTfSftHidden                 = 0x00000008;
	constexpr DWORD  kTfIppmfForSession           = 0x20000000;
	constexpr DWORD  kTfIppmfEnableProfile        = 0x00000001;
	constexpr DWORD  kImeCModeNative              = 0x0001;
	// IMC_* control codes live in dimm.h, which is unusable inside clang
	// modules (same conclusion system_status.ixx already reached).
	constexpr WPARAM kImcGetConversionMode        = 0x0001;
	constexpr WPARAM kImcGetOpenStatus            = 0x0005;
	constexpr WPARAM kImcSetConversionMode        = 0x0003;
	constexpr WPARAM kImcSetOpenStatus            = 0x0006;
}

// --- Hand-declared TSF ABI (msctf.h / ctfutb.h verbatim slots) --------------
namespace
{
	// sizeof(TF_INPUTPROCESSORPROFILE) == 88 on x64 (SDK-verified).
	struct TfInputProcessorProfile
	{
		DWORD  dwProfileType;
		LANGID langid;
		CLSID  clsid;
		GUID   guidProfile;
		GUID   catid;
		HKL    hklSubstitute;
		DWORD  dwCaps;
		HKL    hkl;
		DWORD  dwFlags;
	};

	struct IEnumTfInputProcessorProfiles;
	struct ITfInputProcessorProfiles;
	struct ITfLangBarEventSink;
	struct ITfLangBarItemMgr;
	struct IInputSwitchCallbackImpl;

	struct IEnumTfInputProcessorProfilesVtbl
	{
		HRESULT(STDMETHODCALLTYPE *QueryInterface)(
			IEnumTfInputProcessorProfiles *,
			REFIID,
			void **);

		ULONG(STDMETHODCALLTYPE *AddRef)(IEnumTfInputProcessorProfiles *);

		ULONG(STDMETHODCALLTYPE *Release)(IEnumTfInputProcessorProfiles *);

		HRESULT(STDMETHODCALLTYPE *Clone)(
			IEnumTfInputProcessorProfiles *,
			IEnumTfInputProcessorProfiles **);

		HRESULT(STDMETHODCALLTYPE *Next)(
			IEnumTfInputProcessorProfiles *,
			ULONG,
			TfInputProcessorProfile *,
			ULONG *);

		HRESULT(STDMETHODCALLTYPE *Reset)(IEnumTfInputProcessorProfiles *);

		HRESULT(STDMETHODCALLTYPE *Skip)(IEnumTfInputProcessorProfiles *, ULONG);
	};

	struct IEnumTfInputProcessorProfiles
	{
		const IEnumTfInputProcessorProfilesVtbl *lpVtbl;
	};

	struct ITfInputProcessorProfileMgrVtbl
	{
		HRESULT(STDMETHODCALLTYPE *QueryInterface)(void *, REFIID, void **);

		ULONG(STDMETHODCALLTYPE *AddRef)(void *);

		ULONG(STDMETHODCALLTYPE *Release)(void *);

		HRESULT(STDMETHODCALLTYPE *ActivateProfile)(
			void *,
			DWORD,
			LANGID,
			REFCLSID,
			REFGUID,
			HKL,
			DWORD);

		HRESULT(STDMETHODCALLTYPE *DeactivateProfile)(
			void *,
			DWORD,
			LANGID,
			REFCLSID,
			REFGUID,
			HKL,
			DWORD);

		HRESULT(STDMETHODCALLTYPE *GetProfile)(
			void *,
			DWORD,
			LANGID,
			REFCLSID,
			REFGUID,
			HKL,
			TfInputProcessorProfile *);

		HRESULT(STDMETHODCALLTYPE *EnumProfiles)(
			void *,
			LANGID,
			IEnumTfInputProcessorProfiles **);

		HRESULT(STDMETHODCALLTYPE *ReleaseInputProcessor)(void *, REFCLSID, DWORD);

		HRESULT(STDMETHODCALLTYPE *RegisterProfile)(
			void *,
			REFCLSID,
			LANGID,
			REFGUID,
			const WCHAR *,
			ULONG,
			const WCHAR *,
			ULONG,
			ULONG,
			HKL,
			DWORD,
			BOOL,
			DWORD);

		HRESULT(STDMETHODCALLTYPE *UnregisterProfile)(
			void *,
			REFCLSID,
			LANGID,
			REFGUID,
			DWORD);

		HRESULT(STDMETHODCALLTYPE *GetActiveProfile)(
			void *,
			REFGUID,
			TfInputProcessorProfile *);
	};

	struct ITfInputProcessorProfileMgr
	{
		const ITfInputProcessorProfileMgrVtbl *lpVtbl;
	};

	struct ITfInputProcessorProfilesVtbl
	{
		HRESULT(STDMETHODCALLTYPE *QueryInterface)(void *, REFIID, void **);

		ULONG(STDMETHODCALLTYPE *AddRef)(void *);

		ULONG(STDMETHODCALLTYPE *Release)(void *);

		HRESULT(STDMETHODCALLTYPE *Register)(void *, REFCLSID);

		HRESULT(STDMETHODCALLTYPE *Unregister)(void *, REFCLSID);

		HRESULT(STDMETHODCALLTYPE *AddLanguageProfile)(
			void *,
			REFCLSID,
			LANGID,
			REFGUID,
			const WCHAR *,
			ULONG,
			const WCHAR *,
			ULONG,
			ULONG);

		HRESULT(STDMETHODCALLTYPE *RemoveLanguageProfile)(
			void *,
			REFCLSID,
			LANGID,
			REFGUID);

		HRESULT(STDMETHODCALLTYPE *EnumInputProcessorInfo)(void *, void **);

		HRESULT(STDMETHODCALLTYPE *GetDefaultLanguageProfile)(
			void *,
			LANGID,
			REFGUID,
			CLSID *,
			GUID *);

		HRESULT(STDMETHODCALLTYPE *SetDefaultLanguageProfile)(
			void *,
			LANGID,
			REFCLSID,
			REFGUID);

		HRESULT(STDMETHODCALLTYPE *ActivateLanguageProfile)(
			void *,
			REFCLSID,
			LANGID,
			REFGUID);

		HRESULT(STDMETHODCALLTYPE *GetActiveLanguageProfile)(
			void *,
			REFCLSID,
			LANGID *,
			GUID *);

		HRESULT(STDMETHODCALLTYPE *GetLanguageProfileDescription)(
			void *,
			REFCLSID,
			LANGID,
			REFGUID,
			BSTR *);

		HRESULT(STDMETHODCALLTYPE *GetCurrentLanguage)(void *, LANGID *);

		HRESULT(STDMETHODCALLTYPE *ChangeCurrentLanguage)(void *, LANGID);

		HRESULT(STDMETHODCALLTYPE *GetLanguageList)(void *, LANGID **, ULONG *);

		HRESULT(STDMETHODCALLTYPE *EnumLanguageProfiles)(void *, LANGID, void **);

		HRESULT(STDMETHODCALLTYPE *EnableLanguageProfile)(
			void *,
			REFCLSID,
			LANGID,
			REFGUID,
			BOOL);

		// Slots beyond IsEnabledLanguageProfile are never called; declaring
		// the interface through GetLanguageProfileDescription + the leading
		// slots verbatim keeps the vtable ABI exact for everything we touch.
		HRESULT(STDMETHODCALLTYPE *IsEnabledLanguageProfile)(
			void *,
			REFCLSID,
			LANGID,
			REFGUID,
			BOOL *);

		HRESULT(STDMETHODCALLTYPE *EnableLanguageProfileByDefault)(
			void *,
			REFCLSID,
			LANGID,
			REFGUID,
			BOOL);

		HRESULT(STDMETHODCALLTYPE *SubstituteKeyboardLayout)(
			void *,
			REFCLSID,
			LANGID,
			REFGUID,
			HKL);
	};

	struct ITfInputProcessorProfiles
	{
		const ITfInputProcessorProfilesVtbl *lpVtbl;
	};

	struct ITfLangBarMgrVtbl
	{
		HRESULT(STDMETHODCALLTYPE *QueryInterface)(void *, REFIID, void **);

		ULONG(STDMETHODCALLTYPE *AddRef)(void *);

		ULONG(STDMETHODCALLTYPE *Release)(void *);

		HRESULT(STDMETHODCALLTYPE *AdviseEventSink)(
			void *,
			ITfLangBarEventSink *,
			HWND,
			DWORD,
			DWORD *);

		HRESULT(STDMETHODCALLTYPE *UnadviseEventSink)(void *, DWORD);

		HRESULT(STDMETHODCALLTYPE *GetThreadMarshalInterface)(
			void *,
			DWORD,
			DWORD,
			REFIID,
			IUnknown **);

		HRESULT(STDMETHODCALLTYPE *GetThreadLangBarItemMgr)(
			void *,
			DWORD,
			ITfLangBarItemMgr **,
			DWORD *);

		HRESULT(STDMETHODCALLTYPE *GetInputProcessorProfiles)(
			void *,
			DWORD,
			ITfInputProcessorProfiles **,
			DWORD *);

		HRESULT(STDMETHODCALLTYPE *RestoreLastFocus)(void *, DWORD *, BOOL);

		HRESULT(STDMETHODCALLTYPE *SetModalInput)(
			void *,
			ITfLangBarEventSink *,
			DWORD,
			DWORD);

		HRESULT(STDMETHODCALLTYPE *ShowFloating)(void *, DWORD);

		HRESULT(STDMETHODCALLTYPE *GetShowFloatingStatus)(void *, DWORD *);
	};

	struct ITfLangBarMgr
	{
		const ITfLangBarMgrVtbl *lpVtbl;
	};
}

// --- InputSwitchControl ABI (sv2 = IInputSwitchControl, 18 slots) -----------
// Reverse-engineered layout cross-checked against valinet/ExplorerPatcher
// InputSwitch.h, valinet/sws and NeoShell; probe-verified live on 26300.
namespace
{
	// Output struct of GetCurrentProfile: exactly 0x70 bytes on this build —
	// dword + 10 qword slots of which 7 are caller-owned CoTaskMem strings
	// (offsets 0x08,0x10,0x20,0x40,0x48,0x60 + null slots 0x18/0x50).
	struct InputSwitchProfileData
	{
		DWORD  dwID; // +0x00 (0 for TSF TIPs in practice)
		DWORD  dwPad04;
		LPWSTR langShort;    // +0x08 e.g. L"简体" / L"ENG"
		LPWSTR langName;     // +0x10 e.g. L"简体中文(中国大陆)"
		LPWSTR unknown18;    // +0x18 (nullptr in probe)
		LPWSTR keyboardName; // +0x20 e.g. L"豆包输入法" / L"US keyboard"
		LPWSTR unknown28;    // +0x28 (small int, not a string)
		LPWSTR unknown30;    // +0x30
		LPWSTR unknown38;    // +0x38
		LPWSTR localeTag;    // +0x40 e.g. L"zh-Hans-CN"
		LPWSTR fontName;     // +0x48 e.g. L"Microsoft YaHei UI"
		LPWSTR unknown50;    // +0x50
		LPWSTR unknown58;    // +0x58
		LPWSTR iconFile;     // +0x60 e.g. L"C:\WINDOWS\System32\tsf-oime.dll"
		LPWSTR unknown68;    // +0x68
	};

	static_assert(
		sizeof(InputSwitchProfileData) == 0x70,
		"GetCurrentProfile struct must stay 0x70 bytes");

	// GetCurrentImeModeItem output: exactly 0x28 bytes.
	struct InputSwitchImeModeItemData
	{
		LPWSTR  tooltip; // +0x00 caller-owned CoTaskMem string
		HICON   hIcon;   // +0x08 caller-owned icon handle
		DWORD   dw10;    // +0x10
		DWORD   dw14;    // +0x14
		LPWSTR  glyph;   // +0x18 caller-owned Segoe-Fluent glyph (may be null)
		DWORD64 dw20;    // +0x20
	};

	static_assert(
		sizeof(InputSwitchImeModeItemData) == 0x28,
		"ImeModeItem struct must stay 0x28 bytes");

	struct IInputSwitchControlVtbl
	{
		HRESULT(STDMETHODCALLTYPE *QueryInterface)(void *, REFIID, void **);

		ULONG(STDMETHODCALLTYPE *AddRef)(void *);

		ULONG(STDMETHODCALLTYPE *Release)(void *);

		HRESULT(STDMETHODCALLTYPE *Init)(void *, unsigned int clientType);

		HRESULT(STDMETHODCALLTYPE *SetCallback)(void *, IInputSwitchCallbackImpl *);

		HRESULT(STDMETHODCALLTYPE *ShowInputSwitch)(void *, const RECT *);

		HRESULT(STDMETHODCALLTYPE *GetProfileCount)(void *, int *, int *);

		HRESULT(STDMETHODCALLTYPE *GetCurrentProfile)(void *, InputSwitchProfileData *);

		HRESULT(STDMETHODCALLTYPE *RegisterHotkeys)(void *);

		HRESULT(STDMETHODCALLTYPE *ClickImeModeItem)(void *, int, POINT, const RECT *);

		HRESULT(STDMETHODCALLTYPE *ClickImeModeItemWithAnchor)(
			void *,
			int,
			POINT,
			const RECT *,
			int);

		HRESULT(STDMETHODCALLTYPE *ForceHide)(void *);

		HRESULT(STDMETHODCALLTYPE *ShowTouchKeyboardInputSwitch)(void *, const RECT *);

		HRESULT(STDMETHODCALLTYPE *GetContextFlags)(void *, unsigned int *);

		HRESULT(STDMETHODCALLTYPE *SetContextOverrideMode)(void *, int);

		HRESULT(STDMETHODCALLTYPE *GetCurrentImeModeItem)(
			void *,
			InputSwitchImeModeItemData *);

		HRESULT(STDMETHODCALLTYPE *ActivateInputProfile)(void *, const WCHAR *);

		HRESULT(STDMETHODCALLTYPE *SetUserSid)(void *, const WCHAR *);
	};

	struct IInputSwitchControl
	{
		const IInputSwitchControlVtbl *lpVtbl;
	};

	struct IInputSwitchCallbackVtbl
	{
		HRESULT(STDMETHODCALLTYPE *QueryInterface)(
			IInputSwitchCallbackImpl *,
			REFIID,
			void **);

		ULONG(STDMETHODCALLTYPE *AddRef)(IInputSwitchCallbackImpl *);

		ULONG(STDMETHODCALLTYPE *Release)(IInputSwitchCallbackImpl *);

		HRESULT(STDMETHODCALLTYPE *OnUpdateProfile)(IInputSwitchCallbackImpl *, void *);

		HRESULT(STDMETHODCALLTYPE *OnUpdateTsfFloatingFlags)(
			IInputSwitchCallbackImpl *,
			unsigned int);

		HRESULT(STDMETHODCALLTYPE *OnProfileCountChange)(
			IInputSwitchCallbackImpl *,
			int,
			int);

		HRESULT(STDMETHODCALLTYPE *OnShowHide)(IInputSwitchCallbackImpl *, int);

		HRESULT(STDMETHODCALLTYPE *OnImeModeItemUpdate)(
			IInputSwitchCallbackImpl *,
			void *);

		HRESULT(STDMETHODCALLTYPE *OnModalitySelected)(IInputSwitchCallbackImpl *, int);

		HRESULT(STDMETHODCALLTYPE *OnContextFlagsChange)(
			IInputSwitchCallbackImpl *,
			unsigned int);

		HRESULT(STDMETHODCALLTYPE *OnTouchKeyboardManualInvoke)(
			IInputSwitchCallbackImpl *);
	};
}

export class ImeService
{
public:
	ImeService() = default;

	ImeService(const ImeService &) = delete;

	ImeService &operator=(const ImeService &) = delete;

	~ImeService()
	{
		Stop();
	}

	// Starts the provider on the calling (UI / main STA) thread. Safe to call
	// once; repeated calls are no-ops. Never crashes when InputSwitchControl
	// is unavailable — the TSF+IMM32 fallback keeps every UI feature alive.
	bool Start(HWND notifyHwnd, UINT notifyMsg);

	void Stop();

	ImeSnapshot Snapshot() const;

	bool UsingInputSwitchControl() const
	{
		return control_ != nullptr;
	}

	// The provider is live once Start() ran — regardless of which backend
	// (InputSwitchControl primary or TSF+IMM32 fallback) ended up serving.
	bool IsRunning() const
	{
		return notifyHwnd_ != nullptr;
	}

	// Foreground-window change / 2s tick reconciliation: re-reads the active
	// mode item (third-party TIPs like Weasel report no glyph through the
	// switcher, so IMM32 conversion-mode probing fills the gap).
	void RefreshForForeground(HWND fgHwnd);

	// Activates the input source at `index` within Snapshot().sources.
	bool ActivateSource(size_t index, HWND targetFgHwnd);

	// Toggles the Chinese/English native mode of the active IME (primary:
	// InputSwitchControl::ClickImeModeItem; fallback: IMM32 conversion mode).
	void ToggleChineseEnglishMode(HWND targetFgHwnd, const RECT &anchorPx);

	// Callback entry points — technically public because the static-vtable
	// callback object lives in an anonymous namespace friendship cannot
	// reach across module purview; they are never part of the UI surface.
	void OnCallbackProfileUpdated(const InputSwitchProfileData &liveData);

	void OnCallbackModeItem(const InputSwitchImeModeItemData *liveItem);

	void OnCallbackProfileCount();

	void OnCallbackFloatingFlags();

private:
	bool ConnectInputSwitchControl();

	void DisconnectInputSwitchControl();

	bool SuppressFloatingLangBar();

	void ReloadSources();

	void ReadActiveState(
		InputSwitchProfileData *    outProfile,
		InputSwitchImeModeItemData *outMode);

	void FreeProfileStrings(InputSwitchProfileData &data);

	void FreeModeItem(InputSwitchImeModeItemData &item);

	void NotifyUi();

	HWND notifyHwnd_{nullptr};
	UINT notifyMsg_{0};

	IInputSwitchControl *        control_{nullptr};
	IInputSwitchCallbackImpl *   callback_{nullptr};
	ITfLangBarMgr *              langBarMgr_{nullptr};
	ITfInputProcessorProfileMgr *profileMgr_{nullptr};
	ITfInputProcessorProfiles *  profiles_{nullptr};

	mutable std::mutex mutex_;
	ImeSnapshot        snap_;
};

module :private;

// ---------------------------------------------------------------------------
// IInputSwitchCallback implementation — static-vtable COM object.
// The server invokes these on arbitrary RPC/TSF threads: handlers only copy
// POD/strings under the service mutex and post a message; no reentrancy.
// ---------------------------------------------------------------------------
namespace
{
	struct IInputSwitchCallbackImpl
	{
		const IInputSwitchCallbackVtbl *lpVtbl;
		ImeService *                    service;
		std::atomic<ULONG>              refs{1};
	};
}

namespace
{
	HRESULT STDMETHODCALLTYPE CbQueryInterface(
		IInputSwitchCallbackImpl *self,
		REFIID                    riid,
		void **                   out)
	{
		if (!out) return E_POINTER;
		if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, kIidIInputSwitchCallback))
		{
			*out = self;
			self->refs.fetch_add(1, std::memory_order_relaxed);
			return S_OK;
		}
		*out = nullptr;
		return E_NOINTERFACE;
	}

	ULONG STDMETHODCALLTYPE CbAddRef(IInputSwitchCallbackImpl *self)
	{
		return self->refs.fetch_add(1, std::memory_order_relaxed) + 1;
	}

	ULONG STDMETHODCALLTYPE CbRelease(IInputSwitchCallbackImpl *self)
	{
		const ULONG left = self->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
		if (left == 0)
		{
			self->service = nullptr; // owned by ImeService; object memory freed there
		}
		return left;
	}

	// The payload mirror of InputSwitchProfileData (same 0x70-byte head the
	// probe proved stable across GetCurrentProfile and the live callback).
	HRESULT STDMETHODCALLTYPE CbOnUpdateProfile(IInputSwitchCallbackImpl *self, void *ud)
	{
		if (self->service && ud)
		{
			InputSwitchProfileData copy{};
			memcpy(&copy, ud, sizeof(InputSwitchProfileData));
			self->service->OnCallbackProfileUpdated(copy);
		}
		return S_OK;
	}

	HRESULT STDMETHODCALLTYPE CbOnUpdateTsfFloatingFlags(
		IInputSwitchCallbackImpl *self,
		unsigned int              flags)
	{
		(void) flags;
		if (self->service) self->service->OnCallbackFloatingFlags();
		return S_OK;
	}

	HRESULT STDMETHODCALLTYPE CbOnProfileCountChange(
		IInputSwitchCallbackImpl *self,
		int                       a2,
		int                       a3)
	{
		(void) a2;
		(void) a3;
		if (self->service) self->service->OnCallbackProfileCount();
		return S_OK;
	}

	HRESULT STDMETHODCALLTYPE CbOnShowHide(IInputSwitchCallbackImpl *, int)
	{
		return S_OK;
	}

	HRESULT STDMETHODCALLTYPE CbOnImeModeItemUpdate(
		IInputSwitchCallbackImpl *self,
		void *                    ime)
	{
		if (self->service)
		{
			if (ime)
			{
				InputSwitchImeModeItemData copy{};
				memcpy(&copy, ime, sizeof(InputSwitchImeModeItemData));
				self->service->OnCallbackModeItem(&copy);
			}
			else
			{
				self->service->OnCallbackModeItem(nullptr);
			}
		}
		return S_OK;
	}

	HRESULT STDMETHODCALLTYPE CbOnModalitySelected(IInputSwitchCallbackImpl *, int)
	{
		return S_OK;
	}

	HRESULT STDMETHODCALLTYPE CbOnContextFlagsChange(
		IInputSwitchCallbackImpl *,
		unsigned int)
	{
		return S_OK;
	}

	HRESULT STDMETHODCALLTYPE CbOnTouchKeyboardManualInvoke(IInputSwitchCallbackImpl *)
	{
		return S_OK;
	}

	const IInputSwitchCallbackVtbl kCallbackVtbl = {
		CbQueryInterface,
		CbAddRef,
		CbRelease,
		CbOnUpdateProfile,
		CbOnUpdateTsfFloatingFlags,
		CbOnProfileCountChange,
		CbOnShowHide,
		CbOnImeModeItemUpdate,
		CbOnModalitySelected,
		CbOnContextFlagsChange,
		CbOnTouchKeyboardManualInvoke,
	};

	const wchar_t *SafeStr(const LPWSTR s)
	{
		return s ? s : L"";
	}

	std::wstring LocaleNameForLangId(LANGID langid)
	{
		wchar_t locale[LOCALE_NAME_MAX_LENGTH]{};
		if (!LCIDToLocaleName(
			MAKELCID(langid, SORT_DEFAULT),
			locale,
			LOCALE_NAME_MAX_LENGTH,
			0))
			return {};
		return locale;
	}

	// Localized display language, e.g. "中文(简体)" / "English (United States)".
	std::wstring LanguageDisplayName(LANGID langid)
	{
		const std::wstring locale = LocaleNameForLangId(langid);
		if (locale.empty()) return {};
		wchar_t name[256]{};
		if (GetLocaleInfoEx(
			locale.c_str(),
			LOCALE_SLOCALIZEDDISPLAYNAME,
			name,
			static_cast<int>(std::size(name))) > 0)
			return name;
		return {};
	}

	// Keyboard-layout display name from the registry (SHLoadIndirectString
	// resolves the "@…,-xxxx" resource indirection modern layouts use).
	std::wstring KeyboardLayoutDisplayName(DWORD layoutId)
	{
		wchar_t subkey[128]{};
		swprintf_s(
			subkey,
			L"SYSTEM\\CurrentControlSet\\Control\\Keyboard Layouts\\%08X",
			layoutId);
		HKEY key = nullptr;
		if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, subkey, 0, KEY_READ, &key) != ERROR_SUCCESS
			|| !key)
			return {};
		std::wstring result;
		wchar_t      value[512]{};
		DWORD        size = sizeof(value);
		DWORD        type = 0;
		if (RegQueryValueExW(
				key,
				L"Layout Display Name",
				nullptr,
				&type,
				reinterpret_cast<LPBYTE>(value),
				&size) == ERROR_SUCCESS
			&& type == REG_SZ && value[0])
		{
			wchar_t resolved[512]{};
			if (SUCCEEDED(
				SHLoadIndirectString(
					value,
					resolved,
					static_cast<UINT>(std::size(resolved)),
					nullptr)))
				result = resolved;
		}
		if (result.empty())
		{
			size = sizeof(value);
			if (RegQueryValueExW(
					key,
					L"Layout Text",
					nullptr,
					&type,
					reinterpret_cast<LPBYTE>(value),
					&size) == ERROR_SUCCESS
				&& type == REG_SZ && value[0])
				result = value;
		}
		RegCloseKey(key);
		return result;
	}

	std::wstring Iso2FromLocaleTag(std::wstring_view tag)
	{
		if (tag.size() < 2) return {};
		std::wstring iso;
		iso.push_back(static_cast<wchar_t>(towupper(tag[0])));
		iso.push_back(static_cast<wchar_t>(towupper(tag[1])));
		return iso;
	}

	// The aggregated-status capsule buckets every input source into the
	// coarse tri-state sys_status understands: Chinese-family methods read as
	// Chinese in native mode and English in their alphanumeric mode.
	ImeIndicatorState IndicatorStateFor(LANGID langId, bool hasMode, bool isNativeMode)
	{
		const UINT primary = PRIMARYLANGID(langId);
		if (primary == LANG_CHINESE)
			return (hasMode && !isNativeMode)
				       ? ImeIndicatorState::English
				       : ImeIndicatorState::Chinese;
		if (primary == LANG_ENGLISH)
			return ImeIndicatorState::English;
		return ImeIndicatorState::Other;
	}
}

void ImeService::FreeProfileStrings(InputSwitchProfileData &data)
{
	// Every non-null LPWSTR in the 0x70 head is a CoTaskMem copy owned by the
	// caller (probe: exactly the 6 populated slots + nulls — freeing nulls is
	// a no-op, and unknown slots are never strings we must preserve).
	LPWSTR *fields[] = {
		&data.langShort,
		&data.langName,
		&data.keyboardName,
		&data.localeTag,
		&data.fontName,
		&data.iconFile,
	};
	for (LPWSTR *f: fields)
	{
		if (*f)
		{
			CoTaskMemFree(*f);
			*f = nullptr;
		}
	}
}

void ImeService::FreeModeItem(InputSwitchImeModeItemData &item)
{
	if (item.tooltip)
	{
		CoTaskMemFree(item.tooltip);
		item.tooltip = nullptr;
	}
	if (item.glyph)
	{
		CoTaskMemFree(item.glyph);
		item.glyph = nullptr;
	}
	if (item.hIcon)
	{
		DestroyIcon(item.hIcon);
		item.hIcon = nullptr;
	}
}

bool ImeService::SuppressFloatingLangBar()
{
	if (!langBarMgr_)
	{
		void *raw = nullptr;
		if (FAILED(
			CoCreateInstance(
				kClsIdTfLangBarMgr,
				nullptr,
				CLSCTX_INPROC_SERVER,
				kIidITfLangBarMgr,
				&raw)) || !raw)
			return false;
		langBarMgr_ = static_cast<ITfLangBarMgr *>(raw);
	}
	const HRESULT hr = langBarMgr_->lpVtbl->ShowFloating(langBarMgr_, kTfSftHidden);
	if (SUCCEEDED(hr))
		LogShellDiagnostic(L"ime: floating language bar hidden (TF_SFT_HIDDEN)");
	return SUCCEEDED(hr);
}

bool ImeService::ConnectInputSwitchControl()
{
	void *        raw      = nullptr;
	const HRESULT createHr = CoCreateInstance(
		kClsIdInputSwitchControl,
		nullptr,
		CLSCTX_INPROC_SERVER,
		kIidIInputSwitchControl,
		&raw);
	if (FAILED(createHr) || !raw)
		return false;
	auto *control = static_cast<IInputSwitchControl *>(raw);

	// DesktopXamlClient(7) first — probe-verified S_OK on 26300 — then the
	// plain desktop client as contingency for restricted sessions.
	HRESULT initHr = control->lpVtbl->Init(control, 7);
	if (FAILED(initHr))
	{
		LogShellDiagnostic(L"ime: InputSwitchControl Init(7) failed, retrying Init(0)");
		initHr = control->lpVtbl->Init(control, 0);
	}
	if (FAILED(initHr))
	{
		control->lpVtbl->Release(control);
		return false;
	}

	callback_          = new IInputSwitchCallbackImpl{};
	callback_->lpVtbl  = &kCallbackVtbl;
	callback_->service = this;
	if (FAILED(control->lpVtbl->SetCallback(control, callback_)))
	{
		delete callback_;
		callback_ = nullptr;
		control->lpVtbl->Release(control);
		return false;
	}

	control_ = control;
	LogShellDiagnostic(L"ime: InputSwitchControl primary active (DesktopXamlClient)");
	return true;
}

void ImeService::DisconnectInputSwitchControl()
{
	if (control_)
	{
		// Detach BEFORE releasing: the server must never call into a dying
		// service. SetCallback(nullptr) probe-verified S_OK.
		control_->lpVtbl->SetCallback(control_, nullptr);
		control_->lpVtbl->Release(control_);
		control_ = nullptr;
	}
	if (callback_)
	{
		callback_->service = nullptr;
		delete callback_;
		callback_ = nullptr;
	}
}

void ImeService::ReloadSources()
{
	if (!profileMgr_)
	{
		void *raw = nullptr;
		if (FAILED(
			CoCreateInstance(
				kClsIdTfInputProcessorProfiles,
				nullptr,
				CLSCTX_INPROC_SERVER,
				kIidITfInputProcessorProfileMgr,
				&raw)) || !raw)
			return;
		profileMgr_       = static_cast<ITfInputProcessorProfileMgr *>(raw);
		// The base ITfInputProcessorProfiles object lives on the same server;
		// one extra QI equips profile-description lookups.
		void *rawProfiles = nullptr;
		if (SUCCEEDED(
			profileMgr_->lpVtbl->QueryInterface(
				profileMgr_,
				kIidITfInputProcessorProfiles,
				&rawProfiles)))
			profiles_ = static_cast<ITfInputProcessorProfiles *>(rawProfiles);
	}

	std::vector<InputSourceItem>   sources;
	IEnumTfInputProcessorProfiles *en = nullptr;
	if (SUCCEEDED(profileMgr_->lpVtbl->EnumProfiles(profileMgr_, 0, &en)) && en)
	{
		TfInputProcessorProfile batch[16];
		ULONG                   fetched = 0;
		while (SUCCEEDED(
			en->lpVtbl->Next(
				en,
				static_cast<ULONG>(std::size(batch)),
				batch,
				&fetched)) && fetched)
		{
			for (ULONG i = 0; i < fetched; ++i)
			{
				const TfInputProcessorProfile &p = batch[i];
				// Plan rule: enabled keyboard-category entries with a real
				// language. flags carry TF_IPP_FLAG_ENABLED when the profile
				// sits in the user's language list (probe: 小狼毫/豆包/US = 2).
				if (!(p.dwFlags & kTfIppFlagEnabled)) continue;
				if (p.langid == 0) continue;
				if (!IsEqualGUID(p.catid, kGuidTfCatTipKeyboard)) continue;

				InputSourceItem item;
				item.profileType   = p.dwProfileType;
				item.langId        = p.langid;
				item.clsid         = p.clsid;
				item.guidProfile   = p.guidProfile;
				item.hkl           = p.hkl;
				item.isTextService = p.dwProfileType == kTfProfileTypeInputProcessor;
				item.languageName  = LanguageDisplayName(p.langid);
				item.tipId         = FormatTipId(
					p.langid,
					p.clsid,
					p.guidProfile,
					p.hkl,
					p.dwProfileType);

				const std::wstring locale = LocaleNameForLangId(p.langid);
				if (item.isTextService)
				{
					if (profiles_)
					{
						BSTR desc = nullptr;
						if (SUCCEEDED(
							profiles_->lpVtbl->GetLanguageProfileDescription(
								profiles_,
								p.clsid,
								p.langid,
								p.guidProfile,
								&desc)) && desc)
						{
							item.displayName = desc;
							SysFreeString(desc);
						}
					}
					if (item.displayName.empty())
						item.displayName = item.languageName;
				}
				else
				{
					const DWORD layoutId = static_cast<DWORD>(reinterpret_cast<UINT_PTR>(p
						.hkl) & 0xFFFF);
					item.displayName = KeyboardLayoutDisplayName(layoutId);
					if (item.displayName.empty())
						item.displayName = L"Keyboard";
				}
				item.shortCode = Iso2FromLocaleTag(locale);
				if (item.shortCode.empty())
					item.shortCode = L"??";
				sources.push_back(std::move(item));
			}
			if (fetched < std::size(batch)) break;
		}
		en->lpVtbl->Release(en);
	}

	// Fallback: TSF enumeration yielded nothing usable (server down / fresh
	// session) — at least mirror the raw keyboard-layout list so the dropdown
	// and the switcher never go blank.
	if (sources.empty())
	{
		const int count = GetKeyboardLayoutList(0, nullptr);
		if (count > 0)
		{
			std::vector<HKL> hkls(static_cast<size_t>(count));
			GetKeyboardLayoutList(count, hkls.data());
			for (HKL hkl: hkls)
			{
				const LANGID langid = LOWORD(reinterpret_cast<UINT_PTR>(hkl));
				if (langid == 0) continue;
				InputSourceItem item;
				item.profileType     = kTfProfileTypeKeyboardLayout;
				item.langId          = langid;
				item.hkl             = hkl;
				item.languageName    = LanguageDisplayName(langid);
				const DWORD layoutId = static_cast<DWORD>(reinterpret_cast<UINT_PTR>(hkl)
					& 0xFFFF);
				item.displayName = KeyboardLayoutDisplayName(layoutId);
				if (item.displayName.empty()) item.displayName = L"Keyboard";
				item.tipId = FormatTipId(
					langid,
					CLSID{},
					GUID{},
					hkl,
					kTfProfileTypeKeyboardLayout);
				item.shortCode = Iso2FromLocaleTag(LocaleNameForLangId(langid));
				if (item.shortCode.empty()) item.shortCode = L"??";
				sources.push_back(std::move(item));
			}
		}
	}

	{
		std::lock_guard lock(mutex_);
		snap_.sources = std::move(sources);
	}

	// Pin the active index against the TSF-active profile identity.
	TfInputProcessorProfile active{};
	if (SUCCEEDED(
		profileMgr_->lpVtbl->GetActiveProfile(
			profileMgr_,
			kGuidTfCatTipKeyboard,
			&active)))
	{
		std::lock_guard lock(mutex_);
		snap_.activeIndex = -1;
		for (size_t i = 0; i < snap_.sources.size(); ++i)
		{
			const auto &s            = snap_.sources[i];
			const bool  sameIdentity = s.langId == active.langid
					&& s.profileType == active.dwProfileType
					&& IsEqualCLSID(s.clsid, active.clsid)
					&& IsEqualGUID(s.guidProfile, active.guidProfile)
					&& (s.profileType != kTfProfileTypeKeyboardLayout || s.hkl == active.
						hkl);
			if (sameIdentity)
			{
				snap_.activeIndex = static_cast<int>(i);
				break;
			}
		}
	}

	{
		wchar_t         diag[128]{};
		std::lock_guard lock(mutex_);
		swprintf_s(
			diag,
			L"ime: %zu input sources enumerated, active=%d",
			snap_.sources.size(),
			snap_.activeIndex);
		LogShellDiagnostic(diag);
	}
}

void ImeService::ReadActiveState(
	InputSwitchProfileData *    outProfile,
	InputSwitchImeModeItemData *outMode)
{
	if (outProfile) *outProfile = {};
	if (outMode) *outMode = {};
	if (!control_) return;
	if (outProfile)
	{
		const HRESULT hr = control_->lpVtbl->GetCurrentProfile(control_, outProfile);
		if (FAILED(hr)) *outProfile = {};
	}
	if (outMode)
	{
		const HRESULT hr = control_->lpVtbl->GetCurrentImeModeItem(control_, outMode);
		if (FAILED(hr)) *outMode = {};
	}
}

void ImeService::OnCallbackProfileUpdated(const InputSwitchProfileData &liveData)
{
	{
		std::lock_guard lock(mutex_);
		if (liveData.langShort && liveData.langShort[0])
			snap_.shortLabel = liveData.langShort;
		if (liveData.langName && liveData.langName[0])
			snap_.activeLanguageName = liveData.langName;
		if (liveData.keyboardName && liveData.keyboardName[0])
			snap_.activeDisplayName = liveData.keyboardName;
		// Re-pin activeIndex by matching the display identity against sources.
		for (size_t i = 0; i < snap_.sources.size(); ++i)
		{
			const auto &s       = snap_.sources[i];
			const bool  nameHit = !snap_.activeDisplayName.empty()
					&& (s.displayName == snap_.activeDisplayName);
			const bool langHit = !snap_.activeLanguageName.empty()
					&& (s.languageName == snap_.activeLanguageName
						|| s.languageName.find(snap_.activeLanguageName) !=
						std::wstring::npos
						|| snap_.activeLanguageName.find(s.languageName) !=
						std::wstring::npos);
			if (nameHit && (langHit || snap_.activeLanguageName.empty()))
			{
				snap_.activeIndex    = static_cast<int>(i);
				snap_.indicatorState = IndicatorStateFor(
					s.langId,
					snap_.hasImeModeToggle,
					snap_.isNativeMode);
				break;
			}
		}
	}
	NotifyUi();
}

void ImeService::OnCallbackModeItem(const InputSwitchImeModeItemData *liveItem)
{
	{
		std::lock_guard lock(mutex_);
		if (!liveItem)
		{
			// Probe-verified: a null mode item means the active input method
			// exposes no Chinese/English toggle (plain keyboard layouts).
			snap_.hasImeModeToggle = false;
			snap_.modeTooltip.clear();
		}
		else
		{
			snap_.hasImeModeToggle = true;
			snap_.modeTooltip      = SafeStr(liveItem->tooltip);
			bool isNative          = false;
			if (liveItem->glyph && liveItem->glyph[0]
				&& ClassifyImeModeGlyph(liveItem->glyph, snap_.modeTooltip, isNative))
			{
				snap_.isNativeMode = isNative;
			}
			// No glyph (Weasel & friends): keep the previous mode state — the
			// 2s IMM32 reconciliation in RefreshForForeground owns the truth.
		}
	}
	NotifyUi();
}

void ImeService::OnCallbackProfileCount()
{
	// Sources changed (language list edited in Settings): re-enumerate and
	// re-pin. This runs on the server thread; the enumeration is apartment-
	// neutral TSF state, and PublishSnapshot is mutex-guarded.
	ReloadSources();
	NotifyUi();
}

void ImeService::OnCallbackFloatingFlags()
{
	// Something tried to re-show the legacy floating bar — clamp it again.
	// ShowFloating is a thin server round-trip, safe from this thread.
	if (langBarMgr_)
		langBarMgr_->lpVtbl->ShowFloating(langBarMgr_, kTfSftHidden);
}

void ImeService::NotifyUi()
{
	if (notifyHwnd_ && notifyMsg_)
		PostMessageW(notifyHwnd_, notifyMsg_, 0, 0);
}

bool ImeService::Start(HWND notifyHwnd, UINT notifyMsg)
{
	if (notifyHwnd_) return true; // already running
	notifyHwnd_ = notifyHwnd;
	notifyMsg_  = notifyMsg;

	SuppressFloatingLangBar();
	ReloadSources();
	const bool primary = ConnectInputSwitchControl();

	// Initial state read through whichever path is live.
	InputSwitchProfileData     profile{};
	InputSwitchImeModeItemData mode{};
	if (control_)
	{
		ReadActiveState(&profile, &mode);
		if (profile.langShort || profile.langName || profile.keyboardName)
		{
			std::lock_guard lock(mutex_);
			if (profile.langShort && profile.langShort[0]) snap_.shortLabel = profile.
					langShort;
			if (profile.langName && profile.langName[0]) snap_.activeLanguageName =
					profile.langName;
			if (profile.keyboardName && profile.keyboardName[0]) snap_.activeDisplayName =
					profile.keyboardName;
			if (snap_.activeIndex >= 0 && snap_.activeIndex < static_cast<int>(snap_.
				sources.size()))
			{
				const auto &active = snap_.sources[static_cast<size_t>(snap_.
					activeIndex)];
				snap_.indicatorState = IndicatorStateFor(
					active.langId,
					snap_.hasImeModeToggle,
					snap_.isNativeMode);
			}
		}
		if (mode.tooltip || mode.glyph || mode.hIcon)
		{
			std::lock_guard lock(mutex_);
			snap_.hasImeModeToggle = true;
			snap_.modeTooltip      = SafeStr(mode.tooltip);
			bool isNative          = false;
			if (mode.glyph && mode.glyph[0] && ClassifyImeModeGlyph(
				mode.glyph,
				snap_.modeTooltip,
				isNative))
				snap_.isNativeMode = isNative;
		}
	}
	FreeProfileStrings(profile);
	FreeModeItem(mode);

	if (!primary)
		LogShellDiagnostic(
			L"ime: InputSwitchControl unavailable — TSF+IMM32 fallback active");

	NotifyUi();
	return true;
}

void ImeService::Stop()
{
	DisconnectInputSwitchControl();
	if (langBarMgr_)
	{
		langBarMgr_->lpVtbl->Release(langBarMgr_);
		langBarMgr_ = nullptr;
	}
	if (profiles_)
	{
		profiles_->lpVtbl->Release(profiles_);
		profiles_ = nullptr;
	}
	if (profileMgr_)
	{
		profileMgr_->lpVtbl->Release(profileMgr_);
		profileMgr_ = nullptr;
	}
	notifyHwnd_ = nullptr;
}

ImeSnapshot ImeService::Snapshot() const
{
	std::lock_guard lock(mutex_);
	return snap_;
}

void ImeService::RefreshForForeground(HWND fgHwnd)
{
	ImeSnapshot copy;
	{
		std::lock_guard lock(mutex_);
		copy = snap_;
	}
	if (copy.sources.empty())
		ReloadSources();

	// Third-party TIPs (Weasel) and the fallback path share one truth source
	// for the Chinese/English mode: the foreground thread's IMM conversion
	// state. Only meaningful when a real input-method window answers.
	bool reconciled = false;
	bool nativeMode = copy.isNativeMode;
	HWND target     = fgHwnd;
	if (!target) target = GetForegroundWindow();
	if (target)
	{
		const HWND imeWnd = ImmGetDefaultIMEWnd(target);
		if (imeWnd)
		{
			const LRESULT conversion = SendMessageW(
				imeWnd,
				WM_IME_CONTROL,
				kImcGetConversionMode,
				0);
			const LRESULT open = SendMessageW(
				imeWnd,
				WM_IME_CONTROL,
				kImcGetOpenStatus,
				0);
			nativeMode = open && (conversion & kImeCModeNative);
			reconciled = true;
		}
	}

	bool changed = false;
	{
		std::lock_guard lock(mutex_);
		if (reconciled && snap_.isNativeMode != nativeMode)
		{
			snap_.isNativeMode = nativeMode;
			changed            = true;
		}
		if (snap_.activeIndex >= 0 && snap_.activeIndex < static_cast<int>(snap_.sources.
			size()))
		{
			const auto &activeForState = snap_.sources[static_cast<size_t>(snap_.
				activeIndex)];
			const ImeIndicatorState st = IndicatorStateFor(
				activeForState.langId,
				snap_.hasImeModeToggle,
				snap_.isNativeMode);
			if (snap_.indicatorState != st)
			{
				snap_.indicatorState = st;
				changed              = true;
			}
		}
		// Short-label derivation: the definitive capsule text comes from the
		// model, folding in everything we know (native mode, profile type).
		if (snap_.activeIndex >= 0 && snap_.activeIndex < static_cast<int>(snap_.sources.
			size()))
		{
			const auto &active = snap_.sources[static_cast<size_t>(snap_.activeIndex)];
			const std::wstring label = DeriveImeShortLabel(
				active.langId,
				active.isTextService,
				snap_.hasImeModeToggle,
				snap_.isNativeMode,
				active.shortCode);
			if (!label.empty() && label != snap_.shortLabel)
			{
				snap_.shortLabel = label;
				changed          = true;
			}
		}
	}
	if (changed) NotifyUi();
}

bool ImeService::ActivateSource(size_t index, HWND targetFgHwnd)
{
	ImeSnapshot copy;
	{
		std::lock_guard lock(mutex_);
		copy = snap_;
	}
	if (index >= copy.sources.size()) return false;
	const InputSourceItem &src = copy.sources[index];

	bool activated = false;
	if (control_ && !src.tipId.empty())
	{
		const HRESULT hr = control_->lpVtbl->ActivateInputProfile(
			control_,
			src.tipId.c_str());
		activated = SUCCEEDED(hr);
	}
	if (!activated && profileMgr_)
	{
		const HRESULT hr = profileMgr_->lpVtbl->ActivateProfile(
			profileMgr_,
			src.profileType,
			src.langId,
			src.clsid,
			src.guidProfile,
			src.hkl,
			kTfIppmfForSession | kTfIppmfEnableProfile);
		activated = SUCCEEDED(hr);
	}
	if (!activated && src.profileType == kTfProfileTypeKeyboardLayout && src.hkl &&
		targetFgHwnd)
	{
		PostMessageW(
			targetFgHwnd,
			WM_INPUTLANGCHANGEREQUEST,
			0,
			reinterpret_cast<LPARAM>(src.hkl));
		activated = true;
	}

	{
		std::lock_guard lock(mutex_);
		snap_.activeIndex = static_cast<int>(index);
		if (!src.displayName.empty()) snap_.activeDisplayName = src.displayName;
		if (!src.languageName.empty()) snap_.activeLanguageName = src.languageName;
		const std::wstring label = DeriveImeShortLabel(
			src.langId,
			src.isTextService,
			snap_.hasImeModeToggle,
			snap_.isNativeMode,
			src.shortCode);
		if (!label.empty()) snap_.shortLabel = label;
	}
	NotifyUi();
	return activated;
}

void ImeService::ToggleChineseEnglishMode(HWND targetFgHwnd, const RECT &anchorPx)
{
	bool handled = false;
	{
		std::lock_guard lock(mutex_);
		handled = snap_.hasImeModeToggle;
	}

	if (control_ && handled)
	{
		POINT center{
			(anchorPx.left + anchorPx.right) / 2,
			(anchorPx.top + anchorPx.bottom) / 2
		};
		const HRESULT hr = control_->lpVtbl->ClickImeModeItem(
			control_,
			0,
			center,
			&anchorPx);
		if (SUCCEEDED(hr))
		{
			// Optimistic flip — the next OnImeModeItemUpdate / refresh fixes
			// any divergence, but the capsule animates immediately.
			std::lock_guard lock(mutex_);
			snap_.isNativeMode = !snap_.isNativeMode;
			NotifyUi();
			return;
		}
	}

	// Fallback: IMM32 conversion-mode flip on the foreground thread's IME.
	HWND target = targetFgHwnd ? targetFgHwnd : GetForegroundWindow();
	if (target)
	{
		const HWND imeWnd = ImmGetDefaultIMEWnd(target);
		if (imeWnd)
		{
			const LRESULT conversion = SendMessageW(
				imeWnd,
				WM_IME_CONTROL,
				kImcGetConversionMode,
				0);
			const LRESULT newMode = (conversion & kImeCModeNative)
				                        ? (conversion & ~static_cast<LRESULT>(
					                        kImeCModeNative))
				                        : (conversion | kImeCModeNative);
			SendMessageW(imeWnd, WM_IME_CONTROL, kImcSetConversionMode, newMode);
			SendMessageW(imeWnd, WM_IME_CONTROL, kImcSetOpenStatus, 1);
			std::lock_guard lock(mutex_);
			snap_.isNativeMode = (newMode & kImeCModeNative) != 0;
			NotifyUi();
			return;
		}
	}

	// Not an IME at all (plain keyboard layout): switch to the next source —
	// the least surprising behavior for a mode toggle click on English.
	ImeSnapshot copy;
	{
		std::lock_guard lock(mutex_);
		copy = snap_;
	}
	if (!copy.sources.empty())
	{
		const int next = StepInputSourceIndex(
			copy.activeIndex,
			static_cast<int>(copy.sources.size()),
			+1);
		if (next >= 0)
			ActivateSource(static_cast<size_t>(next), targetFgHwnd);
	}
}
