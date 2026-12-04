#pragma once
//
// Pure-logic session state machine shared by the launcher and the unit tests.
// No Win32 types, no side effects: Apply() consumes one event and returns the
// actions the launcher must perform IN ORDER. The launcher short-circuits
// execution at the first failing step and invokes RollbackResumeFailed() when
// that step is switchToIsolated.
//
// Invariants the launcher keeps in sync with these actions:
//   - WorkArea applied  <=> workarea.backup file exists
//   - Default host controls (resume hotkey + tray icon) active
//       <=> the input desktop is the user's default desktop AND the session
//           is suspended
//   - The toggle hotkey is registered by exactly one process at a time.
//
namespace underway
{
	enum class SessionMode
	{
		ActiveIsolated,
		SuspendedDefault,
		Stopping,
	};

	enum class SessionEvent
	{
		SuspendRequested,
		ResumeRequested,
		QuitRequested,
		ShellExited,
		TimeoutExpired,
	};

	struct SessionTransition
	{
		SessionMode from{SessionMode::ActiveIsolated};
		SessionMode to{SessionMode::ActiveIsolated};
		bool        restoreWorkArea{false};
		bool        applyWorkArea{false};
		bool        suspendWeasel{false};
		bool        resumeWeasel{false};
		bool        switchToDefault{false};
		bool        switchToIsolated{false};
		bool        enableDefaultHostControls{false};
		bool        disableDefaultHostControls{false};
		bool        notifyShellResumed{false};
		bool        notifyShellExit{false};
		bool        terminateSession{false};
	};

	class SessionStateMachine
	{
	public:
		SessionMode Mode() const
		{
			return mode_;
		}

		SessionTransition Apply(SessionEvent ev)
		{
			SessionTransition t{};
			t.from = mode_;
			t.to   = mode_;

			switch (ev)
			{
				case SessionEvent::SuspendRequested:
					if (mode_ == SessionMode::ActiveIsolated)
					{
						t.restoreWorkArea           = true;
						t.suspendWeasel             = true;
						t.switchToDefault           = true;
						t.enableDefaultHostControls = true;
						t.to                        = SessionMode::SuspendedDefault;
					}
					break;

				case SessionEvent::ResumeRequested:
					if (mode_ == SessionMode::SuspendedDefault)
					{
						t.disableDefaultHostControls = true;
						t.applyWorkArea              = true;
						t.resumeWeasel               = true;
						t.switchToIsolated           = true;
						t.notifyShellResumed         = true;
						t.to                         = SessionMode::ActiveIsolated;
					}
					break;

				case SessionEvent::QuitRequested:
				case SessionEvent::ShellExited:
				case SessionEvent::TimeoutExpired:
					if (mode_ != SessionMode::Stopping)
					{
						const bool onIsolated = (mode_ == SessionMode::ActiveIsolated);
						t.switchToDefault = onIsolated;
						t.restoreWorkArea = onIsolated;
						t.disableDefaultHostControls = !onIsolated;
						// QuitRequested asks the shell to close gracefully in both
						// modes; ShellExited and TimeoutExpired skip the notification
						// because the shell is already gone or about to be drained.
						t.notifyShellExit = (ev == SessionEvent::QuitRequested);
						t.terminateSession = true;
						t.to = SessionMode::Stopping;
					}
					break;
			}

			mode_ = t.to;
			return t;
		}

		// The caller ran the Resume transition and the input-desktop switch back
		// to the isolated desktop failed permanently. Everything the resume steps
		// already applied must be reversed so the session settles back into the
		// suspended state with the user's default desktop fully functional, and
		// the host controls are re-armed so the user can retry the return.
		SessionTransition RollbackResumeFailed()
		{
			SessionTransition t{};
			t.from = mode_;
			t.to   = mode_;
			if (mode_ == SessionMode::ActiveIsolated)
			{
				// Reverse order of the resume step list: the input desktop never
				// left the default desktop, so only work area, Weasel and the host
				// controls need to be rewound.
				t.suspendWeasel             = true;
				t.restoreWorkArea           = true;
				t.enableDefaultHostControls = true;
				t.to                        = SessionMode::SuspendedDefault;
			}
			mode_ = t.to;
			return t;
		}

		// Symmetric recovery for a suspend whose SwitchDesktop back to the default
		// desktop failed: the shell already released the suspend hotkey, so the
		// session is re-anchored on the isolated desktop and the shell is asked to
		// re-arm its suspend hotkey via the resumed notification. The work area
		// and Weasel return to the isolated-desktop arrangement.
		SessionTransition RollbackSuspendFailed()
		{
			SessionTransition t{};
			t.from = mode_;
			t.to   = mode_;
			if (mode_ == SessionMode::SuspendedDefault)
			{
				t.applyWorkArea      = true;
				t.resumeWeasel       = true;
				t.notifyShellResumed = true;
				t.to                 = SessionMode::ActiveIsolated;
			}
			mode_ = t.to;
			return t;
		}

	private:
		SessionMode mode_{SessionMode::ActiveIsolated};
	};
} // namespace underway
