module;

#include <Windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <unordered_map>

export module shell.anim;

import shell.layout;
import shell.color;

// ---------------------------------------------------------------------------
// shell.anim — immediate-mode animation engine.
//
// Widgets identify every animatable value by a stable AnimId and simply ask
// for the current value each frame; the registry retargets, integrates,
// garbage-collects and decides whether another frame is needed. Frame pacing
// (VSync vs idle-blocking) lives in main.cpp on top of HasActiveAnimations().
// ---------------------------------------------------------------------------

// High-precision monotonic frame clock. dt is clamped so breakpoints, sleep
// or desktop switches can never launch a spring into orbit.
export struct FrameClock
{
	long long frequency{0};
	long long last{0};
	bool      primed{false};

	FrameClock()
	{
		LARGE_INTEGER f{};
		QueryPerformanceFrequency(&f);
		frequency = f.QuadPart;
	}

	float Tick()
	{
		LARGE_INTEGER now{};
		QueryPerformanceCounter(&now);
		if (!primed)
		{
			last   = now.QuadPart;
			primed = true;
			return 0.f;
		}
		float dt = static_cast<float>(now.QuadPart - last) / static_cast<float>(
			frequency);
		last = now.QuadPart;
		return (std::clamp)(dt, 0.f, 0.05f);
	}
};

// ---------------------------------------------------------------------------
// Easing curves. CubicBezier matches the CSS timing-function semantics;
// solved with Newton-Raphson and a bisection fallback.
// ---------------------------------------------------------------------------

export struct Easing
{
	enum class Kind : uint8_t
	{
		Linear,
		OutQuad,
		OutCubic,
		InOutCubic,
		OutQuint,
		OutExpo,
		OutBack,
		Bezier,
	};

	Kind  kind{Kind::Linear};
	float x1{0.f}, y1{0.f}, x2{0.f}, y2{0.f};

	static constexpr Easing CubicBezier(float ax1, float ay1, float ax2, float ay2)
	{
		Easing e;
		e.kind = Kind::Bezier;
		e.x1   = ax1;
		e.y1   = ay1;
		e.x2   = ax2;
		e.y2   = ay2;
		return e;
	}

	float Evaluate(float t) const
	{
		t = (std::clamp)(t, 0.f, 1.f);
		switch (kind)
		{
			case Kind::Linear:
				return t;
			case Kind::OutQuad:
				return 1.f - (1.f - t) * (1.f - t);
			case Kind::OutCubic:
			{
				const float u = 1.f - t;
				return 1.f - u * u * u;
			}
			case Kind::InOutCubic:
				return t < 0.5f
					       ? 4.f * t * t * t
					       : 1.f - std::pow(-2.f * t + 2.f, 3.f) / 2.f;
			case Kind::OutQuint:
			{
				const float u = 1.f - t;
				return 1.f - u * u * u * u * u;
			}
			case Kind::OutExpo:
				return t >= 1.f ? 1.f : 1.f - std::pow(2.f, -10.f * t);
			case Kind::OutBack:
			{
				constexpr float c1 = 1.70158f;
				constexpr float c3 = c1 + 1.f;
				const float     u  = t - 1.f;
				return 1.f + c3 * u * u * u + c1 * u * u;
			}
			case Kind::Bezier:
				return EvalBezier(t);
		}
		return t;
	}

private:
	float EvalBezier(float x) const
	{
		if (x <= 0.f) return 0.f;
		if (x >= 1.f) return 1.f;

		auto sampleX = [&](float u)
		{
			const float v = 1.f - u;
			return 3.f * v * v * u * x1 + 3.f * v * u * u * x2 + u * u * u;
		};
		auto sampleY = [&](float u)
		{
			const float v = 1.f - u;
			return 3.f * v * v * u * y1 + 3.f * v * u * u * y2 + u * u * u;
		};
		auto sampleDX = [&](float u)
		{
			const float v = 1.f - u;
			return 3.f * v * v * x1 + 6.f * v * u * (x2 - x1) + 3.f * u * u * (1.f - x2);
		};

		// Newton-Raphson, then bisection fallback — mirrors browsers' solvers.
		float u = x;
		for (int i = 0; i < 4; ++i)
		{
			const float err = sampleX(u) - x;
			if (std::fabs(err) < 1e-5f) return sampleY(u);
			const float d = sampleDX(u);
			if (std::fabs(d) < 1e-6f) break;
			u -= err / d;
			u = (std::clamp)(u, 0.f, 1.f);
		}
		float lo = 0.f, hi = 1.f;
		u        = x;
		for (int i = 0; i < 24; ++i)
		{
			const float sx = sampleX(u);
			if (std::fabs(sx - x) < 1e-5f) break;
			if (sx < x) lo = u;
			else hi        = u;
			u = (lo + hi) * 0.5f;
		}
		return sampleY(u);
	}
};

export namespace ease
{
	inline constexpr Easing Linear = {Easing::Kind::Linear, 0.f, 0.f, 0.f, 0.f};
	inline constexpr Easing OutQuad = {Easing::Kind::OutQuad, 0.f, 0.f, 0.f, 0.f};
	inline constexpr Easing OutCubic = {Easing::Kind::OutCubic, 0.f, 0.f, 0.f, 0.f};
	inline constexpr Easing InOutCubic = {Easing::Kind::InOutCubic, 0.f, 0.f, 0.f, 0.f};
	inline constexpr Easing OutQuint = {Easing::Kind::OutQuint, 0.f, 0.f, 0.f, 0.f};
	inline constexpr Easing OutExpo = {Easing::Kind::OutExpo, 0.f, 0.f, 0.f, 0.f};
	inline constexpr Easing OutBack = {Easing::Kind::OutBack, 0.f, 0.f, 0.f, 0.f};
	// GNOME / Libadwaita standard curve: cubic-bezier(0.2, 0.0, 0.0, 1.0)
	inline const Easing     GnomeStandard = Easing::CubicBezier(0.2f, 0.0f, 0.0f, 1.0f);
}

// ---------------------------------------------------------------------------
// Springs. Semi-implicit Euler with a fixed maximum substep keeps behaviour
// identical across 60/120/144/240 Hz refresh rates and numerically stable.
// ---------------------------------------------------------------------------

export struct SpringParams
{
	float stiffness{170.f};
	float damping{20.f};
	float mass{1.f};
	float restPosEps{0.001f};
	float restVelEps{0.001f};

	static constexpr SpringParams Snappy()
	{
		return {260.f, 26.f, 1.f, 0.001f, 0.001f};
	}

	static constexpr SpringParams Smooth()
	{
		return {170.f, 24.f, 1.f, 0.001f, 0.001f};
	}

	static constexpr SpringParams Gentle()
	{
		return {120.f, 16.f, 1.f, 0.001f, 0.001f};
	}
};

// Kinetic scrolling preset, shared by the files main window and the
// properties pages: loose enough to feel like a glide, damped for exactly
// one mild settle past the target. The rest epsilons (0.5 DIP / 2 DIP/s)
// make the settle visually imperceptible yet terminating.
export inline constexpr SpringParams kScrollSpring{260.f, 30.f, 1.f, 0.5f, 2.f};

// Advance a scalar spring one frame; substepped at 1/240 s maximum.
export inline void SpringStep(
	float &             value,
	float &             velocity,
	float               target,
	const SpringParams &p,
	float               dt)
{
	dt                        = (std::clamp)(dt, 0.f, 0.05f);
	constexpr float kMaxStep  = 1.f / 240.f;
	float           remaining = dt;
	while (remaining > 0.f)
	{
		const float h     = (std::min)(remaining, kMaxStep);
		remaining         -= h;
		const float force = -p.stiffness * (value - target) - p.damping * velocity;
		velocity          += (force / p.mass) * h;
		value             += velocity * h;
	}
	if (std::fabs(value - target) < p.restPosEps && std::fabs(velocity) < p.restVelEps)
	{
		value    = target;
		velocity = 0.f;
	}
}

// ---------------------------------------------------------------------------
// Stable animation identity. FNV-1a over the label, the index mixed in.
// ---------------------------------------------------------------------------

export struct AnimId
{
	uint64_t value{0};

	static constexpr uint64_t Hash(std::string_view label)
	{
		uint64_t h = 14695981039346656037ull;
		for (char c: label)
		{
			h ^= static_cast<uint8_t>(c);
			h *= 1099511628211ull;
		}
		return h;
	}

	static constexpr AnimId Make(std::string_view label, int index = 0)
	{
		uint64_t h = Hash(label);
		h          ^= static_cast<uint64_t>(index) + 0x9e3779b97f4a7c15ull;
		h          *= 1099511628211ull;
		return {h};
	}

	static constexpr uint64_t HashWide(std::wstring_view text)
	{
		uint64_t h = 14695981039346656037ull;
		for (wchar_t c: text)
		{
			h ^= static_cast<uint16_t>(c);
			h *= 1099511628211ull;
		}
		return h;
	}

	static constexpr AnimId MakeKey(std::string_view label, uint64_t key)
	{
		uint64_t h = Hash(label);
		h          ^= key + 0x9e3779b97f4a7c15ull;
		h          *= 1099511628211ull;
		return {h};
	}
};

// ---------------------------------------------------------------------------
// The immediate-mode registry.
// ---------------------------------------------------------------------------

export class Animator
{
public:
	// Call once per rendered frame BEFORE querying any animated value.
	void BeginFrame(float dt)
	{
		++frameEpoch;
		lastDt = (std::clamp)(dt, 0.f, 0.05f);
		for (auto &[key, track]: tracks)
			Advance(track, lastDt);
	}

	// Call once per frame AFTER all queries: collects resting tracks that
	// dynamic layouts have stopped touching.
	void EndFrame()
	{
		for (auto it = tracks.begin(); it != tracks.end();)
		{
			const Track &t = it->second;
			if (t.atRest && frameEpoch >= t.lastTouched + 2)
				it = tracks.erase(it);
			else
				++it;
		}
	}

	[[nodiscard]] bool HasActiveAnimations() const
	{
		if (!animationsEnabled) return false;
		for (const auto &[key, track]: tracks)
			if (!track.atRest) return true;
		return false;
	}

	void SetAnimationsEnabled(bool enabled)
	{
		animationsEnabled = enabled;
	}

	[[nodiscard]] bool AnimationsEnabled() const
	{
		return animationsEnabled;
	}

	// Force the initial value a track takes when it is next created.
	// Seeds persist until consumed (erased on use), so calling Seed during
	// message processing before the next render frame is safe.
	void Seed(AnimId id, float v)
	{
		if (!tracks.count(id.value)) seeds[id.value] = {v, 0.f, 0.f, 0.f, 1};
	}

	void Seed(AnimId id, const Color &c)
	{
		if (!tracks.count(id.value)) seeds[id.value] = {c.r, c.g, c.b, c.a, 4};
	}

	void Seed(AnimId id, const Rect &r)
	{
		if (!tracks.count(id.value)) seeds[id.value] = {r.x, r.y, r.w, r.h, 4};
	}

	// Force a spring track to its target with zero velocity. If the track does
	// not exist yet, the value is seeded so first access materializes at target.
	void SnapSpring(AnimId id, float target)
	{
		if (auto it = tracks.find(id.value); it != tracks.end())
		{
			Track &t      = it->second;
			t.current[0]  = target;
			t.target[0]   = target;
			t.velocity[0] = 0.f;
			t.atRest      = true;
			return;
		}
		Seed(id, target);
	}

	// Restart a tween from an explicit value regardless of whether the track
	// exists yet — the entrance-animation primitive used by callers that
	// trigger transitions outside the draw pass (e.g. wallpaper switching).
	void RestartTween(AnimId id, float startValue)
	{
		if (auto it = tracks.find(id.value); it != tracks.end())
		{
			Track &t     = it->second;
			t.current[0] = startValue;
			t.start[0]   = startValue;
			t.elapsed    = 0.f;
			t.atRest     = false;
			return;
		}
		Seed(id, startValue);
	}

	// Rect analogue: reborns an existing rect tween at an explicit rectangle.
	// Quick Look uses this when a fresh open must morph from a NEW anchor row
	// even though the previous close-fade track still exists (Seed is a no-op
	// for live tracks).
	void RestartTween(AnimId id, const Rect &startRect)
	{
		if (auto it = tracks.find(id.value); it != tracks.end())
		{
			Track &     t    = it->second;
			const float v[4] = {startRect.x, startRect.y, startRect.w, startRect.h};
			for (int i = 0; i < 4; ++i)
			{
				t.current[i] = v[i];
				t.start[i]   = v[i];
			}
			t.elapsed = 0.f;
			t.atRest  = false;
			return;
		}
		Seed(id, startRect);
	}

	// --- tweens --------------------------------------------------------------

	float TweenFloat(AnimId id, float target, float duration, const Easing &curve)
	{
		Track &t = Access(id, Channels::Scalar, Kind::Tween, &target, 1);
		return TweenDrive(t, target, duration, curve);
	}

	Color TweenColor(AnimId id, Color target, float duration, const Easing &curve)
	{
		Track &t     = Access(id, Channels::Color, Kind::Tween, &target.r, 4);
		float  tv[4] = {target.r, target.g, target.b, target.a};
		TweenDrive4(t, tv, duration, curve);
		return Color{t.current[0], t.current[1], t.current[2], t.current[3]};
	}

	Rect TweenRect(AnimId id, Rect target, float duration, const Easing &curve)
	{
		Track &t     = Access(id, Channels::Rect, Kind::Tween, &target.x, 4);
		float  tv[4] = {target.x, target.y, target.w, target.h};
		TweenDrive4(t, tv, duration, curve);
		return Rect{t.current[0], t.current[1], t.current[2], t.current[3]};
	}

	// --- springs -------------------------------------------------------------

	float SpringFloat(AnimId id, float target, const SpringParams &params)
	{
		Track &t = Access(id, Channels::Scalar, Kind::Spring, &target, 1);
		t.spring = params;
		if (!animationsEnabled)
		{
			t.current[0]  = target;
			t.velocity[0] = 0.f;
			t.target[0]   = target;
			t.atRest      = true;
			return target;
		}
		if (t.target[0] != target)
			t.target[0] = target; // retarget keeps velocity — seamless interrupt
		t.atRest = (t.velocity[0] == 0.f && t.current[0] == t.target[0]);
		return t.current[0];
	}

	Rect SpringRect(AnimId id, Rect target, const SpringParams &params)
	{
		Track &t    = Access(id, Channels::Rect, Kind::Spring, &target.x, 4);
		t.spring    = params;
		float tv[4] = {target.x, target.y, target.w, target.h};
		if (!animationsEnabled)
		{
			for (int i = 0; i < 4; ++i)
			{
				t.current[i]  = tv[i];
				t.velocity[i] = 0.f;
				t.target[i]   = tv[i];
			}
			t.atRest = true;
			return target;
		}
		bool rest = true;
		for (int i = 0; i < 4; ++i)
		{
			if (t.target[i] != tv[i]) t.target[i] = tv[i];
			if (t.velocity[i] != 0.f || t.current[i] != t.target[i]) rest = false;
		}
		t.atRest = rest;
		return Rect{t.current[0], t.current[1], t.current[2], t.current[3]};
	}

	[[nodiscard]] size_t TrackCount() const
	{
		return tracks.size();
	}

private:
	enum class Kind : uint8_t { Tween, Spring };

	enum class Channels : uint8_t { Scalar = 1, Rect = 4, Color = 4 };

	struct SeedValue
	{
		float   v[4]{};
		uint8_t count{0};
	};

	struct Track
	{
		Kind         kind{Kind::Tween};
		uint8_t      channels{1};
		bool         isColor{false};
		bool         atRest{true};
		float        current[4]{};
		float        target[4]{};
		float        velocity[4]{};
		// tween state
		float        start[4]{};
		float        elapsed{0.f};
		float        duration{0.15f};
		Easing       curve{};
		// spring state
		SpringParams spring{};
		uint64_t     lastTouched{0};
	};

	std::unordered_map<uint64_t, Track>     tracks;
	std::unordered_map<uint64_t, SeedValue> seeds;
	uint64_t                                frameEpoch{0};
	float                                   lastDt{0.f};
	bool                                    animationsEnabled{true};

	Track &Access(
		AnimId       id,
		Channels     channels,
		Kind         kind,
		const float *initial,
		int          count)
	{
		auto it = tracks.find(id.value);
		if (it == tracks.end())
		{
			Track t{};
			t.kind     = kind;
			t.channels = static_cast<uint8_t>(channels);
			t.isColor  = channels == Channels::Color;
			for (int i = 0; i < count; ++i)
			{
				t.current[i] = initial[i];
				t.target[i]  = initial[i];
				t.start[i]   = initial[i];
			}
			// First-appearance semantics: materialize at the target, unless a
			// Seed redirects the birth value (explicit entrance animations).
			if (auto seedIt = seeds.find(id.value); seedIt != seeds.end())
			{
				for (int i = 0; i < count && i < seedIt->second.count; ++i)
				{
					t.current[i] = seedIt->second.v[i];
					// The seed is the birth value AND the interpolation start;
					// otherwise the first advance would snap back to target.
					t.start[i]   = seedIt->second.v[i];
				}
				t.atRest = false;
				seeds.erase(seedIt);
			}
			t.lastTouched = frameEpoch;
			it            = tracks.emplace(id.value, t).first;
		}
		it->second.lastTouched = frameEpoch;
		return it->second;
	}

	// Advance every track by dt. Called once per frame inside BeginFrame so
	// multiple same-frame queries observe one consistent value.
	void Advance(Track &t, float dt)
	{
		if (t.atRest) return;
		if (!animationsEnabled)
		{
			for (int i = 0; i < 4; ++i) t.current[i] = t.target[i];
			t.atRest = true;
			return;
		}

		if (t.kind == Kind::Tween)
		{
			t.elapsed       += dt;
			const float raw = t.duration > 0.f
				                  ? (std::min)(t.elapsed / t.duration, 1.f)
				                  : 1.f;
			const float k = t.curve.Evaluate(raw);
			for (int i = 0; i < t.channels; ++i)
			{
				if (t.isColor && i < 3)
					t.current[i] = LerpLinearChannel(t.start[i], t.target[i], k);
				else
					t.current[i] = t.start[i] + (t.target[i] - t.start[i]) * k;
			}
			if (raw >= 1.f)
			{
				for (int i = 0; i < t.channels; ++i) t.current[i] = t.target[i];
				t.atRest = true;
			}
		}
		else
		{
			bool resting = true;
			for (int i = 0; i < t.channels; ++i)
			{
				SpringStep(t.current[i], t.velocity[i], t.target[i], t.spring, dt);
				if (t.velocity[i] != 0.f || t.current[i] != t.target[i]) resting = false;
			}
			t.atRest = resting;
		}
	}

	static float LerpLinearChannel(float a, float b, float t)
	{
		auto linearize = [](float v)
		{
			return std::pow((std::max)(v, 0.f), 2.2f);
		};
		auto delinearize = [](float v)
		{
			return std::pow((std::max)(v, 0.f), 1.f / 2.2f);
		};
		return delinearize(linearize(a) + (linearize(b) - linearize(a)) * t);
	}

	// Drive a scalar tween: handles retargeting, snaps when motion is disabled.
	float TweenDrive(Track &t, float tv, float duration, const Easing &curve)
	{
		if (!animationsEnabled)
		{
			t.current[0] = tv;
			t.target[0]  = tv;
			t.atRest     = true;
			return tv;
		}
		if (t.target[0] != tv)
		{
			// retarget: current value becomes the new start — no teleporting
			t.start[0]  = t.current[0];
			t.target[0] = tv;
			t.elapsed   = 0.f;
			t.atRest    = false;
		}
		// Duration/curve follow the latest call even without a retarget:
		// freshly created tracks carry only placeholder defaults otherwise.
		t.duration = duration;
		t.curve    = curve;
		return t.current[0];
	}

	void TweenDrive4(Track &t, const float *tv, float duration, const Easing &curve)
	{
		if (!animationsEnabled)
		{
			for (int i = 0; i < 4; ++i)
			{
				t.current[i] = tv[i];
				t.target[i]  = tv[i];
			}
			t.atRest = true;
			return;
		}
		bool changed = false;
		for (int i = 0; i < 4; ++i)
			if (t.target[i] != tv[i]) changed = true;
		if (changed)
		{
			for (int i = 0; i < 4; ++i)
			{
				t.start[i]  = t.current[i];
				t.target[i] = tv[i];
			}
			t.elapsed = 0.f;
			t.atRest  = false;
		}
		t.duration = duration;
		t.curve    = curve;
	}
};

// ---------------------------------------------------------------------------
// Crossfade driver for wallpaper (or any A/B bitmap) transitions.
// ---------------------------------------------------------------------------

export struct CrossfadeResult
{
	int   from{0};
	int   to{0};
	float progress{1.f}; // eased, 0 = fully `from`, 1 = fully `to`
};

// Drive an index crossfade. Call every frame with the desired index; the
// returned pair + eased progress is all the renderer needs. Retargeting mid-
// fade picks the currently dominant side as the new source, avoiding pops.
export inline CrossfadeResult DriveCrossfade(
	Animator &    anim,
	AnimId        id,
	int           currentFrom,
	int           desiredTo,
	float         duration = 0.32f,
	const Easing &curve    = ease::InOutCubic)
{
	// One query per frame: the tween either rests at 1 (fully `desiredTo`)
	// or is mid-flight after a RestartTween(…, 0.f) on index change.
	CrossfadeResult result{};
	result.from     = currentFrom;
	result.to       = desiredTo;
	result.progress = anim.TweenFloat(id, 1.f, duration, curve);
	return result;
}
