module;
#include <Windows.h>
#include <imm.h>
#include <oleauto.h>
#include <propidl.h>
#include <propvarutil.h>
#include <netioapi.h>
#include <atomic>
#include <algorithm>
#include <cstdint>
#include <cwctype>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

export module shell.sys_status;
import shell.log;

// ---------------------------------------------------------------------------
// shell.sys_status — system status backends for the GNOME 48 top bar:
// battery, WASAPI master volume, WMI/DDC-CI brightness, WLAN/Ethernet link
// and the foreground window's input-method state.
//
// Threading model: audio lives on a dedicated STA worker thread (WASAPI COM
// callbacks need a pumping apartment), brightness on an MTA worker thread
// (WMI event subscription + debounced writes), power/network/IME are polled
// or poked on the UI thread. Every piece of mutable state funnels into one
// mutex-protected snapshot inside SystemStatusService; change posts go to the
// shell host window AFTER the lock is released.
// ---------------------------------------------------------------------------

export inline constexpr UINT WM_APP_SYS_STATUS_CHANGED = WM_APP + 20;
export inline constexpr UINT WM_APP_OSD_TRIGGER        = WM_APP + 21;

export enum class NetworkKind { Offline, Ethernet, Wifi };

export enum class ImeIndicatorState { Unknown, English, Chinese, Other };

export enum class OsdKind { Volume, Brightness };

export struct SystemStatusSnapshot
{
	// power
	bool hasBattery{false};
	bool charging{false};
	int batteryPercent{0}; // 0..100
	// audio
	bool audioAvailable{false};
	bool muted{false};
	float volume{0.f}; // 0..1 master scalar
	std::wstring audioDeviceName;
	// brightness
	bool brightnessSupported{false};
	int brightnessPercent{0}; // 0..100
	// network
	NetworkKind networkKind{NetworkKind::Offline};
	int wifiSignal{0}; // 0..100 quality
	std::wstring networkName;
	// input method
	ImeIndicatorState imeState{ImeIndicatorState::Unknown};
	std::wstring imeShortLabel;
	std::wstring imeDisplayName; // active profile label, e.g. "小狼毫" / "English"
	bool imeHasModeToggle{false}; // active source exposes a Chinese/English mode item
};

// --- pure logic (unit-testable, no Win32 dependencies beyond the types) ----

// One wheel detent steps the master volume by `step` (4% by default),
// clamped into [0, 1]; negative detents scroll down.
export inline float StepVolumeScalar(float current, int wheelDetents, float step = 0.04f)
{
	const float next = current + step * static_cast<float>(wheelDetents);
	return (std::clamp)(next, 0.f, 1.f);
}

// WLAN signal quality (0..100) mapped onto the 0..4 arc tiers of the
// symbolic wifi icon.
export inline int WifiSignalBars(int quality0to100)
{
	if (quality0to100 < 10) return 0;
	if (quality0to100 < 30) return 1;
	if (quality0to100 < 55) return 2;
	if (quality0to100 < 80) return 3;
	return 4;
}

// Speaker icon tier: 0 = muted, then three loudness steps.
export inline int VolumeIconTier(float vol, bool muted)
{
	if (muted) return 0;
	if (vol < 0.33f) return 1;
	if (vol < 0.66f) return 2;
	return 3;
}

// Battery severity: 0 normal/charging, 1 low (amber), 2 critical (red).
export inline int BatterySeverity(int percent, bool charging)
{
	if (charging) return 0;
	if (percent <= 10) return 2;
	if (percent <= 20) return 1;
	return 0;
}

struct SysStatusAudioWorker;
struct SysStatusBrightnessWorker;

export class SystemStatusService
{
public:
	SystemStatusService() = default;

	SystemStatusService(const SystemStatusService &) = delete;

	SystemStatusService &operator=(const SystemStatusService &) = delete;

	bool Start(HWND notifyHwnd);

	void Stop();

	// Thread-safe snapshot copy: assembles the last committed state of every
	// backend. Writers are the worker threads and the UI-thread pollers.
	SystemStatusSnapshot Snapshot() const;

	// --- audio actions (UI thread; executed on the audio worker thread) ----
	// Gesture OSDs are posted after the worker has applied the change.
	void AdjustVolumeByWheel(int detents);

	void SetVolumeScalar(float volume01);

	void ToggleMute(bool showOsd = false);

	// Brightness write (debounced inside the worker, 40ms merge window).
	void SetBrightnessPercent(int percent);

	// Input method toggle targeting the window that owns the input focus.
	// Falls back to a layout-cycle input-language request for pure TSF
	// foregrounds where the classic IMM control window does not exist.
	void ToggleInputMethod(HWND targetFgHwnd);

	// External IME provider handoff (shell.ime_service): when engaged, the
	// coarse 2s IMM32 poller stops overwriting the push-driven TSF state.
	// ToggleInputMethod and the poll fallback stay live for the fallback path.
	void SetExternalImeProvider(bool external)
	{
		externalImeProvider_.store(external, std::memory_order_release);
	}

	bool HasExternalImeProvider() const
	{
		return externalImeProvider_.load(std::memory_order_acquire);
	}

	// Commits externally-driven IME state (posts the change message on real
	// deltas only — the IME capsule never flickers from redundant pushes).
	void CommitImeState(
		ImeIndicatorState state,
		std::wstring      shortLabel,
		std::wstring      displayName,
		bool              hasModeToggle);

	// WM_POWERBROADCAST forward: forces an immediate power re-read.
	void NotifyPowerBroadcast();

	// UI-thread poll tick (2s cadence): power every 30s, network every 14s,
	// IME every tick. Polls post the change message only on real deltas.
	void PollTick(HWND fgHwnd = nullptr);

	// Immediate IME probe (foreground window changed). Pass nullptr to probe
	// whatever window currently owns the foreground.
	void PollImeNow(HWND fgHwnd);

	// --- backend entry points (called by the workers, never by the UI) -----
	void CommitAudioState(
		bool                available,
		bool                muted,
		float               volume,
		const std::wstring &deviceName);

	void CommitBrightnessState(bool supported, int percent, bool osdEvent);

	void PostOsd(OsdKind kind);

	HWND NotifyHwnd() const
	{
		return notifyHwnd_;
	}

	// Network state re-read + commit, shared by the poll tick and the system
	// change callbacks (which fire on arbitrary threads).
	void QueryAndCommitNetwork();

private:
	HWND                 notifyHwnd_{nullptr};
	mutable std::mutex   mtx_;
	SystemStatusSnapshot snap_;

	SysStatusAudioWorker *     audio_{nullptr};
	SysStatusBrightnessWorker *brightness_{nullptr};

	int               pollTickCount_{0};
	std::atomic<bool> externalImeProvider_{false};

	SystemStatusSnapshot LockedSnapshot() const;

	void PollPower();

	void PollIme(HWND fgHwnd);
};

module :private;

// Worker state blocks: complete types declared at module scope so the service
// class members resolve to THESE definitions; the anonymous namespace below
// only holds COM declarations and helpers.
// IMC_* control codes (dimm.h — that header is unusable inside clang modules,
// so the two constants this module needs are written as literals).
constexpr WPARAM kImcGetOpenStatus     = 0x0005;
constexpr WPARAM kImcGetConversionMode = 0x0001;
constexpr WPARAM kImcSetOpenStatus     = 0x0006;

struct SysStatusAudioWorker
{
	SystemStatusService *service{nullptr};
	HANDLE               stopEvent{nullptr};
	DWORD                threadId{0};

	std::thread thread;

	struct Command
	{
		int   kind;
		float value;
		bool  showOsd;
	};

	std::mutex           cmdMutex;
	std::vector<Command> commands;

	std::atomic<bool> rebindRequested{false};

	class EndpointCallback;
	class DeviceNotification;
};

struct SysStatusBrightnessWorker
{
	SystemStatusService *service{nullptr};
	HANDLE               stopEvent{nullptr};
	HANDLE               writeEvent{nullptr};
	std::thread          thread;
	std::atomic<int>     pendingPercent{-1};
	std::atomic<int>     selfWritePercent{-1};
};

// --- GUID literals verified against the 10.0.26100.0 SDK headers -----------
// (mmdeviceapi.h, endpointvolume.h, wbemcli.h — written as literals because
// clang modules must never see INITGUID-style extern definitions.)
constexpr GUID kClsIdMMDeviceEnumerator = {
	0xbcde0395,
	0xe52f,
	0x467c,
	{0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e}
};
constexpr GUID kIidIMMDeviceEnumerator = {
	0xa95664d2,
	0x9614,
	0x4f35,
	{0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6}
};
constexpr GUID kIidIMMNotificationClient = {
	0x7991eec9,
	0x7e89,
	0x4d85,
	{0x83, 0x90, 0x6c, 0x70, 0x3c, 0xec, 0x60, 0xc0}
};
constexpr GUID kIidIAudioEndpointVolume = {
	0x5cdf2c82,
	0x841e,
	0x4546,
	{0x97, 0x22, 0x0c, 0xf7, 0x40, 0x78, 0x22, 0x9a}
};
constexpr GUID kIidIAudioEndpointVolumeCallback = {
	0x657804fa,
	0xd6ad,
	0x4496,
	{0x8a, 0x60, 0x35, 0x27, 0x52, 0xaf, 0x4f, 0x89}
};
constexpr GUID kAudioWriteContext = {
	0x669ad3d9,
	0x7085,
	0x4ddf,
	{0x82, 0xd4, 0x4f, 0xc2, 0x56, 0x30, 0x0a, 0x71}
};
constexpr GUID kClsIdWbemLocator = {
	0x4590f811,
	0x1d3a,
	0x11d0,
	{0x89, 0x1f, 0x00, 0xaa, 0x00, 0x4b, 0x2e, 0x24}
};
constexpr GUID kIidIWbemLocator = {
	0xdc12a687,
	0x737f,
	0x11cf,
	{0x88, 0x4d, 0x00, 0xaa, 0x00, 0x4b, 0x2e, 0x24}
};
constexpr GUID kIidIWbemObjectSink = {
	0x7c857801,
	0x7381,
	0x11cf,
	{0x88, 0x4d, 0x00, 0xaa, 0x00, 0x4b, 0x2e, 0x24}
};
// PKEY_Device_FriendlyName (devpkey.h): pid 14 on this fmtid.
constexpr GUID kFmtidPkeyDeviceFriendlyName = {
	0xa45c254e,
	0xdf1c,
	0x4efd,
	{0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}
};

// --- minimal COM interface declarations (vtable-order faithful) -------------
// Hand-declared so this module never depends on mmdeviceapi.h/endpointvolume.h
// MIDL codegen quirks inside clang modules. Every slot up to the methods
// actually consumed is declared in order.

struct IMMDevice;
struct IMMDeviceEnumerator;
struct IAudioEndpointVolume;
struct IAudioEndpointVolumeCallback;
struct IMMNotificationClient;

struct IPropertyStore : IUnknown
{
	virtual HRESULT STDMETHODCALLTYPE GetCount(DWORD *out) = 0;

	virtual HRESULT STDMETHODCALLTYPE GetAt(DWORD index, PROPERTYKEY *key) = 0;

	virtual HRESULT STDMETHODCALLTYPE GetValue(
		const PROPERTYKEY &key,
		PROPVARIANT *      out) = 0;

	virtual HRESULT STDMETHODCALLTYPE SetValue(
		const PROPERTYKEY &key,
		const PROPVARIANT &value) = 0;

	virtual HRESULT STDMETHODCALLTYPE Commit() = 0;
};

struct IMMDevice : IUnknown
{
	virtual HRESULT STDMETHODCALLTYPE Activate(
		const GUID & iid,
		DWORD        clsCtx,
		PROPVARIANT *activationParams,
		void **      outInterface) = 0;

	virtual HRESULT STDMETHODCALLTYPE OpenPropertyStore(
		DWORD            stgmAccess,
		IPropertyStore **out) = 0;

	virtual HRESULT STDMETHODCALLTYPE GetId(LPWSTR *outId) = 0;

	virtual HRESULT STDMETHODCALLTYPE GetState(DWORD *outState) = 0;
};

struct IMMNotificationClient : IUnknown
{
	virtual HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(
		LPCWSTR deviceId,
		DWORD   newState) = 0;

	virtual HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR deviceId) = 0;

	virtual HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR deviceId) = 0;

	virtual HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(
		int     flow,
		int     role,
		LPCWSTR defaultDeviceId) = 0;

	virtual HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(
		LPCWSTR           deviceId,
		const PROPERTYKEY key) = 0;
};

struct IMMDeviceEnumerator : IUnknown
{
	virtual HRESULT STDMETHODCALLTYPE EnumAudioEndpoints(
		int    dataFlow,
		DWORD  stateMask,
		void **out) = 0;

	virtual HRESULT STDMETHODCALLTYPE GetDefaultAudioEndpoint(
		int         dataFlow,
		int         role,
		IMMDevice **out) = 0;

	// GetDevice sits between GetDefault and Register in the real vtable —
	// omitting it shifted every later slot by one, so the notification
	// registration landed on CDeviceEnumerator::GetDevice and tore the
	// process apart (APPCRASH in MMDevApi.dll, 2026-11-29).
	virtual HRESULT STDMETHODCALLTYPE GetDevice(LPCWSTR deviceId, IMMDevice **out) = 0;

	virtual HRESULT STDMETHODCALLTYPE RegisterEndpointNotificationCallback(
		IMMNotificationClient *client) = 0;

	virtual HRESULT STDMETHODCALLTYPE UnregisterEndpointNotificationCallback(
		IMMNotificationClient *client) = 0;
};

struct IAudioEndpointVolumeCallback : IUnknown
{
	virtual HRESULT STDMETHODCALLTYPE OnNotify(void *notifyData) = 0;
};

struct IAudioEndpointVolume : IUnknown
{
	virtual HRESULT STDMETHODCALLTYPE RegisterControlChangeNotify(
		IAudioEndpointVolumeCallback *callback) = 0;

	virtual HRESULT STDMETHODCALLTYPE UnregisterControlChangeNotify(
		IAudioEndpointVolumeCallback *callback) = 0;

	virtual HRESULT STDMETHODCALLTYPE GetChannelCount(UINT *out) = 0;

	virtual HRESULT STDMETHODCALLTYPE SetMasterVolumeLevel(
		float       levelDb,
		const GUID *eventContext) = 0;

	virtual HRESULT STDMETHODCALLTYPE SetMasterVolumeLevelScalar(
		float       level,
		const GUID *eventContext) = 0;

	virtual HRESULT STDMETHODCALLTYPE GetMasterVolumeLevel(float *levelDb) = 0;

	virtual HRESULT STDMETHODCALLTYPE GetMasterVolumeLevelScalar(float *level) = 0;

	virtual HRESULT STDMETHODCALLTYPE SetChannelVolumeLevel(
		UINT        channel,
		float       levelDb,
		const GUID *eventContext) = 0;

	virtual HRESULT STDMETHODCALLTYPE SetChannelVolumeLevelScalar(
		UINT        channel,
		float       level,
		const GUID *eventContext) = 0;

	virtual HRESULT STDMETHODCALLTYPE GetChannelVolumeLevel(UINT channel, float *levelDb)
	= 0;

	virtual HRESULT STDMETHODCALLTYPE GetChannelVolumeLevelScalar(
		UINT   channel,
		float *level) = 0;

	virtual HRESULT STDMETHODCALLTYPE SetMute(BOOL mute, const GUID *eventContext) = 0;

	virtual HRESULT STDMETHODCALLTYPE GetMute(BOOL *mute) = 0;
};

// AUDIO_VOLUME_NOTIFICATION_DATA (endpointvolume.h) — read by the callback.
struct AudioVolumeNotificationData
{
	GUID  guidEventContext;
	BOOL  bMuted;
	float fMasterVolume;
	UINT  nChannels;
	float afChannelVolumes[1];
};

constexpr int kRenderFlow  = 0; // eRender
constexpr int kConsoleRole = 0; // eConsole

// --- WMI interface declarations (wbemcli.h vtables) --------------------------

struct IWbemServices;
struct IWbemClassObject;
struct IEnumWbemClassObject;
struct IWbemContext;

struct IWbemLocator : IUnknown
{
	virtual HRESULT STDMETHODCALLTYPE ConnectServer(
		const BSTR      networkResource,
		const BSTR      user,
		const BSTR      password,
		const BSTR      locale,
		long            securityFlags,
		const BSTR      authority,
		IWbemContext *  ctx,
		IWbemServices **out) = 0;
};

struct IWbemObjectSink : IUnknown
{
	virtual HRESULT STDMETHODCALLTYPE Indicate(
		long               objectCount,
		IWbemClassObject **objects) = 0;

	virtual HRESULT STDMETHODCALLTYPE SetStatus(
		long              flags,
		HRESULT           result,
		const BSTR        strParam,
		IWbemClassObject *objParam) = 0;
};

struct IWbemClassObject : IUnknown
{
	virtual HRESULT STDMETHODCALLTYPE GetQualifierSet(void **out) = 0;

	virtual HRESULT STDMETHODCALLTYPE Get(
		LPCWSTR  name,
		long     flags,
		VARIANT *val,
		long *   type,
		long *   flavor) = 0;

	virtual HRESULT STDMETHODCALLTYPE Put(
		LPCWSTR  name,
		long     flags,
		VARIANT *val,
		long     type) = 0;

	virtual HRESULT STDMETHODCALLTYPE Delete(LPCWSTR name) = 0;

	virtual HRESULT STDMETHODCALLTYPE GetNames(
		LPCWSTR  qualifierName,
		long     flags,
		VARIANT *qualifierVal,
		void **  names) = 0;

	virtual HRESULT STDMETHODCALLTYPE BeginEnumeration(long enumFlags) = 0;

	virtual HRESULT STDMETHODCALLTYPE Next(
		long     flags,
		BSTR *   name,
		VARIANT *val,
		long *   type,
		long *   flavor) = 0;

	virtual HRESULT STDMETHODCALLTYPE EndEnumeration() = 0;

	virtual HRESULT STDMETHODCALLTYPE GetPropertyQualifierSet(LPCWSTR prop, void **out) =
	0;

	virtual HRESULT STDMETHODCALLTYPE Clone(IWbemClassObject **out) = 0;

	virtual HRESULT STDMETHODCALLTYPE GetObjectText(long flags, BSTR *text) = 0;

	virtual HRESULT STDMETHODCALLTYPE SpawnDerivedClass(
		long               flags,
		IWbemClassObject **out) = 0;

	virtual HRESULT STDMETHODCALLTYPE SpawnInstance(long flags, IWbemClassObject **out) =
	0;

	virtual HRESULT STDMETHODCALLTYPE CompareTo(
		long              flags,
		IWbemClassObject *compareTo) = 0;

	virtual HRESULT STDMETHODCALLTYPE GetPropertyOrigin(LPCWSTR name, BSTR *className) =
	0;

	virtual HRESULT STDMETHODCALLTYPE InheritsFrom(LPCWSTR ancestor) = 0;

	virtual HRESULT STDMETHODCALLTYPE GetMethod(
		LPCWSTR            name,
		long               flags,
		IWbemClassObject **inParams,
		IWbemClassObject **outParams) = 0;

	virtual HRESULT STDMETHODCALLTYPE PutMethod(
		LPCWSTR           name,
		long              flags,
		IWbemClassObject *inParams,
		IWbemClassObject *outParams) = 0;

	virtual HRESULT STDMETHODCALLTYPE DeleteMethod(LPCWSTR name) = 0;

	virtual HRESULT STDMETHODCALLTYPE BeginMethodEnumeration(long enumFlags) = 0;

	virtual HRESULT STDMETHODCALLTYPE NextMethod(
		long               flags,
		BSTR *             name,
		IWbemClassObject **inParams,
		IWbemClassObject **outParams) = 0;

	virtual HRESULT STDMETHODCALLTYPE EndMethodEnumeration() = 0;

	virtual HRESULT STDMETHODCALLTYPE GetMethodQualifierSet(LPCWSTR method, void **out) =
	0;

	virtual HRESULT STDMETHODCALLTYPE GetMethodOrigin(
		LPCWSTR methodName,
		BSTR *  className) = 0;
};

struct IEnumWbemClassObject : IUnknown
{
	virtual HRESULT STDMETHODCALLTYPE Reset() = 0;

	virtual HRESULT STDMETHODCALLTYPE Next(
		long               timeout,
		ULONG              count,
		IWbemClassObject **objects,
		ULONG *            returned) = 0;

	virtual HRESULT STDMETHODCALLTYPE NextAsync(ULONG count, IWbemObjectSink *sink) = 0;

	virtual HRESULT STDMETHODCALLTYPE Clone(IEnumWbemClassObject **out) = 0;

	virtual HRESULT STDMETHODCALLTYPE Skip(long timeout, ULONG count) = 0;
};

struct IWbemServices : IUnknown
{
	virtual HRESULT STDMETHODCALLTYPE OpenNamespace(
		const BSTR      ns,
		long            flags,
		IWbemContext *  ctx,
		IWbemServices **out,
		void **         callResult) = 0;

	virtual HRESULT STDMETHODCALLTYPE CancelAsyncCall(IWbemObjectSink *sink) = 0;

	virtual HRESULT STDMETHODCALLTYPE QueryObjectSink(long flags, IWbemObjectSink **out) =
	0;

	virtual HRESULT STDMETHODCALLTYPE GetObject(
		const BSTR         objectPath,
		long               flags,
		IWbemContext *     ctx,
		IWbemClassObject **out,
		void **            callResult) = 0;

	virtual HRESULT STDMETHODCALLTYPE GetObjectAsync(
		const BSTR       objectPath,
		long             flags,
		IWbemContext *   ctx,
		IWbemObjectSink *sink) = 0;

	virtual HRESULT STDMETHODCALLTYPE PutClass(
		IWbemClassObject *obj,
		long              flags,
		IWbemContext *    ctx,
		void **           callResult) = 0;

	virtual HRESULT STDMETHODCALLTYPE PutClassAsync(
		IWbemClassObject *obj,
		long              flags,
		IWbemContext *    ctx,
		IWbemObjectSink * sink) = 0;

	virtual HRESULT STDMETHODCALLTYPE DeleteClass(
		const BSTR    className,
		long          flags,
		IWbemContext *ctx,
		void **       callResult) = 0;

	virtual HRESULT STDMETHODCALLTYPE DeleteClassAsync(
		const BSTR       className,
		long             flags,
		IWbemContext *   ctx,
		IWbemObjectSink *sink) = 0;

	virtual HRESULT STDMETHODCALLTYPE CreateClassEnum(
		const BSTR             superclass,
		long                   flags,
		IWbemContext *         ctx,
		IEnumWbemClassObject **out) = 0;

	virtual HRESULT STDMETHODCALLTYPE CreateClassEnumAsync(
		const BSTR       superclass,
		long             flags,
		IWbemContext *   ctx,
		IWbemObjectSink *sink) = 0;

	virtual HRESULT STDMETHODCALLTYPE PutInstance(
		IWbemClassObject *inst,
		long              flags,
		IWbemContext *    ctx,
		void **           callResult) = 0;

	virtual HRESULT STDMETHODCALLTYPE PutInstanceAsync(
		IWbemClassObject *inst,
		long              flags,
		IWbemContext *    ctx,
		IWbemObjectSink * sink) = 0;

	virtual HRESULT STDMETHODCALLTYPE DeleteInstance(
		const BSTR    objectPath,
		long          flags,
		IWbemContext *ctx,
		void **       callResult) = 0;

	virtual HRESULT STDMETHODCALLTYPE DeleteInstanceAsync(
		const BSTR       objectPath,
		long             flags,
		IWbemContext *   ctx,
		IWbemObjectSink *sink) = 0;

	virtual HRESULT STDMETHODCALLTYPE CreateInstanceEnum(
		const BSTR             className,
		long                   flags,
		IWbemContext *         ctx,
		IEnumWbemClassObject **out) = 0;

	virtual HRESULT STDMETHODCALLTYPE CreateInstanceEnumAsync(
		const BSTR       className,
		long             flags,
		IWbemContext *   ctx,
		IWbemObjectSink *sink) = 0;

	virtual HRESULT STDMETHODCALLTYPE ExecQuery(
		const BSTR             queryLanguage,
		const BSTR             query,
		long                   flags,
		IWbemContext *         ctx,
		IEnumWbemClassObject **out) = 0;

	virtual HRESULT STDMETHODCALLTYPE ExecQueryAsync(
		const BSTR       queryLanguage,
		const BSTR       query,
		long             flags,
		IWbemContext *   ctx,
		IWbemObjectSink *sink) = 0;

	virtual HRESULT STDMETHODCALLTYPE ExecNotificationQuery(
		const BSTR             queryLanguage,
		const BSTR             query,
		long                   flags,
		IWbemContext *         ctx,
		IEnumWbemClassObject **out) = 0;

	virtual HRESULT STDMETHODCALLTYPE ExecNotificationQueryAsync(
		const BSTR       queryLanguage,
		const BSTR       query,
		long             flags,
		IWbemContext *   ctx,
		IWbemObjectSink *sink) = 0;

	virtual HRESULT STDMETHODCALLTYPE ExecMethod(
		const BSTR         objectPath,
		const BSTR         methodName,
		long               flags,
		IWbemContext *     ctx,
		IWbemClassObject * inParams,
		IWbemClassObject **outParams,
		void **            callResult) = 0;

	virtual HRESULT STDMETHODCALLTYPE ExecMethodAsync(
		const BSTR        objectPath,
		const BSTR        methodName,
		long              flags,
		IWbemContext *    ctx,
		IWbemClassObject *inParams,
		IWbemObjectSink * sink) = 0;
};

// Tiny scoped COM pointer for the worker internals (Microsoft::WRL is avoided
// here to keep clang module instantiation surfaces minimal).
template<typename T>
struct ComPtr
{
	T *ptr{nullptr};

	ComPtr() = default;

	ComPtr(const ComPtr &) = delete;

	ComPtr &operator=(const ComPtr &) = delete;

	~ComPtr()
	{
		Reset();
	}

	void Reset()
	{
		if (ptr)
		{
			ptr->Release();
			ptr = nullptr;
		}
	}

	T **operator&()
	{
		Reset();
		return &ptr;
	}

	T *operator->() const
	{
		return ptr;
	}

	operator T *() const
	{
		return ptr;
	}
};

// --- audio worker ------------------------------------------------------------


class SysStatusAudioWorker::EndpointCallback final : public IAudioEndpointVolumeCallback
{
public:
	explicit EndpointCallback(SysStatusAudioWorker *worker) : worker_(worker)
	{}

	HRESULT STDMETHODCALLTYPE QueryInterface(const IID &iid, void **out) override
	{
		if (!out) return E_POINTER;
		if (iid == IID_IUnknown || iid == kIidIAudioEndpointVolumeCallback)
		{
			*out = static_cast<IAudioEndpointVolumeCallback *>(this);
			InterlockedIncrement(&refs_);
			return S_OK;
		}
		*out = nullptr;
		return E_NOINTERFACE;
	}

	ULONG STDMETHODCALLTYPE AddRef() override
	{
		return static_cast<ULONG>(InterlockedIncrement(&refs_));
	}

	ULONG STDMETHODCALLTYPE Release() override
	{
		ULONG left = static_cast<ULONG>(InterlockedDecrement(&refs_));
		if (left == 0) delete this;
		return left;
	}

	HRESULT STDMETHODCALLTYPE OnNotify(void *notifyData) override
	{
		if (!worker_ || !notifyData) return S_OK;
		auto *data = static_cast<AudioVolumeNotificationData *>(notifyData);
		SystemStatusService *service = worker_->service;
		if (!service) return S_OK;
		// Own writes are read back by the worker; delayed echoes must not
		// overwrite newer commands or generate a second OSD.
		if (data->guidEventContext == kAudioWriteContext) return S_OK;
		service->CommitAudioState(true, data->bMuted != FALSE, data->fMasterVolume, {});
		service->PostOsd(OsdKind::Volume);
		return S_OK;
	}

private:
	SysStatusAudioWorker *worker_;
	long                  refs_{1};
};

class SysStatusAudioWorker::DeviceNotification final : public IMMNotificationClient
{
public:
	explicit DeviceNotification(SysStatusAudioWorker *worker) : worker_(worker)
	{}

	HRESULT STDMETHODCALLTYPE QueryInterface(const IID &iid, void **out) override
	{
		if (!out) return E_POINTER;
		if (iid == IID_IUnknown || iid == kIidIMMNotificationClient)
		{
			*out = static_cast<IMMNotificationClient *>(this);
			InterlockedIncrement(&refs_);
			return S_OK;
		}
		*out = nullptr;
		return E_NOINTERFACE;
	}

	ULONG STDMETHODCALLTYPE AddRef() override
	{
		return static_cast<ULONG>(InterlockedIncrement(&refs_));
	}

	ULONG STDMETHODCALLTYPE Release() override
	{
		ULONG left = static_cast<ULONG>(InterlockedDecrement(&refs_));
		if (left == 0) delete this;
		return left;
	}

	HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override
	{
		return S_OK;
	}

	HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override
	{
		return S_OK;
	}

	HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override
	{
		return S_OK;
	}

	HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(int flow, int role, LPCWSTR) override
	{
		// Only the render+console endpoint is bound; any other change is noise.
		if (worker_ && flow == kRenderFlow && role == kConsoleRole)
			worker_->rebindRequested.store(true, std::memory_order_release);
		return S_OK;
	}

	HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override
	{
		return S_OK;
	}

private:
	SysStatusAudioWorker *worker_;
	long                  refs_{1};
};

std::wstring ReadEndpointFriendlyName(IMMDevice *device)
{
	if (!device) return {};
	ComPtr<IPropertyStore> props;
	if (FAILED(device->OpenPropertyStore(STGM_READ, &props.ptr))) return {};
	if (!props.ptr) return {};

	PROPERTYKEY key{};
	key.fmtid = kFmtidPkeyDeviceFriendlyName;
	key.pid   = 14;
	PROPVARIANT var{};
	PropVariantInit(&var);
	std::wstring name;
	if (SUCCEEDED(props->GetValue(key, &var)) && var.vt == VT_LPWSTR && var.pwszVal)
		name = var.pwszVal;
	PropVariantClear(&var);
	return name;
}

void AudioWorkerMain(SysStatusAudioWorker *worker)
{
	SystemStatusService *service = worker->service;
	CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

	ComPtr<IMMDeviceEnumerator>               enumerator;
	ComPtr<IMMDevice>                         device;
	ComPtr<IAudioEndpointVolume>              epv;
	SysStatusAudioWorker::EndpointCallback *  epCallback     = nullptr;
	SysStatusAudioWorker::DeviceNotification *devNotify      = nullptr;
	bool                                      epRegistered   = false;
	bool                                      enumRegistered = false;

	auto releaseEndpoint = [&]()
	{
		if (epRegistered && epv && epCallback)
		{
			epv->UnregisterControlChangeNotify(epCallback);
			epRegistered = false;
		}
		epv.Reset();
		device.Reset();
	};

	if (SUCCEEDED(
		CoCreateInstance(
			kClsIdMMDeviceEnumerator,
			nullptr,
			CLSCTX_ALL,
			kIidIMMDeviceEnumerator,
			reinterpret_cast<void **>(&enumerator))))
	{
		devNotify = new SysStatusAudioWorker::DeviceNotification(worker);
		if (SUCCEEDED(enumerator->RegisterEndpointNotificationCallback(devNotify)))
			enumRegistered = true;
	}

	auto bindDefaultEndpoint = [&]()
	{
		releaseEndpoint();
		ComPtr<IMMDevice> dev;
		if (!enumerator || FAILED(
			enumerator->GetDefaultAudioEndpoint(
				kRenderFlow,
				kConsoleRole,
				&dev.ptr)) || !dev)
		{
			service->CommitAudioState(false, false, 0.f, {});
			return;
		}
		void *rawVolume = nullptr;
		if (FAILED(
			dev->Activate(
				kIidIAudioEndpointVolume,
				CLSCTX_ALL,
				nullptr,
				&rawVolume)) || !rawVolume)
		{
			service->CommitAudioState(false, false, 0.f, {});
			return;
		}
		epv.ptr = static_cast<IAudioEndpointVolume *>(rawVolume);

		if (!epCallback) epCallback = new SysStatusAudioWorker::EndpointCallback(worker);
		epRegistered = SUCCEEDED(epv->RegisterControlChangeNotify(epCallback));

		float scalar = 0.f;
		BOOL  muted  = FALSE;
		epv->GetMasterVolumeLevelScalar(&scalar);
		epv->GetMute(&muted);
		device.ptr = dev.ptr;
		dev.ptr    = nullptr; // adopt ownership into the outer ComPtr
		service->CommitAudioState(
			true,
			muted != FALSE,
			scalar,
			ReadEndpointFriendlyName(device));
	};

	bindDefaultEndpoint();

	std::vector<SysStatusAudioWorker::Command> commands;
	for (;;)
	{
		if (WaitForSingleObject(worker->stopEvent, 0) == WAIT_OBJECT_0)
			break;

		// Pump the STA so marshaled COM callbacks (OnNotify) get delivered.
		MSG msg{};
		while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
		{
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}

		if (worker->rebindRequested.exchange(false, std::memory_order_acq_rel))
			bindDefaultEndpoint();

		{
			std::lock_guard lk(worker->cmdMutex);
			commands.swap(worker->commands);
		}
		for (const auto &command: commands)
		{
			if (!epv) continue;
			if (command.kind == 1)
				epv->SetMasterVolumeLevelScalar(
					(std::clamp)(command.value, 0.f, 1.f),
					&kAudioWriteContext);
			else if (command.kind == 2)
			{
				BOOL muted = FALSE;
				if (SUCCEEDED(epv->GetMute(&muted)))
					epv->SetMute(!muted, &kAudioWriteContext);
			}
			else if (command.kind == 3)
			{
				float current = 0.f;
				if (SUCCEEDED(epv->GetMasterVolumeLevelScalar(&current)))
					epv->SetMasterVolumeLevelScalar(
						StepVolumeScalar(current, static_cast<int>(command.value)),
						&kAudioWriteContext);
			}
			float scalar = 0.f;
			BOOL  muted  = FALSE;
			if (SUCCEEDED(epv->GetMasterVolumeLevelScalar(&scalar)) && SUCCEEDED(
				epv->GetMute(&muted)))
			{
				service->CommitAudioState(true, muted != FALSE, scalar, {});
				if (command.showOsd) service->PostOsd(OsdKind::Volume);
			}
		}
		commands.clear();

		Sleep(20);
	}

	releaseEndpoint();
	if (enumRegistered && enumerator && devNotify)
		enumerator->UnregisterEndpointNotificationCallback(devNotify);
	if (epCallback) epCallback->Release();
	if (devNotify) devNotify->Release();
	enumerator.Reset();
	CoUninitialize();
}

// --- brightness worker ---------------------------------------------------------


class BrightnessEventSink final : public IWbemObjectSink
{
public:
	explicit BrightnessEventSink(SysStatusBrightnessWorker *worker) : worker_(worker)
	{}

	HRESULT STDMETHODCALLTYPE QueryInterface(const IID &iid, void **out) override
	{
		if (!out) return E_POINTER;
		if (iid == IID_IUnknown || iid == kIidIWbemObjectSink)
		{
			*out = static_cast<IWbemObjectSink *>(this);
			InterlockedIncrement(&refs_);
			return S_OK;
		}
		*out = nullptr;
		return E_NOINTERFACE;
	}

	ULONG STDMETHODCALLTYPE AddRef() override
	{
		return static_cast<ULONG>(InterlockedIncrement(&refs_));
	}

	ULONG STDMETHODCALLTYPE Release() override
	{
		ULONG left = static_cast<ULONG>(InterlockedDecrement(&refs_));
		if (left == 0) delete this;
		return left;
	}

	HRESULT STDMETHODCALLTYPE Indicate(
		long               objectCount,
		IWbemClassObject **objects) override
	{
		if (!worker_ || !worker_->service) return S_OK;
		for (long i = 0; i < objectCount; ++i)
		{
			if (!objects || !objects[i]) continue;
			VARIANT val{};
			VariantInit(&val);
			if (SUCCEEDED(objects[i]->Get(L"Brightness", 0, &val, nullptr, nullptr)))
			{
				int percent = -1;
				if (val.vt == VT_UI1) percent = val.bVal;
				else if (val.vt == VT_I4) percent = val.lVal;
				else if (val.vt == VT_UI4) percent = static_cast<int>(val.ulVal);
				if (percent >= 0)
				{
					int        expected = percent;
					const bool ownWrite = worker_->selfWritePercent.
					                               compare_exchange_strong(expected, -1);
					if (!ownWrite)
					{
						worker_->selfWritePercent.store(-1);
						worker_->service->CommitBrightnessState(true, percent, true);
					}
				}
			}
			VariantClear(&val);
		}
		return S_OK;
	}

	HRESULT STDMETHODCALLTYPE SetStatus(
		long,
		HRESULT,
		const BSTR,
		IWbemClassObject *) override
	{
		return S_OK;
	}

private:
	SysStatusBrightnessWorker *worker_;
	long                       refs_{1};
};

// dxva2.dll DDC/CI fallback entry points (delay-loaded: the dll is absent on
// some headless/server configurations).
struct DdcApi
{
	HMODULE module{nullptr};
	using GetNumberOfPhysicalMonitorsFn = BOOL(WINAPI *)(HMONITOR, DWORD *);
	using GetPhysicalMonitorsFn = BOOL(WINAPI *)(HMONITOR, DWORD, void *);
	using GetMonitorBrightnessFn = BOOL(WINAPI *)(HANDLE, DWORD *, DWORD *, DWORD *);
	using SetMonitorBrightnessFn = BOOL(WINAPI *)(HANDLE, DWORD);
	using DestroyPhysicalMonitorFn = BOOL(WINAPI *)(HANDLE);

	GetNumberOfPhysicalMonitorsFn getNumberOfPhysicalMonitors{nullptr};
	GetPhysicalMonitorsFn         getPhysicalMonitors{nullptr};
	GetMonitorBrightnessFn        getMonitorBrightness{nullptr};
	SetMonitorBrightnessFn        setMonitorBrightness{nullptr};
	DestroyPhysicalMonitorFn      destroyPhysicalMonitor{nullptr};
	HANDLE                        physicalMonitor{nullptr};

	bool Load()
	{
		module = LoadLibraryW(L"dxva2.dll");
		if (!module) return false;
		getNumberOfPhysicalMonitors = reinterpret_cast<GetNumberOfPhysicalMonitorsFn>(
			GetProcAddress(module, "GetNumberOfPhysicalMonitorsFromHMONITOR"));
		getPhysicalMonitors = reinterpret_cast<GetPhysicalMonitorsFn>(GetProcAddress(
			module,
			"GetPhysicalMonitorsFromHMONITOR"));
		getMonitorBrightness = reinterpret_cast<GetMonitorBrightnessFn>(GetProcAddress(
			module,
			"GetMonitorBrightness"));
		setMonitorBrightness = reinterpret_cast<SetMonitorBrightnessFn>(GetProcAddress(
			module,
			"SetMonitorBrightness"));
		destroyPhysicalMonitor = reinterpret_cast<DestroyPhysicalMonitorFn>(
			GetProcAddress(module, "DestroyPhysicalMonitor"));
		if (!getNumberOfPhysicalMonitors || !getPhysicalMonitors || !getMonitorBrightness
			|| !setMonitorBrightness || !destroyPhysicalMonitor)
		{
			return false;
		}
		HMONITOR primary = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
		DWORD    count   = 0;
		if (!getNumberOfPhysicalMonitors(primary, &count) || count == 0) return false;
		// PHYSICAL_MONITOR: HANDLE hPhysicalMonitor + WCHAR[128] description.
		struct PhysicalMonitor
		{
			HANDLE  h;
			wchar_t description[128];
		};
		std::vector<PhysicalMonitor> monitors(count);
		if (!getPhysicalMonitors(primary, count, monitors.data())) return false;
		physicalMonitor = monitors[0].h;
		for (DWORD i = 1; i < count; ++i)
			destroyPhysicalMonitor(monitors[i].h);
		return physicalMonitor != nullptr;
	}

	void Unload()
	{
		if (physicalMonitor && destroyPhysicalMonitor)
			destroyPhysicalMonitor(physicalMonitor);
		physicalMonitor = nullptr;
		if (module)
		{
			FreeLibrary(module);
			module = nullptr;
		}
	}
};

void BrightnessWorkerMain(SysStatusBrightnessWorker *worker)
{
	SystemStatusService *service = worker->service;
	CoInitializeEx(nullptr, COINIT_MULTITHREADED);

	ComPtr<IWbemLocator>     locator;
	ComPtr<IWbemServices>    wmi;
	ComPtr<IWbemClassObject> inParamsTemplate;
	BrightnessEventSink *    sink             = nullptr;
	bool                     eventQueryActive = false;
	bool                     haveWmi          = false;
	DdcApi                   ddc;
	bool                     haveDdc = false;
	std::wstring             methodsInstancePath;

	auto applyBrightness = [&](int percent)
	{
		if (haveWmi && inParamsTemplate && !methodsInstancePath.empty())
		{
			ComPtr<IWbemClassObject> inst;
			if (SUCCEEDED(inParamsTemplate->SpawnInstance(0, &inst)) && inst)
			{
				VARIANT timeout{};
				VariantInit(&timeout);
				timeout.vt   = VT_I4;
				timeout.lVal = 1;
				inst->Put(L"Timeout", 0, &timeout, 0);
				VariantClear(&timeout);
				VARIANT level{};
				VariantInit(&level);
				level.vt   = VT_UI1;
				level.bVal = static_cast<unsigned char>((std::clamp)(percent, 0, 100));
				inst->Put(L"Brightness", 0, &level, 0);
				VariantClear(&level);
				BSTR path   = SysAllocString(methodsInstancePath.c_str());
				BSTR method = SysAllocString(L"WmiSetBrightness");
				if (wmi) wmi->ExecMethod(
					path,
					method,
					0,
					nullptr,
					inst.ptr,
					nullptr,
					nullptr);
				SysFreeString(path);
				SysFreeString(method);
			}
		}
		else if (haveDdc && ddc.setMonitorBrightness && ddc.physicalMonitor)
		{
			DWORD minB = 0, curB = 0, maxB = 100;
			if (ddc.getMonitorBrightness(ddc.physicalMonitor, &minB, &curB, &maxB) && maxB
				> minB)
			{
				const DWORD target = minB + static_cast<DWORD>(
					(static_cast<double>((std::clamp)(percent, 0, 100)) / 100.0) * (maxB -
						minB) + 0.5);
				ddc.setMonitorBrightness(ddc.physicalMonitor, target);
			}
		}
	};

	// WMI path: root\wmi → WmiMonitorBrightness (read) + event subscription.
	if (SUCCEEDED(
		CoCreateInstance(
			kClsIdWbemLocator,
			nullptr,
			CLSCTX_INPROC_SERVER,
			kIidIWbemLocator,
			reinterpret_cast<void **>(&locator))))
	{
		BSTR    resource = SysAllocString(L"root\\wmi");
		HRESULT hr       = locator->ConnectServer(
			resource,
			nullptr,
			nullptr,
			nullptr,
			0,
			nullptr,
			nullptr,
			&wmi);
		SysFreeString(resource);
		if (SUCCEEDED(hr) && wmi)
		{
			ComPtr<IEnumWbemClassObject> rows;
			BSTR wql = SysAllocString(L"WQL");
			BSTR query = SysAllocString(L"SELECT * FROM WmiMonitorBrightness");
			// WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY = 0x10 | 0x20
			hr = wmi->ExecQuery(wql, query, 0x30, nullptr, &rows);
			SysFreeString(wql);
			SysFreeString(query);
			if (SUCCEEDED(hr) && rows)
			{
				IWbemClassObject *row      = nullptr;
				ULONG             returned = 0;
				if (SUCCEEDED(rows->Next(-1, 1, &row, &returned)) && returned > 0 && row)
				{
					VARIANT val{};
					VariantInit(&val);
					if (SUCCEEDED(
						row->Get(L"CurrentBrightness", 0, &val, nullptr, nullptr)))
					{
						int percent = -1;
						if (val.vt == VT_UI1) percent = val.bVal;
						else if (val.vt == VT_I4) percent = val.lVal;
						else if (val.vt == VT_UI4) percent = static_cast<int>(val.ulVal);
						if (percent >= 0)
						{
							haveWmi = true;
							service->CommitBrightnessState(true, percent, false);
						}
					}
					VariantClear(&val);
					row->Release();
				}
			}

			if (haveWmi)
			{
				// Method signature + instance path for brightness writes: the
				// input-params prototype comes from the class object, while the
				// exec target must be a WmiMonitorBrightnessMethods INSTANCE.
				ComPtr<IWbemClassObject> cls;
				BSTR className = SysAllocString(L"WmiMonitorBrightnessMethods");
				if (SUCCEEDED(
					wmi->GetObject(className, 0, nullptr, &cls, nullptr)) && cls)
				{
					ComPtr<IWbemClassObject> inParams;
					BSTR methodName = SysAllocString(L"WmiSetBrightness");
					if (SUCCEEDED(
						cls->GetMethod(methodName, 0, &inParams, nullptr)) && inParams)
					{
						inParamsTemplate.ptr = inParams.ptr;
						inParams.ptr         = nullptr;
					}
					SysFreeString(methodName);
				}
				SysFreeString(className);

				ComPtr<IEnumWbemClassObject> methodRows;
				BSTR                         wqlM   = SysAllocString(L"WQL");
				BSTR                         queryM = SysAllocString(
					L"SELECT * FROM WmiMonitorBrightnessMethods");
				if (SUCCEEDED(
					wmi->ExecQuery(
						wqlM,
						queryM,
						0x30,
						nullptr,
						&methodRows)) && methodRows)
				{
					IWbemClassObject *row      = nullptr;
					ULONG             returned = 0;
					if (SUCCEEDED(methodRows->Next(-1, 1, &row, &returned)) && returned >
						0 && row)
					{
						VARIANT pathVar{};
						VariantInit(&pathVar);
						if (SUCCEEDED(row->Get(L"__PATH", 0, &pathVar, nullptr, nullptr))
							&& pathVar.vt == VT_BSTR && pathVar.bstrVal)
						{
							methodsInstancePath = pathVar.bstrVal;
						}
						VariantClear(&pathVar);
						row->Release();
					}
				}
				SysFreeString(wqlM);
				SysFreeString(queryM);

				// Async event subscription for Fn brightness keys.
				sink            = new BrightnessEventSink(worker);
				BSTR wql2       = SysAllocString(L"WQL");
				BSTR eventQuery = SysAllocString(
					L"SELECT * FROM WmiMonitorBrightnessEvent");
				HRESULT eventHr = wmi->ExecNotificationQueryAsync(
					wql2,
					eventQuery,
					0,
					nullptr,
					sink);
				SysFreeString(wql2);
				SysFreeString(eventQuery);
				eventQueryActive = SUCCEEDED(eventHr);
			}
		}
	}

	// DDC/CI fallback for machines without a WMI-exposed internal panel.
	if (!haveWmi)
	{
		if (ddc.Load())
		{
			DWORD minB = 0, curB = 0, maxB = 0;
			if (ddc.getMonitorBrightness(ddc.physicalMonitor, &minB, &curB, &maxB) && maxB
				> minB)
			{
				haveDdc           = true;
				const int percent = static_cast<int>(
					(static_cast<double>(curB - minB) / static_cast<double>(maxB - minB))
					* 100.0 + 0.5);
				service->CommitBrightnessState(true, percent, false);
			}
		}
	}

	if (!haveWmi && !haveDdc)
		service->CommitBrightnessState(false, 0, false);

	// Write loop: merges rapid slider updates into one hardware write per
	// 40ms debounce window. Event notifications arrive on COM threads.
	for (;;)
	{
		HANDLE      waits[2] = {worker->stopEvent, worker->writeEvent};
		const DWORD woke     = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
		if (woke == WAIT_OBJECT_0) break;

		// Debounce: wait a beat, then apply the LATEST requested level once.
		Sleep(40);
		const int percent = worker->pendingPercent.exchange(
			-1,
			std::memory_order_acq_rel);
		if (percent >= 0 && (haveWmi || haveDdc))
		{
			if (haveWmi) worker->selfWritePercent.store(
				percent,
				std::memory_order_release);
			applyBrightness(percent);
			service->CommitBrightnessState(true, percent, false);
		}
	}

	if (eventQueryActive && wmi && sink)
		wmi->CancelAsyncCall(sink);
	if (sink) sink->Release();
	inParamsTemplate.Reset();
	wmi.Reset();
	locator.Reset();
	ddc.Unload();
	CoUninitialize();
}

// --- wlanapi delayed loading --------------------------------------------------

struct WlanApi
{
	HMODULE module{nullptr};
	using WlanOpenHandleFn     = DWORD(WINAPI *)(DWORD, void *, DWORD *, HANDLE *);
	using WlanEnumInterfacesFn = DWORD(WINAPI *)(HANDLE, void *, void **);
	using WlanQueryInterfaceFn = DWORD(WINAPI *)(
		HANDLE,
		const GUID *,
		DWORD,
		void *,
		DWORD *,
		void **,
		DWORD *);
	using WlanRegisterNotificationFn = DWORD(WINAPI *)(
		HANDLE,
		DWORD,
		BOOL,
		void *,
		void *,
		void *,
		DWORD *);
	using WlanCloseHandleFn = DWORD(WINAPI *)(HANDLE, void *);
	using WlanFreeMemoryFn  = void(WINAPI *)(void *);

	WlanOpenHandleFn           openHandle{nullptr};
	WlanEnumInterfacesFn       enumInterfaces{nullptr};
	WlanQueryInterfaceFn       queryInterface{nullptr};
	WlanRegisterNotificationFn registerNotification{nullptr};
	WlanCloseHandleFn          closeHandle{nullptr};
	WlanFreeMemoryFn           freeMemory{nullptr};
	bool                       loaded{false};

	bool Load()
	{
		if (loaded) return openHandle != nullptr;
		loaded = true;
		module = LoadLibraryW(L"wlanapi.dll");
		if (!module) return false;
		openHandle = reinterpret_cast<WlanOpenHandleFn>(GetProcAddress(
			module,
			"WlanOpenHandle"));
		enumInterfaces = reinterpret_cast<WlanEnumInterfacesFn>(GetProcAddress(
			module,
			"WlanEnumInterfaces"));
		queryInterface = reinterpret_cast<WlanQueryInterfaceFn>(GetProcAddress(
			module,
			"WlanQueryInterface"));
		registerNotification = reinterpret_cast<WlanRegisterNotificationFn>(
			GetProcAddress(module, "WlanRegisterNotification"));
		closeHandle = reinterpret_cast<WlanCloseHandleFn>(GetProcAddress(
			module,
			"WlanCloseHandle"));
		freeMemory = reinterpret_cast<WlanFreeMemoryFn>(GetProcAddress(
			module,
			"WlanFreeMemory"));
		return openHandle && enumInterfaces && queryInterface && closeHandle &&
				freeMemory;
	}
};

// WLAN_CONNECTION_ATTRIBUTES / WLAN_ASSOCIATION_ATTRIBUTES / DOT11_SSID,
// reproduced layout-faithfully from wlanapi.h (only the leading fields we
// read matter, but the whole prefix must match the ABI).
struct WlanDot11Ssid
{
	ULONG uSSIDLength;
	UCHAR ucSSID[32];
};

struct WlanAssociationAttributes
{
	WlanDot11Ssid dot11Ssid;
	UINT          dot11BssType;
	UCHAR         dot11Bssid[6];
	UINT          dot11PhyType;
	ULONG         uDot11PhyIndex;
	ULONG         wlanSignalQuality;
	ULONG         ulRxRate;
	ULONG         ulTxRate;
};

struct WlanSecurityAttributes
{
	BOOL bSecurityEnabled;
	BOOL bOneXEnabled;
	UINT dot11AuthAlgorithm;
	UINT dot11CipherAlgorithm;
};

struct WlanConnectionAttributes
{
	UINT                      isState;
	UINT                      wlanConnectionMode;
	wchar_t                   strProfileName[256];
	WlanAssociationAttributes wlanAssociationAttributes;
	WlanSecurityAttributes    wlanSecurityAttributes;
};

struct WlanInterfaceInfo
{
	GUID    interfaceGuid;
	wchar_t strInterfaceDescription[256];
	UINT    isState;
};

struct WlanInterfaceInfoList
{
	DWORD             dwNumberOfItems;
	DWORD             dwIndex;
	WlanInterfaceInfo interfaceInfo[1];
};

constexpr DWORD kWlanIntfOpcodeCurrentConnection = 7;
constexpr UINT  kWlanInterfaceStateConnected     = 1;

struct NetworkNotifyContext
{
	SystemStatusService *service{nullptr};
	WlanApi              api;
	bool                 wlanUsable{false};
	HANDLE               wlanClient{nullptr};
	HANDLE               ipChangeHandle{nullptr};
	HANDLE               wakeEvent{nullptr};
	HANDLE               stopEvent{nullptr};
	std::thread          thread;
};

NetworkNotifyContext g_networkCtx;

// Reads the live network state. Callable from any thread (iphlpapi/wlanapi
// are thread-safe); writes nothing itself.
void QueryNetworkState(NetworkKind &kind, int &signal, std::wstring &name)
{
	kind   = NetworkKind::Offline;
	signal = 0;
	name.clear();

	if (g_networkCtx.wlanUsable)
	{
		HANDLE client     = nullptr;
		DWORD  negotiated = 0;
		if (g_networkCtx.api.openHandle(2, nullptr, &negotiated, &client) == ERROR_SUCCESS
			&& client)
		{
			WlanInterfaceInfoList *list = nullptr;
			if (g_networkCtx.api.enumInterfaces(
				client,
				nullptr,
				reinterpret_cast<void **>(&list)) == ERROR_SUCCESS && list)
			{
				for (DWORD i = 0; i < list->dwNumberOfItems; ++i)
				{
					DWORD dataSize = 0;
					void *data     = nullptr;
					DWORD opcode   = 0;
					if (g_networkCtx.api.queryInterface(
						client,
						&list->interfaceInfo[i].interfaceGuid,
						kWlanIntfOpcodeCurrentConnection,
						nullptr,
						&dataSize,
						&data,
						&opcode) != ERROR_SUCCESS || !data)
						continue;
					if (dataSize >= sizeof(WlanConnectionAttributes))
					{
						auto *conn = static_cast<WlanConnectionAttributes *>(data);
						if (conn->isState == kWlanInterfaceStateConnected)
						{
							kind   = NetworkKind::Wifi;
							signal = static_cast<int>((std::min)(
								100ul,
								conn->wlanAssociationAttributes.wlanSignalQuality));
							const ULONG ssidLen = (std::min)(
								conn->wlanAssociationAttributes.dot11Ssid.uSSIDLength,
								32ul);
							std::string ssidBytes(
								reinterpret_cast<const char *>(conn->
									wlanAssociationAttributes.dot11Ssid.ucSSID),
								static_cast<size_t>(ssidLen));
							// SSIDs are technically arbitrary bytes; UTF-8 is the
							// de-facto modern encoding.
							if (!ssidBytes.empty())
							{
								int len = MultiByteToWideChar(
									CP_UTF8,
									0,
									ssidBytes.data(),
									static_cast<int>(ssidBytes.size()),
									nullptr,
									0);
								if (len > 0)
								{
									name.resize(static_cast<size_t>(len));
									MultiByteToWideChar(
										CP_UTF8,
										0,
										ssidBytes.data(),
										static_cast<int>(ssidBytes.size()),
										name.data(),
										len);
								}
								else
								{
									name.assign(ssidBytes.begin(), ssidBytes.end());
								}
							}
							if (name.empty())
								name = L"Wi-Fi";
							g_networkCtx.api.freeMemory(data);
							data = nullptr;
							break;
						}
					}
					g_networkCtx.api.freeMemory(data);
				}
				g_networkCtx.api.freeMemory(list);
			}
			g_networkCtx.api.closeHandle(client, nullptr);
		}
	}

	if (kind == NetworkKind::Wifi) return;

	// Wired probe: an Ethernet-type interface that is operationally up and
	// media-connected counts as online even when Wi-Fi is absent or down.
	MIB_IF_TABLE2 *table = nullptr;
	if (GetIfTable2(&table) == NO_ERROR && table)
	{
		for (ULONG i = 0; i < table->NumEntries; ++i)
		{
			const MIB_IF_ROW2 &row = table->Table[i];
			if (row.Type != IF_TYPE_ETHERNET_CSMACD) continue;
			if (row.OperStatus != IfOperStatusUp) continue;
			if (row.MediaConnectState != MediaConnectStateConnected) continue;
			kind = NetworkKind::Ethernet;
			name = row.Alias[0] ? std::wstring(row.Alias) : std::wstring(L"Ethernet");
			break;
		}
		FreeMibTable(table);
	}
}


// Callbacks only wake the worker; network discovery may block in drivers.
void CALLBACK WlanNotificationShim(void * /*data*/, void * /*context*/)
{
	if (g_networkCtx.wakeEvent) SetEvent(g_networkCtx.wakeEvent);
}

void CALLBACK IpInterfaceChangeShim(
	void *context,
	MIB_IPINTERFACE_ROW * /*row*/,
	MIB_NOTIFICATION_TYPE /*type*/)
{
	if (context && g_networkCtx.wakeEvent) SetEvent(g_networkCtx.wakeEvent);
}

// --- IME probing --------------------------------------------------------------

struct ImeProbeResult
{
	ImeIndicatorState state{ImeIndicatorState::Unknown};
	std::wstring      label;
};

ImeProbeResult ProbeImeState(HWND fg)
{
	ImeProbeResult result{};
	if (!fg) return result;

	DWORD tid = GetWindowThreadProcessId(fg, nullptr);
	if (!tid) return result;
	HKL          layout  = GetKeyboardLayout(tid);
	const LANGID langid  = LOWORD(reinterpret_cast<UINT_PTR>(layout));
	const UINT   primary = PRIMARYLANGID(langid);

	// Layout-level label: ISO-639 two letters, uppercased. This is the honest
	// fallback whenever the richer IMM probe below is unavailable.
	std::wstring layoutLabel;
	{
		wchar_t iso[8]{};
		LCID    lcid = MAKELCID(langid, SORT_DEFAULT);
		if (GetLocaleInfoW(
			lcid,
			LOCALE_SISO639LANGNAME,
			iso,
			static_cast<int>(std::size(iso))) > 0)
		{
			layoutLabel = iso;
			for (auto &ch: layoutLabel)
				ch = static_cast<wchar_t>(std::towupper(ch));
			if (layoutLabel.size() > 2) layoutLabel.resize(2);
		}
		if (layoutLabel.empty()) layoutLabel = L"??";
	}

	if (primary == LANG_ENGLISH)
	{
		result.state = ImeIndicatorState::English;
		result.label = L"EN";
		return result;
	}

	if (primary == LANG_CHINESE)
	{
		// Chinese input methods carry a native/alphanumeric mode inside the
		// layout. The classic IMM control window answers conversion-mode
		// queries; where it is absent (pure TSF) or unreachable we degrade to
		// the layout-level label per spec.
		HWND imeWnd = ImmGetDefaultIMEWnd(fg);
		if (imeWnd)
		{
			DWORD_PTR openStatus = 0;
			if (SendMessageTimeoutW(
				imeWnd,
				WM_IME_CONTROL,
				kImcGetOpenStatus,
				0,
				SMTO_ABORTIFHUNG,
				30,
				&openStatus))
			{
				if (!openStatus)
				{
					result.state = ImeIndicatorState::English;
					result.label = L"EN";
					return result;
				}
				DWORD_PTR conversion = 0;
				if (SendMessageTimeoutW(
					imeWnd,
					WM_IME_CONTROL,
					kImcGetConversionMode,
					0,
					SMTO_ABORTIFHUNG,
					30,
					&conversion))
				{
					result.state = (conversion & IME_CMODE_NATIVE)
						               ? ImeIndicatorState::Chinese
						               : ImeIndicatorState::English;
					result.label = (conversion & IME_CMODE_NATIVE) ? L"中" : L"EN";
					return result;
				}
			}
		}
		result.state = ImeIndicatorState::Chinese;
		result.label = L"中";
		return result;
	}

	result.state = ImeIndicatorState::Other;
	result.label = layoutLabel;
	return result;
}

void SystemStatusService::QueryAndCommitNetwork()
{
	NetworkKind  kind   = NetworkKind::Offline;
	int          signal = 0;
	std::wstring name;
	QueryNetworkState(kind, signal, name);

	bool changed;
	{
		std::lock_guard lk(mtx_);
		changed = snap_.networkKind != kind || snap_.wifiSignal != signal || snap_.
				networkName != name;
		snap_.networkKind = kind;
		snap_.wifiSignal  = signal;
		snap_.networkName = std::move(name);
	}
	if (changed && notifyHwnd_)
		PostMessageW(notifyHwnd_, WM_APP_SYS_STATUS_CHANGED, 0, 0);
}

// --- SystemStatusService implementation ---------------------------------------


SystemStatusSnapshot SystemStatusService::LockedSnapshot() const
{
	std::lock_guard lk(mtx_);
	return snap_;
}

SystemStatusSnapshot SystemStatusService::Snapshot() const
{
	return LockedSnapshot();
}

bool SystemStatusService::Start(HWND notifyHwnd)
{
	if (notifyHwnd_) return true;
	notifyHwnd_ = notifyHwnd;

	// Audio worker (STA thread, owns WASAPI bindings).
	audio_            = new SysStatusAudioWorker();
	audio_->service   = this;
	audio_->stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	audio_->thread    = std::thread(AudioWorkerMain, audio_);

	// Brightness worker (MTA thread, owns WMI/DDC-CI).
	brightness_             = new SysStatusBrightnessWorker();
	brightness_->service    = this;
	brightness_->stopEvent  = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	brightness_->writeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	brightness_->thread     = std::thread(BrightnessWorkerMain, brightness_);

	// Network callbacks signal a worker instead of querying on the UI thread.
	g_networkCtx.service    = this;
	g_networkCtx.wlanUsable = g_networkCtx.api.Load();
	g_networkCtx.wakeEvent  = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	g_networkCtx.stopEvent  = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	g_networkCtx.thread     = std::thread(
		[this]
		{
			HANDLE waits[] = {g_networkCtx.stopEvent, g_networkCtx.wakeEvent};
			while (WaitForMultipleObjects(2, waits, FALSE, INFINITE) == WAIT_OBJECT_0 + 1)
				QueryAndCommitNetwork();
		});
	if (g_networkCtx.wlanUsable && g_networkCtx.api.registerNotification)
	{
		DWORD negotiated = 0;
		if (g_networkCtx.api.openHandle(
				2,
				nullptr,
				&negotiated,
				&g_networkCtx.wlanClient) == ERROR_SUCCESS
			&& g_networkCtx.wlanClient)
		{
			// WLAN_NOTIFICATION_SOURCE_ACM = 0x00000008
			g_networkCtx.api.registerNotification(
				g_networkCtx.wlanClient,
				0x00000008,
				FALSE,
				reinterpret_cast<void *>(&WlanNotificationShim),
				nullptr,
				nullptr,
				nullptr);
		}
	}
	NotifyIpInterfaceChange(
		AF_UNSPEC,
		reinterpret_cast<PIPINTERFACE_CHANGE_CALLBACK>(&IpInterfaceChangeShim),
		this,
		FALSE,
		&g_networkCtx.ipChangeHandle);

	// Initial reads: everything the pollers cover, right now.
	PollPower();
	SetEvent(g_networkCtx.wakeEvent);
	PollImeNow(nullptr);
	return true;
}

void SystemStatusService::Stop()
{
	if (audio_)
	{
		if (audio_->stopEvent) SetEvent(audio_->stopEvent);
		if (audio_->thread.joinable()) audio_->thread.join();
		if (audio_->stopEvent) CloseHandle(audio_->stopEvent);
		delete audio_;
		audio_ = nullptr;
	}
	if (brightness_)
	{
		if (brightness_->stopEvent) SetEvent(brightness_->stopEvent);
		if (brightness_->thread.joinable()) brightness_->thread.join();
		if (brightness_->stopEvent) CloseHandle(brightness_->stopEvent);
		if (brightness_->writeEvent) CloseHandle(brightness_->writeEvent);
		delete brightness_;
		brightness_ = nullptr;
	}
	if (g_networkCtx.service == this)
	{
		if (g_networkCtx.ipChangeHandle)
		{
			CancelMibChangeNotify2(g_networkCtx.ipChangeHandle);
			g_networkCtx.ipChangeHandle = nullptr;
		}
		if (g_networkCtx.wlanClient && g_networkCtx.api.closeHandle)
		{
			g_networkCtx.api.closeHandle(g_networkCtx.wlanClient, nullptr);
			g_networkCtx.wlanClient = nullptr;
		}
		SetEvent(g_networkCtx.stopEvent);
		if (g_networkCtx.thread.joinable()) g_networkCtx.thread.join();
		CloseHandle(g_networkCtx.stopEvent);
		CloseHandle(g_networkCtx.wakeEvent);
		g_networkCtx.stopEvent = nullptr;
		g_networkCtx.wakeEvent = nullptr;
		g_networkCtx.service   = nullptr;
	}
	notifyHwnd_ = nullptr;
}

// --- audio actions -------------------------------------------------------------

void SystemStatusService::AdjustVolumeByWheel(int detents)
{
	if (!audio_ || detents == 0) return;
	std::lock_guard lk(audio_->cmdMutex);
	audio_->commands.push_back({3, static_cast<float>(detents), true});
}

void SystemStatusService::SetVolumeScalar(float volume01)
{
	if (!audio_) return;
	std::lock_guard lk(audio_->cmdMutex);
	audio_->commands.push_back({1, volume01, false});
}

void SystemStatusService::ToggleMute(bool showOsd)
{
	if (!audio_) return;
	std::lock_guard lk(audio_->cmdMutex);
	audio_->commands.push_back({2, 0.f, showOsd});
}

void SystemStatusService::SetBrightnessPercent(int percent)
{
	if (!brightness_) return;
	brightness_->pendingPercent.store(
		(std::clamp)(percent, 0, 100),
		std::memory_order_release);
	SetEvent(brightness_->writeEvent);
	// The hardware worker publishes the applied value after the debounce.
}

void SystemStatusService::ToggleInputMethod(HWND targetFgHwnd)
{
	HWND target = targetFgHwnd ? targetFgHwnd : GetForegroundWindow();
	if (!target) return;

	HWND imeWnd = ImmGetDefaultIMEWnd(target);
	if (imeWnd)
	{
		DWORD_PTR openStatus = 0;
		if (SendMessageTimeoutW(
			imeWnd,
			WM_IME_CONTROL,
			kImcGetOpenStatus,
			0,
			SMTO_ABORTIFHUNG,
			30,
			&openStatus))
		{
			SendMessageTimeoutW(
				imeWnd,
				WM_IME_CONTROL,
				kImcSetOpenStatus,
				openStatus ? 0 : 1,
				SMTO_ABORTIFHUNG,
				30,
				nullptr);
			PollImeNow(target);
			return;
		}
	}
	// Pure TSF / UIPI-restricted foreground: degrade to cycling layouts.
	PostMessageW(target, WM_INPUTLANGCHANGEREQUEST, INPUTLANGCHANGE_FORWARD, 0);
}

void SystemStatusService::NotifyPowerBroadcast()
{
	PollPower();
}

// --- commit helpers called by the workers --------------------------------------

void SystemStatusService::CommitAudioState(
	bool                available,
	bool                muted,
	float               volume,
	const std::wstring &deviceName)
{
	volume = (std::clamp)(volume, 0.f, 1.f);
	bool changed;
	{
		std::lock_guard     lk(mtx_);
		const std::wstring &name = (!available || !deviceName.empty())
			                           ? deviceName
			                           : snap_.audioDeviceName;
		changed = snap_.audioAvailable != available || snap_.muted != muted || snap_.
				volume != volume || snap_.audioDeviceName != name;
		snap_.audioAvailable = available;
		snap_.muted          = muted;
		snap_.volume         = volume;
		if (!available || !deviceName.empty()) snap_.audioDeviceName = deviceName;
	}
	if (changed && notifyHwnd_)
		PostMessageW(notifyHwnd_, WM_APP_SYS_STATUS_CHANGED, 0, 0);
}

void SystemStatusService::CommitBrightnessState(
	bool supported,
	int  percent,
	bool osdEvent)
{
	percent = (std::clamp)(percent, 0, 100);
	bool changed;
	{
		std::lock_guard lk(mtx_);
		changed = snap_.brightnessSupported != supported || snap_.brightnessPercent !=
				percent;
		snap_.brightnessSupported = supported;
		snap_.brightnessPercent   = percent;
	}
	if (changed && notifyHwnd_)
		PostMessageW(notifyHwnd_, WM_APP_SYS_STATUS_CHANGED, 0, 0);
	if (osdEvent && changed)
		PostOsd(OsdKind::Brightness);
}

void SystemStatusService::PostOsd(OsdKind kind)
{
	if (notifyHwnd_)
		PostMessageW(notifyHwnd_, WM_APP_OSD_TRIGGER, static_cast<WPARAM>(kind), 0);
}


// --- pollers (UI thread) ---------------------------------------------------------

void SystemStatusService::PollPower()
{
	SYSTEM_POWER_STATUS sps{};
	if (!GetSystemPowerStatus(&sps)) return;

	const bool hasBattery = (sps.BatteryFlag & 128) == 0 && sps.BatteryFlag != 255;
	const bool charging   = hasBattery && (sps.BatteryFlag & 8) != 0;
	const int  percent    = sps.BatteryLifePercent == 255
		                        ? 100
		                        : (std::clamp)(
			                        static_cast<int>(sps.BatteryLifePercent),
			                        0,
			                        100);
	bool changed;
	{
		std::lock_guard lk(mtx_);
		changed = snap_.hasBattery != hasBattery || snap_.charging != charging || snap_.
				batteryPercent != percent;
		snap_.hasBattery     = hasBattery;
		snap_.charging       = charging;
		snap_.batteryPercent = percent;
	}
	if (changed && notifyHwnd_)
		PostMessageW(notifyHwnd_, WM_APP_SYS_STATUS_CHANGED, 0, 0);
}

void SystemStatusService::CommitImeState(
	ImeIndicatorState state,
	std::wstring      shortLabel,
	std::wstring      displayName,
	bool              hasModeToggle)
{
	bool changed;
	{
		std::lock_guard lk(mtx_);
		changed = snap_.imeState != state || snap_.imeShortLabel != shortLabel
				|| snap_.imeDisplayName != displayName || snap_.imeHasModeToggle !=
				hasModeToggle;
		snap_.imeState         = state;
		snap_.imeShortLabel    = std::move(shortLabel);
		snap_.imeDisplayName   = std::move(displayName);
		snap_.imeHasModeToggle = hasModeToggle;
	}
	if (changed && notifyHwnd_)
		PostMessageW(notifyHwnd_, WM_APP_SYS_STATUS_CHANGED, 0, 0);
}

void SystemStatusService::PollIme(HWND fgHwnd)
{
	// An external push provider owns the IME fields once engaged — the coarse
	// IMM32 poller would otherwise clobber precise TSF state every 2s.
	if (externalImeProvider_.load(std::memory_order_acquire)) return;
	ImeProbeResult probe = ProbeImeState(fgHwnd);
	bool           changed;
	{
		std::lock_guard lk(mtx_);
		changed = snap_.imeState != probe.state || snap_.imeShortLabel != probe.label;
		snap_.imeState = probe.state;
		snap_.imeShortLabel = std::move(probe.label);
	}
	if (changed && notifyHwnd_)
		PostMessageW(notifyHwnd_, WM_APP_SYS_STATUS_CHANGED, 0, 0);
}

void SystemStatusService::PollImeNow(HWND fgHwnd)
{
	PollIme(fgHwnd ? fgHwnd : GetForegroundWindow());
}

void SystemStatusService::PollTick(HWND fgHwnd)
{
	++pollTickCount_;
	PollImeNow(fgHwnd);
	if (pollTickCount_ % 7 == 1 && g_networkCtx.wakeEvent) SetEvent(
		g_networkCtx.wakeEvent);
	if (pollTickCount_ % 15 == 1) PollPower(); // ~30s cadence
}
