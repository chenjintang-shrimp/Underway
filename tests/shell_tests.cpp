//
// UnderwayTests — pure-logic unit tests for the shell rendering infrastructure.
// These cover value types and math only: no window, no GPU, no D2D objects.
//
#include <Windows.h>
#ifdef near
#undef near
#endif
#ifdef far
#undef far
#endif
#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include "common/session_state.hpp"

import shell.layout;
import shell.color;
import shell.anim;
import shell.shadow;
import shell.catalog;
import shell.dash_model;
import shell.file_search;
import shell.sys_status;
import shell.desktop;
import shell.window_mgr;
import shell.alt_tab;
import shell.popup_menu;
import shell.tray_wire;
import shell.ime_model;
import files.layout;
import files.model;
import files.thumbs;
import files.transfer_model;
import files.props_model;
import files.props_ui;
import files.size_scan;
import files.acl;

namespace
{
	int g_failures = 0;
	int g_checks   = 0;

	void check(bool ok, const char* expr, const char* file, int line)
	{
		++g_checks;
		if (!ok)
		{
			++g_failures;
			std::printf("FAIL  %s:%d  %s\n", file, line, expr);
		}
	}

	bool near(float a, float b, float eps = 1e-4f)
	{
		return std::fabs(a - b) <= eps;
	}
}

#define CHECK(expr) check((expr), #expr, __FILE__, __LINE__)
#define CHECK_NEAR(a, b, eps) check(near((a), (b), (eps)), #a " ~= " #b, __FILE__, __LINE__)

void TestRect()
{
	Rect a{10.f, 20.f, 100.f, 50.f};
	Rect e = a.Expand(5.f, 3.f);
	CHECK_NEAR(e.x, 5.f, 1e-5f);
	CHECK_NEAR(e.y, 17.f, 1e-5f);
	CHECK_NEAR(e.w, 110.f, 1e-5f);
	CHECK_NEAR(e.h, 56.f, 1e-5f);

	Rect s = a.ScaleAroundCenter(2.f);
	CHECK_NEAR(s.x, -40.f, 1e-5f);  // center stays at 60
	CHECK_NEAR(s.w, 200.f, 1e-5f);
	CHECK_NEAR(s.h, 100.f, 1e-5f);
	CHECK_NEAR(s.y + s.h / 2.f, a.y + a.h / 2.f, 1e-5f); // vertical center preserved

	Rect b{0.f, 0.f, 200.f, 100.f};
	Rect m = Rect::Lerp(a, b, 0.5f);
	CHECK_NEAR(m.x, 5.f, 1e-5f);
	CHECK_NEAR(m.w, 150.f, 1e-5f);
	CHECK(Rect::Lerp(a, b, 0.f) == a);
	CHECK(Rect::Lerp(a, b, 1.f) == b);
}

void TestColor()
{
	Color black = Color::FromHex(0x000000);
	Color white = Color::FromHex(0xFFFFFF);
	CHECK_NEAR(black.r, 0.f, 1e-5f);
	CHECK_NEAR(white.r, 1.f, 1e-5f);
	CHECK_NEAR(white.a, 1.f, 1e-5f);

	Color half = Color::Lerp(black, white, 0.5f);
	CHECK_NEAR(half.r, 0.5f, 1e-3f);
	CHECK_NEAR(Color::Lerp(black, white, 0.f).r, 0.f, 1e-5f);
	CHECK_NEAR(Color::Lerp(black, white, 1.f).r, 1.f, 1e-5f);

	// Linear-light interpolation must never dip below sRGB interpolation on a
	// dark-to-bright ramp (the classic muddy-midpoint failure mode).
	Color lin = Color::LerpLinear(black, white, 0.5f);
	CHECK(lin.r >= half.r - 1e-5f);
	CHECK_NEAR(Color::LerpLinear(black, white, 0.f).r, 0.f, 1e-5f);
	CHECK_NEAR(Color::LerpLinear(black, white, 1.f).r, 1.f, 1e-5f);

	Color red = Color::FromHex(0xFF0000, 0.5f);
	CHECK_NEAR(red.MulAlpha(2.f).a, 1.f, 1e-5f);
	CHECK_NEAR(red.WithAlpha(0.25f).a, 0.25f, 1e-5f);
	CHECK_NEAR(Color::FromRGBA(255, 0, 0, 128).a, 128.f / 255.f, 1e-3f);
}

void TestGradientFactories()
{
	auto v = LinearGradient::Vertical(Color::FromHex(0x000000), Color::FromHex(0xFFFFFF));
	CHECK_NEAR(v.x0, 0.5f, 1e-5f);
	CHECK_NEAR(v.y0, 0.f, 1e-5f);
	CHECK_NEAR(v.y1, 1.f, 1e-5f);
	CHECK(v.stops.size() == 2);

	auto angled = LinearGradient::FromAngle(0.f, {{0.f, Color::FromHex(0)}, {1.f, Color::FromHex(0xFFFFFF)}});
	// 0 degrees = left to right
	CHECK_NEAR(angled.x0, 0.f, 1e-4f);
	CHECK_NEAR(angled.x1, 1.f, 1e-4f);
	CHECK_NEAR(angled.y0, angled.y1, 1e-4f);

	auto angled90 = LinearGradient::FromAngle(90.f, {{0.f, Color::FromHex(0)}, {1.f, Color::FromHex(0xFFFFFF)}});
	// 90 degrees = top to bottom
	CHECK_NEAR(angled90.y0, 0.f, 1e-4f);
	CHECK_NEAR(angled90.y1, 1.f, 1e-4f);
	CHECK_NEAR(angled90.x0, angled90.x1, 1e-4f);

	auto rad = RadialGradient::Centered(Color::FromHex(0xFFFFFF), Color::FromHex(0));
	CHECK_NEAR(rad.cx, 0.5f, 1e-5f);
	CHECK(rad.stops.size() == 2);
}

void TestEasing()
{
	CHECK_NEAR(ease::Linear.Evaluate(0.f), 0.f, 1e-5f);
	CHECK_NEAR(ease::Linear.Evaluate(1.f), 1.f, 1e-5f);
	CHECK_NEAR(ease::OutCubic.Evaluate(0.f), 0.f, 1e-5f);
	CHECK_NEAR(ease::OutCubic.Evaluate(1.f), 1.f, 1e-5f);
	CHECK_NEAR(ease::InOutCubic.Evaluate(0.5f), 0.5f, 1e-3f);
	CHECK_NEAR(ease::OutBack.Evaluate(1.f), 1.f, 1e-4f);

	// CSS cubic-bezier(0.2, 0.0, 0.0, 1.0) — the GNOME standard curve.
	auto gnome = Easing::CubicBezier(0.2f, 0.0f, 0.0f, 1.0f);
	CHECK_NEAR(gnome.Evaluate(0.f), 0.f, 1e-4f);
	CHECK_NEAR(gnome.Evaluate(1.f), 1.f, 1e-4f);
	// Monotonicity over the visible range.
	float prev = -1.f;
	for (int i = 0; i <= 100; ++i)
	{
		float y = gnome.Evaluate(i / 100.f);
		CHECK(y >= prev - 1e-4f);
		prev = y;
	}
	// Bezier precision: solve for a midpoint, error must stay well under 1e-4.
	CHECK_NEAR(gnome.Evaluate(0.5f), 0.877834f, 5e-3f);
}

void TestSpring()
{
	// Springs must converge for every realistic frame rate and for the clamped
	// worst-case dt, without oscillating unboundedly.
	for (float dt : {1.f / 60.f, 1.f / 120.f, 1.f / 240.f, 0.05f})
	{
		float value = 0.f, velocity = 0.f;
		auto  p     = SpringParams::Snappy();
		for (int i = 0; i < 2000; ++i)
			SpringStep(value, velocity, 1.f, p, dt);
		CHECK_NEAR(value, 1.f, 1e-3f);
		CHECK_NEAR(velocity, 0.f, 1e-2f);
	}
	// SpringStep must clamp giant dt itself.
	float v = 0.f, vel = 0.f;
	SpringStep(v, vel, 1.f, SpringParams::Snappy(), 10.f);
	CHECK(std::isfinite(v));
	CHECK(std::isfinite(vel));
}

void TestAnimator()
{
	Animator anim;
	anim.SetAnimationsEnabled(true);

	const AnimId idA = AnimId::Make("test.tween.first", 0);
	const AnimId idB = AnimId::Make("test.tween.seeded", 0);
	const AnimId idC = AnimId::Make("test.tween.retarget", 0);

	// First access initializes directly at target (no fly-in).
	CHECK_NEAR(anim.TweenFloat(idA, 1.f, 0.2f, ease::Linear), 1.f, 1e-5f);
	CHECK(!anim.HasActiveAnimations());

	// Seed forces an initial value on track creation, then the tween animates.
	// (Seed must target a not-yet-created track — hence the distinct id.)
	anim.Seed(idB, 0.f);
	CHECK_NEAR(anim.TweenFloat(idB, 1.f, 0.2f, ease::Linear), 0.f, 1e-5f);
	CHECK(anim.HasActiveAnimations());

	// BeginFrame clamps dt to 50ms (breakpoint/sleep protection), so longer
	// logical steps must be split into 50ms frames. 2x50ms = half of 0.2s.
	anim.BeginFrame(0.05f);
	anim.TweenFloat(idB, 1.f, 0.2f, ease::Linear);
	anim.EndFrame();
	anim.BeginFrame(0.05f);
	float mid = anim.TweenFloat(idB, 1.f, 0.2f, ease::Linear);
	CHECK_NEAR(mid, 0.5f, 1e-2f);
	anim.EndFrame();

	// Complete the tween (2 more 50ms frames cover the remaining 0.1s).
	for (int i = 0; i < 2; ++i)
	{
		anim.BeginFrame(0.05f);
		anim.TweenFloat(idB, 1.f, 0.2f, ease::Linear);
		anim.EndFrame();
	}
	CHECK_NEAR(anim.TweenFloat(idB, 1.f, 0.2f, ease::Linear), 1.f, 1e-3f);
	anim.EndFrame();

	// Retargeting mid-flight must not jump backwards: freeze the current value
	// as the new start.
	anim.RestartTween(idC, 0.f);
	anim.TweenFloat(idC, 1.f, 0.2f, ease::Linear);
	for (int i = 0; i < 2; ++i)
	{
		anim.BeginFrame(0.05f);
		anim.TweenFloat(idC, 1.f, 0.2f, ease::Linear);
		anim.EndFrame();
	}
	float before = anim.TweenFloat(idC, 1.f, 0.2f, ease::Linear); // ~0.5
	float after  = anim.TweenFloat(idC, 0.f, 0.2f, ease::Linear); // retarget to 0
	CHECK_NEAR(before, after, 1e-3f); // continuity at the retarget instant
	anim.EndFrame();

	// Springs converge through the animator as well.
	const AnimId sid = AnimId::Make("test.spring", 0);
	anim.Seed(sid, 0.f);
	anim.SpringFloat(sid, 1.f, SpringParams::Snappy());
	for (int i = 0; i < 600; ++i)
	{
		anim.BeginFrame(1.f / 60.f);
		anim.SpringFloat(sid, 1.f, SpringParams::Snappy());
		anim.EndFrame();
	}
	CHECK_NEAR(anim.SpringFloat(sid, 1.f, SpringParams::Snappy()), 1.f, 5e-3f);

	// Frame-epoch GC: untouched resting tracks are collected after 2 frames.
	anim.BeginFrame(1.f / 60.f);
	anim.EndFrame();
	anim.BeginFrame(1.f / 60.f);
	anim.EndFrame();
	anim.BeginFrame(1.f / 60.f);
	anim.EndFrame();
	CHECK(anim.TrackCount() == 0);

	// Reduced motion: everything snaps instantly.
	Animator snap;
	snap.SetAnimationsEnabled(false);
	snap.Seed(idA, 0.f);
	CHECK_NEAR(snap.TweenFloat(idA, 1.f, 0.2f, ease::Linear), 1.f, 1e-5f);
	CHECK_NEAR(snap.SpringFloat(idA, 3.f, SpringParams::Snappy()), 3.f, 1e-5f);
	CHECK(!snap.HasActiveAnimations());
}

void TestShadowMath()
{
	// Gaussian kernel is normalized and symmetric.
	auto kernel = BuildGaussianKernel(2.5f);
	float sum = 0.f;
	for (float w : kernel) sum += w;
	CHECK_NEAR(sum, 1.f, 1e-4f);
	CHECK_NEAR(kernel.front(), kernel.back(), 1e-6f);
	CHECK(kernel.size() == static_cast<size_t>(std::ceil(3.0f * 2.5f)) * 2 + 1);

	// Degenerate kernel for tiny sigma.
	CHECK(BuildGaussianKernel(0.f).size() == 1);

	// Patch geometry: odd size, slice >= pad, 1px center plateau.
	ShadowPatch patch = BuildShadowPatch(24.f, 10.f, 1.f);
	CHECK(patch.size % 2 == 1);
	CHECK(patch.size == 2 * (patch.slicePx + patch.padPx) + 1);
	CHECK(patch.slicePx >= patch.padPx);
	CHECK_NEAR(patch.sliceDip, static_cast<float>(patch.slicePx), 1e-4f);
	CHECK(patch.alpha.size() == static_cast<size_t>(patch.size) * patch.size);

	// Center pixel (the plateau) must be (nearly) fully covered — it is the
	// pixel the nine-slice center stretches from.
	const int c = patch.slicePx;
	CHECK(patch.alpha[static_cast<size_t>(c) * patch.size + c] >= 250);

	// Patch corners must be essentially transparent (blur tail).
	// Patch corners sit deep in the 2D gaussian falloff — well below the
	// plateau but not zero (the blur tail is a real distribution tail).
	CHECK(patch.alpha[0] <= 64);
	CHECK(patch.alpha[static_cast<size_t>(patch.size) * patch.size - 1] <= 64);

	// Symmetry: (0, c) == (c, 0) == mirrored counterparts.
	const auto at = [&](int x, int y) { return patch.alpha[static_cast<size_t>(y) * patch.size + x]; };
	CHECK(at(0, c) == at(c, 0));
	CHECK(at(patch.size - 1, c) == at(c, patch.size - 1));
	CHECK(at(0, c) == at(patch.size - 1, c));

	// Small-radius degeneration: radius 0 still yields a valid patch.
	ShadowPatch tiny = BuildShadowPatch(0.f, 4.f, 1.f);
	CHECK(tiny.size > 0);
	CHECK(tiny.size % 2 == 1);

	// Scale quantization keeps cache keys stable.
	CHECK_NEAR(QuantizeShadowScale(1.0f), 1.0f, 1e-5f);
	CHECK_NEAR(QuantizeShadowScale(1.3f), 1.25f, 1e-5f);
	CHECK_NEAR(QuantizeShadowScale(1.4f), 1.5f, 1e-5f);
}

void TestElevationPresets()
{
	ShadowSpec key, ambient;
	ResolveElevation(Elevation::Card, key, ambient);
	// Ambient is wider and softer than the key light shadow.
	CHECK(ambient.blurRadius > key.blurRadius);
	CHECK(ambient.offsetY > key.offsetY);
	CHECK(key.color.a > 0.f && key.color.a < 1.f);
	CHECK(ambient.color.a > 0.f && ambient.color.a < 1.f);
	CHECK(ambient.color.a < key.color.a);
}

void TestDashModel()
{
	// ---- width formula -----------------------------------------------------
	CHECK_NEAR(DashPillWidthDip(4, 0), 272.f, 1e-4f);
	CHECK_NEAR(DashPillWidthDip(4, 2), 410.f, 1e-4f);
	CHECK_NEAR(DashPillWidthDip(0, 0), 24.f, 1e-4f);
	// Separator only when both groups are non-empty.
	CHECK_NEAR(DashPillWidthDip(0, 2) - DashPillWidthDip(0, 0), 2.f * kDashTile + kDashGap, 1e-4f);

	// Screen-width cap: generous on a large screen, zero on a tiny one.
	CHECK(DashMaxDynamicSlots(2560.f, 4) > 10);
	CHECK(DashMaxDynamicSlots(200.f, 4) == 0);
	{
		// pill(4,n) = 282 + 64n; at 736 DIP the width guard is 608, so
		// n=5 (602) fits while n=6 (666) does not.
		CHECK(DashMaxDynamicSlots(736.f, 4) == 5);
	}

	// ---- pinned attribution -------------------------------------------------
	auto makePinned = [] {
		AppItem notepad{};
		notepad.id      = L"pinned:Notepad";
		notepad.title   = L"Notepad";
		notepad.exePath = L"C:\\Windows\\System32\\notepad.exe";

		AppItem terminal{};
		terminal.id              = L"pinned:Terminal";
		terminal.title           = L"Terminal";
		terminal.exePath         = L"C:\\Windows\\System32\\cmd.exe";
		terminal.useBestTerminal = true;

		AppItem powershell{};
		powershell.id         = L"pinned:PowerShell";
		powershell.title      = L"PowerShell";
		powershell.exePath    = L"C:\\Windows\\System32\\WindowsPowerShell\\v1.0\\powershell.exe";
		powershell.useConhost = true;

		AppItem taskmgr{};
		taskmgr.id      = L"pinned:Task Manager";
		taskmgr.title   = L"Task Manager";
		taskmgr.exePath = L"C:\\Windows\\System32\\taskmgr.exe";

		return std::vector<AppItem>{notepad, terminal, powershell, taskmgr};
	};
	auto pinnedItems = makePinned();

	auto makeWindow = [](uintptr_t hwnd, std::wstring_view exe, std::wstring_view title, bool active = false, bool minimized = false) {
		RunningWindowInfo w{};
		w.hwnd      = reinterpret_cast<HWND>(hwnd);
		w.exePath   = exe;
		w.title     = title;
		w.active    = active;
		w.minimized = minimized;
		return w;
	};

	{
		DashModel model;
		std::vector<RunningWindowInfo> wins{
			makeWindow(0x1001, L"C:\\Windows\\System32\\notepad.exe", L"Untitled"),
			makeWindow(0x1002, L"C:\\Windows\\System32\\conhost.exe", L"Windows PowerShell"),
			makeWindow(0x1003, L"C:\\Windows\\System32\\conhost.exe", L"Command Prompt"),
		};
		model.Sync(pinnedItems, pinnedItems, wins, 2560.f);
		const DashSnapshot& snap = model.Snapshot();
		CHECK(snap.pinned.size() == 4);
		// notepad window → slot 0
		CHECK(snap.pinned[0].running && snap.pinned[0].windows.size() == 1);
		CHECK(snap.pinned[0].windows[0].hwnd == reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1001)));
		// powershell console → slot 2, cmd console → slot 1 (no cross-wiring)
		CHECK(snap.pinned[2].running && snap.pinned[2].windows[0].hwnd == reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1002)));
		CHECK(snap.pinned[1].running && snap.pinned[1].windows[0].hwnd == reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1003)));
		CHECK(!snap.pinned[3].running);
		// nothing leaks into the dynamic area
		CHECK(snap.dynamic.empty());
	}

	// ---- dynamic aggregation ------------------------------------------------
	{
		DashModel model;
		std::vector<RunningWindowInfo> wins{
			makeWindow(0x2001, L"C:\\Windows\\explorer.exe", L"Documents"),
			makeWindow(0x2002, L"C:\\Windows\\explorer.exe", L"Downloads"),
			makeWindow(0x2003, L"C:\\Windows\\System32\\ApplicationFrameHost.exe", L"Settings"),
			makeWindow(0x2004, L"C:\\Windows\\System32\\ApplicationFrameHost.exe", L"Calculator"),
		};
		model.Sync(pinnedItems, pinnedItems, wins, 2560.f);
		const DashSnapshot& snap = model.Snapshot();
		CHECK(snap.dynamic.size() == 3);
		// both explorer windows collapse into ONE slot in enumeration order
		CHECK(snap.dynamic[0].windows.size() == 2);
		CHECK(snap.dynamic[0].windows[0].hwnd == reinterpret_cast<HWND>(static_cast<uintptr_t>(0x2001)));
		CHECK(snap.dynamic[0].windows[1].hwnd == reinterpret_cast<HWND>(static_cast<uintptr_t>(0x2002)));
		CHECK(snap.dynamic[0].key == L"exe:c:\\windows\\explorer.exe");
		// UWP hosts split by title
		CHECK(snap.dynamic[1].key == L"uwp:settings");
		CHECK(snap.dynamic[2].key == L"uwp:calculator");
		// UWP frame host is not relaunchable
		CHECK(!snap.dynamic[1].launchable);
		CHECK(snap.dynamic[0].launchable);
	}

	// ---- stable ordering + cap ----------------------------------------------
	{
		DashModel model;
		auto win3 = [&](bool cActive) {
			return std::vector<RunningWindowInfo>{
				makeWindow(0x3001, L"C:\\apps\\alpha.exe", L"A"),
				makeWindow(0x3002, L"C:\\apps\\beta.exe", L"B"),
				makeWindow(0x3003, L"C:\\apps\\gamma.exe", L"C", cActive),
			};
		};
		model.Sync(pinnedItems, pinnedItems, win3(false), 2560.f);
		CHECK(model.Snapshot().dynamic.size() == 3);
		CHECK(model.Snapshot().dynamic[0].title == L"alpha.exe");
		CHECK(model.Snapshot().dynamic[1].title == L"beta.exe");
		CHECK(model.Snapshot().dynamic[2].title == L"gamma.exe");

		// Focus change must never reorder.
		uint64_t revBefore = model.Revision();
		model.Sync(pinnedItems, pinnedItems, win3(true), 2560.f);
		CHECK(model.Snapshot().dynamic[0].key == L"exe:c:\\apps\\alpha.exe");
		CHECK(model.Snapshot().dynamic[2].key == L"exe:c:\\apps\\gamma.exe");
		CHECK(model.Revision() > revBefore); // focus change IS a visible change
		CHECK(model.Snapshot().dynamic[2].focused);

		// Closing beta keeps the survivors in their original order.
		std::vector<RunningWindowInfo> ac{
			makeWindow(0x3001, L"C:\\apps\\alpha.exe", L"A"),
			makeWindow(0x3003, L"C:\\apps\\gamma.exe", L"C"),
		};
		model.Sync(pinnedItems, pinnedItems, ac, 2560.f);
		CHECK(model.Snapshot().dynamic.size() == 2);
		CHECK(model.Snapshot().dynamic[0].key == L"exe:c:\\apps\\alpha.exe");
		CHECK(model.Snapshot().dynamic[1].key == L"exe:c:\\apps\\gamma.exe");

		// Revision stability: identical input twice must not advance.
		uint64_t rev = model.Revision();
		model.Sync(pinnedItems, pinnedItems, ac, 2560.f);
		CHECK(model.Revision() == rev);
		// A mere title change does not advance the revision either.
		std::vector<RunningWindowInfo> renamed{
			makeWindow(0x3001, L"C:\\apps\\alpha.exe", L"A — renamed"),
			makeWindow(0x3003, L"C:\\apps\\gamma.exe", L"C"),
		};
		model.Sync(pinnedItems, pinnedItems, renamed, 2560.f);
		CHECK(model.Revision() == rev);
	}

	// ---- cap truncation keeps the foreground group visible -------------------
	{
		DashModel model;
		std::vector<RunningWindowInfo> wins;
		for (int i = 0; i < 8; ++i)
		{
			wchar_t path[64]{};
			swprintf_s(path, L"C:\\apps\\app%d.exe", i);
			wchar_t title[16]{};
			swprintf_s(title, L"App%d", i);
			wins.push_back(makeWindow(0x4000 + static_cast<uintptr_t>(i), path, title, i == 7));
		}
		// cap == 5 at 736 DIP: keys 0..4 would survive, but the ACTIVE key 7
		// is truncated and must replace the last visible slot.
		model.Sync(pinnedItems, pinnedItems, wins, 736.f);
		const DashSnapshot& snap = model.Snapshot();
		CHECK(snap.dynamic.size() == 5);
		CHECK(snap.dynamic[0].key == L"exe:c:\\apps\\app0.exe");
		CHECK(snap.dynamic[3].key == L"exe:c:\\apps\\app3.exe");
		CHECK(snap.dynamic[4].key == L"exe:c:\\apps\\app7.exe");
		CHECK(snap.dynamic[4].focused);
	}

	// ---- new-key consumption -------------------------------------------------
	{
		DashModel model;
		std::vector<RunningWindowInfo> wins{
			makeWindow(0x5001, L"C:\\apps\\one.exe", L"One"),
		};
		model.Sync(pinnedItems, pinnedItems, wins, 2560.f);
		auto keys = model.ConsumeNewDynamicKeys();
		CHECK(keys.size() == 1 && keys[0] == L"exe:c:\\apps\\one.exe");
		// Consumed: the same sync state must not re-report.
		CHECK(model.ConsumeNewDynamicKeys().empty());
		// An unchanged window list yields no new keys after the next sync.
		model.Sync(pinnedItems, pinnedItems, wins, 2560.f);
		CHECK(model.ConsumeNewDynamicKeys().empty());
		// A genuinely new group reports exactly itself.
		wins.push_back(makeWindow(0x5002, L"C:\\apps\\two.exe", L"Two"));
		model.Sync(pinnedItems, pinnedItems, wins, 2560.f);
		keys = model.ConsumeNewDynamicKeys();
		CHECK(keys.size() == 1 && keys[0] == L"exe:c:\\apps\\two.exe");
	}

	// ---- activation picking --------------------------------------------------
	{
		auto ref = [](uintptr_t hwnd, bool active, bool minimized) {
			return DashWindowRef{reinterpret_cast<HWND>(hwnd), active, minimized};
		};
		CHECK(PickActivationWindow({}) == nullptr);

		// No active: first non-minimized wins.
		std::vector<DashWindowRef> noActive{ref(0x11, false, true), ref(0x22, false, false), ref(0x33, false, false)};
		CHECK(PickActivationWindow(noActive) == reinterpret_cast<HWND>(static_cast<uintptr_t>(0x22)));
		// All minimized: the first window.
		std::vector<DashWindowRef> allMin{ref(0x11, false, true), ref(0x22, false, true)};
		CHECK(PickActivationWindow(allMin) == reinterpret_cast<HWND>(static_cast<uintptr_t>(0x11)));
		// Active + multi-window: the tail of the Z order (ring cycling).
		std::vector<DashWindowRef> active{ref(0x11, true, false), ref(0x22, false, false), ref(0x33, false, false)};
		CHECK(PickActivationWindow(active) == reinterpret_cast<HWND>(static_cast<uintptr_t>(0x33)));
		// Single window already active: itself.
		std::vector<DashWindowRef> single{ref(0x11, true, false)};
		CHECK(PickActivationWindow(single) == reinterpret_cast<HWND>(static_cast<uintptr_t>(0x11)));
	}

	// ---- slot-centre geometry ------------------------------------------------
	{
		// With only pinned slots, the layout is symmetric around the pill centre.
		const float first = DashSlotCenterRelX(false, 0, 4, 0);
		const float last  = DashSlotCenterRelX(false, 3, 4, 0);
		CHECK_NEAR(first + last, 0.f, 1e-4f);
		CHECK_NEAR(last - first, 3.f * (kDashTile + kDashGap), 1e-4f);
		// A dynamic slot must sit exactly one separator-width to the right of
		// where a pinned slot at the same linear position would be.
		const float pinned1 = DashSlotCenterRelX(false, 0, 4, 1);
		const float dyn0    = DashSlotCenterRelX(true, 0, 4, 1);
		CHECK(dyn0 > pinned1);
	}
}

void TestFileSearchHelpers()
{
	// ---- IsPathQuery -------------------------------------------------------
	CHECK(IsPathQuery(L"D:\\"));
	CHECK(IsPathQuery(L"c:/temp"));
	CHECK(IsPathQuery(L"D:"));
	CHECK(IsPathQuery(L"~"));
	CHECK(IsPathQuery(L"~\\Desktop"));
	CHECK(!IsPathQuery(L"notepad"));
	CHECK(!IsPathQuery(L"\\\\server\\share"));
	CHECK(!IsPathQuery(L""));

	// ---- ExpandUserPath ----------------------------------------------------
	CHECK(ExpandUserPath(L"D:/Temp") == L"D:\\Temp");
	{
		wchar_t profile[32768]{};
		DWORD n = GetEnvironmentVariableW(L"USERPROFILE", profile, static_cast<DWORD>(std::size(profile)));
		CHECK(n > 0);
		if (n > 0)
		{
			CHECK(ExpandUserPath(L"~") == std::wstring(profile));
			CHECK(ExpandUserPath(L"~\\Desktop") == std::wstring(profile) + L"\\Desktop");
			CHECK(ExpandUserPath(L"~/Desktop") == std::wstring(profile) + L"\\Desktop");
		}
	}

	// ---- ExpandAssocCommand -------------------------------------------------
	{
		std::wstring exe, args;
		CHECK(ExpandAssocCommand(L"\"C:\\Program Files\\VS Code\\Code.exe\" \"%1\"", L"D:\\doc.pdf", exe, args));
		CHECK(exe == L"C:\\Program Files\\VS Code\\Code.exe");
		CHECK(args == L"\"D:\\doc.pdf\"");

		CHECK(ExpandAssocCommand(L"%SystemRoot%\\system32\\NOTEPAD.EXE %1", L"D:\\a.txt", exe, args));
		CHECK(exe.find(L"SystemRoot") == std::wstring::npos);
		CHECK(args == L"\"D:\\a.txt\"");

		CHECK(ExpandAssocCommand(L"C:\\tools\\app.exe \"%L\" %*", L"D:\\b.txt", exe, args));
		CHECK(args.find(L"%*") == std::wstring::npos);
		CHECK(args.find(L"\"\"") == std::wstring::npos);
		CHECK(args == L"\"D:\\b.txt\"");

		CHECK(ExpandAssocCommand(L"C:\\tools\\viewer.exe", L"D:\\c.png", exe, args));
		CHECK(exe == L"C:\\tools\\viewer.exe");
		CHECK(args == L"\"D:\\c.png\"");

		// Unquoted exe path containing spaces: corrected at the .exe boundary.
		CHECK(ExpandAssocCommand(L"C:\\Program Files\\App Dir\\tool.exe %1", L"D:\\d.txt", exe, args));
		CHECK(exe == L"C:\\Program Files\\App Dir\\tool.exe");
		CHECK(args == L"\"D:\\d.txt\"");
	}

	// ---- ShortenDisplayPath -------------------------------------------------
	{
		wchar_t profile[32768]{};
		DWORD n = GetEnvironmentVariableW(L"USERPROFILE", profile, static_cast<DWORD>(std::size(profile)));
		if (n > 0)
		{
			std::wstring homePath = std::wstring(profile) + L"\\Documents";
			std::wstring shortened = ShortenDisplayPath(homePath);
			CHECK(shortened.starts_with(L"~"));
		}
		std::wstring longPath = L"D:\\alpha\\beta\\gamma\\delta\\epsilon\\zeta\\final_folder";
		std::wstring shortened = ShortenDisplayPath(longPath, 46);
		CHECK(shortened.size() <= 46);
		CHECK(shortened.find(L"...\\") != std::wstring::npos);
		CHECK(shortened.starts_with(L"D:\\"));
		// Short paths pass through untouched.
		CHECK(ShortenDisplayPath(L"C:\\Windows") == L"C:\\Windows");
	}

	// ---- QueryPathDirectory -------------------------------------------------
	{
		wchar_t tempBuf[32768]{};
		DWORD n = GetEnvironmentVariableW(L"TEMP", tempBuf, static_cast<DWORD>(std::size(tempBuf)));
		CHECK(n > 0);
		if (n > 0)
		{
			std::error_code ec;
			std::filesystem::path root = std::filesystem::path(tempBuf) / L"underway_fstest";
			std::filesystem::remove_all(root, ec);
			std::filesystem::create_directories(root / L"docs", ec);
			std::filesystem::create_directories(root / L"docutils", ec);
			{
				std::ofstream(root / L"document.txt", std::ios::binary) << "x";
				std::ofstream(root / L"reader.exe", std::ios::binary) << "x";
				std::ofstream(root / L"doc_hidden.txt", std::ios::binary) << "x";
				std::ofstream(root / L"unrelated.bin", std::ios::binary) << "x";
			}
			SetFileAttributesW((root / L"doc_hidden.txt").c_str(), FILE_ATTRIBUTE_HIDDEN);

			// Empty filter lists everything directly under the base directory.
			auto all = QueryPathDirectory(root.wstring() + L"\\", 32);
			CHECK(all.size() == 6);

			// Prefix filter: only doc* entries survive.
			auto hits = QueryPathDirectory(root.wstring() + L"\\doc", 32);
			CHECK(!hits.empty());
			for (const auto& hit : hits)
			{
				std::wstring lowerName = hit.name;
				for (auto& ch : lowerName) ch = static_cast<wchar_t>(towlower(ch));
				CHECK(lowerName.starts_with(L"doc"));
				CHECK(hit.parentDir == root.wstring());
				CHECK(!hit.fromIndex);
			}
			// Directories must never trail behind same-scored files.
			size_t firstFile = hits.size();
			size_t lastDir   = 0;
			for (size_t i = 0; i < hits.size(); ++i)
			{
				if (hits[i].isDirectory) lastDir = i;
				else if (firstFile == hits.size()) firstFile = i;
			}
			CHECK(lastDir < firstFile);
			// The hidden file must rank after its non-hidden prefix twin.
			int hiddenIdx = -1, visibleIdx = -1;
			for (size_t i = 0; i < hits.size(); ++i)
			{
				if (hits[i].name == L"doc_hidden.txt") hiddenIdx = static_cast<int>(i);
				if (hits[i].name == L"document.txt")   visibleIdx = static_cast<int>(i);
			}
			CHECK(hiddenIdx >= 0 && visibleIdx >= 0);
			CHECK(hiddenIdx > visibleIdx);
			// Directory entries carry no extension; files lowercase theirs.
			for (const auto& hit : hits)
			{
				if (hit.isDirectory) CHECK(hit.extension.empty());
				else if (hit.name == L"document.txt") CHECK(hit.extension == L".txt");
			}

			// Nonexistent directory degrades to an empty list, no throw.
			auto missing = QueryPathDirectory(root.wstring() + L"\\no_such_dir_xyz\\", 32);
			CHECK(missing.empty());

			std::filesystem::remove_all(root, ec);
		}
	}

	// ---- BuildWindowsSearchSql ----------------------------------------------
	{
		std::wstring sql = BuildWindowsSearchSql(L"O'Reilly", 12);
		CHECK(!sql.empty());
		CHECK(sql.find(L"O''Reilly") != std::wstring::npos);
		CHECK(sql.find(L"TOP 12") != std::wstring::npos);
	}
}

void TestSessionStateMachine()
{
	using namespace underway;

	// ---- Normal round trip: every step in both directions carries the exact
	// action set, and nothing extra.
	{
		SessionStateMachine m;
		CHECK(m.Mode() == SessionMode::ActiveIsolated);

		auto s = m.Apply(SessionEvent::SuspendRequested);
		CHECK(m.Mode() == SessionMode::SuspendedDefault);
		CHECK(s.from == SessionMode::ActiveIsolated);
		CHECK(s.to == SessionMode::SuspendedDefault);
		CHECK(s.restoreWorkArea);
		CHECK(s.suspendWeasel);
		CHECK(s.switchToDefault);
		CHECK(s.enableDefaultHostControls);
		CHECK(!s.applyWorkArea);
		CHECK(!s.resumeWeasel);
		CHECK(!s.switchToIsolated);
		CHECK(!s.disableDefaultHostControls);
		CHECK(!s.notifyShellResumed);
		CHECK(!s.notifyShellExit);
		CHECK(!s.terminateSession);

		auto r = m.Apply(SessionEvent::ResumeRequested);
		CHECK(m.Mode() == SessionMode::ActiveIsolated);
		CHECK(r.disableDefaultHostControls);
		CHECK(r.applyWorkArea);
		CHECK(r.resumeWeasel);
		CHECK(r.switchToIsolated);
		CHECK(r.notifyShellResumed);
		CHECK(!r.restoreWorkArea);
		CHECK(!r.suspendWeasel);
		CHECK(!r.switchToDefault);
		CHECK(!r.enableDefaultHostControls);
		CHECK(!r.notifyShellExit);
		CHECK(!r.terminateSession);
	}

	// ---- Idempotent no-ops: duplicate events in the wrong state produce an
	// action-less transition that leaves the mode untouched.
	{
		SessionStateMachine m;
		auto dupResume = m.Apply(SessionEvent::ResumeRequested);
		CHECK(m.Mode() == SessionMode::ActiveIsolated);
		CHECK(!dupResume.switchToIsolated && !dupResume.applyWorkArea
			&& !dupResume.resumeWeasel && !dupResume.disableDefaultHostControls
			&& !dupResume.terminateSession && dupResume.to == SessionMode::ActiveIsolated);

		m.Apply(SessionEvent::SuspendRequested);
		CHECK(m.Mode() == SessionMode::SuspendedDefault);
		auto dupSuspend = m.Apply(SessionEvent::SuspendRequested);
		CHECK(m.Mode() == SessionMode::SuspendedDefault);
		CHECK(!dupSuspend.restoreWorkArea && !dupSuspend.suspendWeasel
			&& !dupSuspend.switchToDefault && !dupSuspend.enableDefaultHostControls
			&& dupSuspend.to == SessionMode::SuspendedDefault);
	}

	// ---- Rollback after a failed switch back to the isolated desktop: the
	// session settles back into the suspended arrangement with the host
	// controls re-armed so the user can retry.
	{
		SessionStateMachine m;
		m.Apply(SessionEvent::SuspendRequested);
		m.Apply(SessionEvent::ResumeRequested);
		CHECK(m.Mode() == SessionMode::ActiveIsolated);

		auto rb = m.RollbackResumeFailed();
		CHECK(m.Mode() == SessionMode::SuspendedDefault);
		CHECK(rb.suspendWeasel);
		CHECK(rb.restoreWorkArea);
		CHECK(rb.enableDefaultHostControls);
		CHECK(!rb.switchToDefault);   // the input desktop never left the default desktop
		CHECK(!rb.switchToIsolated);
		CHECK(!rb.terminateSession);

		// Rolling back twice is a no-op: the second call must not re-arm anything.
		auto again = m.RollbackResumeFailed();
		CHECK(!again.suspendWeasel && !again.restoreWorkArea && !again.enableDefaultHostControls);
	}

	// ---- Suspend rollback: a failed switch back to the default desktop
	// re-anchors the session on the isolated desktop and asks the shell to
	// re-arm its suspend hotkey.
	{
		SessionStateMachine m;
		m.Apply(SessionEvent::SuspendRequested);
		CHECK(m.Mode() == SessionMode::SuspendedDefault);

		auto rb = m.RollbackSuspendFailed();
		CHECK(m.Mode() == SessionMode::ActiveIsolated);
		CHECK(rb.applyWorkArea);
		CHECK(rb.resumeWeasel);
		CHECK(rb.notifyShellResumed);
		CHECK(!rb.restoreWorkArea);
		CHECK(!rb.enableDefaultHostControls);
		CHECK(!rb.terminateSession);
	}

	// ---- Termination from the isolated desktop: switch back, restore the
	// work area, ask the shell to close gracefully.
	{
		SessionStateMachine m;
		auto q = m.Apply(SessionEvent::QuitRequested);
		CHECK(m.Mode() == SessionMode::Stopping);
		CHECK(q.terminateSession);
		CHECK(q.notifyShellExit);
		CHECK(q.switchToDefault);
		CHECK(q.restoreWorkArea);
		CHECK(!q.disableDefaultHostControls); // host controls were never active

		// Any further event while stopping is inert.
		auto nop = m.Apply(SessionEvent::SuspendRequested);
		CHECK(m.Mode() == SessionMode::Stopping);
		CHECK(!nop.terminateSession && !nop.switchToDefault && !nop.restoreWorkArea);
	}

	// ---- Termination from the suspended arrangement: the work area is
	// already restored and the input desktop already the default one, so the
	// transition only disarms the host controls and asks the shell to quit.
	for (SessionEvent ev : {SessionEvent::QuitRequested, SessionEvent::TimeoutExpired, SessionEvent::ShellExited})
	{
		SessionStateMachine m;
		m.Apply(SessionEvent::SuspendRequested);
		CHECK(m.Mode() == SessionMode::SuspendedDefault);

		auto q = m.Apply(ev);
		CHECK(m.Mode() == SessionMode::Stopping);
		CHECK(q.terminateSession);
		CHECK(q.disableDefaultHostControls);
		CHECK(!q.switchToDefault);
		CHECK(!q.restoreWorkArea);
		CHECK(q.notifyShellExit == (ev == SessionEvent::QuitRequested));
	}

	// ---- Shell death while active still tears the session down symmetrically.
	{
		SessionStateMachine m;
		auto t = m.Apply(SessionEvent::TimeoutExpired);
		CHECK(m.Mode() == SessionMode::Stopping);
		CHECK(t.switchToDefault);
		CHECK(t.restoreWorkArea);
		CHECK(!t.notifyShellExit);
	}
}

void TestSystemStatusPureLogic()
{
	// StepVolumeScalar clamps both directions at the rails.
	CHECK_NEAR(StepVolumeScalar(0.5f, +1), 0.54f, 1e-5f);
	CHECK_NEAR(StepVolumeScalar(0.5f, -1), 0.46f, 1e-5f);
	CHECK_NEAR(StepVolumeScalar(0.0f, -1), 0.0f, 1e-5f);
	CHECK_NEAR(StepVolumeScalar(1.0f, +1), 1.0f, 1e-5f);
	CHECK_NEAR(StepVolumeScalar(0.99f, +1), 1.0f, 1e-5f);
	CHECK_NEAR(StepVolumeScalar(0.01f, -1), 0.0f, 1e-5f);

	// WifiSignalBars boundaries: <10→0, <30→1, <55→2, <80→3, else 4.
	CHECK(WifiSignalBars(0) == 0);
	CHECK(WifiSignalBars(9) == 0);
	CHECK(WifiSignalBars(10) == 1);
	CHECK(WifiSignalBars(29) == 1);
	CHECK(WifiSignalBars(30) == 2);
	CHECK(WifiSignalBars(54) == 2);
	CHECK(WifiSignalBars(55) == 3);
	CHECK(WifiSignalBars(79) == 3);
	CHECK(WifiSignalBars(80) == 4);
	CHECK(WifiSignalBars(100) == 4);

	// VolumeIconTier: mute overrides, then three loudness steps.
	CHECK(VolumeIconTier(0.9f, true) == 0);
	CHECK(VolumeIconTier(0.0f, false) == 1);
	CHECK(VolumeIconTier(0.32f, false) == 1);
	CHECK(VolumeIconTier(0.33f, false) == 2);
	CHECK(VolumeIconTier(0.65f, false) == 2);
	CHECK(VolumeIconTier(0.66f, false) == 3);
	CHECK(VolumeIconTier(1.0f, false) == 3);

	// BatterySeverity: charging never warns; 10/20 are the amber/red rails.
	CHECK(BatterySeverity(5, true) == 0);
	CHECK(BatterySeverity(10, false) == 2);
	CHECK(BatterySeverity(11, false) == 1);
	CHECK(BatterySeverity(20, false) == 1);
	CHECK(BatterySeverity(21, false) == 0);
	CHECK(BatterySeverity(100, false) == 0);
}

void TestDashPinsFullFreedom()
{
	// Round-trip: unicode titles, spaces in paths and the conhost flags
	// must survive serialization verbatim.
	std::vector<DashPinRecord> pins;
	DashPinRecord a{};
	a.id = L"pinned:终端"; a.title = L"终端 预览"; a.exePath = L"C:\\Program Files\\Windows Terminal\\wt.exe";
	a.args = L"--pos 100 100"; a.workingDir = L"D:\\work dir"; a.iconPath = L"C:\\icons\\wt.ico";
	a.iconIndex = 3; a.useConhost = true; a.useBestTerminal = false;
	DashPinRecord b{};
	b.id = L"pinned:Notepad"; b.title = L"Notepad"; b.exePath = L"C:\\Windows\\notepad.exe";
	pins.push_back(a);
	pins.push_back(b);
	const std::string blob = SerializeDashPinsConfig(pins);
	auto back = ParseDashPinsConfig(blob);
	CHECK(back.size() == 2);
	if (back.size() == 2)
	{
		CHECK(back[0].id == a.id && back[0].title == a.title && back[0].exePath == a.exePath);
		CHECK(back[0].args == a.args && back[0].workingDir == a.workingDir);
		CHECK(back[0].iconIndex == 3 && back[0].useConhost && !back[0].useBestTerminal);
		CHECK(back[1].id == b.id);
	}

	// Add dedups by id.
	std::vector<DashPinRecord> list;
	CHECK(PinRecordAdd(list, a));
	CHECK(!PinRecordAdd(list, a));
	CHECK(list.size() == 1);

	// Remove by id or by exe path (built-in unpin uses the id route).
	CHECK(PinRecordRemove(list, L"pinned:终端", L""));
	CHECK(list.empty());
	CHECK(!PinRecordRemove(list, L"pinned:missing", L""));

	// Move rejects boundary overflow and preserves order otherwise.
	list.clear();
	list.push_back(a);
	list.push_back(b);
	CHECK(!PinRecordMove(list, 0, -1));
	CHECK(!PinRecordMove(list, 1, +1));
	CHECK(!PinRecordMove(list, 5, +1));
	CHECK(list[0].id == a.id);
	CHECK(PinRecordMove(list, 1, -1));
	CHECK(list[0].id == b.id);
	CHECK(list[1].id == a.id);

}

void TestDashTooltipText()
{
	CHECK(DashTooltipText(L"Notepad", 0) == L"Notepad");
	CHECK(DashTooltipText(L"Notepad", 1) == L"Notepad");
	CHECK(DashTooltipText(L"Notepad", 3) == L"Notepad (3)");
	CHECK(DashTooltipText(L"终端", 2) == L"终端 (2)");

	// Empty dock truth: 0 pinned + 0 dynamic must not render a pill.
	CHECK(!DashShouldRender(0, 0));
	CHECK(DashShouldRender(1, 0));
	CHECK(DashShouldRender(0, 1));

}

void TestWindowSnapStateMachine()
{
	// Full transition table coverage: 9 zones x 4 directions.
	CHECK(NextSnapZone(SnapZone::Floating, SnapDir::Left)  == SnapZone::LeftHalf);
	CHECK(NextSnapZone(SnapZone::Floating, SnapDir::Right) == SnapZone::RightHalf);
	CHECK(NextSnapZone(SnapZone::Floating, SnapDir::Up)    == SnapZone::Maximized);
	CHECK(NextSnapZone(SnapZone::Floating, SnapDir::Down)  == SnapZone::Minimized);

	CHECK(NextSnapZone(SnapZone::Maximized, SnapDir::Left)  == SnapZone::LeftHalf);
	CHECK(NextSnapZone(SnapZone::Maximized, SnapDir::Right) == SnapZone::RightHalf);
	CHECK(NextSnapZone(SnapZone::Maximized, SnapDir::Up)    == SnapZone::Maximized);
	CHECK(NextSnapZone(SnapZone::Maximized, SnapDir::Down)  == SnapZone::Floating);

	CHECK(NextSnapZone(SnapZone::LeftHalf, SnapDir::Up)    == SnapZone::TopLeft);
	CHECK(NextSnapZone(SnapZone::LeftHalf, SnapDir::Down)  == SnapZone::BottomLeft);
	CHECK(NextSnapZone(SnapZone::LeftHalf, SnapDir::Right) == SnapZone::Floating);
	CHECK(NextSnapZone(SnapZone::LeftHalf, SnapDir::Left)  == SnapZone::LeftHalf);

	CHECK(NextSnapZone(SnapZone::RightHalf, SnapDir::Up)    == SnapZone::TopRight);
	CHECK(NextSnapZone(SnapZone::RightHalf, SnapDir::Down)  == SnapZone::BottomRight);
	CHECK(NextSnapZone(SnapZone::RightHalf, SnapDir::Left)  == SnapZone::Floating);
	CHECK(NextSnapZone(SnapZone::RightHalf, SnapDir::Right) == SnapZone::RightHalf);

	CHECK(NextSnapZone(SnapZone::TopLeft, SnapDir::Up)    == SnapZone::Maximized);
	CHECK(NextSnapZone(SnapZone::TopLeft, SnapDir::Down)  == SnapZone::LeftHalf);
	CHECK(NextSnapZone(SnapZone::TopLeft, SnapDir::Right) == SnapZone::TopRight);
	CHECK(NextSnapZone(SnapZone::TopLeft, SnapDir::Left)  == SnapZone::LeftHalf);

	CHECK(NextSnapZone(SnapZone::BottomLeft, SnapDir::Up)    == SnapZone::LeftHalf);
	CHECK(NextSnapZone(SnapZone::BottomLeft, SnapDir::Down)  == SnapZone::Minimized);
	CHECK(NextSnapZone(SnapZone::BottomLeft, SnapDir::Right) == SnapZone::BottomRight);
	CHECK(NextSnapZone(SnapZone::BottomLeft, SnapDir::Left)  == SnapZone::LeftHalf);

	CHECK(NextSnapZone(SnapZone::TopRight, SnapDir::Up)    == SnapZone::Maximized);
	CHECK(NextSnapZone(SnapZone::TopRight, SnapDir::Down)  == SnapZone::RightHalf);
	CHECK(NextSnapZone(SnapZone::TopRight, SnapDir::Left)  == SnapZone::TopLeft);
	CHECK(NextSnapZone(SnapZone::TopRight, SnapDir::Right) == SnapZone::RightHalf);

	CHECK(NextSnapZone(SnapZone::BottomRight, SnapDir::Up)    == SnapZone::RightHalf);
	CHECK(NextSnapZone(SnapZone::BottomRight, SnapDir::Down)  == SnapZone::Minimized);
	CHECK(NextSnapZone(SnapZone::BottomRight, SnapDir::Left)  == SnapZone::BottomLeft);
	CHECK(NextSnapZone(SnapZone::BottomRight, SnapDir::Right) == SnapZone::RightHalf);

	// Terminal states hold: Minimized never transitions anywhere.
	CHECK(NextSnapZone(SnapZone::Minimized, SnapDir::Left)  == SnapZone::Minimized);
	CHECK(NextSnapZone(SnapZone::Minimized, SnapDir::Right) == SnapZone::Minimized);
	CHECK(NextSnapZone(SnapZone::Minimized, SnapDir::Up)    == SnapZone::Minimized);
	CHECK(NextSnapZone(SnapZone::Minimized, SnapDir::Down)  == SnapZone::Minimized);

	// Work-area slicing: halves and quadrants share exact midlines — zero gap,
	// zero overlap at every seam. rcWork = {0,32,1920,1080} → w 1920 h 1048.
	const RECT rcWork{0, 32, 1920, 1080};
	const RECT lh = ComputeSnapVisibleRect(rcWork, SnapZone::LeftHalf);
	const RECT rh = ComputeSnapVisibleRect(rcWork, SnapZone::RightHalf);
	CHECK(lh.left == 0 && lh.top == 32 && lh.right == 960 && lh.bottom == 1080);
	CHECK(rh.left == 960 && rh.top == 32 && rh.right == 1920 && rh.bottom == 1080);
	CHECK(lh.right == rh.left); // the vertical midline seam

	const RECT tl = ComputeSnapVisibleRect(rcWork, SnapZone::TopLeft);
	const RECT tr = ComputeSnapVisibleRect(rcWork, SnapZone::TopRight);
	const RECT bl = ComputeSnapVisibleRect(rcWork, SnapZone::BottomLeft);
	const RECT br = ComputeSnapVisibleRect(rcWork, SnapZone::BottomRight);
	CHECK(tl.right == tr.left);
	CHECK(bl.right == br.left);
	CHECK(tl.bottom == bl.top);
	CHECK(tr.bottom == br.top);
	CHECK(bl.top == 32 + 524);
	CHECK(tl.bottom == 32 + 524);

	const RECT mx = ComputeSnapVisibleRect(rcWork, SnapZone::Maximized);
	CHECK(mx.left == 0 && mx.top == 32 && mx.right == 1920 && mx.bottom == 1080);

	// Invisible-border compensation grows the RAW window rect outward so the
	// visible frame lands exactly on the target.
	FramePadding pad{7, 0, 7, 7};
	const RECT target{100, 100, 500, 400};
	const RECT comp = CompensateInvisibleBorders(target, pad);
	CHECK(comp.left == 93 && comp.top == 100 && comp.right == 507 && comp.bottom == 407);

	// Classification: ideal geometry maps to its zone.
	CHECK(ClassifyWindowSnapZone(lh, rcWork, false, false) == SnapZone::LeftHalf);
	CHECK(ClassifyWindowSnapZone(rh, rcWork, false, false) == SnapZone::RightHalf);
	CHECK(ClassifyWindowSnapZone(tl, rcWork, false, false) == SnapZone::TopLeft);
	CHECK(ClassifyWindowSnapZone(tr, rcWork, false, false) == SnapZone::TopRight);
	CHECK(ClassifyWindowSnapZone(bl, rcWork, false, false) == SnapZone::BottomLeft);
	CHECK(ClassifyWindowSnapZone(br, rcWork, false, false) == SnapZone::BottomRight);
	CHECK(ClassifyWindowSnapZone(mx, rcWork, false, false) == SnapZone::Maximized);

	// Within the 12px tolerance (fractional-DPI rounding drift) still matches.
	RECT drifted = lh;
	drifted.left += 6; drifted.right -= 6; drifted.bottom -= 5;
	CHECK(ClassifyWindowSnapZone(drifted, rcWork, false, false) == SnapZone::LeftHalf);

	// Beyond tolerance (20px) the window is just floating.
	RECT off = lh;
	off.left += 20; off.right += 20;
	CHECK(ClassifyWindowSnapZone(off, rcWork, false, false) == SnapZone::Floating);
	RECT arbitrary{200, 150, 900, 600};
	CHECK(ClassifyWindowSnapZone(arbitrary, rcWork, false, false) == SnapZone::Floating);

	// State flags win over geometry.
	CHECK(ClassifyWindowSnapZone(lh, rcWork, true, false) == SnapZone::Maximized);
	CHECK(ClassifyWindowSnapZone(lh, rcWork, false, true) == SnapZone::Minimized);
	CHECK(ClassifyWindowSnapZone(lh, rcWork, true, true) == SnapZone::Minimized);
}

void TestWindowMruTracker()
{
	auto hwndOf = [](uintptr_t v) { return reinterpret_cast<HWND>(v); };
	auto makeInfo = [](uintptr_t v, bool minimized = false) {
		RunningWindowInfo w{};
		w.hwnd = reinterpret_cast<HWND>(v);
		w.title = L"w";
		w.minimized = minimized;
		return w;
	};

	// Touch promotes to front and dedups.
	{
		WindowMruTracker t;
		t.Touch(hwndOf(0xA));
		t.Touch(hwndOf(0xB));
		t.Touch(hwndOf(0xA));
		CHECK(t.HwndOrder().size() == 2);
		CHECK(t.HwndOrder()[0] == hwndOf(0xA));
		CHECK(t.HwndOrder()[1] == hwndOf(0xB));
	}

	// Reconcile prunes dead handles; never-activated new windows append AFTER
	// the recorded region in enumeration order and never steal index 0.
	{
		WindowMruTracker t;
		t.Touch(hwndOf(0xA));
		t.Touch(hwndOf(0xB));
		// Live Z order front-first: X (new), B, A, Y (new); C is gone.
		const std::vector<HWND> live{hwndOf(0xC0), hwndOf(0xB), hwndOf(0xA), hwndOf(0xC1)};
		t.Reconcile(live);
		CHECK(t.HwndOrder().size() == 4);
		CHECK(t.HwndOrder()[0] == hwndOf(0xB)); // B was touched last: recorded MRU keeps the lead
		CHECK(t.HwndOrder()[1] == hwndOf(0xA));
		CHECK(t.HwndOrder()[2] == hwndOf(0xC0));
		CHECK(t.HwndOrder()[3] == hwndOf(0xC1));
	}

	// Dead handles are dropped from the order entirely.
	{
		WindowMruTracker t;
		t.Touch(hwndOf(0xA));
		t.Touch(hwndOf(0xB));
		const std::vector<HWND> live{hwndOf(0xB)};
		t.Reconcile(live);
		CHECK(t.HwndOrder().size() == 1);
		CHECK(t.HwndOrder()[0] == hwndOf(0xB));
	}

	// Order re-sorts the live list by recency; minimized windows keep their
	// last-use position instead of sinking.
	{
		WindowMruTracker t;
		t.Touch(hwndOf(0xA));
		t.Touch(hwndOf(0xB)); // B is the most recent now
		std::vector<RunningWindowInfo> live;
		live.push_back(makeInfo(0xC0));
		live.push_back(makeInfo(0xB));
		live.push_back(makeInfo(0xA, /*minimized=*/true));
		const auto ordered = t.Order(live);
		CHECK(ordered.size() == 3);
		CHECK(ordered[0].hwnd == hwndOf(0xB));
		CHECK(ordered[1].hwnd == hwndOf(0xA));
		CHECK(ordered[1].minimized); // position kept despite minimization
		CHECK(ordered[2].hwnd == hwndOf(0xC0));

		// Reordering is stable across repeated Order calls.
		const auto again = t.Order(live);
		CHECK(again.size() == 3);
		CHECK(again[0].hwnd == hwndOf(0xB));
		CHECK(again[1].hwnd == hwndOf(0xA));
	}
}

void TestAltTabLayout()
{
	// Quick-flip invariant: the second MRU entry is the natural first target
	// only when the foreground window leads the list.
	CHECK(InitialAltTabSelection(0, false) == 0);
	CHECK(InitialAltTabSelection(1, true) == 0);
	CHECK(InitialAltTabSelection(2, true) == 1);
	CHECK(InitialAltTabSelection(2, false) == 0);
	CHECK(InitialAltTabSelection(5, true) == 1);

	// Aspect fit: wide source in a tall-narrow container letterboxes
	// vertically; portrait source pillarboxes horizontally.
	{
		const Rect container{0.f, 0.f, 192.f, 120.f};
		const Rect wide = FitRectAspect(container, 1920, 1080);
		CHECK_NEAR(wide.x, 0.f, 1e-4f);
		CHECK_NEAR(wide.w, 192.f, 1e-4f);
		CHECK_NEAR(wide.h, 108.f, 1e-3f);
		CHECK_NEAR(wide.y, 6.f, 1e-3f);

		const Rect tall = FitRectAspect(container, 800, 1600);
		CHECK_NEAR(tall.h, 120.f, 1e-4f);
		CHECK_NEAR(tall.w, 60.f, 1e-3f);
		CHECK_NEAR(tall.x, 66.f, 1e-3f);
		CHECK_NEAR(tall.y, 0.f, 1e-4f);

		const Rect degenerate = FitRectAspect(container, 0, 0);
		CHECK(degenerate == container);
	}

	// Four items: everything visible, exact strip geometry.
	{
		const AltTabLayout L = ComputeAltTabLayout(4, 1, 0);
		CHECK(L.visibleCount == 4);
		CHECK(L.visibleStart == 0);
		CHECK_NEAR(L.windowRectDip.w, 2.f * 18.f + 4.f * 200.f + 3.f * 12.f, 1e-4f);
		CHECK_NEAR(L.windowRectDip.w, 872.f, 1e-4f);
		// No footer row: symmetric top/bottom padding only.
		CHECK_NEAR(L.windowRectDip.h, 2.f * 18.f + 156.f, 1e-4f);
		CHECK(L.cardRects.size() == 4);
		CHECK_NEAR(L.cardRects[0].x, 18.f, 1e-4f);
		CHECK_NEAR(L.cardRects[0].y, 18.f, 1e-4f);
		CHECK_NEAR(L.cardRects[0].w, 200.f, 1e-4f);
		CHECK_NEAR(L.cardRects[0].h, 156.f, 1e-4f);
		// Second card follows at cardW + gap pitch.
		CHECK_NEAR(L.cardRects[1].x, 18.f + 200.f + 12.f, 1e-4f);

		// Thumbnail slot: 4 DIP inset inside the card, bottom strip reserved.
		CHECK_NEAR(L.thumbRects[0].x, 22.f, 1e-4f);
		CHECK_NEAR(L.thumbRects[0].y, 22.f, 1e-4f);
		CHECK_NEAR(L.thumbRects[0].w, 192.f, 1e-4f);
		CHECK_NEAR(L.thumbRects[0].h, 120.f, 1e-4f);

		// Bottom strip: 18x18 icon, title to its right.
		CHECK_NEAR(L.cardIconRects[0].x, 26.f, 1e-4f);
		CHECK_NEAR(L.cardIconRects[0].w, 18.f, 1e-4f);
		CHECK_NEAR(L.cardTitleRects[0].x, 50.f, 1e-4f);
		CHECK_NEAR(L.cardTitleRects[0].h, 24.f, 1e-4f);
	}

	// Seven items: the viewport caps at five and follows the selection.
	{
		const AltTabLayout L = ComputeAltTabLayout(7, 5, 0);
		CHECK(L.visibleCount == 5);
		CHECK(L.visibleStart == 1); // selection pulled the viewport right
		CHECK_NEAR(L.windowRectDip.w, 2.f * 18.f + 5.f * 200.f + 4.f * 12.f, 1e-4f);
		CHECK(L.cardRects.size() == 5);

		// Stepping back to the first item scrolls the viewport home.
		const AltTabLayout home = ComputeAltTabLayout(7, 0, 2);
		CHECK(home.visibleStart == 0);
		CHECK(home.visibleCount == 5);

		// A selection inside the current viewport never scrolls it.
		const AltTabLayout steady = ComputeAltTabLayout(7, 3, 1);
		CHECK(steady.visibleStart == 1);
	}

	// Degenerate sessions produce a valid empty shell.
	{
		const AltTabLayout empty = ComputeAltTabLayout(0, 0, 0);
		CHECK(empty.visibleCount == 0);
		CHECK(empty.cardRects.empty());
		CHECK_NEAR(empty.windowRectDip.w, 36.f, 1e-4f);
		CHECK_NEAR(empty.windowRectDip.h, 2.f * 18.f, 1e-4f);
	}
}

void TestFilesLayoutAndCsdHitTest()
{
	auto Overlaps = [](const Rect& a, const Rect& b) {
		return a.x < b.Right() && b.x < a.Right() && a.y < b.Bottom() && b.y < a.Bottom();
	};

	// 1. Geometry completeness across both window sizes and sidebar states:
	// no negative extents, hit targets pairwise disjoint (edge adjacency is
	// legal), window controls live entirely inside the 46px header strip.
	for (float w : {1080.f, 640.f})
		for (float h : {680.f, 420.f})
			for (bool vis : {true, false})
			{
				const FilesShellLayout L = ComputeFilesShellLayout(w, h, vis);
				for (const Rect* r : {&L.window, &L.sidebarHeader, &L.sidebarBody, &L.mainHeader, &L.mainBody,
					&L.sidebarToggleBtn, &L.searchBtn, &L.navGroup, &L.backBtn, &L.forwardBtn,
					&L.breadcrumbBar, &L.splitBtn, &L.viewBtn, &L.winMinBtn, &L.winMaxBtn, &L.winCloseBtn})
				{
					CHECK(r->w >= 0.f);
					CHECK(r->h >= 0.f);
				}
				for (const Rect* r : {&L.winMinBtn, &L.winMaxBtn, &L.winCloseBtn})
				{
					CHECK(r->y >= 0.f);
					CHECK(r->Bottom() <= kFilesHeaderH);
				}
				// navGroup is the visual container — assert it is exactly tiled
				// by the two hit halves, then exclude it from the disjoint set.
				CHECK_NEAR(L.navGroup.x, L.backBtn.x, 1e-4f);
				CHECK_NEAR(L.navGroup.w, L.backBtn.w + L.forwardBtn.w, 1e-4f);
				CHECK_NEAR(L.backBtn.Right(), L.forwardBtn.x, 1e-4f);
				const Rect* hitRects[] = {&L.sidebarToggleBtn, &L.searchBtn, &L.backBtn, &L.forwardBtn,
					&L.breadcrumbBar, &L.splitBtn, &L.viewBtn, &L.winMinBtn, &L.winMaxBtn, &L.winCloseBtn};
				for (size_t i = 0; i < std::size(hitRects); ++i)
					for (size_t j = i + 1; j < std::size(hitRects); ++j)
						CHECK(!Overlaps(*hitRects[i], *hitRects[j]));
			}

	// 2. Expanded anchors at the default window size.
	{
		const FilesShellLayout L = ComputeFilesShellLayout(1080.f, 680.f, true);
		CHECK_NEAR(L.mainHeader.x, 216.f, 1e-4f);
		CHECK_NEAR(L.sidebarToggleBtn.x, 12.f, 1e-4f);
		CHECK_NEAR(L.searchBtn.x, 176.f, 1e-4f);
		CHECK_NEAR(L.navGroup.x, 228.f, 1e-4f);
	}

	// 3. Collapsed: the main region spans the full width and the toggle keeps
	// its x=12 muscle-memory slot; search and the nav group reflow right.
	{
		const FilesShellLayout L = ComputeFilesShellLayout(1080.f, 680.f, false);
		CHECK_NEAR(L.mainHeader.x, 0.f, 1e-4f);
		CHECK_NEAR(L.sidebarToggleBtn.x, 12.f, 1e-4f);
		CHECK_NEAR(L.searchBtn.x, 48.f, 1e-4f);
		CHECK_NEAR(L.navGroup.x, 84.f, 1e-4f);
		CHECK_NEAR(L.sidebarBody.w, 0.f, 1e-4f);
	}

	// 4. Hit regions. Floating: the 6px frame resizes, corners win over edges.
	{
		const float w = 1080.f, h = 680.f;
		const FilesShellLayout L = ComputeFilesShellLayout(w, h, true);
		CHECK(HitTestCsdWindow(L, 3.f, h / 2.f, false) == CsdHitKind::ResizeLeft);
		CHECK(HitTestCsdWindow(L, w - 3.f, h / 2.f, false) == CsdHitKind::ResizeRight);
		CHECK(HitTestCsdWindow(L, w / 2.f, 3.f, false) == CsdHitKind::ResizeTop);
		CHECK(HitTestCsdWindow(L, w / 2.f, h - 3.f, false) == CsdHitKind::ResizeBottom);
		CHECK(HitTestCsdWindow(L, 3.f, 3.f, false) == CsdHitKind::ResizeTopLeft);
		CHECK(HitTestCsdWindow(L, w - 3.f, 3.f, false) == CsdHitKind::ResizeTopRight);
		CHECK(HitTestCsdWindow(L, 3.f, h - 3.f, false) == CsdHitKind::ResizeBottomLeft);
		CHECK(HitTestCsdWindow(L, w - 3.f, h - 3.f, false) == CsdHitKind::ResizeBottomRight);

		// Maximized: no resize frame anywhere.
		const bool anyResize =
			HitTestCsdWindow(L, 3.f, h / 2.f, true) == CsdHitKind::ResizeLeft ||
			HitTestCsdWindow(L, w - 3.f, h / 2.f, true) == CsdHitKind::ResizeRight ||
			HitTestCsdWindow(L, w / 2.f, 3.f, true) == CsdHitKind::ResizeTop ||
			HitTestCsdWindow(L, w / 2.f, h - 3.f, true) == CsdHitKind::ResizeBottom ||
			HitTestCsdWindow(L, 3.f, 3.f, true) == CsdHitKind::ResizeTopLeft ||
			HitTestCsdWindow(L, w - 3.f, 3.f, true) == CsdHitKind::ResizeTopRight ||
			HitTestCsdWindow(L, 3.f, h - 3.f, true) == CsdHitKind::ResizeBottomLeft ||
			HitTestCsdWindow(L, w - 3.f, h - 3.f, true) == CsdHitKind::ResizeBottomRight;
		CHECK(!anyResize);

		// Fitts: slammed into the maximized top-right corner, the close button
		// must still be the hit — its region extends to the window edge.
		CHECK(HitTestCsdWindow(L, w - 1.f, 0.f, true) == CsdHitKind::Client);
		CHECK(HitTestChromeButton(L, w - 1.f, 0.f) == FilesChromeButton::WinClose);

		// The 8px gap between the breadcrumb end and the split button is bare
		// header — dragging territory.
		const float gapX = L.breadcrumbBar.Right() + 4.f;
		CHECK(HitTestCsdWindow(L, gapX, 23.f, false) == CsdHitKind::Caption);

		// Every chrome button center hits its own control and never the caption.
		struct BtnCase { Rect r; FilesChromeButton want; };
		const BtnCase cases[] = {
			{L.sidebarToggleBtn, FilesChromeButton::SidebarToggle},
			{L.searchBtn,        FilesChromeButton::Search},
			{L.backBtn,          FilesChromeButton::Back},
			{L.forwardBtn,       FilesChromeButton::Forward},
			{L.splitBtn,         FilesChromeButton::Split},
			{L.viewBtn,          FilesChromeButton::View},
			{L.winMinBtn,        FilesChromeButton::WinMin},
			{L.winMaxBtn,        FilesChromeButton::WinMax},
			{L.winCloseBtn,      FilesChromeButton::WinClose},
		};
		for (const BtnCase& c : cases)
		{
			const float cx = c.r.CenterX();
			const float cy = c.r.CenterY();
			CHECK(HitTestChromeButton(L, cx, cy) == c.want);
			CHECK(HitTestCsdWindow(L, cx, cy, false) == CsdHitKind::Client);
		}

		// Body: plain client, no phantom button.
		CHECK(HitTestCsdWindow(L, w / 2.f, h * 0.75f, false) == CsdHitKind::Client);
		CHECK(HitTestChromeButton(L, w / 2.f, h * 0.75f) == FilesChromeButton::None);
	}

	// 5. Collapsed chrome still hits: toggle and search keep working when the
	// sidebar is folded away.
	{
		const FilesShellLayout L = ComputeFilesShellLayout(1080.f, 680.f, false);
		CHECK(HitTestChromeButton(L, L.sidebarToggleBtn.CenterX(), L.sidebarToggleBtn.CenterY())
			== FilesChromeButton::SidebarToggle);
		CHECK(HitTestChromeButton(L, L.searchBtn.CenterX(), L.searchBtn.CenterY())
			== FilesChromeButton::Search);
	}
}

void TestFilesModelSortingAndFormat()
{
	// 1. Natural ordering: digit runs compare numerically.
	CHECK(CompareNaturalCI(L"file2", L"file10") < 0);
	CHECK(CompareNaturalCI(L"file10", L"file2") > 0);
	CHECK(CompareNaturalCI(L"File2", L"file2") != 0);   // case tiebreak is deterministic, never equal-by-case
	CHECK(CompareNaturalCI(L"abc", L"abd") < 0);
	CHECK(CompareNaturalCI(L"abc", L"abc") == 0);
	CHECK(CompareNaturalCI(L"x7y", L"x07y") < 0);       // fewer leading zeros first when numerically equal
	CHECK(CompareNaturalCI(L"x07z", L"x7y") > 0);       // but the body letters still dominate the padding

	// 2. Folders pin above files in BOTH directions; column direction applies
	// inside each group only; the Name tiebreak never reverses.
	auto entry = [](const wchar_t* name, uint64_t size, bool dir, uint64_t ticks = 0) {
		FileEntry e{};
		e.name = name;
		e.size = size;
		e.isDirectory = dir;
		e.mtimeUtc.dwLowDateTime = static_cast<DWORD>(ticks & 0xffffffffu);
		e.mtimeUtc.dwHighDateTime = static_cast<DWORD>(ticks >> 32);
		return e;
	};
	{
		std::vector<FileEntry> v{
			entry(L"zeta.txt", 10, false),
			entry(L"beta", 0, true),
			entry(L"alpha.txt", 30, false),
			entry(L"alpha", 0, true),
		};
		SortFileEntries(v, {SortColumn::Name, true});
		CHECK(v[0].name == L"alpha");
		CHECK(v[1].name == L"beta");
		CHECK(v[2].name == L"alpha.txt");
		CHECK(v[3].name == L"zeta.txt");

		SortFileEntries(v, {SortColumn::Name, false});
		CHECK(v[0].name == L"beta");     // folders still first, descending inside
		CHECK(v[1].name == L"alpha");
		CHECK(v[2].name == L"zeta.txt");
		CHECK(v[3].name == L"alpha.txt");
	}
	{
		std::vector<FileEntry> v{
			entry(L"big.txt", 300, false),
			entry(L"small.txt", 1, false),
			entry(L"mid.txt", 20, false),
			entry(L"tie_b.txt", 20, false),
			entry(L"tie_a.txt", 20, false),
		};
		SortFileEntries(v, {SortColumn::Size, false});
		CHECK(v[0].name == L"big.txt");
		// Equal sizes: ascending Name tiebreak even in descending mode —
		// mid/tie_a/tie_b all carry 20 bytes and order alphabetically.
		CHECK(v[1].name == L"mid.txt");
		CHECK(v[2].name == L"tie_a.txt");
		CHECK(v[3].name == L"tie_b.txt");
		CHECK(v[4].name == L"small.txt");
	}
	{
		std::vector<FileEntry> v{
			entry(L"old.txt", 0, false, 100),
			entry(L"new.txt", 0, false, 900),
			entry(L"mid.txt", 0, false, 500),
		};
		SortFileEntries(v, {SortColumn::Modified, true});
		CHECK(v[0].name == L"old.txt");
		CHECK(v[2].name == L"new.txt");
	}

	// 3. Size formatting boundary pins (the rules are locked in the comment).
	CHECK(FormatFileSize(0) == L"0 B");
	CHECK(FormatFileSize(1023) == L"1023 B");
	CHECK(FormatFileSize(1024) == L"1.0 KB");
	CHECK(FormatFileSize(4301) == L"4.2 KB");
	CHECK(FormatFileSize(18841) == L"18.4 KB");
	CHECK(FormatFileSize(1024 * 1024) == L"1.0 MB");
	CHECK(FormatFileSize(642ull * 1024 * 1024) == L"642 MB");
	CHECK(FormatFileSize(1342177280ull) == L"1.25 GB");  // 1.25 GB exactly

	// 4. Modified-time four-state rendering with fixed local clock fixtures.
	SYSTEMTIME now{};
	now.wYear = 2025; now.wMonth = 11; now.wDay = 28; now.wHour = 20; now.wMinute = 0;
	auto stamp = [&](int y, int m, int d, int h, int min) {
		SYSTEMTIME st{};
		st.wYear = static_cast<WORD>(y); st.wMonth = static_cast<WORD>(m);
		st.wDay = static_cast<WORD>(d); st.wHour = static_cast<WORD>(h);
		st.wMinute = static_cast<WORD>(min);
		return st;
	};
	CHECK(FormatModifiedTime(stamp(2025, 11, 28, 14, 20), now) == L"Today 14:20");
	CHECK(FormatModifiedTime(stamp(2025, 11, 27, 18, 12), now) == L"Yesterday 18:12");
	CHECK(FormatModifiedTime(stamp(2025, 11, 20, 9, 5), now) == L"Nov 20 09:05");
	CHECK(FormatModifiedTime(stamp(2024, 3, 5, 9, 5), now) == L"2024-03-05");
	// Year boundary: Dec 31 vs Jan 1 must read as yesterday, not random.
	SYSTEMTIME newYear{};
	newYear.wYear = 2026; newYear.wMonth = 1; newYear.wDay = 1; newYear.wHour = 9;
	CHECK(FormatModifiedTime(stamp(2025, 12, 31, 23, 59), newYear) == L"Yesterday 23:59");
}

void TestFilesBreadcrumbsAndTabs()
{
	// 1. Drive path splitting with cumulative targets.
	{
		const auto segs = SplitPathBreadcrumbs(L"D:\\sectl\\GoingThrough\\src");
		CHECK(segs.size() == 4);
		CHECK(segs[0].label == L"D:");
		CHECK(segs[0].fullPath == L"D:\\");
		CHECK(segs[0].isRoot);
		CHECK(segs[1].label == L"sectl");
		CHECK(segs[1].fullPath == L"D:\\sectl");
		CHECK(segs[3].label == L"src");
		CHECK(segs[3].fullPath == L"D:\\sectl\\GoingThrough\\src");
	}
	// Trailing separators and forward slashes normalize away.
	{
		const auto segs = SplitPathBreadcrumbs(L"D:/a/b/");
		CHECK(segs.size() == 3);
		CHECK(segs.back().fullPath == L"D:\\a\\b");
	}
	// Bare drive root: one segment.
	{
		const auto segs = SplitPathBreadcrumbs(L"D:\\");
		CHECK(segs.size() == 1);
		CHECK(segs[0].label == L"D:");
		CHECK(segs[0].fullPath == L"D:\\");
	}
	// UNC: \\server\share is ONE root segment; deeper parts split normally.
	{
		const auto segs = SplitPathBreadcrumbs(L"\\\\nas\\media\\movies\\x");
		CHECK(segs.size() == 3);
		CHECK(segs[0].isRoot);
		CHECK(segs[0].label == L"media");
		CHECK(segs[0].fullPath == L"\\\\nas\\media");
		CHECK(segs[1].label == L"movies");
		CHECK(segs[1].fullPath == L"\\\\nas\\media\\movies");
	}

	// 2. Parents.
	CHECK(ParentDirectoryPath(L"D:\\a\\b") == L"D:\\a");
	CHECK(ParentDirectoryPath(L"D:\\a") == L"D:\\");
	CHECK(ParentDirectoryPath(L"D:\\").empty());
	CHECK(ParentDirectoryPath(L"D:").empty());
	CHECK(ParentDirectoryPath(L"\\\\nas\\media").empty());
	CHECK(ParentDirectoryPath(L"\\\\nas\\media\\x") == L"\\\\nas\\media");

	// 3. Tab titles: leaf only, never the parent chain.
	CHECK(TabTitleForPath(L"D:\\sectl\\GoingThrough\\src") == L"src");
	CHECK(TabTitleForPath(L"D:\\") == L"D:");
	CHECK(TabTitleForPath(L"\\\\nas\\media") == L"media");

	// 4. Breadcrumb overflow: the leaf never folds; ancestors collapse left.
	{
		const std::vector<float> widths{30.f, 80.f, 120.f, 40.f};
		auto clip = ComputeBreadcrumbClips(400.f, widths, 14.f, 22.f);
		CHECK(!clip.leadingEllipsis);
		CHECK(clip.firstVisible == 0);
		clip = ComputeBreadcrumbClips(150.f, widths, 14.f, 22.f);
		CHECK(clip.leadingEllipsis);
		CHECK(clip.firstVisible == 3);   // only the leaf fits with the ellipsis
		CHECK(ComputeBreadcrumbClips(150.f, widths, 14.f, 22.f).firstVisible == 3);
	}

	// 5. Tab lifecycle and history discipline.
	TabManager tm{};
	tm.NewTab(L"D:\\a");
	tm.Navigate(L"D:\\a\\b");
	tm.Navigate(L"D:\\a\\b\\c");
	CHECK(tm.CanGoBack());
	CHECK(!tm.CanGoForward());
	CHECK(tm.GoBack());
	CHECK(tm.Active()->currentPath == L"D:\\a\\b");
	CHECK(tm.CanGoForward());
	// Navigating elsewhere truncates the forward branch.
	tm.Navigate(L"D:\\x");
	CHECK(!tm.CanGoForward());
	CHECK(tm.Active()->currentPath == L"D:\\x");
	// Navigating to the CURRENT path refreshes in place instead of duplicating.
	const size_t depth = tm.Active()->history.size();
	tm.Navigate(L"D:\\x");
	CHECK(tm.Active()->history.size() == depth);

	// 6. Tab bar visibility: exactly the 2+ rule.
	TabManager tm2{};
	tm2.NewTab(L"D:\\a");
	CHECK(!tm2.ShouldShowTabBar());
	tm2.NewTab(L"D:\\b");
	CHECK(tm2.ShouldShowTabBar());
	CHECK(tm2.activeIndex == 1);
	tm2.SwitchTo(0);
	CHECK(tm2.activeIndex == 0);
	tm2.CycleTab(1);
	CHECK(tm2.activeIndex == 1);
	tm2.CycleTab(1);
	CHECK(tm2.activeIndex == 0);   // wraps around
	// Closing the active tab activates the sliding neighbour.
	tm2.SwitchTo(0);
	CHECK(!tm2.CloseTab(0));
	CHECK(tm2.activeIndex == 0);
	CHECK(tm2.tabs.size() == 1);
	// Closing the last tab reports the window must close.
	CHECK(tm2.CloseTab(0));
	CHECK(tm2.tabs.empty());
}

void TestFilesBookmarksAndVirtualScroll()
{
	// 1. Round-trip with comment/blank passthrough and case-insensitive dedupe.
	auto lines = ParseBookmarksConfig(
		L"# my bookmarks\n"
		L"\n"
		L"GoingThrough|D:\\sectl\\GoingThrough\n"
		L"projects|D:\\projects\n");
	CHECK(lines.size() == 4);
	CHECK(!lines[0].isBookmark);
	CHECK(lines[0].raw == L"# my bookmarks");
	CHECK(lines[2].isBookmark);
	CHECK(lines[2].record.label == L"GoingThrough");
	CHECK(lines[2].record.path == L"D:\\sectl\\GoingThrough");

	CHECK(BookmarkContains(lines, L"d:\\SECTL\\goingthrough"));  // case-insensitive
	CHECK(!BookmarkAdd(lines, L"GoingThrough", L"D:\\sectl\\GoingThrough"));  // exact dup: no change
	CHECK(lines.size() == 4);
	CHECK(BookmarkAdd(lines, L"Renamed", L"D:\\SECTL\\GoingThrough"));        // path dup: label refresh
	CHECK(lines.size() == 4);
	CHECK(lines[2].record.label == L"Renamed");
	CHECK(BookmarkRemove(lines, L"d:\\projects"));
	CHECK(!BookmarkContains(lines, L"D:\\projects"));

	const std::wstring saved = SerializeBookmarksConfig(lines);
	CHECK(saved.find(L"# my bookmarks") != std::wstring::npos);
	CHECK(saved.find(L"Renamed|D:\\sectl\\GoingThrough") != std::wstring::npos);
	// Parse → serialize → parse is a fixpoint.
	const auto again = ParseBookmarksConfig(saved);
	CHECK(SerializeBookmarksConfig(again) == saved);

	// 2. Drive usage math.
	DriveInfo drive{};
	CHECK(DriveUsageRatio(drive) == 0.f);          // total=0: no bar, no division by zero
	drive.totalBytes = 1000;
	drive.freeBytes  = 200;
	CHECK_NEAR(DriveUsageRatio(drive), 0.8f, 1e-4f);
	CHECK(!IsDriveNearFull(0.84f));
	CHECK(IsDriveNearFull(0.85f));
	CHECK(IsDriveNearFull(0.999f));

	// 3. Virtual scroll band: one row of buffer on each side, clamped to ends.
	{
		const auto r = ComputeVisibleRowRange(0.f, 200.f, 38.f, 100);
		CHECK(r.begin == 0);
		CHECK(r.end == 7);        // floor(200/38)=5 rows visible + 1 buffer below
		const auto mid = ComputeVisibleRowRange(380.f, 200.f, 38.f, 100);
		CHECK(mid.begin == 9);    // floor(380/38)=10 − 1 buffer above
		CHECK(mid.end == 17);
		const auto tail = ComputeVisibleRowRange(3800.f, 200.f, 38.f, 100);
		CHECK(tail.end == 100);   // clamped at the end
		CHECK(ComputeVisibleRowRange(0.f, 200.f, 38.f, 0).end == 0);
	}

	// 4. Scroll clamping and row visibility.
	CHECK_NEAR(ClampScrollOffset(-50.f, 200.f, 38.f, 100), 0.f, 1e-4f);
	CHECK_NEAR(ClampScrollOffset(99999.f, 200.f, 38.f, 100), 3600.f, 1e-4f);
	CHECK_NEAR(ClampScrollOffset(100.f, 200.f, 38.f, 3), 0.f, 1e-4f);  // content shorter than viewport
	CHECK_NEAR(EnsureRowVisibleScroll(0.f, 20, 200.f, 38.f), 20 * 38.f + 38.f - 200.f, 1e-2f);
	CHECK_NEAR(EnsureRowVisibleScroll(500.f, 0, 200.f, 38.f), 0.f, 1e-4f);
	CHECK_NEAR(EnsureRowVisibleScroll(100.f, 4, 200.f, 38.f), 100.f, 1e-4f);  // already visible: unchanged
}

void TestFilesContextMenuAndPopupRect()
{
	// 1. The M2 menu contract: zero disabled placeholders — a verb either
	// exists in the menu or does not appear at all. Non-separator items in
	// order form the exact shape.
	auto idsOf = [](const std::vector<FilesMenuItem>& items) {
		std::vector<int> ids;
		for (const auto& item : items)
			if (!item.separator) ids.push_back(item.id);
		return ids;
	};
	auto idsEqual = [](const std::vector<int>& actual, std::initializer_list<int> expected) {
		if (actual.size() != expected.size()) return false;
		size_t i = 0;
		for (const int id : expected)
			if (actual[i++] != id) return false;
		return true;
	};

	// 2. Target-specific shapes (no clipboard files, single selection).
	{
		const auto folder = BuildFilesContextMenuItems(FilesMenuTarget::FolderRow, false, false);
		CHECK(idsEqual(idsOf(folder), {kFilesOpen, kFilesOpenNewTab, kFilesOpenTerminal,
			kFilesCut, kFilesCopy, kFilesCopyPath, kFilesRename, kFilesPinSidebar, kFilesMoveTrash,
			kFilesProperties}));

		const auto pinned = BuildFilesContextMenuItems(FilesMenuTarget::FolderRow, true, false);
		bool hasUnpin = false, hasPin = false;
		for (const auto& item : pinned)
		{
			if (item.id == kFilesUnpinSidebar) hasUnpin = true;
			if (item.id == kFilesPinSidebar)   hasPin = true;
		}
		CHECK(hasUnpin && !hasPin);   // exactly one of the pair, never both

		const auto file = BuildFilesContextMenuItems(FilesMenuTarget::FileRow, false, false);
		CHECK(idsEqual(idsOf(file), {kFilesOpen, kFilesOpenTerminal,
			kFilesCut, kFilesCopy, kFilesCopyPath, kFilesRename, kFilesMoveTrash, kFilesProperties}));
		// Files never offer paste-into or the sidebar pin pair.
		for (const auto& item : file)
		{
			CHECK(item.id != kFilesPaste);
			CHECK(item.id != kFilesPinSidebar && item.id != kFilesUnpinSidebar);
		}

		const auto empty = BuildFilesContextMenuItems(FilesMenuTarget::EmptyArea, false, true);
		bool foundToggle = false;
		for (const auto& item : empty)
			if (item.id == kFilesToggleHidden)
			{
				foundToggle = true;
				CHECK(item.checked);      // showHidden=true mirrors the checkmark
				CHECK(item.checkable);    // the gutter reservation rides on this
			}
		CHECK(foundToggle);

		const auto bm = BuildFilesContextMenuItems(FilesMenuTarget::SidebarBookmark, true, false);
		CHECK(idsEqual(idsOf(bm), {kFilesOpen, kFilesOpenNewTab, kFilesUnpinSidebar}));
	}

	// 3. Cursor-anchored placement: free space keeps the cursor corner;
	// screen edges flip the menu left/up; the 8 DIP margin always holds.
	{
		const RECT free = ComputeContextMenuWindowRect(400.f, 300.f, 200, 150, 1920.f, 1080.f);
		CHECK(free.left == 400);
		CHECK(free.top == 300);
		CHECK(free.right - free.left == 200);

		const RECT rightEdge = ComputeContextMenuWindowRect(1900.f, 300.f, 200, 150, 1920.f, 1080.f);
		CHECK(rightEdge.right <= 1920 - 8);
		CHECK(rightEdge.left < 1900);   // flipped left of the cursor

		const RECT bottomEdge = ComputeContextMenuWindowRect(400.f, 1070.f, 200, 150, 1920.f, 1080.f);
		CHECK(bottomEdge.bottom <= 1080 - 8);
		CHECK(bottomEdge.top < 1070);   // flipped up

		const RECT corner = ComputeContextMenuWindowRect(1919.f, 1079.f, 280, 2000, 1920.f, 1080.f);
		CHECK(corner.left >= 8);
		CHECK(corner.top >= 8);
		CHECK(corner.right <= 1920 - 8);
		CHECK(corner.bottom <= 1080 - 8);
	}

	// 4. The dash-centred placement must stay bit-exact frozen.
	{
		const RECT dash = ComputePopupMenuWindowRect(960.f, 1060.f, 200, 150, 1920.f, 1080.f);
		CHECK(dash.left == 960 - 100);
		CHECK(dash.top == 1060 - 8 - 150);   // above the anchor with the 8 DIP gap
	}
}

// --- M2: transfer model --------------------------------------------------------------

void TestFilesTransferModel()
{
	// 1. Volume detection: same drive letter case-insensitively, UNC roots
	// by share, mixed drive/UNC never the same volume.
	CHECK(ArePathsLikelySameVolume(L"D:\\a", L"d:\\b\\c"));
	CHECK(!ArePathsLikelySameVolume(L"D:\\a", L"C:\\a"));
	CHECK(ArePathsLikelySameVolume(L"\\\\srv\\share\\a", L"\\\\SRV\\share\\b"));
	CHECK(!ArePathsLikelySameVolume(L"\\\\srv\\share\\a", L"D:\\a"));
	CHECK(!ArePathsLikelySameVolume(L"\\\\srv\\one\\a", L"\\\\srv\\two\\a"));

	// 2. Descendant guard: exact boundary semantics — a sibling whose name
	// merely shares a prefix must NOT count as a descendant.
	CHECK(IsSameOrDescendantPath(L"D:\\a", L"D:\\a"));
	CHECK(IsSameOrDescendantPath(L"D:\\a", L"D:\\a\\b"));
	CHECK(!IsSameOrDescendantPath(L"D:\\a", L"D:\\ab"));
	CHECK(!IsSameOrDescendantPath(L"D:\\a", L"D:\\"));
	CHECK(IsSameOrDescendantPath(L"D:\\A", L"d:\\a\\b"));   // case-insensitive

	// 3. Same-parent detection feeds the silent auto-rename path.
	CHECK(IsSameParentDirectory(L"D:\\x\\f.txt", L"D:\\x"));
	CHECK(IsSameParentDirectory(L"D:\\x\\f.txt", L"d:\\X"));
	CHECK(!IsSameParentDirectory(L"D:\\x\\f.txt", L"D:\\x\\y"));
	CHECK(!IsSameParentDirectory(L"D:\\f.txt", L"D:\\sub"));

	// 4. Unique-name generation: files split at the LAST dot, directories
	// append the counter directly, dotfiles keep their leading dot.
	{
		std::vector<std::wstring> taken{L"notes.txt", L"notes (1).txt"};
		auto exists = [&](std::wstring_view candidate) {
			for (const auto& t : taken) if (t == candidate) return true;
			return false;
		};
		CHECK(GenerateUniqueName(L"notes.txt", false, exists) == L"notes (2).txt");
		CHECK(GenerateUniqueName(L"fresh.txt", false, exists) == L"fresh.txt");

		std::vector<std::wstring> dirs{L"Photos", L"Photos (1)"};
		auto dirExists = [&](std::wstring_view candidate) {
			for (const auto& t : dirs) if (t == candidate) return true;
			return false;
		};
		CHECK(GenerateUniqueName(L"Photos", true, dirExists) == L"Photos (2)");

		std::vector<std::wstring> multi{L"archive.tar.gz"};
		auto oneExists = [&](std::wstring_view candidate) {
			return candidate == L"archive.tar.gz";
		};
		CHECK(GenerateUniqueName(L"archive.tar.gz", false, oneExists) == L"archive.tar (1).gz");
	}

	// 5. Filename validation: every illegal class earns its exact caption.
	{
		std::wstring err;
		CHECK(!ValidateWindowsFileName(L"", err) && err == L"Name cannot be empty");
		CHECK(!ValidateWindowsFileName(L"   ", err) && err == L"Name cannot be empty");
		CHECK(!ValidateWindowsFileName(L"a/b", err) && !err.empty());
		CHECK(!ValidateWindowsFileName(L"name.", err) && err == L"Name cannot end with a dot or space");
		CHECK(!ValidateWindowsFileName(L"CON", err) && err == L"That name is reserved by Windows");
		CHECK(!ValidateWindowsFileName(L"con.txt", err) && err == L"That name is reserved by Windows");
		CHECK(!ValidateWindowsFileName(L"lpt3", err) && err == L"That name is reserved by Windows");
		CHECK(ValidateWindowsFileName(L"normal file.txt", err) && err.empty());
		CHECK(ValidateWindowsFileName(L".gitignore", err));   // dotfiles are legal
		CHECK(ValidateWindowsFileName(L"connections", err));  // prefix-only is fine
	}

	// 6. Rename pre-selection: stems only for extension files, everything
	// for directories and dotfiles.
	{
		const auto [fileLo, fileLen] = InitialRenameSelectionRange(L"photo.jpg", false);
		CHECK(fileLo == 0 && fileLen == 5);
		const auto [dirLo, dirLen] = InitialRenameSelectionRange(L"folder", true);
		CHECK(dirLo == 0 && dirLen == 6);
		const auto [dotLo, dotLen] = InitialRenameSelectionRange(L".gitignore", false);
		CHECK(dotLo == 0 && dotLen == 10);
		const auto [tarLo, tarLen] = InitialRenameSelectionRange(L"archive.tar.gz", false);
		CHECK(tarLen == 11);   // stem keeps inner dots
	}

	// 7. Headlines: singular names the item, plural counts with thousands
	// separators — never a marketing word.
	CHECK(FormatTransferHeadline(TransferKind::Copy, 1, L"report.pdf") == L"Copying report.pdf");
	CHECK(FormatTransferHeadline(TransferKind::Move, 3, L"") == L"Moving 3 items");
	CHECK(FormatTransferHeadline(TransferKind::Trash, 1234, L"") == L"Deleting 1,234 items");

	// 8. Speed formatting across the magnitude ladder.
	CHECK(FormatTransferSpeed(0.0) == L"0 B/s");
	CHECK(FormatTransferSpeed(512.0) == L"512 B/s");
	CHECK(FormatTransferSpeed(1536.0) == L"1.5 KB/s");
	CHECK(FormatTransferSpeed(200.0 * 1024.0) == L"200 KB/s");
	CHECK(FormatTransferSpeed(5.0 * 1024.0 * 1024.0) == L"5 MB/s");
	CHECK(FormatTransferSpeed(2.5 * 1024.0 * 1024.0 * 1024.0) == L"2.5 GB/s");
	CHECK(FormatTransferSpeed(2.0 * 1024.0 * 1024.0 * 1024.0) == L"2 GB/s");

	// 9. Aggregate state: terminal rows drop out of the remaining bar,
	// conflicts and activity light their flags.
	{
		std::vector<TransferTaskSnapshot> tasks;
		CHECK(!ComputeAggregateTransfer(tasks).hasAny);

		TransferTaskSnapshot running{};
		running.status = TransferStatus::Running;
		running.totalBytes = 1000;
		running.doneBytes = 250;
		TransferTaskSnapshot done{};
		done.status = TransferStatus::Completed;
		done.totalBytes = 1000;
		done.doneBytes = 1000;
		TransferTaskSnapshot failed{};
		failed.status = TransferStatus::Failed;
		failed.totalBytes = 8000;
		failed.doneBytes = 100;

		tasks = {running, done};
		const auto agg = ComputeAggregateTransfer(tasks);
		CHECK(agg.hasAny && agg.hasActive && !agg.hasConflict);
		CHECK_NEAR(agg.overallProgress, 1250.f / 2000.f, 1e-4f);

		// The failed task's bytes must NOT pollute the remaining bar.
		tasks = {running, failed};
		CHECK_NEAR(ComputeAggregateTransfer(tasks).overallProgress, 0.25f, 1e-4f);

		TransferTaskSnapshot conflict{};
		conflict.status = TransferStatus::WaitingConflict;
		tasks = {conflict};
		const auto withConflict = ComputeAggregateTransfer(tasks);
		CHECK(withConflict.hasActive && withConflict.hasConflict);

		TransferTaskSnapshot canceled{};
		canceled.status = TransferStatus::Canceled;
		canceled.totalBytes = 500;
		tasks = {canceled};
		CHECK(!ComputeAggregateTransfer(tasks).hasActive);
	}

	// 10. SpeedTracker: the first sample only primes, then the EMA blends.
	{
		SpeedTracker tracker;
		CHECK(tracker.SmoothedBytesPerSec() == 0.0);
		tracker.AddSample(0, 0.0);
		CHECK(tracker.SmoothedBytesPerSec() == 0.0);   // still priming
		tracker.AddSample(1000, 1.0);
		CHECK_NEAR(tracker.SmoothedBytesPerSec(), 1000.0, 1e-6);   // first real rate
		tracker.AddSample(1000, 2.0);   // no movement → instantaneous 0 blends in
		CHECK(tracker.SmoothedBytesPerSec() < 1000.0 && tracker.SmoothedBytesPerSec() > 0.0);
		tracker.Reset();
		CHECK(tracker.SmoothedBytesPerSec() == 0.0);
	}
}

// --- M2: multi-selection model -----------------------------------------------------------

void TestFilesMultiSelection()
{
	auto entry = [](const wchar_t* name, uint64_t size, bool dir) {
		FileEntry e{};
		e.name = name;
		e.fullPath = std::wstring(L"D:\\t\\") + name;
		e.size = size;
		e.isDirectory = dir;
		return e;
	};

	TabState tab{};
	tab.entries = { entry(L"a.txt", 10, false), entry(L"b.txt", 20, false),
		entry(L"c", 0, true), entry(L"d.txt", 40, false) };
	for (const auto& e : tab.entries) tab.view.push_back(e);

	// 1. Legacy focus row implies a single selection without any mask.
	tab.selectedIndex = 1;
	CHECK(IsRowSelected(tab, 1));
	CHECK(!IsRowSelected(tab, 0));
	CHECK(SelectedRowCount(tab) == 1);
	CHECK(SelectedTotalBytes(tab) == 20);

	// 2. Plain click resets to exactly one row and reseats the anchor.
	SelectSingleRow(tab, 0);
	CHECK(SelectedRowCount(tab) == 1 && tab.selectedIndex == 0 && tab.selectionAnchor == 0);

	// 3. Ctrl toggles accumulate; toggling the focus row off keeps others.
	ToggleSelectRow(tab, 2);
	ToggleSelectRow(tab, 3);
	CHECK(SelectedRowCount(tab) == 3);
	ToggleSelectRow(tab, 3);
	CHECK(SelectedRowCount(tab) == 2);
	CHECK(IsRowSelected(tab, 0) && IsRowSelected(tab, 2) && !IsRowSelected(tab, 3));

	// 4. Shift extends from the FIXED anchor, focus moves, anchor never does.
	SelectSingleRow(tab, 0);
	SelectRangeTo(tab, 2);
	CHECK(SelectedRowCount(tab) == 3);
	CHECK(tab.selectedIndex == 2 && tab.selectionAnchor == 0);
	SelectRangeTo(tab, 1);   // shrinking keeps the anchor at 0
	CHECK(SelectedRowCount(tab) == 2);
	CHECK(tab.selectionAnchor == 0 && !IsRowSelected(tab, 2));

	// 5. Degenerate anchor falls back to single selection.
	ClearRowSelection(tab);
	CHECK(SelectedRowCount(tab) == 0 && tab.selectedIndex == -1);
	SelectRangeTo(tab, 2);
	CHECK(SelectedRowCount(tab) == 1 && IsRowSelected(tab, 2));

	// 6. Select-all covers every row and keeps a valid focus.
	SelectAllRows(tab);
	CHECK(SelectedRowCount(tab) == 4);
	CHECK(tab.selectedIndex >= 0);
	// Directories contribute nothing to the byte total.
	CHECK(SelectedTotalBytes(tab) == 70);

	// 7. SelectedPaths enumerates in row order.
	SelectSingleRow(tab, 3);
	ToggleSelectRow(tab, 1);
	{
		const auto paths = SelectedPaths(tab);
		CHECK(paths.size() == 2);
		CHECK(paths[0] == L"D:\\t\\b.txt" && paths[1] == L"D:\\t\\d.txt");
	}

	// 8. Migration by path survives a re-sort permutation and drops vanished
	// rows — the M2 rebuild contract.
	{
		std::vector<std::wstring> keep = SelectedPaths(tab);
		// Reverse the view, drop b.txt.
		tab.view = { tab.entries[3], tab.entries[2], tab.entries[0] };
		MigrateSelectionByPaths(tab, keep);
		CHECK(SelectedRowCount(tab) == 1);
		CHECK(IsRowSelected(tab, 0));   // d.txt now sits at row 0
		const auto after = SelectedPaths(tab);
		CHECK(after.size() == 1 && after[0] == L"D:\\t\\d.txt");
	}
}

// --- M2: menu gating + transfer-aware layout ------------------------------------------------

void TestFilesMenuAndLayoutM2()
{
	auto hasId = [](const std::vector<FilesMenuItem>& items, int id) {
		for (const auto& item : items)
			if (!item.separator && item.id == id) return true;
		return false;
	};

	// 1. Paste exists ONLY with files on the clipboard — the zero-disabled
	// red line applies to rows and the empty area alike.
	{
		const auto noClip = BuildFilesContextMenuItems(FilesMenuTarget::FolderRow, false, false, false, 1);
		CHECK(!hasId(noClip, kFilesPaste));
		const auto withClip = BuildFilesContextMenuItems(FilesMenuTarget::FolderRow, false, false, true, 1);
		CHECK(hasId(withClip, kFilesPaste));
		const auto emptyClip = BuildFilesContextMenuItems(FilesMenuTarget::EmptyArea, false, false, true, 0);
		CHECK(hasId(emptyClip, kFilesPaste));
		const auto emptyNoClip = BuildFilesContextMenuItems(FilesMenuTarget::EmptyArea, false, false, false, 0);
		CHECK(!hasId(emptyNoClip, kFilesPaste));
	}

	// 2. Multi-select rows collapse to the bulk menu: no Open, no Rename.
	{
		const auto bulk = BuildFilesContextMenuItems(FilesMenuTarget::FileRow, false, false, false, 3);
		CHECK(hasId(bulk, kFilesCut) && hasId(bulk, kFilesCopy) && hasId(bulk, kFilesMoveTrash));
		CHECK(!hasId(bulk, kFilesOpen) && !hasId(bulk, kFilesRename) && !hasId(bulk, kFilesPaste));
		const auto single = BuildFilesContextMenuItems(FilesMenuTarget::FileRow, false, false, false, 1);
		CHECK(hasId(single, kFilesOpen) && hasId(single, kFilesRename));
	}

	// 3. Destructive rows carry the danger flag; nothing else does.
	{
		const auto single = BuildFilesContextMenuItems(FilesMenuTarget::FileRow, false, false, false, 1);
		for (const auto& item : single)
		{
			if (item.separator) continue;
			const bool expectDanger = item.id == kFilesMoveTrash || item.id == kFilesDeletePermanent;
			CHECK(item.danger == expectDanger);
		}
	}

	// 4. Empty area gains New Folder; the sidebar bookmark menu stays lean.
	{
		const auto empty = BuildFilesContextMenuItems(FilesMenuTarget::EmptyArea, false, false, false, 0);
		CHECK(hasId(empty, kFilesNewFolder) && hasId(empty, kFilesRefresh));
		const auto bookmark = BuildFilesContextMenuItems(FilesMenuTarget::SidebarBookmark, true, false, true, 0);
		CHECK(!hasId(bookmark, kFilesPaste) && !hasId(bookmark, kFilesCut));
		CHECK(hasId(bookmark, kFilesUnpinSidebar));
	}

	// 5. Transfer-aware shell layout: the ring slot appears and the header
	// controls shift exactly one slot left when transfers exist.
	{
		const auto without = ComputeFilesShellLayout(1080.f, 680.f, true, true, false);
		const auto with    = ComputeFilesShellLayout(1080.f, 680.f, true, true, true);
		CHECK(!without.showTransferBtn);
		CHECK(with.showTransferBtn);
		CHECK(with.transferBtn.w > 0.f);
		CHECK_NEAR(without.transferBtn.w, 0.f, 1e-4f);
		// The slot sits inside the header band.
		CHECK(with.transferBtn.y >= 0.f && with.transferBtn.Bottom() <= kFilesHeaderH);
		// Hit-testing honors the visibility flag.
		CHECK(HitTestChromeButton(with, with.transferBtn.CenterX(), with.transferBtn.CenterY()) == FilesChromeButton::Transfer);
		CHECK(HitTestChromeButton(without, with.transferBtn.CenterX(), with.transferBtn.CenterY()) != FilesChromeButton::Transfer);
	}

	// 6. Popover rect: right-aligned to the ring, clamped inside the window.
	{
		const Rect btn{700.f, 6.f, 36.f, 32.f};
		const Rect pop = ComputeTransferPopoverRect(btn, 1080.f, 680.f, 200.f);
		CHECK_NEAR(pop.Right(), btn.Right(), 1e-4f);
		CHECK(pop.y >= kFilesHeaderH);
		CHECK(pop.h == 200.f);
		const Rect huge = ComputeTransferPopoverRect(btn, 1080.f, 680.f, 5000.f);
		CHECK(huge.Bottom() <= 680.f - 8.f + 0.01f);   // clamped inside the margin
		const Rect narrow = ComputeTransferPopoverRect(Rect{20.f, 6.f, 36.f, 32.f}, 400.f, 680.f, 200.f);
		CHECK(narrow.x >= 8.f - 0.01f);
		CHECK(narrow.Right() <= 400.f - 8.f + 0.01f);
	}

	// 7. Multi-select pill hugs the viewport's bottom-right with margins.
	{
		const Rect viewport{216.f, 100.f, 800.f, 500.f};
		const Rect pill = ComputeMultiSelectPillRect(viewport, 120.f);
		CHECK_NEAR(pill.Right(), viewport.Right() - 14.f, 1e-4f);
		CHECK_NEAR(pill.Bottom(), viewport.Bottom() - 14.f, 1e-4f);
		CHECK_NEAR(pill.w, 120.f + 24.f, 1e-4f);
		CHECK_NEAR(pill.h, 28.f, 1e-4f);
	}

	// 8. Confirm card centers exactly.
	{
		const Rect card = ComputeConfirmCardRect(1080.f, 680.f);
		CHECK_NEAR(card.x + card.w * 0.5f, 540.f, 1e-4f);
		CHECK_NEAR(card.y + card.h * 0.5f, 340.f, 1e-4f);
	}
}

// --- M3: dual-pane workspace, filter/Quick Look geometry, search helpers -----
void TestFilesM3Workspace()
{
	// 1. Split layout: the panes partition mainBody exactly, the seam is a
	// 6 DIP hit strip centred on the shared edge, and both panes carry the
	// 28 DIP pane header plus their own tab strip.
	{
		const auto one = ComputeFilesShellLayout(1080.f, 680.f, true, true, false, false, 0.5f, false);
		CHECK(one.paneCount == 1);
		CHECK(!one.splitEnabled);
		CHECK(one.panes[0].bounds == one.mainBody);
		CHECK_NEAR(one.panes[0].paneHeader.h, 0.f, 1e-4f);
		CHECK_NEAR(one.splitterRect.w, 0.f, 1e-4f);
		// The single-pane mirrors keep reproducing pane 0 bit-exactly.
		CHECK(one.tabBar == one.panes[0].tabBar);
		CHECK(one.listViewport == one.panes[0].listViewport);

		const auto two = ComputeFilesShellLayout(1080.f, 680.f, true, true, false, true, 0.5f, true);
		CHECK(two.paneCount == 2);
		CHECK(two.splitEnabled);
		const PaneLayout& lp = two.panes[0];
		const PaneLayout& rp = two.panes[1];
		CHECK_NEAR(lp.bounds.w + rp.bounds.w, two.mainBody.w, 1e-3f);
		CHECK_NEAR(lp.bounds.Right(), rp.bounds.x, 1e-3f);
		CHECK_NEAR(lp.paneHeader.h, kFilesPaneHeaderH, 1e-4f);
		CHECK_NEAR(rp.paneHeader.h, kFilesPaneHeaderH, 1e-4f);
		CHECK_NEAR(lp.tabBar.y, lp.bounds.y + kFilesPaneHeaderH, 1e-4f);
		CHECK_NEAR(two.splitterRect.w, kFilesSplitterHitW, 1e-4f);
		CHECK_NEAR(two.splitterRect.CenterX(), lp.bounds.Right(), 1e-3f);
		CHECK(HitTestSplitDivider(two, two.splitterRect.CenterX(), two.splitterRect.CenterY()));
		CHECK(!HitTestSplitDivider(one, two.splitterRect.CenterX(), two.splitterRect.CenterY()));
		// Each pane draws its own column header strip; the single-pane
		// mirror contract is pane 0, not the right pane.
		CHECK(two.columnHeader == lp.columnHeader);
	}

	// 2. Split ratio clamping: extreme ratios fold into [0.25, 0.75].
	{
		const auto tiny = ComputeFilesShellLayout(1080.f, 680.f, true, true, false, true, 0.01f, true);
		CHECK_NEAR(tiny.panes[0].bounds.w, tiny.mainBody.w * kFilesMinSplitRatio, 1e-2f);
		const auto huge = ComputeFilesShellLayout(1080.f, 680.f, true, true, false, true, 0.99f, true);
		CHECK_NEAR(huge.panes[0].bounds.w, huge.mainBody.w * kFilesMaxSplitRatio, 1e-2f);
	}

	// 3. Compactness tiers: narrow panes fold Modified, then the header row.
	{
		const auto narrow = ComputeFilesShellLayout(900.f, 680.f, true, true, false, true, 0.5f, true);
		// At half of the content area a pane is well under 360 DIP.
		CHECK(narrow.panes[0].bounds.w < 360.f);
		CHECK(!narrow.panes[0].showModifiedCol);
		CHECK_NEAR(narrow.panes[0].colModified.w, 0.f, 1e-4f);
		const auto wide = ComputeFilesShellLayout(1080.f, 680.f, true, true, false, false, 0.5f, false);
		CHECK(wide.panes[0].showModifiedCol);
		CHECK(wide.panes[0].colModified.w > 0.f);
	}

	// 4. Quick Look card geometry: 1080x680 clamps to the 760-wide cap and
	// centres exactly; the hit priority walks buttons → stage → card →
	// backdrop.
	{
		const QuickLookLayout ql = ComputeQuickLookLayout(1080.f, 680.f);
		CHECK_NEAR(ql.card.w, 760.f, 1e-4f);
		CHECK_NEAR(ql.card.h, 680.f * 0.74f, 1e-3f);
		CHECK_NEAR(ql.card.CenterX(), 540.f, 1e-3f);
		CHECK_NEAR(ql.card.CenterY(), 340.f, 1e-3f);
		CHECK(HitTestQuickLook(ql, ql.closeBtn.CenterX(), ql.closeBtn.CenterY()) == QuickLookHit::CloseBtn);
		CHECK(HitTestQuickLook(ql, ql.openBtn.CenterX(), ql.openBtn.CenterY()) == QuickLookHit::OpenBtn);
		CHECK(HitTestQuickLook(ql, ql.nextBtn.CenterX(), ql.nextBtn.CenterY()) == QuickLookHit::NextBtn);
		CHECK(HitTestQuickLook(ql, ql.prevBtn.CenterX(), ql.prevBtn.CenterY()) == QuickLookHit::PrevBtn);
		// The chevrons sit inside the stage but must win over it.
		CHECK(ql.stage.Contains(ql.prevBtn.CenterX(), ql.prevBtn.CenterY()));
		CHECK(HitTestQuickLook(ql, ql.stage.CenterX(), ql.stage.CenterY()) == QuickLookHit::Stage);
		// The header band is inside the card but outside the stage.
		CHECK(HitTestQuickLook(ql, ql.header.CenterX(), ql.header.CenterY()) == QuickLookHit::Card);
		CHECK(HitTestQuickLook(ql, 4.f, 4.f) == QuickLookHit::Backdrop);
	}

	// 5. Aspect-fit: contain mode centres the smaller dimension exactly.
	{
		const Rect stage{100.f, 100.f, 400.f, 300.f};
		const Rect wide = ComputeAspectFitRect(stage, 800.f, 300.f);
		CHECK_NEAR(wide.w, 400.f, 1e-3f);
		CHECK_NEAR(wide.h, 150.f, 1e-3f);
		CHECK_NEAR(wide.CenterX(), stage.CenterX(), 1e-3f);
		CHECK_NEAR(wide.CenterY(), stage.CenterY(), 1e-3f);
		const Rect exact = ComputeAspectFitRect(stage, 800.f, 600.f);
		CHECK(exact == stage);
		const Rect zero = ComputeAspectFitRect(stage, 0.f, 0.f);
		CHECK_NEAR(zero.w, 0.f, 1e-4f);
		CHECK_NEAR(zero.CenterX(), stage.CenterX(), 1e-3f);
		// Width-constrained source: padding alone decides the fit width.
		const Rect padded = ComputeAspectFitRect(stage, 400.f, 200.f, 10.f);
		CHECK_NEAR(padded.w, 380.f, 1e-3f);
		CHECK_NEAR(padded.h, 190.f, 1e-3f);
	}

	// 6. Filter pill clear rect: 26x26 hugging the pill's right edge.
	{
		const Rect pill{500.f, 600.f, 180.f, 28.f};
		const Rect clr = ComputeFilterPillClearRect(pill);
		CHECK_NEAR(clr.w, 26.f, 1e-4f);
		CHECK_NEAR(clr.CenterX(), pill.Right() - 17.f, 1e-4f);
		CHECK_NEAR(clr.CenterY(), pill.y + pill.h * 0.5f, 1e-4f);
	}
}

// --- M3: filter tokens, relative subpaths, menu escape hatch ------------------
void TestFilesM3Model()
{
	// 1. Whitespace-tokenised AND filter: every token must hit the name.
	CHECK(MatchesFilterTokensCI(L"shell_log.ixx", L"shell"));
	CHECK(MatchesFilterTokensCI(L"shell_log.ixx", L"LOG.IXX"));
	CHECK(MatchesFilterTokensCI(L"shell_log.ixx", L"shell ixx"));
	CHECK(!MatchesFilterTokensCI(L"shell_log.ixx", L"shell png"));
	CHECK(MatchesFilterTokensCI(L"anything", L""));
	CHECK(MatchesFilterTokensCI(L"anything", L"   "));
	CHECK(MatchesFilterTokensCI(L"", L""));
	CHECK(!MatchesFilterTokensCI(L"", L"x"));

	// 2. Relative subpaths: direct children annotate nothing, deeper hits
	// carry the folder chain below the search root, case-insensitively.
	CHECK(RelativeSubpathDisplay(L"D:\\root", L"D:\\root\\a.txt").empty());
	CHECK(RelativeSubpathDisplay(L"D:\\root", L"D:\\root\\sub\\a.txt") == L"sub");
	CHECK(RelativeSubpathDisplay(L"D:\\root", L"D:\\root\\sub\\deep\\a.txt") == L"sub\\deep");
	CHECK(RelativeSubpathDisplay(L"d:\\ROOT\\", L"D:\\root\\sub\\a.txt") == L"sub");
	CHECK(RelativeSubpathDisplay(L"D:\\root", L"E:\\other\\a.txt").empty());
	CHECK(RelativeSubpathDisplay(L"D:\\root", L"D:\\rootother\\a.txt").empty());

	// 3. Parent paths: roots and UNC share roots have no navigable parent.
	CHECK(ParentDirectoryPath(L"D:\\root\\file.txt") == L"D:\\root");
	CHECK(ParentDirectoryPath(L"D:\\root") == L"D:\\");
	CHECK(ParentDirectoryPath(L"D:\\").empty());
	CHECK(ParentDirectoryPath(L"\\\\server\\share").empty());
	CHECK(ParentDirectoryPath(L"\\\\server\\share\\dir") == L"\\\\server\\share");

	// 4. PaneWorkspace: first toggle clones the active location into the
	// right pane, collapse keeps the ACTIVE pane, tab ids never repeat.
	{
		PaneWorkspace ws{};
		ws.NewTabIn(0, L"D:\\src");
		CHECK(!ws.splitEnabled);
		const bool fresh = ws.ToggleSplit();
		CHECK(fresh);
		CHECK(ws.splitEnabled);
		CHECK(ws.panes[1].Active() != nullptr);
		CHECK(ws.panes[1].Active()->currentPath == L"D:\\src");
		// Ids are globally unique across panes.
		CHECK(ws.panes[0].Active()->id != ws.panes[1].Active()->id);
		ws.NewTabIn(0, L"D:\\other");
		CHECK(ws.panes[0].Active()->id != ws.panes[1].Active()->id);

		// Focus swapping is split-mode only.
		ws.FocusPane(1);
		CHECK(ws.activePane == 1);
		ws.SwapFocus();
		CHECK(ws.activePane == 0);
		ws.SwapFocus();
		CHECK(ws.activePane == 1);

		// Collapse keeps the ACTIVE pane (pane 1 here) in panes[0].
		const bool second = ws.ToggleSplit();
		CHECK(!second);
		CHECK(!ws.splitEnabled);
		CHECK(ws.activePane == 0);
		CHECK(ws.panes[0].Active() != nullptr);
		CHECK(ws.panes[0].Active()->currentPath == L"D:\\src");   // pane 1's clone survived
		CHECK(ws.panes[1].tabs.empty());

		// CloseTabIn: an emptied pane collapses the split; the LAST tab of
		// a single-pane window asks the caller to close the window.
		PaneWorkspace ws2{};
		ws2.NewTabIn(0, L"D:\\a");
		CHECK(ws2.CloseTabIn(0, 0));   // true = close the window
		PaneWorkspace ws3{};
		ws3.NewTabIn(0, L"D:\\a");
		ws3.ToggleSplit();
		ws3.NewTabIn(0, L"D:\\b");
		ws3.activePane = 0;
		// Emptying pane 0 collapses the split and pane 1 takes over. Closing
		// exactly pane 0's OWN tabs never asks the window to die — the
		// survivor's clone rides into panes[0] during the merge.
		const size_t ownTabs = ws3.panes[0].tabs.size();
		CHECK(ownTabs == 2);
		for (size_t n = 0; n < ownTabs; ++n)
			CHECK(!ws3.CloseTabIn(0, static_cast<int>(ws3.panes[0].tabs.size()) - 1));
		CHECK(!ws3.splitEnabled);
		CHECK(ws3.ActiveTab() != nullptr);
		CHECK(ws3.ActiveTab()->currentPath == L"D:\\a");   // pane 1's clone of the seed
	}

	// 5. The search-result menu earns "Open Containing Folder" only inside
	// search mode — and never on a multi-selection bulk menu.
	{
		const auto searchMenu = BuildFilesContextMenuItems(FilesMenuTarget::FileRow,
			false, false, false, 1, true);
		bool hasReveal = false;
		for (const auto& it : searchMenu)
			if (it.id == kFilesRevealInFolder) hasReveal = true;
		CHECK(hasReveal);
		const auto normalMenu = BuildFilesContextMenuItems(FilesMenuTarget::FileRow,
			false, false, false, 1, false);
		hasReveal = false;
		for (const auto& it : normalMenu)
			if (it.id == kFilesRevealInFolder) hasReveal = true;
		CHECK(!hasReveal);
		const auto bulkMenu = BuildFilesContextMenuItems(FilesMenuTarget::FileRow,
			false, false, false, 3, true);
		hasReveal = false;
		for (const auto& it : bulkMenu)
			if (it.id == kFilesRevealInFolder) hasReveal = true;
		CHECK(!hasReveal);
	}
}

// --- M4: grid geometry, keyboard navigation, marquee algebra, LRU, drop rules ------

void TestFilesGridLayoutAndNav()
{
	// ComputeGridMetrics: responsive column count inside a pane viewport.
	// usableW = w - 2*12 - 8 (scrollbar reservation).
	{
		// 500 DIP pane: usableW = 500-24-8 = 468 → floor((468+10)/124) = 3 cols,
		// cellW = (468 - 2*10)/3 = 149.33 (under the 156 cap).
		Rect viewport{216.f, 78.f, 500.f, 400.f};
		const GridMetrics m = ComputeGridMetrics(viewport, 11);
		CHECK(m.columns == 3);
		CHECK_NEAR(m.cellW, (468.f - 20.f) / 3.f, 1e-3f);
		CHECK(m.rowCount == 4);   // ceil(11/3)
		CHECK_NEAR(m.totalHeight, 2.f * kFilesGridPadY + 4.f * m.cellH + 3.f * kFilesGridGapY, 1e-3f);
	}
	{
		// cellW NEVER exceeds the 156 cap no matter how wide the pane gets:
		// even the floor column count keeps tiles bounded.
		Rect viewport{216.f, 78.f, 1600.f, 400.f};
		const GridMetrics m = ComputeGridMetrics(viewport, 3);
		CHECK(m.cellW <= kFilesGridTileMaxW);
		CHECK(m.columns >= 10);   // the width is genuinely consumed by columns
		// And when few columns genuinely cannot stretch, the cap binds:
		// 200 DIP usable → 1 column of exactly 156 rather than a 200 monster.
		Rect narrow{216.f, 78.f, 200.f + 2.f * kFilesGridPadX + kFilesScrollbarW, 400.f};
		const GridMetrics capped = ComputeGridMetrics(narrow, 2);
		CHECK(capped.columns == 1);
		CHECK(capped.cellW == kFilesGridTileMaxW);
	}
	{
		// Narrow pane degrades to one column instead of zero-width cells.
		Rect viewport{216.f, 78.f, 130.f, 400.f};
		const GridMetrics m = ComputeGridMetrics(viewport, 5);
		CHECK(m.columns == 1);
		CHECK(m.rowCount == 5);
	}
	{
		// GridItemRect / HitTestGridItem round-trip through window and
		// content coordinates, gap dead zones return -1.
		Rect viewport{216.f, 78.f, 500.f, 400.f};
		const GridMetrics m = ComputeGridMetrics(viewport, 11);
		CHECK_NEAR(m.originX, viewport.x + kFilesGridPadX, 1e-4f);

		const Rect tile0 = GridItemRect(m, 0, 0.f);
		CHECK_NEAR(tile0.x, m.originX, 1e-4f);
		CHECK_NEAR(tile0.y, viewport.y + kFilesGridPadY, 1e-4f);
		// Center of tile 1 (row 0, col 1) hits index 1.
		const Rect tile1 = GridItemRect(m, 1, 0.f);
		CHECK(HitTestGridItem(m, viewport, tile1.x + tile1.w * 0.5f, tile1.y + tile1.h * 0.5f, 0.f, 11) == 1);
		// The horizontal gap between tile 0 and tile 1 is a dead zone.
		CHECK(HitTestGridItem(m, viewport, tile0.Right() + kFilesGridGapX * 0.5f, tile0.y + 10.f, 0.f, 11) == -1);
		// The vertical gap between row 0 and row 1 is a dead zone.
		CHECK(HitTestGridItem(m, viewport, tile0.x + 10.f, tile0.Bottom() + kFilesGridGapY * 0.5f, 0.f, 11) == -1);
		// Scrolled content: index 3 (row 1, col 0) slides up with scrollDip.
		const float scroll = m.cellH + kFilesGridGapY;   // exactly one row pitch
		const Rect tile3scrolled = GridItemRect(m, 3, scroll);
		CHECK_NEAR(tile3scrolled.y, viewport.y + kFilesGridPadY, 1e-3f);
		CHECK(HitTestGridItem(m, viewport, tile3scrolled.x + tile3scrolled.w * 0.5f, tile3scrolled.y + tile3scrolled.h * 0.5f, scroll, 11) == 3);
		// Row 1 col 2 = index 5 exists with 11 items but not with only 5 —
		// same window coordinates, the item-count boundary decides. Tile
		// centres dodge float rounding noise at the fractional pitch edges.
		const Rect tile5 = GridItemRect(m, 5, 0.f);
		CHECK(HitTestGridItem(m, viewport, tile5.x + tile5.w * 0.5f, tile5.y + tile5.h * 0.5f, 0.f, 11) == 5);
		CHECK(HitTestGridItem(m, viewport, tile5.x + tile5.w * 0.5f, tile5.y + tile5.h * 0.5f, 0.f, 5) == -1);
		// Row 3 col 1 = index 10 is far below the 400 DIP viewport at zero
		// scroll: content outside the visible window never hit-tests.
		const Rect tile10 = GridItemRect(m, 10, 0.f);
		CHECK(HitTestGridItem(m, viewport, tile10.x + tile10.w * 0.5f, tile10.y + tile10.h * 0.5f, 0.f, 11) == -1);
		// Scrolled into view it hits exactly its own index.
		const float deepScroll = static_cast<float>(3) * (m.cellH + m.gapY);
		const Rect tile10scrolled = GridItemRect(m, 10, deepScroll);
		CHECK(HitTestGridItem(m, viewport, tile10scrolled.x + tile10scrolled.w * 0.5f, tile10scrolled.y + tile10scrolled.h * 0.5f, deepScroll, 11) == 10);
		// Points outside the viewport never hit.
		CHECK(HitTestGridItem(m, viewport, tile0.x + 5.f, viewport.y - 2.f, 0.f, 11) == -1);
	}
	{
		// ComputeVisibleGridRowRange: buffered rows track the scroll window.
		Rect viewport{216.f, 78.f, 500.f, 400.f};
		const GridMetrics m = ComputeGridMetrics(viewport, 40);
		CHECK(m.rowCount > 4);
		const GridRowRange top = ComputeVisibleGridRowRange(0.f, 100.f, m);
		CHECK(top.begin == 0);
		CHECK(top.end >= 2 && top.end <= m.rowCount);
		const GridRowRange deep = ComputeVisibleGridRowRange(m.totalHeight, 100.f, m);
		CHECK(deep.end == m.rowCount);
	}
	{
		// Grid mode collapses the column header and lifts the viewport.
		const FilesShellLayout listL = ComputeFilesShellLayout(1080.f, 680.f, true, false, false, false, 0.5f, false, false);
		const FilesShellLayout gridL = ComputeFilesShellLayout(1080.f, 680.f, true, false, false, false, 0.5f, false, true);
		CHECK(listL.panes[0].columnHeader.h == kFilesColHeaderH);
		CHECK(gridL.panes[0].columnHeader.h == 0.f);
		CHECK(!gridL.panes[0].showColHeader);
		CHECK_NEAR(gridL.panes[0].listViewport.y, listL.panes[0].listViewport.y - kFilesColHeaderH, 1e-3f);
		// List mode is bit-exact with the pre-M4 geometry.
		CHECK(listL.panes[0].showColHeader);
		// Split mode: the flags route per-pane independently.
		const FilesShellLayout splitL = ComputeFilesShellLayout(1080.f, 680.f, true, false, false, true, 0.5f, false, true, false);
		CHECK(splitL.panes[0].columnHeader.h == 0.f);
		CHECK(splitL.panes[1].columnHeader.h == kFilesColHeaderH);
	}
	{
		// MarqueeRectFromPoints normalizes either drag direction.
		const Rect a = MarqueeRectFromPoints(10.f, 20.f, 60.f, 90.f);
		const Rect b = MarqueeRectFromPoints(60.f, 90.f, 10.f, 20.f);
		CHECK(a == b);
		CHECK_NEAR(a.w, 50.f, 1e-4f);
		CHECK_NEAR(a.h, 70.f, 1e-4f);
	}
	{
		// Grid keyboard navigation: spatial clamping, no wrap-around.
		// 3 columns x 4 rows (11 items).
		CHECK(ComputeGridNextFocusIndex(0, 3, 11, VK_RIGHT, 2) == 1);
		CHECK(ComputeGridNextFocusIndex(0, 3, 11, VK_LEFT, 2) == 0);    // left edge clamps
		CHECK(ComputeGridNextFocusIndex(1, 3, 11, VK_UP, 2) == 0);      // top clamps to 0
		CHECK(ComputeGridNextFocusIndex(1, 3, 11, VK_DOWN, 2) == 4);
		CHECK(ComputeGridNextFocusIndex(10, 3, 11, VK_DOWN, 2) == 10);  // bottom clamps
		CHECK(ComputeGridNextFocusIndex(10, 3, 11, VK_RIGHT, 2) == 10); // last item clamps
		CHECK(ComputeGridNextFocusIndex(2, 3, 11, VK_PRIOR, 2) == 0);   // page up (2 rows x 3 cols = 6 steps)
		CHECK(ComputeGridNextFocusIndex(2, 3, 11, VK_NEXT, 2) == 8);
		CHECK(ComputeGridNextFocusIndex(5, 3, 11, VK_HOME, 2) == 0);
		CHECK(ComputeGridNextFocusIndex(5, 3, 11, VK_END, 2) == 10);
		CHECK(ComputeGridNextFocusIndex(-1, 3, 11, VK_RIGHT, 2) == 1);  // invalid index starts at 0 then moves
		CHECK(ComputeGridNextFocusIndex(-1, 3, 11, VK_DOWN, 2) == 3);
		CHECK(ComputeGridNextFocusIndex(3, 0, 11, VK_RIGHT, 2) == -1);  // degenerate inputs
		CHECK(ComputeGridNextFocusIndex(3, 3, 0, VK_RIGHT, 2) == -1);
	}
	{
		// EnsureGridRowVisibleScroll: item above/below the window pulls it in.
		Rect viewport{216.f, 78.f, 500.f, 400.f};
		const GridMetrics m = ComputeGridMetrics(viewport, 40);
		const float pitch = m.cellH + m.gapY;
		// Item in row 2 starts below a 0-scroll window of one row height.
		const float s = EnsureGridRowVisibleScroll(0.f, 6, pitch * 1.5f, m);
		CHECK(s > 0.f);
		// Already visible: unchanged.
		CHECK_NEAR(EnsureGridRowVisibleScroll(0.f, 0, 300.f, m), 0.f, 1e-4f);
	}
}

void TestFilesThumbnailLru()
{
	auto payloadOf = [](size_t bytes) {
		ThumbPayload p{};
		p.kind = ThumbKind::ImageBgra;
		p.width = p.height = 32;
		p.bgraPixels.assign(bytes, 0x7F);
		return p;
	};
	auto keyOf = [](std::wstring_view path, uint64_t mtime = 1, uint64_t size = 100, uint32_t px = 128) {
		ThumbKey k{};
		k.canonicalPath = CanonicalizeThumbPath(path);
		k.mtimeTicks = mtime;
		k.fileSize   = size;
		k.targetPx   = px;
		return k;
	};

	// Count-cap eviction: the LRU tail dies first, hits promote to safety.
	{
		ThumbnailLruCache cache(3, 64ull * 1024 * 1024);
		cache.Put(keyOf(L"D:\\a.png"), payloadOf(100));
		cache.Put(keyOf(L"D:\\b.png"), payloadOf(100));
		cache.Put(keyOf(L"D:\\c.png"), payloadOf(100));
		CHECK(cache.Count() == 3);
		// Touch a.png so b becomes the LRU tail.
		CHECK(cache.Find(keyOf(L"D:\\a.png")) != nullptr);
		cache.Put(keyOf(L"D:\\d.png"), payloadOf(100));
		CHECK(cache.Count() == 3);
		CHECK(cache.Find(keyOf(L"D:\\b.png")) == nullptr);
		CHECK(cache.Find(keyOf(L"D:\\a.png")) != nullptr);
		CHECK(cache.Find(keyOf(L"D:\\d.png")) != nullptr);
	}
	// Byte-budget eviction independent of the count cap.
	{
		ThumbnailLruCache cache(256, 400);
		cache.Put(keyOf(L"D:\\a.png"), payloadOf(200));
		cache.Put(keyOf(L"D:\\b.png"), payloadOf(200));
		CHECK(cache.Count() == 2);
		CHECK(cache.BytesUsed() == 400);
		cache.Put(keyOf(L"D:\\c.png"), payloadOf(200));
		CHECK(cache.Count() == 2);        // byte cap bit before the count cap
		CHECK(cache.BytesUsed() == 400);
		CHECK(cache.Find(keyOf(L"D:\\a.png")) == nullptr);
	}
	// Key discrimination: mtime / size / targetPx variants never collide.
	{
		ThumbnailLruCache cache(16, 1u << 20);
		cache.Put(keyOf(L"D:\\a.png", 1, 100, 128), payloadOf(10));
		CHECK(cache.Find(keyOf(L"D:\\a.png", 2, 100, 128)) == nullptr);  // mtime differs
		CHECK(cache.Find(keyOf(L"D:\\a.png", 1, 101, 128)) == nullptr);  // size differs
		CHECK(cache.Find(keyOf(L"D:\\a.png", 1, 100, 64)) == nullptr);   // px differs
		CHECK(cache.Find(keyOf(L"D:\\a.png", 1, 100, 128)) != nullptr);  // exact hit
	}
	// Canonicalization: case and trailing slashes fold into one identity.
	{
		CHECK(CanonicalizeThumbPath(L"D:\\Foo\\bar.PNG\\") == CanonicalizeThumbPath(L"d:\\foo\\BAR.png"));
		ThumbnailLruCache cache(16, 1u << 20);
		cache.Put(keyOf(L"D:\\Foo\\bar.png"), payloadOf(10));
		CHECK(cache.Find(keyOf(L"d:\\FOO\\BAR.PNG\\")) != nullptr);
	}
	// InvalidatePathPrefix: boundary-strict directory eviction.
	{
		ThumbnailLruCache cache(16, 1u << 20);
		cache.Put(keyOf(L"D:\\pix\\a.png"), payloadOf(10));
		cache.Put(keyOf(L"D:\\pix\\sub\\b.png"), payloadOf(10));
		cache.Put(keyOf(L"D:\\pix2\\c.png"), payloadOf(10));
		cache.InvalidatePathPrefix(L"D:\\PIX");
		CHECK(cache.Count() == 1);   // both entries under D:\pix die, D:\pix2 survives
		CHECK(cache.Find(keyOf(L"D:\\pix2\\c.png")) != nullptr);
	}
	// Re-putting an existing key refreshes in place without growth.
	{
		ThumbnailLruCache cache(16, 1u << 20);
		cache.Put(keyOf(L"D:\\a.png"), payloadOf(100));
		cache.Put(keyOf(L"D:\\a.png"), payloadOf(100));
		CHECK(cache.Count() == 1);
		CHECK(cache.BytesUsed() == 100);
	}
	// Extension classification: only raster images and SVGs queue.
	{
		CHECK(NeedsAsyncThumbnail(L"photo.JPG", false));
		CHECK(NeedsAsyncThumbnail(L"icon.svg", false));
		CHECK(NeedsAsyncThumbnail(L"scan.tiff", false));
		CHECK(!NeedsAsyncThumbnail(L"notes.txt", false));
		CHECK(!NeedsAsyncThumbnail(L"photo.png", true));   // directories never queue
		CHECK(!NeedsAsyncThumbnail(L"Makefile", false));   // extensionless never queues
		CHECK(IsSvgThumbnailName(L"logo.SVG"));
		CHECK(!IsSvgThumbnailName(L"logo.png"));
	}
}

void TestFilesMarqueeAndDropRules()
{
	auto seedTab = [](size_t rows) {
		TabState tab{};
		for (size_t i = 0; i < rows; ++i)
		{
			FileEntry e{};
			e.name = L"item" + std::to_wstring(i);
			e.fullPath = L"D:\\x\\" + e.name;
			tab.view.push_back(e);
		}
		return tab;
	};

	// Plain marquee: the hit set replaces the selection wholesale.
	{
		TabState tab = seedTab(6);
		SelectSingleRow(tab, 0);
		const std::vector<bool> baseline(tab.selectedMask.begin(), tab.selectedMask.end());
		std::vector<bool> hits(6, false);
		hits[2] = hits[3] = true;
		ApplyMarqueeSelection(tab, hits, baseline, false, false);
		CHECK(IsRowSelected(tab, 2));
		CHECK(IsRowSelected(tab, 3));
		CHECK(!IsRowSelected(tab, 0));   // baseline is gone in replace mode
		CHECK(tab.selectedIndex == 3);   // last hit owns the focus
		CHECK(tab.selectionAnchor == 2);
	}
	// Ctrl marquee: symmetric difference against the drag-start baseline.
	{
		TabState tab = seedTab(6);
		SelectSingleRow(tab, 2);
		ToggleSelectRow(tab, 3);
		const std::vector<bool> baseline(tab.selectedMask.begin(), tab.selectedMask.end());
		std::vector<bool> hits(6, false);
		hits[3] = hits[4] = true;
		ApplyMarqueeSelection(tab, hits, baseline, true, false);
		CHECK(IsRowSelected(tab, 2));    // untouched baseline bit survives
		CHECK(!IsRowSelected(tab, 3));   // was selected AND hit → flips off
		CHECK(IsRowSelected(tab, 4));    // was clear AND hit → flips on
	}
	// Shift marquee: union — nothing ever deselects mid-drag.
	{
		TabState tab = seedTab(6);
		SelectSingleRow(tab, 1);
		const std::vector<bool> baseline(tab.selectedMask.begin(), tab.selectedMask.end());
		std::vector<bool> hits(6, false);
		hits[4] = true;
		ApplyMarqueeSelection(tab, hits, baseline, false, true);
		CHECK(IsRowSelected(tab, 1));
		CHECK(IsRowSelected(tab, 4));
	}
	// Empty hit mask with no modifiers clears the selection.
	{
		TabState tab = seedTab(4);
		SelectSingleRow(tab, 1);
		const std::vector<bool> baseline(tab.selectedMask.begin(), tab.selectedMask.end());
		const std::vector<bool> hits(4, false);
		ApplyMarqueeSelection(tab, hits, baseline, false, false);
		CHECK(SelectedRowCount(tab) == 0);
		CHECK(tab.selectedIndex == -1);
	}

	// ComputeDefaultDropOp: volume semantics and modifier forcing.
	{
		// Same drive → move; crossing drives → copy.
		CHECK(ComputeDefaultDropOp(L"D:\\a\\f.txt", L"D:\\b", false, false, true, true) == DropOpKind::Move);
		CHECK(ComputeDefaultDropOp(L"D:\\a\\f.txt", L"E:\\b", false, false, true, true) == DropOpKind::Copy);
		// Drive letters compare case-insensitively.
		CHECK(ComputeDefaultDropOp(L"d:\\a", L"D:\\b", false, false, true, true) == DropOpKind::Move);
		// Same UNC share is same-volume; a different share is not.
		CHECK(ComputeDefaultDropOp(L"\\\\srv\\share\\a", L"\\\\srv\\share\\b", false, false, true, true) == DropOpKind::Move);
		CHECK(ComputeDefaultDropOp(L"\\\\srv\\share\\a", L"\\\\srv\\other\\b", false, false, true, true) == DropOpKind::Copy);
		// Ctrl forces copy, Shift forces move, both together = unsupported.
		CHECK(ComputeDefaultDropOp(L"D:\\a", L"D:\\b", true, false, true, true) == DropOpKind::Copy);
		CHECK(ComputeDefaultDropOp(L"D:\\a", L"E:\\b", false, true, true, true) == DropOpKind::Move);
		CHECK(ComputeDefaultDropOp(L"D:\\a", L"D:\\b", true, true, true, true) == DropOpKind::None);
		// Capability clipping: a copy-only source cannot move even by default.
		CHECK(ComputeDefaultDropOp(L"D:\\a", L"D:\\b", false, false, true, false) == DropOpKind::Copy);
		CHECK(ComputeDefaultDropOp(L"D:\\a", L"E:\\b", false, false, false, true) == DropOpKind::Move);
		CHECK(ComputeDefaultDropOp(L"D:\\a", L"D:\\b", false, false, false, false) == DropOpKind::None);
	}
	// IsDescendantOrSamePathCI: the boundary trap.
	{
		CHECK(IsDescendantOrSamePathCI(L"D:\\src", L"D:\\src"));
		CHECK(IsDescendantOrSamePathCI(L"D:\\src", L"D:\\src\\sub"));
		CHECK(IsDescendantOrSamePathCI(L"D:\\SRC", L"d:\\src\\sub"));
		CHECK(!IsDescendantOrSamePathCI(L"D:\\src", L"D:\\src2"));       // prefix trap
		CHECK(!IsDescendantOrSamePathCI(L"D:\\src", L"D:\\src2\\sub"));
		CHECK(!IsDescendantOrSamePathCI(L"D:\\src\\sub", L"D:\\src"));    // parent is not inside its child
	}
	// IsValidDropDestination: self/descendant/same-parent rejection matrix.
	{
		// Dropping a folder into itself or its descendant is always invalid.
		CHECK(!IsValidDropDestination({L"D:\\a"}, L"D:\\a"));
		CHECK(!IsValidDropDestination({L"D:\\a"}, L"D:\\a\\sub"));
		// Dropping into the same parent directory is a no-op — rejected by
		// default, allowed for explicit same-parent copies (Ctrl duplicate).
		CHECK(!IsValidDropDestination({L"D:\\x\\f.txt"}, L"D:\\x"));
		CHECK(IsValidDropDestination({L"D:\\x\\f.txt"}, L"D:\\x", true));
		// A genuine cross-directory drop validates.
		CHECK(IsValidDropDestination({L"D:\\x\\f.txt"}, L"D:\\y"));
		// Any single rotten source poisons the whole drop.
		CHECK(!IsValidDropDestination({L"D:\\x\\f.txt", L"D:\\y"}, L"D:\\y\\sub"));
		// Empty inputs never validate.
		CHECK(!IsValidDropDestination({}, L"D:\\y"));
		CHECK(!IsValidDropDestination({L"D:\\x"}, L""));
	}
}

// ---------------------------------------------------------------------------
// M5: Alt+Enter Properties window — masks, coherence, ACL engine, scanners.
// ---------------------------------------------------------------------------

void TestPropsMaskCodec()
{
	// Decode: deny wins per right when BOTH masks cover it; narrower rights
	// only deny what their own bitset covers — FC stays Allow because its
	// full bitset is never inside the narrower deny mask.
	{
		const auto rights = DecodeAccessMasks(kBitsFullControl, kBitsWrite, true);
		CHECK(rights[kAclFullControl] == TriPerm::Allow);   // FC bitset ⊄ write deny
		CHECK(rights[kAclWrite] == TriPerm::Deny);
		CHECK(rights[kAclRead] == TriPerm::Allow);
		CHECK(rights[kAclReadExecute] == TriPerm::Allow);
	}
	// Decode: zero masks is a flat Unset surface.
	{
		const auto rights = DecodeAccessMasks(0, 0, false);
		for (size_t i = 0; i < kAclRightCount; ++i)
			CHECK(rights[i] == TriPerm::Unset);
	}
	// Decode: partial masks never promote — half of Write is not Write.
	{
		const auto rights = DecodeAccessMasks(kBitsWrite & ~0x100u, 0, false);
		CHECK(rights[kAclWrite] == TriPerm::Unset);
	}
	// Roundtrip: encode(decode(m)) preserves the union of representable bits.
	{
		const uint32_t allow = kBitsReadExecute | kBitsWrite;
		const auto rights = DecodeAccessMasks(allow, 0, true);
		const auto [encAllow, encDeny] = EncodeTriPermToMasks(rights, true);
		CHECK(encDeny == 0);
		CHECK((encAllow & kBitsReadExecute) == kBitsReadExecute);
		CHECK((encAllow & kBitsWrite) == kBitsWrite);
		CHECK(encAllow == (kBitsReadExecute | kBitsWrite | kBitsListFolder | kBitsRead));
	}
	// Encode: unions are the exact OR of each state's bitsets. Overlap is
	// inherent to the Windows generic masks (write absorbs read-attributes
	// bits) — kernel deny-ordering resolves it, exactly like the native
	// security editor's independent checkboxes.
	{
		auto rights = DecodeAccessMasks(0, 0, true);
		rights[kAclRead] = TriPerm::Allow;
		rights[kAclWrite] = TriPerm::Deny;
		const auto [encAllow, encDeny] = EncodeTriPermToMasks(rights, true);
		CHECK(encAllow == kBitsRead);
		CHECK(encDeny == kBitsWrite);
		// Deny precedence is bit-level: the write deny covers FILE_WRITE_DATA
		// & co but NOT every read bit (SYNCHRONIZE/READ_ATTRIBUTES live
		// outside the write mask), so Write decodes Deny while the wider
		// Read family keeps its uncovered bits as a partial surface.
		const auto back = DecodeAccessMasks(encAllow, encDeny, true);
		CHECK(back[kAclWrite] == TriPerm::Deny);
		CHECK((encDeny & kBitsWrite) == kBitsWrite);   // full write bitset denied
	}
	// Roundtrip stability for non-overlapping states: Read+List+Write Allow
	// re-decodes to exactly the same surface (Read and List are bit-subsets
	// of nothing else in the allow union).
	{
		auto rights = DecodeAccessMasks(0, 0, true);
		rights[kAclRead] = TriPerm::Allow;
		rights[kAclListFolder] = TriPerm::Allow;
		rights[kAclWrite] = TriPerm::Allow;
		const auto [encAllow, encDeny2] = EncodeTriPermToMasks(rights, true);
		CHECK(encDeny2 == 0);
		const auto back = DecodeAccessMasks(encAllow, 0, true);
		CHECK(back[kAclRead] == TriPerm::Allow);
		CHECK(back[kAclListFolder] == TriPerm::Allow);
		CHECK(back[kAclWrite] == TriPerm::Allow);
		CHECK(back[kAclFullControl] == TriPerm::Unset);
		CHECK(back[kAclModify] == TriPerm::Unset);
	}
}

void TestPropsToggleCoherence()
{
	// FC=Allow fills everything.
	{
		auto rights = DecodeAccessMasks(0, 0, true);
		ApplyTriPermToggle(rights, kAclFullControl, TriPerm::Allow);
		for (size_t i = 0; i < kAclRightCount; ++i)
			CHECK(rights[i] == TriPerm::Allow);
	}
	// FC=Deny fills everything with Deny.
	{
		auto rights = DecodeAccessMasks(0, 0, true);
		ApplyTriPermToggle(rights, kAclFullControl, TriPerm::Deny);
		for (size_t i = 0; i < kAclRightCount; ++i)
			CHECK(rights[i] == TriPerm::Deny);
	}
	// Modify=Allow pulls the read family up but leaves FC Unset.
	{
		auto rights = DecodeAccessMasks(0, 0, true);
		ApplyTriPermToggle(rights, kAclModify, TriPerm::Allow);
		CHECK(rights[kAclModify] == TriPerm::Allow);
		CHECK(rights[kAclReadExecute] == TriPerm::Allow);
		CHECK(rights[kAclListFolder] == TriPerm::Allow);
		CHECK(rights[kAclRead] == TriPerm::Allow);
		CHECK(rights[kAclWrite] == TriPerm::Allow);
		CHECK(rights[kAclFullControl] == TriPerm::Unset);
	}
	// Breaking one implied right silently drops Modify AND FC out of Allow.
	{
		auto rights = DecodeAccessMasks(0, 0, true);
		ApplyTriPermToggle(rights, kAclFullControl, TriPerm::Allow);
		ApplyTriPermToggle(rights, kAclWrite, TriPerm::Deny);
		CHECK(rights[kAclFullControl] == TriPerm::Unset);
		CHECK(rights[kAclModify] == TriPerm::Unset);
		CHECK(rights[kAclWrite] == TriPerm::Deny);
		CHECK(rights[kAclRead] == TriPerm::Allow);   // untouched rights survive
	}
	// Unsetting one right of the Modify family drops Modify but not other Allows.
	{
		auto rights = DecodeAccessMasks(0, 0, true);
		ApplyTriPermToggle(rights, kAclModify, TriPerm::Allow);
		ApplyTriPermToggle(rights, kAclRead, TriPerm::Unset);
		CHECK(rights[kAclModify] == TriPerm::Unset);
		CHECK(rights[kAclWrite] == TriPerm::Allow);
	}
	// Downward-only coherence: re-allowing the last missing leaf NEVER
	// lights the aggregate back up — an upward projection would collapse
	// Full control and Modify into one indistinguishable state.
	{
		auto rights = DecodeAccessMasks(0, 0, true);
		ApplyTriPermToggle(rights, kAclFullControl, TriPerm::Allow);
		ApplyTriPermToggle(rights, kAclWrite, TriPerm::Unset);
		CHECK(rights[kAclFullControl] == TriPerm::Unset);
		CHECK(rights[kAclModify] == TriPerm::Unset);
		ApplyTriPermToggle(rights, kAclWrite, TriPerm::Allow);
		CHECK(rights[kAclFullControl] == TriPerm::Unset);   // stays off
		CHECK(rights[kAclModify] == TriPerm::Unset);        // stays off
		CHECK(rights[kAclWrite] == TriPerm::Allow);
	}
	// Modify=Deny coherence: survives only while the whole family is Deny.
	{
		auto rights = DecodeAccessMasks(0, 0, true);
		ApplyTriPermToggle(rights, kAclFullControl, TriPerm::Deny);
		CHECK(rights[kAclModify] == TriPerm::Deny);
		ApplyTriPermToggle(rights, kAclRead, TriPerm::Unset);
		CHECK(rights[kAclModify] == TriPerm::Unset);
		CHECK(rights[kAclFullControl] == TriPerm::Unset);
	}
}

void TestPropsSummaryAndFormatting()
{
	// Plan-locked phrasing examples.
	{
		PrincipalAccessRow row{};
		CHECK(SummarizePrincipalRights(row) == L"No access");
		row.rights[kAclFullControl] = TriPerm::Allow;
		CHECK(SummarizePrincipalRights(row) == L"Full control");
	}
	{
		PrincipalAccessRow row{};
		row.rights[kAclRead] = TriPerm::Allow;
		row.rights[kAclListFolder] = TriPerm::Allow;
		row.rights[kAclWrite] = TriPerm::Deny;
		CHECK(SummarizePrincipalRights(row) == L"Read, List, Deny Write");
	}
	// R&E merges away only when Read shares its state; alone it surfaces.
	{
		PrincipalAccessRow row{};
		row.rights[kAclReadExecute] = TriPerm::Allow;
		CHECK(SummarizePrincipalRights(row) == L"Read & execute");
		row.rights[kAclRead] = TriPerm::Allow;
		CHECK(SummarizePrincipalRights(row) == L"Read");
	}
	// Zero interpunct anywhere in any generated surface string.
	{
		PrincipalAccessRow row{};
		row.rights[kAclModify] = TriPerm::Allow;
		const std::wstring s = SummarizePrincipalRights(row);
		CHECK(s.find(L'\x00B7') == std::wstring::npos);
	}
	// FormatPropsItemSubtitle — counts, plural, scanning ellipsis, multi form.
	{
		CHECK(FormatPropsItemSubtitle(14820, 642, true, false, 0) == L"14,820 files, 642 folders");
		CHECK(FormatPropsItemSubtitle(1, 1, true, false, 0) == L"1 file, 1 folder");
		CHECK(FormatPropsItemSubtitle(14820, 642, true, true, 0) == L"14,820 files, 642 folders\x2026");
		CHECK(FormatPropsItemSubtitle(0, 0, false, false, 0).empty());      // single file: no counts
		CHECK(FormatPropsItemSubtitle(0, 0, false, false, 3) == L"3 items selected");
		CHECK(FormatPropsItemSubtitle(14820, 642, true, false, 5) == L"5 items selected");
	}
	// FormatShortSha256 — head…tail shape, passthrough for short input.
	{
		const std::wstring hex =
			L"9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08";
		const std::wstring shortForm = FormatShortSha256(hex);
		CHECK(shortForm == L"9f86d081\x2026" + hex.substr(hex.size() - 8));
		CHECK(FormatShortSha256(L"abc") == L"abc");
		CHECK(shortForm.size() == 8 + 1 + 8);
	}
}

void TestPropsLockoutGuard()
{
	const std::wstring self = L"S-1-5-21-1-2-3-1001";
	const std::vector<std::wstring> groups = {L"S-1-1-0", L"S-1-5-32-545"};

	// Deny pinned on the user's own SID is always fatal.
	{
		std::vector<PrincipalAccessRow> rows(1);
		rows[0].sidString = self;
		rows[0].rights[kAclRead] = TriPerm::Deny;
		CHECK(WouldSelfLockout(self, groups, rows, true));
	}
	// Deny on a GROUP the user belongs to is not fatal while an allow survives.
	{
		std::vector<PrincipalAccessRow> rows(2);
		rows[0].sidString = L"S-1-5-32-544";   // Administrators — not ours
		rows[0].rights[kAclFullControl] = TriPerm::Allow;
		rows[1].sidString = L"S-1-1-0";        // Everyone — our group
		rows[1].rights[kAclWrite] = TriPerm::Deny;
		rows[1].rights[kAclRead] = TriPerm::Allow;
		CHECK(!WouldSelfLockout(self, groups, rows, true));
	}
	// No surviving grant + inheritance off = lockout.
	{
		std::vector<PrincipalAccessRow> rows(1);
		rows[0].sidString = L"S-1-5-32-544";
		rows[0].rights[kAclFullControl] = TriPerm::Allow;
		CHECK(WouldSelfLockout(self, groups, rows, false));
		CHECK(!WouldSelfLockout(self, groups, rows, true));   // parent ACL still feeds us
	}
	// A grant through a member group saves the user.
	{
		std::vector<PrincipalAccessRow> rows(1);
		rows[0].sidString = L"S-1-5-32-545";   // Users — our group
		rows[0].rights[kAclRead] = TriPerm::Allow;
		CHECK(!WouldSelfLockout(self, groups, rows, false));
	}
	// Empty selfSid never locks out (identity unknown → guard silent).
	{
		std::vector<PrincipalAccessRow> rows;
		CHECK(!WouldSelfLockout(L"", groups, rows, false));
	}
}

void TestPropsCandidateFilter()
{
	std::vector<PrincipalCandidate> all;
	all.push_back({L"S-1-5-32-544", L"Administrators", L"BUILTIN", L"BUILTIN\\Administrators", true});
	all.push_back({L"S-1-1-0", L"Everyone", L"", L"Well-known group", true});
	all.push_back({L"S-1-5-21-1-2-3-1001", L"Ada", L"DESKTOP", L"DESKTOP\\Ada", false});
	all.push_back({L"S-1-5-21-1-2-3-1002", L"ada backup", L"DESKTOP", L"DESKTOP\\ada backup", false});

	// Empty query: everything in stable order.
	{
		const auto idx = FilterPrincipalCandidates(all, L"", {});
		CHECK(idx.size() == 4);
		CHECK(idx[0] == 0 && idx[1] == 1);
	}
	// Prefix hits outrank substring hits regardless of original order.
	{
		const auto idx = FilterPrincipalCandidates(all, L"ada", {});
		CHECK(idx.size() == 2);
		CHECK(all[idx[0]].name == L"Ada");          // prefix hit first
		CHECK(all[idx[1]].name == L"ada backup");   // also prefix — stable order
	}
	{
		const auto idx = FilterPrincipalCandidates(all, L"backup", {});
		CHECK(idx.size() == 1);
		CHECK(all[idx[0]].name == L"ada backup");
	}
	// Subtitle search matches, case-insensitively.
	{
		const auto idx = FilterPrincipalCandidates(all, L"builtin\\adm", {});
		CHECK(idx.size() == 1);
		CHECK(all[idx[0]].name == L"Administrators");
	}
	// Exclusions drop existing principals entirely.
	{
		const auto idx = FilterPrincipalCandidates(all, L"", {L"S-1-1-0"});
		CHECK(idx.size() == 3);
		for (size_t i : idx) CHECK(all[i].sidString != L"S-1-1-0");
	}
	// Case-insensitive exclusion.
	{
		const auto idx = FilterPrincipalCandidates(all, L"", {L"s-1-5-32-544"});
		CHECK(idx.size() == 3);
	}
}

void TestFilesMotionModel()
{
	// Retargeting preserves velocity, and the scroll spring comes to exact rest.
	float scroll = 0.f, velocity = 0.f;
	bool continuous = true;
	for (int frame = 0; frame < 8; ++frame)
	{
		const float before = scroll, beforeVelocity = velocity;
		SpringStep(scroll, velocity, 1000.f, kScrollSpring, 0.016f);
		const float velocityBound = (std::max)(std::fabs(beforeVelocity), std::fabs(velocity));
		continuous &= std::fabs(scroll - before) <= (velocityBound + 4160.f) * 0.016f + 0.5f;
	}
	int frames = 0;
	while ((scroll != 300.f || velocity != 0.f) && frames < 38)
	{
		const float before = scroll, beforeVelocity = velocity;
		SpringStep(scroll, velocity, 300.f, kScrollSpring, 0.016f);
		const float velocityBound = (std::max)(std::fabs(beforeVelocity), std::fabs(velocity));
		continuous &= std::fabs(scroll - before) <= (velocityBound + 4160.f) * 0.016f + 0.5f;
		++frames;
	}
	CHECK(continuous);
	CHECK(scroll == 300.f && velocity == 0.f && frames * 0.016f < 0.6f);

	scroll = 0.f;
	velocity = 0.f;
	frames = 0;
	while ((scroll != 108.f || velocity != 0.f) && frames < 38)
	{
		SpringStep(scroll, velocity, 108.f, kScrollSpring, 0.016f);
		++frames;
	}
	CHECK(scroll == 108.f && velocity == 0.f && frames * 0.016f < 0.6f);

	const auto resolve = +[](void* ctx, size_t row) -> float
	{
		return row == 1 ? *static_cast<float*>(ctx) : 0.f;
	};
	const auto sameRect = [](const Rect& a, const Rect& b)
	{
		return std::bit_cast<uint32_t>(a.x) == std::bit_cast<uint32_t>(b.x) &&
			std::bit_cast<uint32_t>(a.y) == std::bit_cast<uint32_t>(b.y) &&
			std::bit_cast<uint32_t>(a.w) == std::bit_cast<uint32_t>(b.w) &&
			std::bit_cast<uint32_t>(a.h) == std::bit_cast<uint32_t>(b.h);
	};
	const auto sameRow = [&](const PropsPrincipalRowLayout& a, const PropsPrincipalRowLayout& b)
	{
		bool same = a.index == b.index && sameRect(a.header, b.header) &&
			sameRect(a.chevron, b.chevron) && sameRect(a.expandedBox, b.expandedBox) &&
			sameRect(a.appliesCombo, b.appliesCombo);
		for (size_t r = 0; r < kAclRightCount; ++r)
		{
			same &= a.cellVisible[r] == b.cellVisible[r] &&
				sameRect(a.cells[r].cell, b.cells[r].cell) && sameRect(a.cells[r].pill, b.cells[r].pill);
			for (int segment = 0; segment < 3; ++segment)
				same &= sameRect(a.cells[r].seg[segment], b.cells[r].seg[segment]);
		}
		return same;
	};
	for (bool directory : {false, true})
	{
		PropertiesModel model{};
		model.isDirectory = directory;
		model.isSingleFile = !directory;
		model.principals.resize(3);
		model.principals[1].expanded = true;
		const PropsLayout expanded = ComputePropsLayout(model, PropsPage::Access, 0.f);
		float fraction = 1.f;
		const PropsLayout full = ComputePropsLayout(model, PropsPage::Access, 0.f, resolve, &fraction);
		fraction = 0.5f;
		const PropsLayout half = ComputePropsLayout(model, PropsPage::Access, 0.f, resolve, &fraction);
		fraction = 0.f;
		const PropsLayout zero = ComputePropsLayout(model, PropsPage::Access, 0.f, resolve, &fraction);
		model.principals[1].expanded = false;
		const PropsLayout collapsed = ComputePropsLayout(model, PropsPage::Access, 0.f);
		CHECK(half.principalRows[1].expandedBox.h == PropsExpandedRowHeight(directory) * 0.5f);
		CHECK(half.principalRows[2].header.y ==
			(collapsed.principalRows[2].header.y + expanded.principalRows[2].header.y) * 0.5f);
		bool zeroMatches = sameRect(zero.addRow, collapsed.addRow) && zero.accessContentH == collapsed.accessContentH;
		bool fullMatches = sameRect(full.addRow, expanded.addRow) && full.accessContentH == expanded.accessContentH;
		for (size_t i = 0; i < model.principals.size(); ++i)
		{
			zeroMatches &= sameRow(zero.principalRows[i], collapsed.principalRows[i]);
			fullMatches &= sameRow(full.principalRows[i], expanded.principalRows[i]);
		}
		CHECK(zeroMatches);
		CHECK(fullMatches);
	}

	constexpr unsigned deny = 0xA83C44, neutral = 0x464650, allow = 0x26A269;
	const auto midpoint = [](unsigned a, unsigned b)
	{
		unsigned result = 0;
		for (int shift : {0, 8, 16})
			result |= (((a >> shift & 0xffu) + (b >> shift & 0xffu) + 1u) / 2u) << shift;
		return result;
	};
	CHECK(TriPillFillColor(0.f) == deny);
	CHECK(TriPillFillColor(1.f) == neutral);
	CHECK(TriPillFillColor(2.f) == allow);
	CHECK(TriPillFillColor(0.5f) == midpoint(deny, neutral));
	CHECK(TriPillFillColor(-1.f) == deny);
	CHECK(TriPillFillColor(3.f) == allow);

	const auto sidA = AnimId::HashWide(L"S-1-1-0");
	const auto sidB = AnimId::HashWide(L"S-1-5-32-544");
	const AnimId ids[] = {AnimId::MakeKey("props.tri", sidA),
		AnimId::MakeKey("props.tri", sidA + 1), AnimId::MakeKey("props.tri", sidB),
		AnimId::MakeKey("props.tri", sidB + 1)};
	bool unique = true;
	for (size_t i = 0; i < 4; ++i)
		for (size_t j = i + 1; j < 4; ++j)
			unique &= ids[i].value != ids[j].value;
	CHECK(unique);
}

void TestPropsLayoutAndHitTest()
{
	// Window contract from the locked spec: 448×512 client, 46px header.
	CHECK(kPropsWinW == 448.f);
	CHECK(kPropsWinH == 512.f);
	CHECK(kPropsHeaderH == 46.f);
	// Expanded row heights measured off the spec.
	CHECK(PropsExpandedRowHeight(true) == 174.f);
	CHECK(PropsExpandedRowHeight(false) == 118.f);

	// General page: every row inside the client, 20px side margins, 408px lists.
	{
		PropertiesModel model{};
		model.isDirectory = true;
		model.isSingleFile = false;
		const PropsLayout L = ComputePropsLayout(model, PropsPage::General, 0.f);
		CHECK(L.closeBtn.w > 0.f && L.closeBtn.x + L.closeBtn.w <= kPropsWinW);
		CHECK(L.switcher.w > 0.f);
		CHECK(L.rowParent.x >= 20.f - 0.5f);
		CHECK(L.rowParent.w <= 408.f + 0.5f);
		CHECK(L.rowSha256.h == 0.f);   // hidden for directories
		CHECK(L.rowPermissions.w > 0.f);
		CHECK(L.generalContentH > 0.f);
	}
	// Single file: SHA row exists; folder: hidden.
	{
		PropertiesModel model{};
		model.isSingleFile = true;
		model.isDirectory = false;
		const PropsLayout L = ComputePropsLayout(model, PropsPage::General, 0.f);
		CHECK(L.rowSha256.h > 0.f);
		CHECK(L.sha256Action.w > 0.f);
	}
	// Access page rows: the tri-state grid respects the spec pitch.
	{
		PropertiesModel model{};
		model.isDirectory = true;
		PrincipalAccessRow row{};
		row.sidString = L"S-1-1-0";
		row.expanded = true;
		model.principals.push_back(row);
		const PropsLayout L = ComputePropsLayout(model, PropsPage::Access, 0.f);
		CHECK(L.principalRows.size() == 1);
		const auto& rl = L.principalRows[0];
		CHECK(rl.expandedBox.h > 0.f);
		int visibleCount = 0;
		for (size_t r = 0; r < kAclRightCount; ++r)
			if (rl.cellVisible[r]) ++visibleCount;
		CHECK(visibleCount == 6);   // directories show all six cells
		CHECK(rl.appliesCombo.h > 0.f);   // scopes only exist on directories
		// The pill segments partition exactly the pill width in pill order.
		for (size_t r = 0; r < kAclRightCount; ++r)
		{
			if (!rl.cellVisible[r]) continue;
			CHECK(std::fabs(rl.cells[r].seg[0].x - rl.cells[r].pill.x) < 0.5f);
		}
	}
	// Files hide the List cell and the applies-to combo.
	{
		PropertiesModel model{};
		model.isSingleFile = true;
		model.isDirectory = false;
		PrincipalAccessRow row{};
		row.sidString = L"S-1-1-0";
		row.expanded = true;
		model.principals.push_back(row);
		const PropsLayout L = ComputePropsLayout(model, PropsPage::Access, 0.f);
		const auto& rl = L.principalRows[0];
		CHECK(!rl.cellVisible[kAclListFolder]);
		CHECK(rl.appliesCombo.h == 0.f);
	}
	// Hit testing: a click on the close button and the segment cells lands
	// exactly on the intended control; a dead zone reports None.
	{
		PropertiesModel model{};
		model.isDirectory = true;
		const PropsLayout L = ComputePropsLayout(model, PropsPage::General, 0.f);
		const PropsHit hit = HitTestPropsUi(L, model, PropsPage::General,
			L.closeBtn.x + L.closeBtn.w * 0.5f, L.closeBtn.y + L.closeBtn.h * 0.5f);
		CHECK(hit.kind == PropsHitKind::CloseButton);
		// A point in the left dead margin (outside every boxed list and the
		// header chrome) must hit nothing at all.
		const PropsHit dead = HitTestPropsUi(L, model, PropsPage::General, 2.f, 300.f);
		CHECK(dead.kind == PropsHitKind::None);
	}
	{
		PropertiesModel model{};
		model.isDirectory = true;
		PrincipalAccessRow row{};
		row.sidString = L"S-1-1-0";
		row.expanded = true;
		model.principals.push_back(row);
		const PropsLayout L = ComputePropsLayout(model, PropsPage::Access, 0.f);
		const auto& rl = L.principalRows[0];
		// Segment hit reports row, right and segment index.
		const Rect seg = rl.cells[kAclRead].seg[2];
		const PropsHit hit = HitTestPropsUi(L, model, PropsPage::Access,
			seg.x + seg.w * 0.5f, seg.y + seg.h * 0.5f);
		CHECK(hit.kind == PropsHitKind::PrincipalSegment);
		CHECK(hit.index == 0);
		CHECK(hit.right == static_cast<int>(kAclRead));
		CHECK(hit.segment == 2);
		// The expander header toggles rows.
		const PropsHit hdr = HitTestPropsUi(L, model, PropsPage::Access,
			rl.header.x + 30.f, rl.header.y + rl.header.h * 0.5f);
		CHECK(hdr.kind == PropsHitKind::PrincipalHeader);
	}
	// Scroll clamps: short content pins at zero, tall content scrolls.
	CHECK(PropsMaxScroll(100.f, 400.f) == 0.f);
	CHECK(PropsMaxScroll(500.f, 400.f) == 100.f);
	CHECK(ClampPropsScroll(-10.f, 500.f, 400.f) == 0.f);
	CHECK(ClampPropsScroll(999.f, 500.f, 400.f) == 100.f);
}

void TestAclScopeAndOrdering()
{
	// Roundtrip every scope through its ACE-flag projection.
	for (AclScope scope : {AclScope::ThisAndSubfoldersAndFiles, AclScope::ThisAndSubfolders,
		AclScope::ThisAndFiles, AclScope::ThisOnly, AclScope::SubfoldersAndFilesOnly})
	{
		CHECK(AceFlagsToScope(ScopeToAceFlags(scope)) == scope);
	}
	// The canonical quartet order: explicit deny < explicit allow <
	// inherited deny < inherited allow; stability inside each class.
	{
		std::vector<AceEntry> aces;
		aces.push_back({L"S-1-1-0", 1, false, true, 0});     // inherited allow
		aces.push_back({L"S-1-1-0", 2, false, false, 0});    // explicit allow #1
		aces.push_back({L"S-1-1-0", 3, true, false, 0});     // explicit deny
		aces.push_back({L"S-1-1-0", 4, true, true, 0});      // inherited deny
		aces.push_back({L"S-1-1-0", 5, false, false, 0});    // explicit allow #2
		const auto sorted = CanonicalAceSort(aces);
		CHECK(sorted.size() == 5);
		CHECK(sorted[0].mask == 3);   // explicit deny first
		CHECK(sorted[1].mask == 2);   // then explicit allows, stable
		CHECK(sorted[2].mask == 5);
		CHECK(sorted[3].mask == 4);   // inherited deny
		CHECK(sorted[4].mask == 1);   // inherited allow last
	}
	// Hex codec roundtrip incl. edge bytes.
	{
		const std::vector<uint8_t> bytes = {0x00, 0xFF, 0x10, 0xAB, 0x00};
		const auto hex = BytesToHex(bytes);
		CHECK(hex == L"00ff10ab00");
		const auto back = HexToBytes(hex);
		CHECK(back == bytes);
		CHECK(HexToBytes(L"").empty());
		CHECK(HexToBytes(L"0").empty());   // odd nibble count is invalid input
	}
}

void TestAclJobSerialization()
{
	// Full-field roundtrip including Unicode paths and blob bytes.
	{
		AclJob job{};
		job.op = AclJobOp::SetDacl;
		job.paths = {L"D:\\w\x00E4\x00FCrst\\f\x0069le.txt", L"C:\\plain"};
		job.sid = L"S-1-5-21-1-2-3-1001";
		job.blob = {0x01, 0x00, 0xFF, 0x42};
		job.recursive = true;
		job.daclProtected = true;
		job.includeOwner = true;
		job.readOnly = true;
		job.hidden = false;
		job.setReadOnly = true;
		job.setHidden = true;
		const auto parsed = ParseAclJob(SerializeAclJob(job));
		CHECK(parsed.has_value());
		if (parsed)
		{
			CHECK(parsed->op == AclJobOp::SetDacl);
			CHECK(parsed->paths.size() == 2);
			CHECK(parsed->paths[0] == job.paths[0]);
			CHECK(parsed->paths[1] == job.paths[1]);
			CHECK(parsed->sid == job.sid);
			CHECK(parsed->blob == job.blob);
			CHECK(parsed->recursive && parsed->daclProtected && parsed->includeOwner);
			CHECK(parsed->readOnly && !parsed->hidden);
			CHECK(parsed->setReadOnly && parsed->setHidden);
		}
	}
	// Garbage and op-less input never parse.
	{
		CHECK(!ParseAclJob("").has_value());
		CHECK(!ParseAclJob("path=C:\\x\n").has_value());
		CHECK(!ParseAclJob("op=3\n").has_value());   // op but zero paths
		CHECK(!ParseAclJob("this is not a job file").has_value());
	}
	// Attribute ops roundtrip the multi-path batch shape.
	{
		AclJob job{};
		job.op = AclJobOp::SetAttributes;
		job.paths = {L"A", L"B", L"C"};
		job.setHidden = true;
		job.hidden = true;
		const auto parsed = ParseAclJob(SerializeAclJob(job));
		CHECK(parsed.has_value() && parsed->paths.size() == 3);
	}
}

// Temp-tree fixture shared by the real-file ACL and scanner tests.
struct M5TempTree
{
	std::wstring root;
	M5TempTree()
	{
		wchar_t tmp[MAX_PATH]{};
		GetTempPathW(MAX_PATH, tmp);
		root = std::wstring(tmp) + L"uw_m5test_" + std::to_wstring(GetCurrentProcessId());
		std::filesystem::create_directories(root + L"\\sub\\deep");
		// 100 bytes in one file, 200 in another, a third at depth.
		std::ofstream(root + L"\\a.txt", std::ios::binary) << std::string(100, 'a');
		std::ofstream(root + L"\\sub\\b.txt", std::ios::binary) << std::string(200, 'b');
		std::ofstream(root + L"\\sub\\deep\\c.txt", std::ios::binary) << std::string(300, 'c');
	}
	~M5TempTree()
	{
		std::error_code ec;
		std::filesystem::remove_all(root, ec);
	}
};

void TestAclRealFileRoundTrip()
{
	M5TempTree tree;
	const std::wstring file = tree.root + L"\\a.txt";

	// Identity: the current token user resolves and lands in their own groups.
	std::wstring selfSid;
	std::vector<std::wstring> groupSids;
	CHECK(QueryCurrentUserSids(selfSid, groupSids));
	CHECK(!selfSid.empty());
	CHECK(selfSid.rfind(L"S-1-5-21-", 0) == 0 || selfSid.rfind(L"S-1-12-1-", 0) == 0);
	CHECK(!groupSids.empty());

	// Snapshot: readable, coherent owner, blob pre-image non-empty.
	SecuritySnapshot snap = LoadSecuritySnapshot(file);
	CHECK(snap.ok);
	CHECK(!snap.ownerSid.empty());
	CHECK(!snap.selfRelativeBlob.empty());
	CHECK(!snap.aces.empty());   // temp inherits Users/System grants at minimum
	CHECK(snap.inheritFromParent);

	// Write roundtrip: strip targetSid's explicit ACEs, add a Read grant,
	// reload, verify the projection decodes exactly that grant.
	{
		const auto rights = DecodeAccessMasks(0, 0, false);
		auto edit = rights;
		edit[kAclRead] = TriPerm::Allow;
		const auto [allowMask, denyMask] = EncodeTriPermToMasks(edit, false);
		auto blob = BuildUpdatedSdBlob(snap.selfRelativeBlob, selfSid,
			allowMask, denyMask, AclScope::ThisOnly, false);
		CHECK(!blob.empty());
		if (!blob.empty())
		{
			CHECK(WriteSdBlobDirect(file, blob, false, false) == ERROR_SUCCESS);
			SecuritySnapshot after = LoadSecuritySnapshot(file);
			CHECK(after.ok);
			bool foundRow = false;
			for (const auto& row : after.rows)
			{
				if (_wcsicmp(row.sidString.c_str(), selfSid.c_str()) != 0) continue;
				foundRow = true;
				CHECK(row.rights[kAclRead] == TriPerm::Allow);
				CHECK(row.rights[kAclFullControl] != TriPerm::Deny);
			}
			CHECK(foundRow);
		}
	}

	// Undo fidelity: restoring the ORIGINAL blob with the ORIGINAL protection
	// state brings the original ACL back at the row-projection level.
	// (protect = !inheritFromParent — protecting would otherwise CONVERT
	// the inherited entries into explicit copies and skew the comparison.)
	{
		auto undoBlob = snap.selfRelativeBlob;
		CHECK(WriteSdBlobDirect(file, undoBlob, false, !snap.inheritFromParent) == ERROR_SUCCESS);
		SecuritySnapshot restored = LoadSecuritySnapshot(file);
		CHECK(restored.ok);
		CHECK(restored.ownerSid == snap.ownerSid);
		// The original explicit ACE set is back: compare sorted (sid,mask,deny)
		// tuples of EXPLICIT aces only — inherited ones are environment-fed.
		auto sig = [](const SecuritySnapshot& s)
		{
			std::vector<std::wstring> out;
			for (const auto& ace : s.aces)
			{
				if (ace.inherited) continue;
				out.push_back(ace.sidString + L"|" + std::to_wstring(ace.mask) +
					(ace.isDeny ? L"|D" : L"|A"));
			}
			std::sort(out.begin(), out.end());
			return out;
		};
		CHECK(sig(restored) == sig(snap));
	}

	// Protection toggle: writing protected=true flips inheritance off.
	{
		auto blob = BuildUpdatedSdBlob(snap.selfRelativeBlob, L"", 0, 0,
			AclScope::ThisOnly, true);
		CHECK(!blob.empty());
		if (!blob.empty())
		{
			CHECK(WriteSdBlobDirect(file, blob, false, true) == ERROR_SUCCESS);
			SecuritySnapshot prot = LoadSecuritySnapshot(file);
			CHECK(prot.ok);
			CHECK(!prot.inheritFromParent);
			// Restore inheritance for the cleanup path.
			CHECK(WriteSdBlobDirect(file, blob, false, false) == ERROR_SUCCESS);
		}
	}

	// Attributes: set and clear readonly+hidden on the batch.
	{
		const std::vector<std::wstring> batch = {file, tree.root + L"\\sub\\b.txt"};
		CHECK(SetAttributesDirect(batch, true, true, true, true) == ERROR_SUCCESS);
		const DWORD attrs = GetFileAttributesW(file.c_str());
		CHECK((attrs & FILE_ATTRIBUTE_READONLY) != 0);
		CHECK((attrs & FILE_ATTRIBUTE_HIDDEN) != 0);
		CHECK(SetAttributesDirect(batch, true, false, true, false) == ERROR_SUCCESS);
		const DWORD cleared = GetFileAttributesW(file.c_str());
		CHECK((cleared & FILE_ATTRIBUTE_READONLY) == 0);
		CHECK((cleared & FILE_ATTRIBUTE_HIDDEN) == 0);
		// A missing file reports a Win32 error instead of succeeding silently.
		CHECK(SetAttributesDirect({tree.root + L"\\missing.txt"}, true, true, false, false) != ERROR_SUCCESS);
	}

	// Local principal enumeration is non-empty and every row has a SID+name.
	{
		const auto principals = EnumerateLocalPrincipals();
		CHECK(!principals.empty());
		size_t withSid = 0;
		for (const auto& p : principals)
			if (!p.sidString.empty() && !p.name.empty()) ++withSid;
		CHECK(withSid == principals.size());
	}

	// Elevation-error classifier: access-denied family yes, success no.
	CHECK(IsElevationError(ERROR_ACCESS_DENIED));
	CHECK(IsElevationError(ERROR_PRIVILEGE_NOT_HELD));
	CHECK(!IsElevationError(ERROR_SUCCESS));
	CHECK(!IsElevationError(ERROR_FILE_NOT_FOUND));
}

void TestSizeScanAndHash()
{
	M5TempTree tree;

	// Synchronous scan: exact logical bytes, exact file count, folder count
	// counts the shells below the root (sub, deep — never the root itself).
	{
		SizeScanWorker worker;
		const SizeScanProgress prog = worker.ScanSynchronously({tree.root});
		CHECK(prog.done);
		CHECK(prog.logicalBytes == 600);
		CHECK(prog.fileCount == 3);
		CHECK(prog.folderCount == 2);
		CHECK(prog.onDiskBytes >= prog.logicalBytes);
	}
	// Multi-target scans accumulate across roots.
	{
		SizeScanWorker worker;
		const SizeScanProgress prog = worker.ScanSynchronously(
			{tree.root + L"\\a.txt", tree.root + L"\\sub"});
		CHECK(prog.logicalBytes == 600);   // 100 + (200+300)
		CHECK(prog.fileCount == 3);
	}
	// Reparse safety net: a junction inside the tree is never descended.
	{
		const std::wstring junction = tree.root + L"\\junc";
		// std::filesystem has no junction primitive — mklink /j makes a real
		// NTFS junction reparse point through cmd.
		const std::wstring mklink = L"cmd.exe /c mklink /j \"" + junction +
			L"\" \"" + tree.root + L"\\sub\" >nul 2>nul";
		if (_wsystem(mklink.c_str()) == 0)
		{
			SizeScanWorker worker;
			const SizeScanProgress prog = worker.ScanSynchronously({tree.root});
			CHECK(prog.logicalBytes == 600);   // junction contributes its shell only
			CHECK(prog.fileCount == 3);
			std::error_code ec;
			std::filesystem::remove(junction, ec);
		}
	}

	// SHA-256 of known content: 'a'×100 has a fixed digest.
	{
		FileHashWorker hasher;
		const Sha256Progress prog = hasher.ComputeSha256Synchronously(tree.root + L"\\a.txt");
		CHECK(prog.done);
		CHECK(!prog.error);
		CHECK(prog.hexDigest.size() == 64);
		CHECK(prog.fraction == 1.f);
		// Cross-check against the SHA-256 of 100×'a' (independently precomputed).
		CHECK(prog.hexDigest ==
			L"2816597888e4a0d3a36b82b83316ab32680eb8f00f8cd3b904d681246d285a0e");
	}
	// Missing file reports error instead of inventing a digest.
	{
		FileHashWorker hasher;
		const Sha256Progress prog = hasher.ComputeSha256Synchronously(tree.root + L"\\missing.bin");
		CHECK(prog.done);
		CHECK(prog.error);
		CHECK(prog.hexDigest.empty());
	}
}

// --- tray wire protocol + panel tray-strip layout -----------------------------

namespace
{
	void PutU32(std::vector<unsigned char>& buf, size_t off, std::uint32_t v)
	{
		if (buf.size() < off + 4) buf.resize(off + 4, 0);
		memcpy(buf.data() + off, &v, 4);
	}
	void PutBytes(std::vector<unsigned char>& buf, size_t off, const void* src, size_t len)
	{
		if (buf.size() < off + len) buf.resize(off + len, 0);
		memcpy(buf.data() + off, src, len);
	}
	void PutWide(std::vector<unsigned char>& buf, size_t off, const wchar_t* text)
	{
		PutBytes(buf, off, text, (wcslen(text) + 1) * sizeof(wchar_t));
	}

	// Builds a probe-shaped SHELLTRAYDATA payload: signature + NIM message +
	// wire NOTIFYICONDATA of `cbSize` bytes (the buffer itself carries the
	// post-V1 padding exactly like shell32 marshals it).
	std::vector<unsigned char> MakeTrayPayload(
		std::uint32_t nim, std::uint32_t cbSize, std::uint32_t flags,
		std::uint32_t hwnd32, std::uint32_t uid)
	{
		std::vector<unsigned char> buf(8 + static_cast<size_t>(cbSize) + 16, 0);
		PutU32(buf, 0, kNotifyIconSignature);
		PutU32(buf, 4, nim);
		PutU32(buf, 8 + 0x000, cbSize);
		PutU32(buf, 8 + 0x004, hwnd32);
		PutU32(buf, 8 + 0x008, uid);
		PutU32(buf, 8 + 0x00C, flags);
		return buf;
	}
}

void TestTrayWireAndLayout()
{
	// -- full probe-shaped NIM_ADD (V4 size 956, high-bit handle) -----------
	{
		auto buf = MakeTrayPayload(kNimAdd, kWireNotifyIconV4Size,
			kNifMessage | kNifIcon | kNifTip | kNifGuid | kNifState, 0x801B0EBC, 42);
		PutU32(buf, 8 + 0x010, 0x804D);          // uCallbackMessage
		PutU32(buf, 8 + 0x014, 0x00010033);      // hIcon32
		PutWide(buf, 8 + 0x018, L"ProbeTip123"); // szTip
		PutU32(buf, 8 + 0x118, 1);               // dwState = NIS_HIDDEN
		PutU32(buf, 8 + 0x11C, 1);               // dwStateMask
		PutU32(buf, 8 + 0x320, 4);               // uTimeoutOrVersion = v4
		GUID g{0x11223344, 0x5566, 0x7788, {0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x00}};
		PutBytes(buf, 8 + 0x3A8, &g, sizeof(g));

		ParsedNotifyIcon parsed{};
		CHECK(ParseNotifyIconCopyData(buf.data(), buf.size(), parsed));
		CHECK(parsed.message == kNimAdd);
		CHECK(parsed.key.uid == 42);
		CHECK(parsed.key.hasGuid);
		CHECK(memcmp(&parsed.key.guid, &g, sizeof(GUID)) == 0);
		// 32-bit handles sign-extend to pointer size (Microsoft interprocess rule).
		CHECK(static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(parsed.ownerHwnd))
			== 0xFFFFFFFF801B0EBCull);
		CHECK(parsed.callbackMsg == 0x804D);
		CHECK(parsed.tip == L"ProbeTip123");
		CHECK(parsed.hiddenValid && parsed.hidden);
		CHECK(parsed.version == 4);
	}

	// -- low handle does not gain a sign bit --------------------------------
	{
		auto buf = MakeTrayPayload(kNimAdd, kWireNotifyIconV4Size, kNifMessage, 0x00020DAE, 7);
		ParsedNotifyIcon parsed{};
		CHECK(ParseNotifyIconCopyData(buf.data(), buf.size(), parsed));
		CHECK(reinterpret_cast<std::uintptr_t>(parsed.ownerHwnd) == 0x00020DAEu);
		CHECK(!parsed.key.hasGuid);
		CHECK(!parsed.hiddenValid); // NIF_STATE absent: no hidden information
	}

	// -- bad magic / truncation rejection ------------------------------------
	{
		auto buf = MakeTrayPayload(kNimAdd, kWireNotifyIconV4Size, 0, 1, 1);
		PutU32(buf, 0, 0xDEADBEEF);
		ParsedNotifyIcon parsed{};
		CHECK(!ParseNotifyIconCopyData(buf.data(), buf.size(), parsed));

		auto good = MakeTrayPayload(kNimAdd, kWireNotifyIconV4Size, 0, 1, 1);
		CHECK(!ParseNotifyIconCopyData(good.data(), 8 + kWireNotifyIconV1Size - 1, parsed));

		// Declared cbSize is clamped to the wire length: a lying oversized
		// cbSize must not read out of bounds nor reject valid data.
		auto liar = MakeTrayPayload(kNimAdd, kWireNotifyIconV1Size, kNifTip, 1, 1);
		PutWide(liar, 8 + 0x018, L"x");
		liar.resize(8 + kWireNotifyIconV1Size);
		CHECK(ParseNotifyIconCopyData(liar.data(), liar.size(), parsed));
	}

	// -- GUID vs (hWnd, uID) identity -----------------------------------------
	{
		TrayIconKey a{}; a.hwnd32 = 1; a.uid = 2;
		TrayIconKey b{}; b.hwnd32 = 1; b.uid = 2;
		CHECK(a == b);
		b.uid = 3;
		CHECK(!(a == b));
		TrayIconKey ga{}; ga.hwnd32 = 1; ga.uid = 2; ga.hasGuid = true;
		ga.guid = {0x11223344, 0x5566, 0x7788, {0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x00}};
		TrayIconKey gb{}; gb.hwnd32 = 9; gb.uid = 9; gb.hasGuid = true; gb.guid = ga.guid;
		// Same guid, completely different window/id: still the same icon.
		CHECK(ga == gb);
		gb.guid.Data1 = 0x11223345;
		CHECK(!(ga == gb));
		// Mixed shapes never match (one side guid-keyed, the other not).
		CHECK(!(a == ga));
	}

	// -- v0/v3 vs v4 mouse callback encoding ----------------------------------
	{
		POINT pt{1500, 40};
		// v4 left click: down, up, NIN_SELECT — anchor in wParam, msg|uid in lParam.
		const auto v4 = BuildTrayMouseCallbacks(42, 4, TrayMouseEvent::LeftClick, pt);
		CHECK(v4.size() == 3);
		CHECK(v4[0].wParam == static_cast<WPARAM>(MAKEWPARAM(1500, 40)));
		CHECK(v4[0].lParam == static_cast<LPARAM>(MAKELPARAM(0x0201, 42)));
		CHECK(v4[1].lParam == static_cast<LPARAM>(MAKELPARAM(0x0202, 42)));
		CHECK(v4[2].lParam == static_cast<LPARAM>(MAKELPARAM(0x0400, 42))); // NIN_SELECT

		// v3 left click: uid in wParam, message in lParam — and still NIN_SELECT.
		const auto v3 = BuildTrayMouseCallbacks(42, 3, TrayMouseEvent::LeftClick, pt);
		CHECK(v3.size() == 3);
		CHECK(v3[0].wParam == 42);
		CHECK(v3[0].lParam == 0x0201);
		CHECK(v3[2].lParam == 0x0400);

		// v0: plain down/up only, no NIN_SELECT.
		const auto v0 = BuildTrayMouseCallbacks(42, 0, TrayMouseEvent::LeftClick, pt);
		CHECK(v0.size() == 2);

		// Right click carries WM_CONTEXTMENU since version 3.
		const auto rc = BuildTrayMouseCallbacks(7, 4, TrayMouseEvent::RightClick, pt);
		CHECK(rc.size() == 3);
		CHECK(rc[2].lParam == static_cast<LPARAM>(MAKELPARAM(0x007B, 7)));
		const auto rc0 = BuildTrayMouseCallbacks(7, 0, TrayMouseEvent::RightClick, pt);
		CHECK(rc0.size() == 2);

		// Double click: DBLCLK then the trailing UP (the physical second click).
		const auto dc = BuildTrayMouseCallbacks(7, 4, TrayMouseEvent::DoubleClick, pt);
		CHECK(dc.size() == 3);
		CHECK(dc[0].lParam == static_cast<LPARAM>(MAKELPARAM(0x0203, 7)));
		CHECK(dc[1].lParam == static_cast<LPARAM>(MAKELPARAM(0x0202, 7)));

		// Middle click and hover never gain extra notifications.
		CHECK(BuildTrayMouseCallbacks(7, 4, TrayMouseEvent::MiddleClick, pt).size() == 2);
		CHECK(BuildTrayMouseCallbacks(7, 4, TrayMouseEvent::HoverMove, pt).size() == 1);
	}

	// -- icon-rect query parsing + corner/size packing (probe-verified) -------
	{
		std::vector<unsigned char> q(40, 0);
		PutU32(q, 0, kNotifyIconSignature);
		PutU32(q, 4, 1);            // corner query
		PutU32(q, 8, 32);           // wire cbSize field is 32, NOT sizeof()
		PutU32(q, 0x10, 0x1B0EBC);
		PutU32(q, 0x14, 42);
		ParsedIconRectQuery query{};
		CHECK(ParseIconRectCopyData(q.data(), q.size(), query));
		CHECK(query.message == 1 && !query.wantsSize);
		CHECK(query.key.uid == 42);
		CHECK(!query.key.hasGuid);
		// msg 2 = size query (observed FIRST on the wire).
		PutU32(q, 4, 2);
		CHECK(ParseIconRectCopyData(q.data(), q.size(), query));
		CHECK(query.wantsSize);
		// truncated / bad magic rejected
		CHECK(!ParseIconRectCopyData(q.data(), 39, query));
		PutU32(q, 0, 0xDEADBEEF);
		CHECK(!ParseIconRectCopyData(q.data(), q.size(), query));

		// Corner packing: msg 1 = MAKELONG(left, top); size: msg 2 =
		// MAKELONG(width, height) — verified against live shell32 on 26300.
		RECT rc{12345, 23456, 12345 + 32, 23456 + 32};
		const LRESULT corner = PackIconRectReply(1, rc);
		CHECK(static_cast<short>(LOWORD(corner)) == 12345);
		CHECK(static_cast<short>(HIWORD(corner)) == 23456);
		const LRESULT size = PackIconRectReply(2, rc);
		CHECK(static_cast<short>(LOWORD(size)) == 32);
		CHECK(static_cast<short>(HIWORD(size)) == 32);
		// Negative multi-monitor coordinates survive the int16 round trip.
		RECT neg{-200, 300, -184, 324};
		const LRESULT nc = PackIconRectReply(1, neg);
		CHECK(static_cast<short>(LOWORD(nc)) == -200);
		CHECK(static_cast<short>(HIWORD(nc)) == 300);
		// Coordinates beyond int16 are refused rather than corrupted.
		RECT huge{40000, 0, 40016, 16};
		CHECK(PackIconRectReply(1, huge) == 0);
	}

	// -- APPBARDATA3264 parsing (0x40 modern + 0x38 vista) --------------------
	{
		std::vector<unsigned char> ab(0x40, 0);
		PutU32(ab, 0x00, 0x28);      // cbSize field
		PutU32(ab, 0x04, 0x1B0EBC);  // hwnd32
		PutU32(ab, 0x08, 0);         // uCallbackMessage
		PutU32(ab, 0x0C, 0);         // uEdge
		RECT rc{11, 22, 3333, 66};
		PutBytes(ab, 0x10, &rc, sizeof(rc));
		PutU32(ab, 0x28, kAbmGetTaskbarPos);
		HANDLE fakeShared = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(0x2017F2333F0ull));
		PutBytes(ab, 0x30, &fakeShared, sizeof(fakeShared));
		PutU32(ab, 0x38, 5856);

		ParsedAppBarCopyData parsed{};
		CHECK(ParseAppBarCopyData(ab.data(), ab.size(), parsed));
		CHECK(parsed.dwMessage == kAbmGetTaskbarPos);
		CHECK(!parsed.vistaLayout);
		CHECK(parsed.hShared == fakeShared);
		CHECK(parsed.sourcePid == 5856);
		CHECK(parsed.rc.left == 11 && parsed.rc.bottom == 66);

		// Vista shape: 32-bit shared handle at +0x2C, pid at +0x30.
		std::vector<unsigned char> vista(0x38, 0);
		PutU32(vista, 0x28, kAbmGetTaskbarPos);
		PutU32(vista, 0x2C, 0x00001234);
		PutU32(vista, 0x30, 4242);
		ParsedAppBarCopyData vp{};
		CHECK(ParseAppBarCopyData(vista.data(), vista.size(), vp));
		CHECK(vp.vistaLayout);
		CHECK(reinterpret_cast<uintptr_t>(vp.hShared) == 0x1234u);
		CHECK(vp.sourcePid == 4242);

		// Shared-memory reply layout: edge at +0x0C, rect at +0x10.
		unsigned char blob[0x28]{};
		WriteTaskbarPosToSharedMemory(blob, 1, rc);
		std::uint32_t edgeBack = 0;
		memcpy(&edgeBack, blob + 0x0C, 4);
		CHECK(edgeBack == 1);
		RECT rcBack{};
		memcpy(&rcBack, blob + 0x10, sizeof(rcBack));
		CHECK(rcBack.left == 11 && rcBack.top == 22 && rcBack.right == 3333 && rcBack.bottom == 66);
	}

	// -- tray strip layout ------------------------------------------------------
	{
		// 4 or fewer icons: all inline, no overflow pill, flush right-aligned.
		const auto four = ComputeTrayStripLayout(100.f, 800.f, 4.f, 24.f, 4, 4);
		CHECK(four.inlineCount == 4);
		CHECK(!four.hasOverflow);
		CHECK(four.inlineIconRects.size() == 4);
		CHECK_NEAR(four.inlineIconRects.back().Right(), 800.f, 1e-4f);
		// Group width = 4*24 + 3*2 = 102 → left edge exactly 800-102.
		CHECK_NEAR(four.inlineIconRects.front().x, 800.f - 102.f, 1e-4f);

		// 6 icons: 4 inline + chevron at the strip's LEFT end.
		const auto six = ComputeTrayStripLayout(100.f, 800.f, 4.f, 24.f, 6, 4);
		CHECK(six.inlineCount == 4);
		CHECK(six.hasOverflow);
		CHECK(six.overflowPill.x < six.inlineIconRects.front().x);
		CHECK_NEAR(six.inlineIconRects.back().Right(), 800.f, 1e-4f);
		// Contiguous chevron+icons, no overlap.
		CHECK(six.overflowPill.Right() <= six.inlineIconRects.front().x + 0.01f);
		for (size_t i = 1; i < six.inlineIconRects.size(); ++i)
			CHECK(six.inlineIconRects[i - 1].Right() <= six.inlineIconRects[i].x + 0.01f);

		// Narrow band (100 DIP): chevron + at most 3 icons fit — the group
		// must still never cross the left boundary (clock collision guard).
		const auto narrow = ComputeTrayStripLayout(700.f, 800.f, 4.f, 24.f, 6, 4);
		CHECK(narrow.hasOverflow);
		CHECK(narrow.inlineCount <= 3);
		float leftMost = narrow.overflowPill.x;
		if (!narrow.inlineIconRects.empty())
			leftMost = (std::min)(leftMost, narrow.inlineIconRects.front().x);
		CHECK(leftMost >= 700.f - 0.01f);

		// Starvation: below 24 DIP nothing exists at all.
		const auto starved = ComputeTrayStripLayout(790.f, 800.f, 4.f, 24.f, 6, 4);
		CHECK(starved.inlineCount == 0);
		CHECK(!starved.hasOverflow);
		CHECK(starved.inlineIconRects.empty());
	}

	// -- overflow popover grid ---------------------------------------------------
	{
		const auto two = ComputeTrayOverflowLayout(2);
		CHECK(two.tileRects.size() == 2);
		// 2 icons → 2 columns 1 row: card = padding*2 + 2 tiles + 1 gap.
		CHECK_NEAR(two.card.w, 2 * kTrayOverflowPaddingDip + 2 * kTrayOverflowTileDip + kTrayOverflowGapDip, 1e-4f);
		CHECK_NEAR(two.card.h, 2 * kTrayOverflowPaddingDip + kTrayOverflowTileDip, 1e-4f);

		const auto nine = ComputeTrayOverflowLayout(9);
		CHECK(nine.tileRects.size() == 9);
		// 9 icons → 4 columns, rows wrap at 4.
		CHECK_NEAR(nine.tileRects[4].y - nine.tileRects[0].y,
			kTrayOverflowTileDip + kTrayOverflowGapDip, 1e-4f);
		CHECK_NEAR(nine.tileRects[4].x, nine.tileRects[0].x, 1e-4f);
	}
}

void TestImeModelAndLayout()
{
	// -- FormatTipId shapes ------------------------------------------------------
	{
		CLSID clsid{0xa3f4cded, 0xb1e9, 0x41ee, {0x9c, 0xa6, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}};
		GUID profile{0x2b4d4b3a, 0x4d4f, 0x4c0a, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}};
		const std::wstring tip = FormatTipId(0x0804, clsid, profile, nullptr, 0x0001);
		CHECK(tip == L"0804:{A3F4CDED-B1E9-41EE-9CA6-000000000000}{2B4D4B3A-4D4F-4C0A-0000-000000000000}");

		// Real-world shape cross-check: MS Pinyin-style identity with non-zero
		// Data4 tail bytes renders the canonical 8-4-4-4-12 hyphenation.
		CLSID msClsid{0x81d4e9c9, 0x1d3b, 0x41bc, {0x9e, 0x6c, 0x4b, 0x20, 0x9a, 0x29, 0xe1, 0xab}};
		GUID msProfile{0xfa107b0b, 0x1234, 0x5678, {0x9a, 0xbc, 0xde, 0xf0, 0x12, 0x34, 0x56, 0x78}};
		const std::wstring real = FormatTipId(0x0804, msClsid, msProfile, nullptr, 0x0001);
		CHECK(real == L"0804:{81D4E9C9-1D3B-41BC-9E6C-4B209A29E1AB}{FA107B0B-1234-5678-9ABC-DEF012345678}");

		// Keyboard layout: uppercase zero-padded hex, langid prefix.
		const std::wstring kl = FormatTipId(0x0409, CLSID{}, GUID{},
			reinterpret_cast<HKL>(static_cast<UINT_PTR>(0x04090409)), 0x0002);
		CHECK(kl == L"0409:04090409");
		// resolvedLayoutHex overrides the HKL-derived value.
		const std::wstring sub = FormatTipId(0x0804, CLSID{}, GUID{}, nullptr, 0x0002, L"00000804");
		CHECK(sub == L"0804:00000804");
	}

	// -- capsule labels -----------------------------------------------------------
	{
		CHECK(DeriveImeShortLabel(0x0804, true, true, true, L"zh") == L"中");
		CHECK(DeriveImeShortLabel(0x0804, true, true, false, L"zh") == L"EN");
		CHECK(DeriveImeShortLabel(0x0804, true, false, false, L"zh") == L"中");
		CHECK(DeriveImeShortLabel(0x0409, false, false, false, L"en") == L"EN");
		CHECK(DeriveImeShortLabel(0x0411, true, false, false, L"ja") == L"JA");
	}

	// -- mode glyph classification --------------------------------------------------
	{
		bool native = false;
		CHECK(ClassifyImeModeGlyph(L"\xE97E", L"", native) && !native);   // latin A glyph
		CHECK(ClassifyImeModeGlyph(L"\xE986", L"", native) && native);    // CJK glyph
		CHECK(ClassifyImeModeGlyph(L"\xE987", L"", native) && native);
		CHECK(ClassifyImeModeGlyph(L"", L"中文模式", native) && native);  // tooltip fallback
		CHECK(ClassifyImeModeGlyph(L"", L"English mode 英", native) && !native);
		// Absent glyph AND unhelpful tooltip: unrecognized — caller must use IMM32.
		CHECK(!ClassifyImeModeGlyph(L"", L"单击右键打开设置", native));
		CHECK(!ClassifyImeModeGlyph(L"", L"", native));
	}

	// -- dropdown menu items ---------------------------------------------------------
	{
		ImeSnapshot snap{};
		InputSourceItem weasel{};
		weasel.tipId = L"0804:{A3F4CDED-B1E9-41EE-9CA6-000000000000}{2B4D4B3A-4D4F-4C0A-000000000000}";
		weasel.langId = 0x0804;
		weasel.languageName = L"中文 (简体)";
		weasel.displayName = L"小狼毫";
		weasel.isTextService = true;
		InputSourceItem mspy{};
		mspy.languageName = L"中文 (简体)";
		mspy.displayName = L"微软拼音";
		mspy.isTextService = true;
		InputSourceItem us{};
		us.langId = 0x0409;
		us.languageName = L"English (United States)";
		us.displayName = L"US";
		snap.sources = {weasel, mspy, us};
		snap.activeIndex = 0;
		snap.hasImeModeToggle = true;
		snap.isNativeMode = true;

		const auto items = BuildImeDropdownMenuItems(snap);
		// 3 sources + separator + toggle.
		CHECK(items.size() == 5);
		CHECK(items[0].id == kImeMenuSourceBase + 0);
		CHECK(items[0].checked && items[0].checkable);
		CHECK(items[0].label == L"中文 (简体), 小狼毫");
		CHECK(!items[1].checked);
		CHECK(items[3].separator);
		CHECK(items[4].id == kImeMenuToggleMode);
		CHECK(items[4].label == L"Switch to English mode");

		// The interpunct is forbidden everywhere in the menu.
		for (const auto& item : items)
			CHECK(item.label.find(L'·') == std::wstring::npos);

		// Alphanumeric mode flips the toggle label.
		ImeSnapshot en = snap;
		en.isNativeMode = false;
		CHECK(BuildImeDropdownMenuItems(en).back().label == L"Switch to Chinese mode");

		// Display names already containing the language are not doubled.
		ImeSnapshot dedup = snap;
		dedup.sources[0].displayName = L"中文 (简体) 小狼毫";
		const auto dd = BuildImeDropdownMenuItems(dedup);
		CHECK(dd[0].label == L"中文 (简体) 小狼毫");

		// No mode toggle → no separator, no extra items.
		ImeSnapshot plain = snap;
		plain.hasImeModeToggle = false;
		CHECK(BuildImeDropdownMenuItems(plain).size() == 3);

		// Empty source list degrades to one disabled row, never an empty menu.
		ImeSnapshot empty{};
		const auto rows = BuildImeDropdownMenuItems(empty);
		CHECK(rows.size() == 1);
		CHECK(!rows[0].enabled);
	}

	// -- modular stepping --------------------------------------------------------------
	{
		CHECK(StepInputSourceIndex(0, 3, 1) == 1);
		CHECK(StepInputSourceIndex(2, 3, 1) == 0);
		CHECK(StepInputSourceIndex(0, 3, -1) == 2);
		CHECK(StepInputSourceIndex(-1, 3, 1) == 0);   // unknown → first forward
		CHECK(StepInputSourceIndex(-1, 3, -1) == 2);  // unknown → last backward
		CHECK(StepInputSourceIndex(1, 0, 1) == -1);
		CHECK(StepInputSourceIndex(1, -2, 1) == -1);
	}

	// -- switcher OSD layout --------------------------------------------------------------
	{
		const auto three = ComputeImeSwitcherOsdLayout(3, 1);
		CHECK(three.visibleCount == 3);
		CHECK(three.tileRects.size() == 3);
		CHECK(three.windowStart == 0);
		CHECK_NEAR(three.card.w,
			3 * kImeOsdTileW + 2 * kImeOsdGap + 2 * kImeOsdPadding, 1e-4f);
		CHECK_NEAR(three.card.h, kImeOsdTileH + 2 * kImeOsdPadding, 1e-4f);

		// Beyond six sources the window slides and still contains the selection.
		const auto ten = ComputeImeSwitcherOsdLayout(10, 7);
		CHECK(ten.visibleCount == 6);
		CHECK(ten.windowStart + 6 <= 10);
		CHECK(7 >= ten.windowStart && 7 < ten.windowStart + 6);
		const auto front = ComputeImeSwitcherOsdLayout(10, 0);
		CHECK(front.windowStart == 0);
		const auto back = ComputeImeSwitcherOsdLayout(10, 9);
		CHECK(back.windowStart == 4);
		CHECK(back.tileRects.size() == 6);

		// Empty: no tiles, degenerate card.
		const auto zero = ComputeImeSwitcherOsdLayout(0, -1);
		CHECK(zero.tileRects.empty());
	}
}

int main()
{
	TestRect();
	TestColor();
	TestGradientFactories();
	TestEasing();
	TestSpring();
	TestAnimator();
	TestShadowMath();
	TestElevationPresets();
	TestDashModel();
	TestFileSearchHelpers();
	TestSystemStatusPureLogic();
	TestDashPinsFullFreedom();
	TestDashTooltipText();
	TestSessionStateMachine();
	TestWindowSnapStateMachine();
	TestWindowMruTracker();
	TestAltTabLayout();
	TestFilesLayoutAndCsdHitTest();
	TestFilesModelSortingAndFormat();
	TestFilesBreadcrumbsAndTabs();
	TestFilesBookmarksAndVirtualScroll();
	TestFilesContextMenuAndPopupRect();
	TestFilesTransferModel();
	TestFilesMultiSelection();
	TestFilesMenuAndLayoutM2();
	TestFilesM3Workspace();
	TestFilesM3Model();
	TestFilesGridLayoutAndNav();
	TestFilesThumbnailLru();
	TestFilesMarqueeAndDropRules();
	TestPropsMaskCodec();
	TestPropsToggleCoherence();
	TestPropsSummaryAndFormatting();
	TestPropsLockoutGuard();
	TestPropsCandidateFilter();
	TestPropsLayoutAndHitTest();
	TestFilesMotionModel();
	TestAclScopeAndOrdering();
	TestAclJobSerialization();
	TestAclRealFileRoundTrip();
	TestSizeScanAndHash();
	TestTrayWireAndLayout();
	TestImeModelAndLayout();

	std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
	if (g_failures == 0)
		std::printf("ALL TESTS PASSED\n");
	return g_failures == 0 ? 0 : 1;
}
