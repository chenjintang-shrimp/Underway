#pragma once
//
// Cross-process named kernel objects and hotkey constants shared by the
// launcher (Underway) and the shell (UnderwayShell). Both binaries include
// this header so the wire strings never drift apart.
//
// Event lifecycle: every event is an AUTO-RESET event except kBackEvent,
// which is manual-reset because several waiters (console ctrl handler,
// second-instance --quit, shell teardown) must all observe the same latched
// quit signal.
//
#include <Windows.h>

namespace underway::ipc
{
inline constexpr wchar_t kSingleInstanceMutex[] = L"Local\\UnderwaySingleInstance";
inline constexpr wchar_t kBackEvent[]           = L"Local\\UnderwayBackEvent";          // permanent quit, destroys the session
inline constexpr wchar_t kSuspendEvent[]        = L"Local\\UnderwaySuspendEvent";       // shell -> launcher: suspend to the default desktop
inline constexpr wchar_t kResumeEvent[]         = L"Local\\UnderwayResumeEvent";        // second instance / external -> launcher: return to the isolated desktop
inline constexpr wchar_t kResumedNotifyEvent[]  = L"Local\\UnderwayResumedNotifyEvent"; // launcher -> shell: the input desktop is back on the isolated one
inline constexpr wchar_t kExitRequestEvent[]    = L"Local\\UnderwayExitRequestEvent";   // launcher -> shell: please shut down gracefully (WM_CLOSE path)

// One toggle chord for both directions of travel. The hotkey table is shared
// per window station, so ownership of this registration must move with the
// currently active desktop: the shell registers it while the isolated desktop
// is active, the launcher registers it while suspended on the default desktop.
inline constexpr UINT kToggleModifiers = MOD_CONTROL | MOD_SHIFT | MOD_ALT | MOD_NOREPEAT;
inline constexpr UINT kToggleVk        = 'D';
} // namespace underway::ipc
