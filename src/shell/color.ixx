module;
#include <d2d1.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <variant>
#include <vector>

export module shell.color;

// ---------------------------------------------------------------------------
// Color: linear float RGBA with explicit sRGB / linear-light interpolation.
// ---------------------------------------------------------------------------
export struct Color
{
	float r{0.f}, g{0.f}, b{0.f}, a{1.f};

	static constexpr Color FromHex(unsigned rgb, float alpha = 1.f)
	{
		return {
			static_cast<float>((rgb >> 16) & 0xFF) / 255.f,
			static_cast<float>((rgb >> 8) & 0xFF) / 255.f,
			static_cast<float>(rgb & 0xFF) / 255.f,
			alpha,
		};
	}

	static constexpr Color FromRGBA(
		std::uint8_t r8,
		std::uint8_t g8,
		std::uint8_t b8,
		std::uint8_t a8 = 255)
	{
		return {
			static_cast<float>(r8) / 255.f,
			static_cast<float>(g8) / 255.f,
			static_cast<float>(b8) / 255.f,
			static_cast<float>(a8) / 255.f,
		};
	}

	constexpr Color WithAlpha(float alpha) const
	{
		return {r, g, b, alpha};
	}

	constexpr Color MulAlpha(float factor) const
	{
		return {r, g, b, a * factor};
	}

	operator D2D1_COLOR_F() const
	{
		return {r, g, b, a};
	}

	bool operator==(const Color &) const = default;

	// Interpolation in gamma-encoded sRGB space: cheap, fine within one hue family.
	static Color Lerp(Color x, Color y, float t)
	{
		t         = (std::clamp)(t, 0.f, 1.f);
		auto lerp = [t](float u, float v)
		{
			return u + (v - u) * t;
		};
		return {lerp(x.r, y.r), lerp(x.g, y.g), lerp(x.b, y.b), lerp(x.a, y.a)};
	}

	// Interpolation in linear-light space: avoids the muddy mid-point when
	// tweening dark surfaces toward saturated accents.
	static Color LerpLinear(Color x, Color y, float t)
	{
		t           = (std::clamp)(t, 0.f, 1.f);
		auto encode = [](float v)
		{
			return std::pow((std::max)(v, 0.f), 2.2f);
		};
		auto decode = [](float v)
		{
			return std::pow((std::max)(v, 0.f), 1.f / 2.2f);
		};
		auto lerp = [t](float u, float v)
		{
			return u + (v - u) * t;
		};
		return {
			decode(lerp(encode(x.r), encode(y.r))),
			decode(lerp(encode(x.g), encode(y.g))),
			decode(lerp(encode(x.b), encode(y.b))),
			lerp(x.a, y.a),
		};
	}

	// HSL lightness shift, matching the sass lighten()/darken() semantics
	// GNOME Shell uses for tile/button state fills: fraction is an absolute
	// lightness delta in [0,1] units, clamped into the gamut.
	Color Lightened(float fraction) const
	{
		return ShiftLightness(fraction);
	}

	Color Darkened(float fraction) const
	{
		return ShiftLightness(-fraction);
	}

private:
	Color ShiftLightness(float delta) const
	{
		float mx = (std::max)({r, g, b});
		float mn = (std::min)({r, g, b});
		float l  = (mx + mn) * 0.5f;
		if (mx - mn < 1e-6f)
		{
			float nl = (std::clamp)(l + delta, 0.f, 1.f);
			return {nl, nl, nl, a};
		}
		float d = mx - mn;
		float s = d / (l > 0.5f ? 2.f - mx - mn : mx + mn);
		float h = 0.f;
		if (mx == r) h = std::fmod((g - b) / d + 6.f, 6.f);
		else if (mx == g) h = (b - r) / d + 2.f;
		else h              = (r - g) / d + 4.f;
		h /= 6.f;

		float nl      = (std::clamp)(l + delta, 0.f, 1.f);
		// Recompose HSL -> RGB.
		auto  hue2rgb = [](float p, float q, float t)
		{
			if (t < 0.f) t += 1.f;
			if (t > 1.f) t -= 1.f;
			if (t < 1.f / 6.f) return p + (q - p) * 6.f * t;
			if (t < 1.f / 2.f) return q;
			if (t < 2.f / 3.f) return p + (q - p) * (2.f / 3.f - t) * 6.f;
			return p;
		};
		float q = nl < 0.5f ? nl * (1.f + s) : nl + s - nl * s;
		float p = 2.f * nl - q;
		return {
			hue2rgb(p, q, h + 1.f / 3.f),
			hue2rgb(p, q, h),
			hue2rgb(p, q, h - 1.f / 3.f),
			a,
		};
	}
};

// ---------------------------------------------------------------------------
// Gradients. Coordinates are normalized into the painted rect by default
// ([0,1]x[0,1]); absoluteCoords switches them to raw DIPs.
// ---------------------------------------------------------------------------
export struct GradientStop
{
	float offset{0.f}; // [0, 1]
	Color color{};
};

export enum class GradientExtend : std::uint8_t { Clamp, Wrap, Mirror };

export enum class GradientGamma : std::uint8_t { SRGB_2_2, Linear_1_0 };

export struct LinearGradient
{
	float                     x0{0.f}, y0{0.f}, x1{0.f}, y1{1.f};
	bool                      absoluteCoords{false};
	GradientExtend            extend{GradientExtend::Clamp};
	GradientGamma             gamma{GradientGamma::SRGB_2_2};
	std::vector<GradientStop> stops;

	// degrees: 0 = left to right, 90 = top to bottom, clockwise.
	// The axis passes through the rect center and is scaled so that the
	// [0,1] segment always spans the full bounding box in that direction.
	static LinearGradient FromAngle(
		float                               degrees,
		std::initializer_list<GradientStop> stopList)
	{
		LinearGradient g;
		g.stops.assign(stopList.begin(), stopList.end());
		constexpr float kDegToRad = 3.14159265358979323846f / 180.f;
		float           dx        = std::cos(degrees * kDegToRad);
		float           dy        = std::sin(degrees * kDegToRad);
		float           lenSq     = dx * dx + dy * dy;
		if (lenSq < 1e-6f)
		{
			g.x0 = 0.5f;
			g.y0 = 0.f;
			g.x1 = 0.5f;
			g.y1 = 1.f;
			return g;
		}
		float len     = std::sqrt(lenSq);
		dx            /= len;
		dy            /= len;
		// The [0,1] gradient segment must span the full rect in the chosen
		// direction: scale the axis so the ray from the rect center exactly
		// reaches the bounding-box edge, i.e. halfLen = 0.5 / max(|dx|, |dy|).
		float halfLen = 0.5f / (std::max)(std::fabs(dx), std::fabs(dy));
		g.x0          = 0.5f - dx * halfLen;
		g.y0          = 0.5f - dy * halfLen;
		g.x1          = 0.5f + dx * halfLen;
		g.y1          = 0.5f + dy * halfLen;
		return g;
	}

	static LinearGradient Vertical(Color top, Color bottom)
	{
		LinearGradient g;
		g.x0    = 0.5f;
		g.y0    = 0.f;
		g.x1    = 0.5f;
		g.y1    = 1.f;
		g.stops = {{0.f, top}, {1.f, bottom}};
		return g;
	}

	static LinearGradient Horizontal(Color left, Color right)
	{
		LinearGradient g;
		g.x0    = 0.f;
		g.y0    = 0.5f;
		g.x1    = 1.f;
		g.y1    = 0.5f;
		g.stops = {{0.f, left}, {1.f, right}};
		return g;
	}
};

export struct RadialGradient
{
	float                     cx{0.5f},           cy{0.5f}, rx{0.5f}, ry{0.5f};
	float                     originOffsetX{0.f}, originOffsetY{0.f};
	bool                      absoluteCoords{false};
	GradientExtend            extend{GradientExtend::Clamp};
	GradientGamma             gamma{GradientGamma::SRGB_2_2};
	std::vector<GradientStop> stops;

	static RadialGradient Centered(Color inner, Color outer, float radius = 0.5f)
	{
		RadialGradient g;
		g.cx    = 0.5f;
		g.cy    = 0.5f;
		g.rx    = radius;
		g.ry    = radius;
		g.stops = {{0.f, inner}, {1.f, outer}};
		return g;
	}
};

export using Paint = std::variant<Color, LinearGradient, RadialGradient>;

// ---------------------------------------------------------------------------
// Shadow / elevation value types.
// ---------------------------------------------------------------------------
export struct ShadowSpec
{
	Color color{Color::FromHex(0x000000, 0.36f)};
	float offsetX{0.f};
	float offsetY{6.f};
	float blurRadius{16.f};       // CSS blur-radius semantics; sigma = blurRadius * 0.5
	float spread{0.f};            // positive expands, negative contracts
	bool  excludeInterior{false}; // hollow out the interior for translucent surfaces
};

export enum class Elevation : std::uint8_t { None, Subtle, Card, Dock, Popover };

// GNOME / Libadwaita style two-layer elevation: a tight key shadow plus a
// wide soft ambient shadow. Returns false when the level casts nothing.
export inline bool ResolveElevation(Elevation level, ShadowSpec &key, ShadowSpec &ambient)
{
	switch (level)
	{
		case Elevation::Subtle:
			key = {Color::FromHex(0x000000, 0.14f), 0.f, 1.f, 3.f, 0.f, false};
			ambient = {Color::FromHex(0x000000, 0.08f), 0.f, 2.f, 8.f, 0.f, false};
			return true;
		case Elevation::Card:
			key = {Color::FromHex(0x000000, 0.20f), 0.f, 2.f, 6.f, 0.f, false};
			ambient = {Color::FromHex(0x000000, 0.10f), 0.f, 6.f, 16.f, 0.f, false};
			return true;
		case Elevation::Dock:
			key = {Color::FromHex(0x000000, 0.26f), 0.f, 3.f, 8.f, 0.f, false};
			ambient = {Color::FromHex(0x000000, 0.14f), 0.f, 10.f, 28.f, 1.f, false};
			return true;
		case Elevation::Popover:
			key = {Color::FromHex(0x000000, 0.30f), 0.f, 4.f, 10.f, 0.f, false};
			ambient = {Color::FromHex(0x000000, 0.16f), 0.f, 14.f, 36.f, 1.f, false};
			return true;
		default:
			return false;
	}
}
