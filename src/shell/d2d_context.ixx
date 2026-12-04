//
// Created by jimmy on 2026/11/27.
//
module;
#include <Windows.h>
#include <shellapi.h>
#include <commctrl.h>
#include <commoncontrols.h>
#include <d2d1.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <numbers>
#include <string>
#include <string_view>
#include <variant>
#include <vector>
export module shell.d2d;
import shell.layout;
import shell.color;
import shell.svg;
import shell.shadow;

export enum class TextAlign { Left, Center, Right };

export enum class FontWeight { Regular, Medium, SemiBold, Bold };

// ---------------------------------------------------------------------------
// Render state RAII guards. All of them are 100% pure Direct2D 1.0:
// layers are always pooled real ID2D1Layer objects (never the nullptr
// shorthand, which is a D2D 1.1-only convenience).
// ---------------------------------------------------------------------------
export struct ScopedTransform;
export struct ScopedClip;
export struct ScopedOpacity;
export struct ScopedRoundedClip;

export struct D2DContext
{
	// Device-independent factories. d2dFactory is the 1.0 base and is always
	// valid after InitIndependent; d2dFactory1 is the 1.1 derivation used only
	// for the Flip-Model swapchain path (null when forced or unavailable).
	Microsoft::WRL::ComPtr<ID2D1Factory> d2dFactory;
	Microsoft::WRL::ComPtr<ID2D1Factory1> d2dFactory1;
	Microsoft::WRL::ComPtr<IDWriteFactory> dwFactory;
	Microsoft::WRL::ComPtr<IWICImagingFactory> wicFactory;
	Microsoft::WRL::ComPtr<ID2D1StrokeStyle> roundStroke;
	Microsoft::WRL::ComPtr<ID2D1PathGeometry> unitPowerArc;
	Microsoft::WRL::ComPtr<ID2D1PathGeometry> unitSpeaker;
	// filled speaker silhouette, unit box
	Microsoft::WRL::ComPtr<ID2D1PathGeometry> unitVolumeArc;
	// hollow quarter-ish arc, unit radius
	Microsoft::WRL::ComPtr<ID2D1PathGeometry> unitBolt; // filled lightning bolt, unit box

	// Device-dependent targets. renderTarget is the 1.0-typed interface every
	// drawing primitive goes through. In the primary path it aliases
	// d2dContext (1.1, swapchain); in the --d2d10 fallback it aliases
	// hwndTarget; in tests it aliases an externally adopted WIC target.
	Microsoft::WRL::ComPtr<ID2D1RenderTarget>     renderTarget;
	Microsoft::WRL::ComPtr<ID3D11Device>          d3dDevice;
	Microsoft::WRL::ComPtr<ID2D1Device>           d2dDevice;
	Microsoft::WRL::ComPtr<ID2D1DeviceContext>    d2dContext;
	Microsoft::WRL::ComPtr<IDXGISwapChain1>       swapChain;
	Microsoft::WRL::ComPtr<ID2D1Bitmap1>          targetBitmap;
	Microsoft::WRL::ComPtr<ID2D1HwndRenderTarget> hwndTarget;

	// --- transparent-surface device objects (independent #dash window) ---
	// Composition path (D2D 1.1): the swapchain is premultiplied-alpha and
	// bound to a DirectComposition visual rooted at the window. Layered
	// fallback (pure D2D 1.0): an ID2D1DCRenderTarget drawing into a 32bpp
	// top-down DIB section, pushed to the window with UpdateLayeredWindow.
	Microsoft::WRL::ComPtr<IDCompositionDevice> dcompDevice;
	Microsoft::WRL::ComPtr<IDCompositionTarget> dcompTarget;
	Microsoft::WRL::ComPtr<IDCompositionVisual> dcompVisual;
	Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> dcTarget;
	HDC                                         dibDC{nullptr};
	HBITMAP                                     dibBitmap{nullptr};
	HBITMAP                                     dibOldBitmap{nullptr};
	void *                                      dibBits{nullptr};
	UINT                                        dibWidth{0};
	UINT                                        dibHeight{0};

	UINT64 epoch{1};
	float  currentDpi{96.f};
	bool   forceD2D10{false};
	bool   externalTarget{false};
	// Opt-in transparent surface mode: HWNDs created with WS_EX_NOREDIRECTIONBITMAP
	// (composition) or WS_EX_LAYERED (D2D 1.0 fallback) show per-pixel alpha.
	bool   transparentSurface{false};
	bool   usingLayeredDc{false};
	// True while the hardware VSync swapchain path is active; false in the
	// pure D2D 1.0 Hwnd fallback (used by main.cpp for DwmFlush frame pacing).
	bool   usingSwapChain{false};

	HRESULT InitIndependent(bool preferD2D10 = false, bool transparent = false);

	HRESULT EnsureTarget(HWND hwnd);

	void AdoptExternalTarget(ID2D1RenderTarget *rt);

	void Resize(UINT width, UINT height);

	void SetDpi(float dpi);

	bool BeginFrame(HWND hwnd);

	void EndFrame();

	void Clear(unsigned rgb, float alpha = 1.f);

	void Clear(const Color &c);

	// --- painting (Paint overloads; legacy (rgb, alpha) forwarders below) ---
	void FillRect(Rect rect, const Paint &paint);

	void FillRoundRect(Rect rect, float radius, const Paint &paint);

	void DrawRoundRect(Rect rect, float radius, const Paint &paint, float stroke = 1.f);

	void FillCircle(float cx, float cy, float r, const Paint &paint);

	void DrawCircle(float cx, float cy, float r, const Paint &paint, float stroke = 1.5f);

	void DrawLine(
		float        x1,
		float        y1,
		float        x2,
		float        y2,
		const Paint &paint,
		float        stroke = 1.5f);

	void DrawLabel(
		Rect              rect,
		std::wstring_view text,
		float             fontSize,
		const Paint &     paint,
		TextAlign         align  = TextAlign::Left,
		FontWeight        weight = FontWeight::Regular);

	// --- legacy flat-color forwarders (kept source-compatible) ---
	void FillRect(Rect rect, unsigned rgb, float alpha)
	{
		FillRect(rect, Paint{Color::FromHex(rgb, alpha)});
	}

	void FillRoundRect(Rect rect, float radius, unsigned rgb, float alpha)
	{
		FillRoundRect(rect, radius, Paint{Color::FromHex(rgb, alpha)});
	}

	void DrawRoundRect(
		Rect     rect,
		float    radius,
		unsigned rgb,
		float    alpha,
		float    stroke = 1.f)
	{
		DrawRoundRect(rect, radius, Paint{Color::FromHex(rgb, alpha)}, stroke);
	}

	void FillCircle(float cx, float cy, float r, unsigned rgb, float alpha)
	{
		FillCircle(cx, cy, r, Paint{Color::FromHex(rgb, alpha)});
	}

	void DrawCircle(
		float    cx,
		float    cy,
		float    r,
		unsigned rgb,
		float    alpha,
		float    stroke = 1.5f)
	{
		DrawCircle(cx, cy, r, Paint{Color::FromHex(rgb, alpha)}, stroke);
	}

	void DrawLine(
		float    x1,
		float    y1,
		float    x2,
		float    y2,
		unsigned rgb,
		float    alpha,
		float    stroke = 1.5f)
	{
		DrawLine(x1, y1, x2, y2, Paint{Color::FromHex(rgb, alpha)}, stroke);
	}

	void DrawLabel(
		Rect              rect,
		std::wstring_view text,
		float             fontSize,
		unsigned          rgb,
		float             alpha  = 1.f,
		TextAlign         align  = TextAlign::Left,
		FontWeight        weight = FontWeight::Regular)
	{
		DrawLabel(rect, text, fontSize, Paint{Color::FromHex(rgb, alpha)}, align, weight);
	}

	void DrawPowerGlyph(
		float    cx,
		float    cy,
		float    size,
		unsigned rgb,
		float    alpha  = 0.92f,
		float    stroke = 1.7f);

	void DrawSwitchDesktopGlyph(
		float    cx,
		float    cy,
		float    size,
		unsigned rgb,
		float    alpha  = 0.92f,
		float    stroke = 1.6f);

	// GNOME symbolic system-status glyphs (Adwaita symbolic language: flat
	// monochrome silhouettes + thin round-cap strokes).
	void DrawSymbolicVolume(
		float    cx,
		float    cy,
		float    size,
		int      tier,
		unsigned rgb,
		float    alpha = 0.92f);

	void DrawSymbolicWifi(
		float    cx,
		float    cy,
		float    size,
		int      bars,
		bool     offline,
		unsigned rgb,
		float    alpha = 0.92f);

	void DrawSymbolicEthernet(
		float    cx,
		float    cy,
		float    size,
		unsigned rgb,
		float    alpha = 0.92f);

	void DrawSymbolicBattery(
		float    cx,
		float    cy,
		float    size,
		int      percent,
		bool     charging,
		unsigned rgb,
		float    alpha = 0.92f);

	void DrawSymbolicBrightness(
		float    cx,
		float    cy,
		float    size,
		unsigned rgb,
		float    alpha = 0.92f);

	void DrawSymbolicKeyboard(
		float    cx,
		float    cy,
		float    size,
		unsigned rgb,
		float    alpha = 0.92f);

	bool DrawExeIcon(
		Rect              rect,
		std::wstring_view exePath,
		float             alpha     = 1.f,
		int               iconIndex = 0);

	bool DrawFileIcon(
		Rect              rect,
		std::wstring_view path,
		bool              isDirectory,
		float             alpha = 1.f);

	bool DrawSvgWallpaperCover(Rect rect, UINT resourceId, float alpha = 1.f);

	// Generic bitmap paint/upload for caller-owned bitmaps (M3 Quick Look).
	// Bitmaps are device-dependent: callers bind them to `epoch` and discard
	// them when the epoch rolls, so no epoch argument is needed here — a
	// bitmap from a dead target simply fails creation upstream.
	bool DrawBitmap(Rect rect, ID2D1Bitmap *bitmap, float alpha = 1.f);

	// Uploads raw 32bppPBGRA pixels into a device bitmap on the CURRENT
	// render target (WIC-source-independent; the Quick Look preview pipeline
	// decodes on its worker thread and only uploads here, UI-thread-side).
	Microsoft::WRL::ComPtr<ID2D1Bitmap> CreateBitmapFromMemory(
		const void *bgraPixels,
		UINT        width,
		UINT        height);

	// `monospace` switches to Cascadia Mono with a Consolas fallback (the
	// files path-edit control); every other caller keeps the Segoe UI stack.
	float MeasureTextWidth(
		std::wstring_view text,
		float             fontSize,
		FontWeight        weight    = FontWeight::Regular,
		bool              monospace = false);

	// Tier 1 soft shadows (pure D2D 1.0 nine-slice). The mask bitmap carries
	// only alpha, so shadow colour/opacity animation is a plain brush recolor.
	void DrawShadow(Rect rect, float radius, const ShadowSpec &spec);

	void DrawElevation(Rect rect, float radius, Elevation level, float intensity = 1.f);

	// --- render state stack factories (pure D2D 1.0) ---
	ScopedTransform PushTransform(D2D1_MATRIX_3X2_F local);

	ScopedTransform PushTranslate(float dx, float dy);

	ScopedTransform PushScale(float sx, float sy, float pivotX, float pivotY);

	ScopedTransform PushRotate(float degrees, float pivotX, float pivotY);

	ScopedClip PushClip(Rect rect, bool antialiased = false);

	ScopedOpacity PushOpacity(float opacity);

	ScopedRoundedClip PushRoundedClip(Rect rect, float radius, float opacity = 1.f);

private:
	friend struct ScopedTransform;
	friend struct ScopedClip;
	friend struct ScopedOpacity;
	friend struct ScopedRoundedClip;

	struct FormatEntry
	{
		float                                     size;
		FontWeight                                weight;
		TextAlign                                 align;
		bool                                      monospace{false};
		Microsoft::WRL::ComPtr<IDWriteTextFormat> format;
	};

	struct IconEntry
	{
		std::wstring                        path;
		int                                 iconIndex{0};
		Microsoft::WRL::ComPtr<ID2D1Bitmap> bitmap;
		bool                                tried{false};
	};

	struct ShellIconEntry
	{
		int                                 sysIconIndex{-1};
		Microsoft::WRL::ComPtr<ID2D1Bitmap> bitmap;
	};

	struct SvgWallpaperEntry
	{
		UINT                                id;
		float                               w{};
		float                               h{};
		Microsoft::WRL::ComPtr<ID2D1Bitmap> bitmap;
	};

	// Gradient brushes are cached by their stop collection (the expensive
	// part); per-geometry endpoints are mutated on the cached brush each use.
	struct GradientCacheEntry
	{
		std::uint64_t                                       hash{};
		bool                                                radial{};
		GradientGamma                                       gamma{};
		GradientExtend                                      extend{};
		std::vector<GradientStop>                           stops;
		Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> collection;
		Microsoft::WRL::ComPtr<ID2D1Brush>                  brush;
		std::uint64_t                                       lastUse{};
	};

	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> solidBrush;
	std::vector<FormatEntry>                     formats;
	std::vector<IconEntry>                       icons;
	std::vector<SvgWallpaperEntry>               svgWallpapers;
	std::vector<ShellIconEntry>                  shellIcons;
	std::vector<GradientCacheEntry>              gradientCache;
	std::uint64_t                                gradientClock{0};
	ShadowPatchCache                             shadowCache;

	// Pooled ID2D1Layer objects. D2D 1.0 requires a real layer pointer for
	// PushLayer, so layers are created once per depth level and reused.
	std::vector<Microsoft::WRL::ComPtr<ID2D1Layer> > layerPool;
	int                                              activeLayerDepth{0};

	HWND boundHwnd{nullptr};

	HRESULT BindSwapChainTarget(HWND hwnd);

	HRESULT CreateHwndFallback(HWND hwnd);

	HRESULT CreateLayeredDcTarget(HWND hwnd);

	void ReleaseLayeredDcResources();

	void ReleaseDeviceResources();

	ID2D1SolidColorBrush *SolidBrush(const Color &c);

	ID2D1Brush *ResolveBrush(const Paint &paint, Rect bounds);

	ID2D1Brush *ResolveLinear(const LinearGradient &g, Rect bounds);

	ID2D1Brush *ResolveRadial(const RadialGradient &g, Rect bounds);

	ID2D1Layer *AcquirePooledLayer();

	void ReleasePooledLayer();

	bool DrawShadowWithCache(Rect base, float radius, const ShadowSpec &spec);

	IDWriteTextFormat *Format(float size, FontWeight weight, TextAlign align);

	ID2D1Bitmap *IconBitmap(std::wstring_view exePath, int iconIndex = 0);

	ID2D1Bitmap *ShellFileIconBitmap(std::wstring_view path, bool isDirectory);

	ID2D1Bitmap *SvgWallpaperBitmap(UINT resourceId, float w, float h);

	void DiscardTarget();

public:
	// Monospace text output (files path edit). Cascadia Mono with a Consolas
	// fallback; legacy call sites keep the Segoe UI stack untouched.
	void DrawLabelMono(
		Rect              rect,
		std::wstring_view text,
		float             fontSize,
		unsigned          rgb,
		float             alpha = 1.f,
		TextAlign         align = TextAlign::Left);

private:
	IDWriteTextFormat *FormatMono(float size, TextAlign align);
};

// ---------------------------------------------------------------------------
// ScopedTransform: restores the previous transform on destruction.
// Local matrices are pre-multiplied (local * prev) matching D2D row-vector
// semantics so the local transform is applied in the parent's coordinate
// space.
// ---------------------------------------------------------------------------
export struct ScopedTransform
{
	D2DContext *      ctx{};
	D2D1_MATRIX_3X2_F prev{};
	bool              active{false};

	ScopedTransform() = default;

	ScopedTransform(D2DContext &c, D2D1_MATRIX_3X2_F local) : ctx(&c)
	{
		if (!ctx->renderTarget) return;
		ctx->renderTarget->GetTransform(&prev);
		ctx->renderTarget->SetTransform(local * prev);
		active = true;
	}

	ScopedTransform(const ScopedTransform &) = delete;

	ScopedTransform &operator=(const ScopedTransform &) = delete;

	~ScopedTransform()
	{
		if (active && ctx->renderTarget) ctx->renderTarget->SetTransform(prev);
	}
};

export struct ScopedClip
{
	D2DContext *ctx{};
	bool        active{false};

	ScopedClip() = default;

	ScopedClip(D2DContext &c, Rect rect, bool antialiased) : ctx(&c)
	{
		if (!ctx->renderTarget) return;
		ctx->renderTarget->PushAxisAlignedClip(
			rect,
			antialiased
				? D2D1_ANTIALIAS_MODE_PER_PRIMITIVE
				: D2D1_ANTIALIAS_MODE_ALIASED);
		active = true;
	}

	ScopedClip(const ScopedClip &) = delete;

	ScopedClip &operator=(const ScopedClip &) = delete;

	~ScopedClip()
	{
		if (active && ctx->renderTarget) ctx->renderTarget->PopAxisAlignedClip();
	}
};

export struct ScopedOpacity
{
	D2DContext *ctx{};
	bool        pushed{false};

	ScopedOpacity() = default;

	ScopedOpacity(D2DContext &c, float opacity, ID2D1Geometry *mask = nullptr) : ctx(&c)
	{
		if (!ctx->renderTarget) return;
		opacity = (std::clamp)(opacity, 0.f, 1.f);
		// Degenerate fast path: an (almost) opaque, unmasked layer adds nothing.
		if (opacity >= 0.999f && !mask) return;
		ID2D1Layer *layer = ctx->AcquirePooledLayer();
		if (!layer) return;
		D2D1_LAYER_PARAMETERS params{};
		params.contentBounds     = D2D1::InfiniteRect();
		params.geometricMask     = mask;
		params.maskAntialiasMode = D2D1_ANTIALIAS_MODE_PER_PRIMITIVE;
		params.maskTransform     = D2D1::Matrix3x2F::Identity();
		params.opacity           = opacity;
		params.opacityBrush      = nullptr;
		params.layerOptions      = D2D1_LAYER_OPTIONS_NONE;
		ctx->renderTarget->PushLayer(&params, layer);
		pushed = true;
	}

	explicit operator bool() const
	{
		return pushed;
	}

	ScopedOpacity(const ScopedOpacity &) = delete;

	ScopedOpacity &operator=(const ScopedOpacity &) = delete;

	~ScopedOpacity()
	{
		if (pushed && ctx->renderTarget)
		{
			ctx->renderTarget->PopLayer();
			ctx->ReleasePooledLayer();
		}
	}
};

export struct ScopedRoundedClip
{
	D2DContext *                                          ctx{};
	bool                                                  pushed{false};
	Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> geom;

	ScopedRoundedClip() = default;

	ScopedRoundedClip(D2DContext &c, Rect rect, float radius, float opacity) : ctx(&c)
	{
		if (!ctx->d2dFactory || !ctx->renderTarget) return;
		if (FAILED(
			ctx->d2dFactory->CreateRoundedRectangleGeometry(
				D2D1::RoundedRect(rect, radius, radius), geom.GetAddressOf())))
			return;
		opacity           = (std::clamp)(opacity, 0.f, 1.f);
		ID2D1Layer *layer = ctx->AcquirePooledLayer();
		if (!layer) return;
		D2D1_LAYER_PARAMETERS params{};
		params.contentBounds     = D2D1::InfiniteRect();
		params.geometricMask     = geom.Get();
		params.maskAntialiasMode = D2D1_ANTIALIAS_MODE_PER_PRIMITIVE;
		params.maskTransform     = D2D1::Matrix3x2F::Identity();
		params.opacity           = opacity;
		params.opacityBrush      = nullptr;
		params.layerOptions      = D2D1_LAYER_OPTIONS_NONE;
		ctx->renderTarget->PushLayer(&params, layer);
		pushed = true;
	}

	ScopedRoundedClip(const ScopedRoundedClip &) = delete;

	ScopedRoundedClip &operator=(const ScopedRoundedClip &) = delete;

	~ScopedRoundedClip()
	{
		if (pushed && ctx->renderTarget)
		{
			ctx->renderTarget->PopLayer();
			ctx->ReleasePooledLayer();
		}
	}
};

inline ScopedTransform D2DContext::PushTransform(D2D1_MATRIX_3X2_F local)
{
	return ScopedTransform(*this, local);
}

inline ScopedTransform D2DContext::PushTranslate(float dx, float dy)
{
	return ScopedTransform(*this, D2D1::Matrix3x2F::Translation(dx, dy));
}

inline ScopedTransform D2DContext::PushScale(
	float sx,
	float sy,
	float pivotX,
	float pivotY)
{
	// Row-vector semantics: in the product A * B the LEFT matrix applies
	// first. Scaling about a pivot therefore translates the pivot to the
	// origin FIRST, scales, then translates back:
	//   p' = (p - c) * S + c   ⇔   T(-c) * S * T(c)
	return ScopedTransform(
		*this,
		D2D1::Matrix3x2F::Translation(-pivotX, -pivotY) *
		D2D1::Matrix3x2F::Scale(sx, sy) *
		D2D1::Matrix3x2F::Translation(pivotX, pivotY));
}

inline ScopedTransform D2DContext::PushRotate(float degrees, float pivotX, float pivotY)
{
	return ScopedTransform(
		*this,
		D2D1::Matrix3x2F::Translation(-pivotX, -pivotY) *
		D2D1::Matrix3x2F::Rotation(degrees) *
		D2D1::Matrix3x2F::Translation(pivotX, pivotY));
}

inline ScopedClip D2DContext::PushClip(Rect rect, bool antialiased)
{
	return ScopedClip(*this, rect, antialiased);
}

inline ScopedOpacity D2DContext::PushOpacity(float opacity)
{
	return ScopedOpacity(*this, opacity);
}

inline ScopedRoundedClip D2DContext::PushRoundedClip(
	Rect  rect,
	float radius,
	float opacity)
{
	return ScopedRoundedClip(*this, rect, radius, opacity);
}

module :private;

static DWRITE_FONT_WEIGHT ToDWriteWeight(FontWeight weight)
{
	switch (weight)
	{
		case FontWeight::Medium:
			return DWRITE_FONT_WEIGHT_MEDIUM;
		case FontWeight::SemiBold:
			return DWRITE_FONT_WEIGHT_SEMI_BOLD;
		case FontWeight::Bold:
			return DWRITE_FONT_WEIGHT_BOLD;
		default:
			return DWRITE_FONT_WEIGHT_REGULAR;
	}
}

static D2D1_EXTEND_MODE ToExtendMode(GradientExtend extend)
{
	switch (extend)
	{
		case GradientExtend::Wrap:
			return D2D1_EXTEND_MODE_WRAP;
		case GradientExtend::Mirror:
			return D2D1_EXTEND_MODE_MIRROR;
		default:
			return D2D1_EXTEND_MODE_CLAMP;
	}
}

static D2D1_GAMMA ToGamma(GradientGamma gamma)
{
	return gamma == GradientGamma::Linear_1_0 ? D2D1_GAMMA_1_0 : D2D1_GAMMA_2_2;
}

static std::uint64_t HashGradientStops(const std::vector<GradientStop> &stops)
{
	// FNV-1a over raw float bits; exact comparison in the cache entry
	// guards against collisions, so this only needs to distribute well.
	std::uint64_t h   = 14695981039346656037ull;
	auto          mix = [&h](std::uint64_t bits)
	{
		h ^= bits;
		h *= 1099511628211ull;
	};
	for (const auto &s: stops)
	{
		std::uint32_t obits;
		std::memcpy(&obits, &s.offset, sizeof(obits));
		mix(obits);
		for (float v: {s.color.r, s.color.g, s.color.b, s.color.a})
		{
			std::uint32_t bits;
			std::memcpy(&bits, &v, sizeof(bits));
			mix(bits);
		}
	}
	return h;
}

static bool StopsEqual(
	const std::vector<GradientStop> &a,
	const std::vector<GradientStop> &b)
{
	if (a.size() != b.size()) return false;
	for (size_t i = 0; i < a.size(); ++i)
		if (a[i].offset != b[i].offset || !(a[i].color == b[i].color)) return false;
	return true;
}

// Normalize a user stop list into a strictly valid D2D 1.0 collection:
// at least two stops, clamped to [0,1] and sorted ascending.
static std::vector<D2D1_GRADIENT_STOP> NormalizeStops(
	const std::vector<GradientStop> &input)
{
	std::vector<GradientStop> stops = input;
	if (stops.empty())
		stops = {{0.f, Color::FromHex(0x000000)}, {1.f, Color::FromHex(0x000000)}};
	else if (stops.size() == 1)
		stops.push_back({1.f, stops[0].color});

	for (auto &s: stops)
		s.offset = (std::clamp)(s.offset, 0.f, 1.f);
	std::stable_sort(
		stops.begin(),
		stops.end(),
		[](const GradientStop &a, const GradientStop &b)
		{
			return a.offset < b.offset;
		});

	std::vector<D2D1_GRADIENT_STOP> out;
	out.reserve(stops.size());
	for (const auto &s: stops)
		out.push_back({s.offset, static_cast<D2D1_COLOR_F>(s.color)});
	return out;
}

HRESULT D2DContext::InitIndependent(bool preferD2D10, bool transparent)
{
	forceD2D10         = preferD2D10;
	transparentSurface = transparent;

	if (!preferD2D10)
	{
		if (SUCCEEDED(
			D2D1CreateFactory(
				D2D1_FACTORY_TYPE_SINGLE_THREADED,
				__uuidof(ID2D1Factory1),
				nullptr,
				reinterpret_cast<void**>(d2dFactory1.GetAddressOf()))))
		{
			d2dFactory = d2dFactory1;
		}
	}
	if (!d2dFactory)
	{
		// Pure D2D 1.0 fallback factory.
		HRESULT hr = D2D1CreateFactory(
			D2D1_FACTORY_TYPE_SINGLE_THREADED,
			__uuidof(ID2D1Factory),
			nullptr,
			reinterpret_cast<void **>(d2dFactory.GetAddressOf()));
		if (FAILED(hr)) return hr;
	}

	d2dFactory->CreateStrokeStyle(
		D2D1::StrokeStyleProperties(
			D2D1_CAP_STYLE_ROUND,
			D2D1_CAP_STYLE_ROUND,
			D2D1_CAP_STYLE_ROUND,
			D2D1_LINE_JOIN_ROUND),
		nullptr,
		0,
		roundStroke.GetAddressOf());

	if (SUCCEEDED(d2dFactory->CreatePathGeometry(unitPowerArc.GetAddressOf())))
	{
		Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
		if (SUCCEEDED(unitPowerArc->Open(&sink)))
		{
			constexpr float kDegToRad = std::numbers::pi_v<float> / 180.f;
			float           a0        = -52.f * kDegToRad;
			float           a1        = (-52.f + 284.f) * kDegToRad;
			sink->BeginFigure(
				D2D1::Point2F(std::cos(a0), std::sin(a0)),
				D2D1_FIGURE_BEGIN_HOLLOW);
			sink->AddArc(
				D2D1::ArcSegment(
					D2D1::Point2F(std::cos(a1), std::sin(a1)),
					D2D1::SizeF(1.f, 1.f),
					0.f,
					D2D1_SWEEP_DIRECTION_CLOCKWISE,
					D2D1_ARC_SIZE_LARGE));
			sink->EndFigure(D2D1_FIGURE_END_OPEN);
			sink->Close();
		}
	}

	// Unit symbolic geometries, authored once in a [0,1] box / unit radius and
	// scaled+translated at draw time (the unitPowerArc pattern).
	if (SUCCEEDED(d2dFactory->CreatePathGeometry(unitSpeaker.GetAddressOf())))
	{
		Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
		if (SUCCEEDED(unitSpeaker->Open(&sink)))
		{
			// Speaker silhouette in a [0,1]x[0,1] box: rectangular base on the
			// left, trapezoidal cone opening to the right.
			sink->BeginFigure(D2D1::Point2F(0.00f, 0.34f), D2D1_FIGURE_BEGIN_FILLED);
			sink->AddLine(D2D1::Point2F(0.30f, 0.34f));
			sink->AddLine(D2D1::Point2F(0.78f, 0.02f));
			sink->AddLine(D2D1::Point2F(0.78f, 0.98f));
			sink->AddLine(D2D1::Point2F(0.30f, 0.66f));
			sink->AddLine(D2D1::Point2F(0.00f, 0.66f));
			sink->EndFigure(D2D1_FIGURE_END_CLOSED);
			sink->Close();
		}
	}
	if (SUCCEEDED(d2dFactory->CreatePathGeometry(unitVolumeArc.GetAddressOf())))
	{
		Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
		if (SUCCEEDED(unitVolumeArc->Open(&sink)))
		{
			// Hollow open arc of unit radius sweeping -50..+50 degrees around
			// the origin — the volume wave / wifi arc primitive.
			constexpr float kDegToRad = std::numbers::pi_v<float> / 180.f;
			float           a0        = -50.f * kDegToRad;
			float           a1        = 50.f * kDegToRad;
			sink->BeginFigure(
				D2D1::Point2F(std::cos(a0), std::sin(a0)),
				D2D1_FIGURE_BEGIN_HOLLOW);
			sink->AddArc(
				D2D1::ArcSegment(
					D2D1::Point2F(std::cos(a1), std::sin(a1)),
					D2D1::SizeF(1.f, 1.f),
					0.f,
					D2D1_SWEEP_DIRECTION_CLOCKWISE,
					D2D1_ARC_SIZE_SMALL));
			sink->EndFigure(D2D1_FIGURE_END_OPEN);
			sink->Close();
		}
	}
	if (SUCCEEDED(d2dFactory->CreatePathGeometry(unitBolt.GetAddressOf())))
	{
		Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
		if (SUCCEEDED(unitBolt->Open(&sink)))
		{
			// Lightning bolt in a [0,1] box (slightly wider stance for legibility).
			sink->BeginFigure(D2D1::Point2F(0.58f, 0.00f), D2D1_FIGURE_BEGIN_FILLED);
			sink->AddLine(D2D1::Point2F(0.14f, 0.58f));
			sink->AddLine(D2D1::Point2F(0.44f, 0.58f));
			sink->AddLine(D2D1::Point2F(0.36f, 1.00f));
			sink->AddLine(D2D1::Point2F(0.86f, 0.42f));
			sink->AddLine(D2D1::Point2F(0.55f, 0.42f));
			sink->EndFigure(D2D1_FIGURE_END_CLOSED);
			sink->Close();
		}
	}

	CoCreateInstance(
		CLSID_WICImagingFactory,
		nullptr,
		CLSCTX_INPROC_SERVER,
		__uuidof(IWICImagingFactory),
		reinterpret_cast<void **>(wicFactory.GetAddressOf()));

	return DWriteCreateFactory(
		DWRITE_FACTORY_TYPE_SHARED,
		__uuidof(IDWriteFactory),
		reinterpret_cast<IUnknown **>(dwFactory.GetAddressOf()));
}

HRESULT D2DContext::BindSwapChainTarget(HWND hwnd)
{
	if (!swapChain || !d2dContext) return E_UNEXPECTED;

	Microsoft::WRL::ComPtr<IDXGISurface> backBuffer;
	HRESULT                              hr = swapChain->GetBuffer(
		0,
		__uuidof(IDXGISurface),
		reinterpret_cast<void **>(backBuffer.GetAddressOf()));
	if (FAILED(hr)) return hr;

	float dpi                     = static_cast<float>(GetDpiForWindow(hwnd));
	currentDpi                    = dpi;
	D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
		D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
		D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
		dpi,
		dpi);

	hr = d2dContext->CreateBitmapFromDxgiSurface(
		backBuffer.Get(),
		&props,
		targetBitmap.GetAddressOf());
	if (FAILED(hr)) return hr;

	d2dContext->SetTarget(targetBitmap.Get());
	d2dContext->SetDpi(dpi, dpi);
	d2dContext->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
	d2dContext->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
	renderTarget   = d2dContext;
	usingSwapChain = true;
	return S_OK;
}

HRESULT D2DContext::CreateHwndFallback(HWND hwnd)
{
	if (!d2dFactory) return E_UNEXPECTED;

	float dpi  = static_cast<float>(GetDpiForWindow(hwnd));
	currentDpi = dpi;

	RECT rc{};
	GetClientRect(hwnd, &rc);
	UINT w = static_cast<UINT>((std::max)(1L, rc.right - rc.left));
	UINT h = static_cast<UINT>((std::max)(1L, rc.bottom - rc.top));

	// D2D1_PRESENT_OPTIONS_NONE keeps the default vblank-synchronized
	// presentation on the pure D2D 1.0 HWND render target.
	HRESULT hr = d2dFactory->CreateHwndRenderTarget(
		D2D1::RenderTargetProperties(
			D2D1_RENDER_TARGET_TYPE_DEFAULT,
			D2D1::PixelFormat(DXGI_FORMAT_UNKNOWN, D2D1_ALPHA_MODE_PREMULTIPLIED),
			dpi,
			dpi),
		D2D1::HwndRenderTargetProperties(
			hwnd,
			D2D1::SizeU(w, h),
			D2D1_PRESENT_OPTIONS_NONE),
		hwndTarget.GetAddressOf());
	if (FAILED(hr)) return hr;

	hwndTarget->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
	hwndTarget->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
	renderTarget   = hwndTarget;
	usingSwapChain = false;
	return S_OK;
}

HRESULT D2DContext::EnsureTarget(HWND hwnd)
{
	if (externalTarget) return renderTarget ? S_OK : E_UNEXPECTED;
	if (usingSwapChain && swapChain && d2dContext && targetBitmap) return S_OK;
	if (usingLayeredDc && dcTarget && renderTarget) return S_OK;
	if (!usingSwapChain && !usingLayeredDc && hwndTarget && renderTarget) return S_OK;

	boundHwnd = hwnd;
	renderTarget.Reset();
	// Pure D2D 1.0 transparent fallback never enters the swapchain chain at
	// all: a DC render target over a 32bpp DIB is the whole device story.
	if (forceD2D10 && transparentSurface)
		return CreateLayeredDcTarget(hwnd);


	if (!forceD2D10 && d2dFactory1)
	{
		static constexpr D3D_FEATURE_LEVEL kLevels[] = {
			D3D_FEATURE_LEVEL_11_1,
			D3D_FEATURE_LEVEL_11_0,
			D3D_FEATURE_LEVEL_10_1,
			D3D_FEATURE_LEVEL_10_0,
		};

		UINT    flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
		HRESULT hr    = D3D11CreateDevice(
			nullptr,
			D3D_DRIVER_TYPE_HARDWARE,
			nullptr,
			flags,
			kLevels,
			ARRAYSIZE(kLevels),
			D3D11_SDK_VERSION,
			d3dDevice.GetAddressOf(),
			nullptr,
			nullptr);
		if (FAILED(hr))
		{
			hr = D3D11CreateDevice(
				nullptr,
				D3D_DRIVER_TYPE_WARP,
				nullptr,
				flags,
				kLevels,
				ARRAYSIZE(kLevels),
				D3D11_SDK_VERSION,
				d3dDevice.GetAddressOf(),
				nullptr,
				nullptr);
		}

		bool swapchainReady = false;
		if (SUCCEEDED(hr))
		{
			Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
			hr = d3dDevice.As(&dxgiDevice);
			if (SUCCEEDED(hr) && SUCCEEDED(
				d2dFactory1->CreateDevice(dxgiDevice.Get(), d2dDevice.GetAddressOf())))
			{
				if (SUCCEEDED(
					d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE,
						d2dContext.GetAddressOf())))
				{
					Microsoft::WRL::ComPtr<IDXGIAdapter> dxgiAdapter;
					if (SUCCEEDED(dxgiDevice->GetAdapter(dxgiAdapter.GetAddressOf())))
					{
						Microsoft::WRL::ComPtr<IDXGIFactory2> dxgiFactory;
						if (SUCCEEDED(
							dxgiAdapter->GetParent(__uuidof(IDXGIFactory2),
								reinterpret_cast<void**>(dxgiFactory.GetAddressOf()))))
						{
							RECT rc{};
							GetClientRect(hwnd, &rc);
							UINT w = static_cast<UINT>((std::max)(
								1L,
								rc.right - rc.left));
							UINT h = static_cast<UINT>((std::max)(
								1L,
								rc.bottom - rc.top));

							DXGI_SWAP_CHAIN_DESC1 desc{};
							desc.Width              = w;
							desc.Height             = h;
							desc.Format             = DXGI_FORMAT_B8G8R8A8_UNORM;
							desc.SampleDesc.Count   = 1;
							desc.SampleDesc.Quality = 0;
							desc.BufferUsage        = DXGI_USAGE_RENDER_TARGET_OUTPUT;
							desc.BufferCount        = 2;
							desc.Scaling            = DXGI_SCALING_STRETCH;
							desc.SwapEffect         = DXGI_SWAP_EFFECT_FLIP_DISCARD;
							desc.AlphaMode          = transparentSurface
								                          ? DXGI_ALPHA_MODE_PREMULTIPLIED
								                          : DXGI_ALPHA_MODE_IGNORE;

							if (transparentSurface)
							{
								// DirectComposition path: the premultiplied swapchain is
								// bound to a visual rooted at the window instead of being
								// presented to it, so DWM composes per-pixel alpha.
								bool dcompReady =
										SUCCEEDED(
											DCompositionCreateDevice(
												dxgiDevice.Get(),
												__uuidof(IDCompositionDevice),
												reinterpret_cast<void**>(dcompDevice.
													GetAddressOf()))) &&
										SUCCEEDED(
											dcompDevice->CreateTargetForHwnd(hwnd, TRUE,
												dcompTarget.GetAddressOf())) &&
										SUCCEEDED(
											dcompDevice->CreateVisual(dcompVisual.
												GetAddressOf()));

								if (dcompReady && SUCCEEDED(
									dxgiFactory->CreateSwapChainForComposition(
										d3dDevice.Get(), &desc, nullptr, swapChain.
										GetAddressOf())))
								{
									if (SUCCEEDED(
											dcompVisual->SetContent(swapChain.Get())) &&
										SUCCEEDED(
											dcompTarget->SetRoot(dcompVisual.Get())) &&
										SUCCEEDED(dcompDevice->Commit()) &&
										SUCCEEDED(BindSwapChainTarget(hwnd)))
									{
										swapchainReady = true;
									}
								}

								if (!swapchainReady)
								{
									dcompVisual.Reset();
									dcompTarget.Reset();
									dcompDevice.Reset();
								}
							}
							else if (SUCCEEDED(
								dxgiFactory->CreateSwapChainForHwnd(d3dDevice.Get(), hwnd,
									&desc, nullptr, nullptr, swapChain.GetAddressOf())))
							{
								dxgiFactory->MakeWindowAssociation(
									hwnd,
									DXGI_MWA_NO_ALT_ENTER);
								swapchainReady = SUCCEEDED(BindSwapChainTarget(hwnd));
							}
						}
					}
				}
			}
		}

		if (swapchainReady) return S_OK;

		// Any failure in the 1.1 chain falls through to the pure D2D 1.0
		// HWND render target; tear down half-built device state first.
		if (d2dContext) d2dContext->SetTarget(nullptr);
		targetBitmap.Reset();
		swapChain.Reset();
		dcompVisual.Reset();
		dcompTarget.Reset();
		dcompDevice.Reset();
		d2dContext.Reset();
		d2dDevice.Reset();
		d3dDevice.Reset();
	}

	// Transparent-surface mode must never silently degrade into an opaque
	// HWND target: when the composition path failed, the correct fallback
	// is the D2D 1.0 layered-DC renderer, not the classic HWND one.
	if (transparentSurface)
		return CreateLayeredDcTarget(hwnd);

	return CreateHwndFallback(hwnd);
}

HRESULT D2DContext::CreateLayeredDcTarget(HWND hwnd)
{
	if (!d2dFactory) return E_UNEXPECTED;

	ReleaseLayeredDcResources();

	RECT rc{};
	GetClientRect(hwnd, &rc);
	UINT w = static_cast<UINT>((std::max)(1L, rc.right - rc.left));
	UINT h = static_cast<UINT>((std::max)(1L, rc.bottom - rc.top));

	float dpi  = static_cast<float>(GetDpiForWindow(hwnd));
	currentDpi = dpi;

	HDC screenDC = GetDC(nullptr);
	if (!screenDC) return E_UNEXPECTED;
	dibDC = CreateCompatibleDC(screenDC);
	ReleaseDC(nullptr, screenDC);
	if (!dibDC) return E_UNEXPECTED;

	// 32bpp BI_RGB memory layout is little-endian BGRA — exactly what
	// DXGI_FORMAT_B8G8R8A8_UNORM expects. Negative height: top-down rows.
	BITMAPINFO bmi{};
	bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
	bmi.bmiHeader.biWidth       = static_cast<LONG>(w);
	bmi.bmiHeader.biHeight      = -static_cast<LONG>(h);
	bmi.bmiHeader.biPlanes      = 1;
	bmi.bmiHeader.biBitCount    = 32;
	bmi.bmiHeader.biCompression = BI_RGB;

	dibBitmap = CreateDIBSection(dibDC, &bmi, DIB_RGB_COLORS, &dibBits, nullptr, 0);
	if (!dibBitmap || !dibBits)
	{
		ReleaseLayeredDcResources();
		return E_UNEXPECTED;
	}
	dibOldBitmap = static_cast<HBITMAP>(SelectObject(dibDC, dibBitmap));
	dibWidth     = w;
	dibHeight    = h;

	// ID2D1DCRenderTarget is a first-class D2D 1.0 citizen; every drawing
	// primitive in this context stays inside the 1.0 contract. Unlike the
	// HWND factory this one takes the properties by pointer.
	D2D1_RENDER_TARGET_PROPERTIES dcProps = D2D1::RenderTargetProperties(
		D2D1_RENDER_TARGET_TYPE_DEFAULT,
		D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
		dpi,
		dpi);
	HRESULT hr = d2dFactory->CreateDCRenderTarget(&dcProps, dcTarget.GetAddressOf());
	if (FAILED(hr))
	{
		ReleaseLayeredDcResources();
		return hr;
	}

	dcTarget->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
	renderTarget   = dcTarget;
	usingLayeredDc = true;
	usingSwapChain = false;
	return S_OK;
}

void D2DContext::ReleaseLayeredDcResources()
{
	dcTarget.Reset();
	if (dibDC && dibBitmap && dibOldBitmap)
		SelectObject(dibDC, dibOldBitmap);
	dibOldBitmap = nullptr;
	if (dibBitmap)
	{
		DeleteObject(dibBitmap);
		dibBitmap = nullptr;
	}
	if (dibDC)
	{
		DeleteDC(dibDC);
		dibDC = nullptr;
	}
	dibBits        = nullptr;
	dibWidth       = 0;
	dibHeight      = 0;
	usingLayeredDc = false;
}

void D2DContext::AdoptExternalTarget(ID2D1RenderTarget *rt)
{
	ReleaseDeviceResources();
	if (d2dContext) d2dContext->SetTarget(nullptr);
	targetBitmap.Reset();
	swapChain.Reset();
	dcompVisual.Reset();
	dcompTarget.Reset();
	dcompDevice.Reset();
	d2dContext.Reset();
	d2dDevice.Reset();
	d3dDevice.Reset();
	hwndTarget.Reset();
	ReleaseLayeredDcResources();

	renderTarget   = rt;
	externalTarget = rt != nullptr;
	usingSwapChain = false;
	currentDpi     = 96.f;
}

void D2DContext::ReleaseDeviceResources()
{
	// Everything below is device-dependent and must die with the device.
	solidBrush.Reset();
	gradientCache.clear();
	icons.clear();
	shellIcons.clear();
	svgWallpapers.clear();
	shadowCache.Reset();
	layerPool.clear();
	activeLayerDepth = 0;
}

void D2DContext::DiscardTarget()
{
	ReleaseDeviceResources();
	if (d2dContext) d2dContext->SetTarget(nullptr);
	targetBitmap.Reset();
	swapChain.Reset();
	dcompVisual.Reset();
	dcompTarget.Reset();
	dcompDevice.Reset();
	d2dContext.Reset();
	d2dDevice.Reset();
	d3dDevice.Reset();
	hwndTarget.Reset();
	ReleaseLayeredDcResources();
	renderTarget.Reset();
	usingSwapChain = false;
	++epoch;
}

void D2DContext::Resize(UINT width, UINT height)
{
	if (externalTarget || width == 0 || height == 0) return;

	if (hwndTarget && !usingSwapChain && !usingLayeredDc)
	{
		if (FAILED(hwndTarget->Resize(D2D1::SizeU(width, height))))
			DiscardTarget();
		return;
	}
	if (usingLayeredDc)
	{
		// The DIB section itself owns the backing store; recreate everything
		// at the new size on the next frame (resize is one-shot for the dash).
		DiscardTarget();
		return;
	}
	if (!swapChain || !d2dContext) return;

	d2dContext->SetTarget(nullptr);
	targetBitmap.Reset();

	HRESULT hr = swapChain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0);
	if (FAILED(hr))
	{
		DiscardTarget();
		return;
	}
	if (FAILED(BindSwapChainTarget(boundHwnd)))
		DiscardTarget();
}

void D2DContext::SetDpi(float dpi)
{
	currentDpi = dpi;
	if (d2dContext && usingSwapChain)
		d2dContext->SetDpi(dpi, dpi);
	else if (hwndTarget || usingLayeredDc)
		// The D2D 1.0 HWND/DC targets freeze their DPI at creation; recreate.
		DiscardTarget();
}

bool D2DContext::BeginFrame(HWND hwnd)
{
	if (!externalTarget && FAILED(EnsureTarget(hwnd))) return false;
	if (!renderTarget) return false;
	if (usingLayeredDc && dcTarget)
	{
		// The DIB is reused across frames: clear it explicitly, then hand the
		// memory DC to Direct2D for this frame's command stream.
		if (dibBits && dibWidth && dibHeight)
			std::memset(dibBits, 0, static_cast<size_t>(dibWidth) * dibHeight * 4);
		RECT rc{};
		GetClientRect(hwnd ? hwnd : boundHwnd, &rc);
		if (FAILED(dcTarget->BindDC(dibDC, &rc))) return false;
	}
	renderTarget->BeginDraw();
	return true;
}

void D2DContext::EndFrame()
{
	if (!renderTarget) return;

	HRESULT hr = renderTarget->EndDraw();
	if (hr == D2DERR_RECREATE_TARGET)
	{
		if (!externalTarget) DiscardTarget();
		return;
	}

	if (usingSwapChain && swapChain)
	{
		// SyncInterval = 1 enforces hardware VSync via DXGI Flip Model
		hr = swapChain->Present(1, 0);
		if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
		{
			DiscardTarget();
			return;
		}
		if (transparentSurface && dcompDevice)
			dcompDevice->Commit();
		return;
	}

	if (usingLayeredDc && dcTarget && boundHwnd && dibBits)
	{
		// Push the premultiplied BGRA frame into the layered window. The
		// window position itself is driven by SetWindowPos (slide animation),
		// so the ULW destination point is left untouched.
		SIZE          size{static_cast<LONG>(dibWidth), static_cast<LONG>(dibHeight)};
		POINT         srcPt{0, 0};
		BLENDFUNCTION blend{};
		blend.BlendOp             = AC_SRC_OVER;
		blend.SourceConstantAlpha = 255;
		blend.AlphaFormat         = AC_SRC_ALPHA;
		UpdateLayeredWindow(
			boundHwnd,
			nullptr,
			nullptr,
			&size,
			dibDC,
			&srcPt,
			0,
			&blend,
			ULW_ALPHA);
	}
}

void D2DContext::Clear(unsigned rgb, float alpha)
{
	if (renderTarget)
		renderTarget->Clear(D2D1::ColorF(rgb, alpha));
}

void D2DContext::Clear(const Color &c)
{
	if (renderTarget)
		renderTarget->Clear(static_cast<D2D1_COLOR_F>(c));
}

// ---------------------------------------------------------------------------
// Brushes
// ---------------------------------------------------------------------------

ID2D1SolidColorBrush *D2DContext::SolidBrush(const Color &c)
{
	if (!renderTarget) return nullptr;
	if (!solidBrush)
	{
		// One lazily created brush for every solid fill; SetColor is batched
		// into the command stream, so mutating it between draw calls is the
		// documented best practice (O(1), zero per-frame allocation).
		if (FAILED(
			renderTarget->CreateSolidColorBrush(static_cast<D2D1_COLOR_F>(c), &solidBrush
			)))
			return nullptr;
	}
	else
		solidBrush->SetColor(static_cast<D2D1_COLOR_F>(c));
	return solidBrush.Get();
}

ID2D1Brush *D2DContext::ResolveLinear(const LinearGradient &g, Rect bounds)
{
	if (!renderTarget) return nullptr;

	std::uint64_t       hash  = HashGradientStops(g.stops);
	GradientCacheEntry *entry = nullptr;
	for (auto &e: gradientCache)
	{
		if (!e.radial && e.hash == hash && e.gamma == g.gamma && e.extend == g.extend &&
			StopsEqual(e.stops, g.stops))
		{
			entry = &e;
			break;
		}
	}

	if (!entry)
	{
		if (gradientCache.size() >= 64)
		{
			// LRU eviction: drop the least recently used entry so animated
			// gradients cannot accumulate COM objects without bound.
			auto oldest = std::min_element(
				gradientCache.begin(),
				gradientCache.end(),
				[](const GradientCacheEntry &a, const GradientCacheEntry &b)
				{
					return a.lastUse < b.lastUse;
				});
			gradientCache.erase(oldest);
		}

		GradientCacheEntry fresh{};
		fresh.hash   = hash;
		fresh.radial = false;
		fresh.gamma  = g.gamma;
		fresh.extend = g.extend;
		fresh.stops  = g.stops;

		auto normalized = NormalizeStops(g.stops);
		// The 4-argument overload is the pure D2D 1.0 signature; the
		// color-space overload is D2D 1.1-only and deliberately not used.
		if (FAILED(
			renderTarget->CreateGradientStopCollection(
				normalized.data(),
				static_cast<UINT32>(normalized.size()),
				ToGamma(g.gamma),
				ToExtendMode(g.extend),
				fresh.collection.GetAddressOf())))
			return nullptr;

		Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> brush;
		if (FAILED(
			renderTarget->CreateLinearGradientBrush(
				D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.f, 0.f), D2D1::Point2F
					(1.f, 1.f)),
				fresh.collection.Get(),
				brush.GetAddressOf())))
			return nullptr;

		fresh.brush = brush;
		gradientCache.push_back(std::move(fresh));
		entry = &gradientCache.back();
	}

	entry->lastUse = ++gradientClock;

	float ox = g.absoluteCoords ? 0.f : bounds.x;
	float oy = g.absoluteCoords ? 0.f : bounds.y;
	float sx = g.absoluteCoords ? 1.f : (std::max)(0.0001f, bounds.w);
	float sy = g.absoluteCoords ? 1.f : (std::max)(0.0001f, bounds.h);

	auto *linear = static_cast<ID2D1LinearGradientBrush *>(entry->brush.Get());
	linear->SetStartPoint(D2D1::Point2F(ox + g.x0 * sx, oy + g.y0 * sy));
	linear->SetEndPoint(D2D1::Point2F(ox + g.x1 * sx, oy + g.y1 * sy));
	return linear;
}

ID2D1Brush *D2DContext::ResolveRadial(const RadialGradient &g, Rect bounds)
{
	if (!renderTarget) return nullptr;

	std::uint64_t       hash  = HashGradientStops(g.stops);
	GradientCacheEntry *entry = nullptr;
	for (auto &e: gradientCache)
	{
		if (e.radial && e.hash == hash && e.gamma == g.gamma && e.extend == g.extend &&
			StopsEqual(e.stops, g.stops))
		{
			entry = &e;
			break;
		}
	}

	if (!entry)
	{
		if (gradientCache.size() >= 64)
		{
			auto oldest = std::min_element(
				gradientCache.begin(),
				gradientCache.end(),
				[](const GradientCacheEntry &a, const GradientCacheEntry &b)
				{
					return a.lastUse < b.lastUse;
				});
			gradientCache.erase(oldest);
		}

		GradientCacheEntry fresh{};
		fresh.hash   = hash;
		fresh.radial = true;
		fresh.gamma  = g.gamma;
		fresh.extend = g.extend;
		fresh.stops  = g.stops;

		auto normalized = NormalizeStops(g.stops);
		if (FAILED(
			renderTarget->CreateGradientStopCollection(
				normalized.data(),
				static_cast<UINT32>(normalized.size()),
				ToGamma(g.gamma),
				ToExtendMode(g.extend),
				fresh.collection.GetAddressOf())))
			return nullptr;

		Microsoft::WRL::ComPtr<ID2D1RadialGradientBrush> brush;
		if (FAILED(
			renderTarget->CreateRadialGradientBrush(
				D2D1::RadialGradientBrushProperties(
					D2D1::Point2F(0.f, 0.f), D2D1::Point2F(0.f, 0.f), 1.f, 1.f),
				fresh.collection.Get(),
				brush.GetAddressOf())))
			return nullptr;

		fresh.brush = brush;
		gradientCache.push_back(std::move(fresh));
		entry = &gradientCache.back();
	}

	entry->lastUse = ++gradientClock;

	float ox = g.absoluteCoords ? 0.f : bounds.x;
	float oy = g.absoluteCoords ? 0.f : bounds.y;
	float sx = g.absoluteCoords ? 1.f : (std::max)(0.0001f, bounds.w);
	float sy = g.absoluteCoords ? 1.f : (std::max)(0.0001f, bounds.h);

	auto *radial = static_cast<ID2D1RadialGradientBrush *>(entry->brush.Get());
	radial->SetCenter(D2D1::Point2F(ox + g.cx * sx, oy + g.cy * sy));
	radial->SetGradientOriginOffset(
		D2D1::Point2F(g.originOffsetX * sx, g.originOffsetY * sy));
	radial->SetRadiusX((std::max)(0.0001f, g.rx * sx));
	radial->SetRadiusY((std::max)(0.0001f, g.ry * sy));
	return radial;
}

ID2D1Brush *D2DContext::ResolveBrush(const Paint &paint, Rect bounds)
{
	if (const auto *c = std::get_if<Color>(&paint))
		return SolidBrush(*c);
	if (const auto *lg = std::get_if<LinearGradient>(&paint))
		return ResolveLinear(*lg, bounds);
	if (const auto *rg = std::get_if<RadialGradient>(&paint))
		return ResolveRadial(*rg, bounds);
	return nullptr;
}

// ---------------------------------------------------------------------------
// Layers
// ---------------------------------------------------------------------------

ID2D1Layer *D2DContext::AcquirePooledLayer()
{
	if (!renderTarget) return nullptr;
	if (activeLayerDepth < static_cast<int>(layerPool.size()))
		return layerPool[static_cast<size_t>(activeLayerDepth++)].Get();

	Microsoft::WRL::ComPtr<ID2D1Layer> layer;
	if (FAILED(renderTarget->CreateLayer(nullptr, layer.GetAddressOf())))
		return nullptr;
	layerPool.push_back(layer);
	++activeLayerDepth;
	return layer.Get();
}

void D2DContext::ReleasePooledLayer()
{
	if (activeLayerDepth > 0) --activeLayerDepth;
}

// ---------------------------------------------------------------------------
// Text
// ---------------------------------------------------------------------------

IDWriteTextFormat *D2DContext::Format(float size, FontWeight weight, TextAlign align)
{
	if (!dwFactory) return nullptr;
	for (auto &entry: formats)
		if (entry.size == size && entry.weight == weight && entry.align == align) return
				entry.format.Get();

	Microsoft::WRL::ComPtr<IDWriteTextFormat> format;
	if (FAILED(
		dwFactory->CreateTextFormat(
			L"Segoe UI",
			nullptr,
			ToDWriteWeight(weight),
			DWRITE_FONT_STYLE_NORMAL,
			DWRITE_FONT_STRETCH_NORMAL,
			size,
			L"",
			&format)))
		return nullptr;

	format->SetTextAlignment(
		align == TextAlign::Center
			? DWRITE_TEXT_ALIGNMENT_CENTER
			: align == TextAlign::Right
				  ? DWRITE_TEXT_ALIGNMENT_TRAILING
				  : DWRITE_TEXT_ALIGNMENT_LEADING);
	format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
	format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
	formats.push_back({size, weight, align, false, format});
	return format.Get();
}

// Monospace format cache: Cascadia Mono first, Consolas when the Cascadia
// family is absent (DirectWrite falls back per-glyph, so a single create
// with the preferred family is enough — missing families fall through the
// system fallback chain automatically).
IDWriteTextFormat *D2DContext::FormatMono(float size, TextAlign align)
{
	if (!dwFactory) return nullptr;
	for (auto &entry: formats)
		if (entry.monospace && entry.size == size && entry.align == align) return entry.
				format.Get();

	Microsoft::WRL::ComPtr<IDWriteTextFormat> format;
	if (FAILED(
		dwFactory->CreateTextFormat(
			L"Cascadia Mono",
			nullptr,
			DWRITE_FONT_WEIGHT_NORMAL,
			DWRITE_FONT_STYLE_NORMAL,
			DWRITE_FONT_STRETCH_NORMAL,
			size,
			L"",
			&format)))
		return nullptr;

	format->SetTextAlignment(
		align == TextAlign::Center
			? DWRITE_TEXT_ALIGNMENT_CENTER
			: align == TextAlign::Right
				  ? DWRITE_TEXT_ALIGNMENT_TRAILING
				  : DWRITE_TEXT_ALIGNMENT_LEADING);
	format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
	format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
	formats.push_back({size, FontWeight::Regular, align, true, format});
	return format.Get();
}

float D2DContext::MeasureTextWidth(
	std::wstring_view text,
	float             fontSize,
	FontWeight        weight,
	bool              monospace)
{
	if (text.empty() || !dwFactory) return 0.f;
	auto *format = monospace
		               ? FormatMono(fontSize, TextAlign::Left)
		               : Format(fontSize, weight, TextAlign::Left);
	if (!format) return 0.f;
	Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
	if (FAILED(
		dwFactory->CreateTextLayout(text.data(), static_cast<UINT32>(text.size()), format,
			100000.f, 1000.f, &layout))) return 0.f;
	DWRITE_TEXT_METRICS metrics{};
	return SUCCEEDED(layout->GetMetrics(&metrics))
		       ? metrics.widthIncludingTrailingWhitespace
		       : 0.f;
}

// ---------------------------------------------------------------------------
// Bitmaps
// ---------------------------------------------------------------------------

ID2D1Bitmap *D2DContext::IconBitmap(std::wstring_view exePath, int iconIndex)
{
	if (!renderTarget || !wicFactory || exePath.empty()) return nullptr;
	for (auto &entry: icons)
		if (entry.path == exePath && entry.iconIndex == iconIndex) return entry.bitmap.
				Get();

	IconEntry entry{};
	entry.path      = std::wstring(exePath);
	entry.iconIndex = iconIndex;
	entry.tried     = true;

	HICON hIcon     = nullptr;
	// Extract onto a uniform 256px canvas (the same size the shell image
	// list uses for SHIL_JUMBO). PrivateExtractIconsW scales the nearest
	// embedded size up when a small exe only ships 16/32px art — the bitmap
	// itself stays a consistent 256x256 either way, which keeps every dash
	// and grid icon box visually uniform.
	UINT  extracted = PrivateExtractIconsW(
		entry.path.c_str(),
		iconIndex,
		256,
		256,
		&hIcon,
		nullptr,
		1,
		0);
	if (extracted > 0 && hIcon)
	{
		Microsoft::WRL::ComPtr<IWICBitmap> wicBmp;
		if (SUCCEEDED(wicFactory->CreateBitmapFromHICON(hIcon, &wicBmp)))
		{
			Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
			if (SUCCEEDED(wicFactory->CreateFormatConverter(&converter)) &&
				SUCCEEDED(
					converter->Initialize(
						wicBmp.Get(),
						GUID_WICPixelFormat32bppPBGRA,
						WICBitmapDitherTypeNone,
						nullptr,
						0.f,
						WICBitmapPaletteTypeCustom)))
			{
				renderTarget->CreateBitmapFromWicBitmap(
					converter.Get(),
					nullptr,
					entry.bitmap.GetAddressOf());
			}
		}
		DestroyIcon(hIcon);
	}

	ID2D1Bitmap *result = entry.bitmap.Get();
	icons.push_back(std::move(entry));
	return result;
}

// File/folder icons via the system image list. Bitmaps are cached by system
// icon index, so every file sharing a type icon reuses ONE bitmap — no
// per-row VRAM allocation. .exe/.ico/.lnk hit the real file (embedded art);
// documents and directories use attribute-only lookups so rendering never
// pays per-file disk I/O for types that share a generic icon.
ID2D1Bitmap *D2DContext::ShellFileIconBitmap(std::wstring_view path, bool isDirectory)
{
	if (!renderTarget || !wicFactory) return nullptr;

	std::wstring pathCopy(path);
	std::wstring lowerExt;
	if (!isDirectory)
	{
		lowerExt = std::filesystem::path(pathCopy).extension().wstring();
		for (auto &ch: lowerExt) ch = static_cast<wchar_t>(towlower(ch));
	}

	// Real-file lookup for types whose icon is embedded per-file.
	bool realLookup = false;
	if (!isDirectory && (lowerExt == L".exe" || lowerExt == L".ico" || lowerExt ==
		L".lnk"))
	{
		DWORD attrs = GetFileAttributesW(pathCopy.c_str());
		realLookup  = attrs != INVALID_FILE_ATTRIBUTES;
	}

	SHFILEINFOW sfi{};
	UINT        flags = SHGFI_SYSICONINDEX;
	if (!realLookup)
		flags |= SHGFI_USEFILEATTRIBUTES;
	DWORD attrs = isDirectory ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
	if (!SHGetFileInfoW(pathCopy.c_str(), attrs, &sfi, sizeof(sfi), flags))
		return nullptr;

	for (auto &entry: shellIcons)
		if (entry.sysIconIndex == sfi.iIcon) return entry.bitmap.Get();

	ShellIconEntry entry{};
	entry.sysIconIndex = sfi.iIcon;

	HICON                              hIcon = nullptr;
	Microsoft::WRL::ComPtr<IImageList> imgList;
	if (SUCCEEDED(SHGetImageList(SHIL_EXTRALARGE, IID_PPV_ARGS(&imgList))) && imgList)
		imgList->GetIcon(sfi.iIcon, ILD_TRANSPARENT, &hIcon);

	SHFILEINFOW sfiIcon{};
	if (!hIcon)
	{
		UINT iconFlags = SHGFI_ICON | SHGFI_LARGEICON;
		if (!realLookup) iconFlags |= SHGFI_USEFILEATTRIBUTES;
		if (SHGetFileInfoW(pathCopy.c_str(), attrs, &sfiIcon, sizeof(sfiIcon), iconFlags))
			hIcon = sfiIcon.hIcon; // owned by us: DestroyIcon below either way
	}

	if (hIcon)
	{
		Microsoft::WRL::ComPtr<IWICBitmap> wicBmp;
		if (SUCCEEDED(wicFactory->CreateBitmapFromHICON(hIcon, &wicBmp)))
		{
			Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
			if (SUCCEEDED(wicFactory->CreateFormatConverter(&converter)) &&
				SUCCEEDED(
					converter->Initialize(
						wicBmp.Get(),
						GUID_WICPixelFormat32bppPBGRA,
						WICBitmapDitherTypeNone,
						nullptr,
						0.f,
						WICBitmapPaletteTypeCustom)))
			{
				renderTarget->CreateBitmapFromWicBitmap(
					converter.Get(),
					nullptr,
					entry.bitmap.GetAddressOf());
			}
		}
		DestroyIcon(hIcon);
	}

	ID2D1Bitmap *result = entry.bitmap.Get();
	shellIcons.push_back(std::move(entry));
	return result;
}

ID2D1Bitmap *D2DContext::SvgWallpaperBitmap(UINT resourceId, float w, float h)
{
	if (!d2dFactory || !renderTarget || w <= 0.f || h <= 0.f) return nullptr;
	for (auto &entry: svgWallpapers)
	{
		if (entry.id == resourceId)
		{
			if (entry.w == w && entry.h == h && entry.bitmap)
				return entry.bitmap.Get();
			entry.w      = w;
			entry.h      = h;
			entry.bitmap = RasterizeEmbeddedSvg(
				d2dFactory.Get(),
				renderTarget.Get(),
				resourceId,
				w,
				h);
			return entry.bitmap.Get();
		}
	}

	SvgWallpaperEntry entry{};
	entry.id     = resourceId;
	entry.w      = w;
	entry.h      = h;
	entry.bitmap = RasterizeEmbeddedSvg(
		d2dFactory.Get(),
		renderTarget.Get(),
		resourceId,
		w,
		h);
	ID2D1Bitmap *result = entry.bitmap.Get();
	svgWallpapers.push_back(std::move(entry));
	return result;
}

// ---------------------------------------------------------------------------
// Drawing primitives
// ---------------------------------------------------------------------------

void D2DContext::FillRect(Rect rect, const Paint &paint)
{
	if (!renderTarget) return;
	if (auto *brush = ResolveBrush(paint, rect))
		renderTarget->FillRectangle(rect, brush);
}

void D2DContext::FillRoundRect(Rect rect, float radius, const Paint &paint)
{
	if (!renderTarget) return;
	if (auto *brush = ResolveBrush(paint, rect))
		renderTarget->FillRoundedRectangle(
			D2D1::RoundedRect(rect, radius, radius),
			brush);
}

void D2DContext::DrawRoundRect(Rect rect, float radius, const Paint &paint, float stroke)
{
	if (!renderTarget) return;
	if (auto *brush = ResolveBrush(paint, rect))
		renderTarget->DrawRoundedRectangle(
			D2D1::RoundedRect(rect, radius, radius),
			brush,
			stroke);
}

void D2DContext::FillCircle(float cx, float cy, float r, const Paint &paint)
{
	if (!renderTarget) return;
	if (auto *brush = ResolveBrush(paint, Rect{cx - r, cy - r, r * 2.f, r * 2.f}))
		renderTarget->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), brush);
}

void D2DContext::DrawCircle(float cx, float cy, float r, const Paint &paint, float stroke)
{
	if (!renderTarget) return;
	if (auto *brush = ResolveBrush(paint, Rect{cx - r, cy - r, r * 2.f, r * 2.f}))
		renderTarget->DrawEllipse(
			D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r),
			brush,
			stroke,
			roundStroke.Get());
}

void D2DContext::DrawLine(
	float        x1,
	float        y1,
	float        x2,
	float        y2,
	const Paint &paint,
	float        stroke)
{
	if (!renderTarget) return;
	float bx = (std::min)(x1, x2), by = (std::min)(y1, y2);
	Rect  bounds{
		bx,
		by,
		(std::max)(1.f, std::fabs(x2 - x1)),
		(std::max)(1.f, std::fabs(y2 - y1))
	};
	if (auto *brush = ResolveBrush(paint, bounds))
		renderTarget->DrawLine(
			D2D1::Point2F(x1, y1),
			D2D1::Point2F(x2, y2),
			brush,
			stroke,
			roundStroke.Get());
}

void D2DContext::DrawPowerGlyph(
	float    cx,
	float    cy,
	float    size,
	unsigned rgb,
	float    alpha,
	float    stroke)
{
	if (!renderTarget || !unitPowerArc) return;
	auto *brush = SolidBrush(Color::FromHex(rgb, alpha));
	if (!brush) return;

	float r = size * 0.40f;
	{
		auto guard = PushTransform(
			D2D1::Matrix3x2F::Scale(D2D1::SizeF(r, r)) *
			D2D1::Matrix3x2F::Translation(cx, cy + size * 0.04f));
		renderTarget->DrawGeometry(
			unitPowerArc.Get(),
			brush,
			stroke / r,
			roundStroke.Get());
	}

	renderTarget->DrawLine(
		D2D1::Point2F(cx, cy - r * 1.08f),
		D2D1::Point2F(cx, cy + size * 0.02f),
		brush,
		stroke,
		roundStroke.Get());
}

// Two overlapping panes — the GNOME symbolic language for switching between
// workspaces/desktops. Draws the front pane complete and only the exposed
// top-left L-contour of the rear pane so the glyph stays transparent on any
// surface (dark #panel or lighter Quick Settings buttons).
void D2DContext::DrawSwitchDesktopGlyph(
	float    cx,
	float    cy,
	float    size,
	unsigned rgb,
	float    alpha,
	float    stroke)
{
	if (!renderTarget || !d2dFactory) return;
	const float w   = size * 0.54f;
	const float h   = size * 0.42f;
	const float r   = size * 0.09f;
	const float off = size * 0.22f;
	Rect        back{cx - off * 0.5f - w * 0.5f, cy - off * 0.5f - h * 0.5f, w, h};
	Rect        front{cx + off * 0.5f - w * 0.5f, cy + off * 0.5f - h * 0.5f, w, h};

	// Cut front's outer silhouette (expanded by stroke) out of the rear frame.
	Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> backGeom;
	Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> maskGeom;
	Microsoft::WRL::ComPtr<ID2D1PathGeometry> clippedBack;
	Rect maskRect = front.Expand(stroke * 0.85f);
	bool built =
			SUCCEEDED(
				d2dFactory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(back, r, r),
					backGeom.GetAddressOf())) &&
			SUCCEEDED(
				d2dFactory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(maskRect, r +
					stroke * 0.5f, r + stroke * 0.5f), maskGeom.GetAddressOf())) &&
			SUCCEEDED(d2dFactory->CreatePathGeometry(clippedBack.GetAddressOf()));
	if (built)
	{
		Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
		if (SUCCEEDED(clippedBack->Open(sink.GetAddressOf())))
		{
			HRESULT hr = backGeom->CombineWithGeometry(
				maskGeom.Get(),
				D2D1_COMBINE_MODE_EXCLUDE,
				nullptr,
				sink.Get());
			HRESULT hc = sink->Close();
			if (SUCCEEDED(hr) && SUCCEEDED(hc))
			{
				if (auto *brush = SolidBrush(Color::FromHex(rgb, alpha)))
					renderTarget->DrawGeometry(
						clippedBack.Get(),
						brush,
						stroke,
						roundStroke.Get());
			}
			else
			{
				built = false;
			}
		}
		else
		{
			built = false;
		}
	}
	if (!built)
	{
		DrawLine(back.x, front.y - stroke, back.x, back.y + r, rgb, alpha, stroke);
		DrawLine(back.x + r, back.y, front.x - stroke, back.y, rgb, alpha, stroke);
	}
	DrawRoundRect(front, r, rgb, alpha, stroke);
}

// Speaker silhouette + loudness arcs. tier: 0 muted (slash), 1 silent speaker,
// 2 one wave, 3 two waves — the GNOME audio-volume-*-symbolic ladder.
void D2DContext::DrawSymbolicVolume(
	float    cx,
	float    cy,
	float    size,
	int      tier,
	unsigned rgb,
	float    alpha)
{
	if (!renderTarget || !unitSpeaker) return;
	auto *brush = SolidBrush(Color::FromHex(rgb, alpha));
	if (!brush) return;

	const float stroke     = size * 0.115f;
	// Shift the speaker cone horizontally based on how many waves sit to its
	// right so every loudness tier stays visually centred on cx.
	const float bodySize   = size * 0.54f;
	const float rightShift = (tier == 1)
		                         ? -size * 0.27f
		                         : (tier == 2)
			                           ? -size * 0.42f
			                           : -size * 0.48f;
	const float bx = cx + rightShift;
	const float by = cy - bodySize * 0.5f;
	{
		auto guard = PushTransform(
			D2D1::Matrix3x2F::Scale(D2D1::SizeF(bodySize, bodySize)) *
			D2D1::Matrix3x2F::Translation(bx, by));
		renderTarget->FillGeometry(unitSpeaker.Get(), brush);
	}

	// Wave arcs centred on the speaker mouth (right edge of the cone).
	if (tier >= 2 && unitVolumeArc)
	{
		const float mouthX = bx + bodySize * 0.78f;
		const float waveCx = mouthX + size * 0.05f;
		const int   waves  = tier >= 3 ? 2 : 1;
		for (int i = 0; i < waves; ++i)
		{
			const float r     = size * (0.20f + 0.17f * static_cast<float>(i));
			auto        guard = PushTransform(
				D2D1::Matrix3x2F::Scale(D2D1::SizeF(r, r)) *
				D2D1::Matrix3x2F::Translation(waveCx, cy));
			renderTarget->DrawGeometry(
				unitVolumeArc.Get(),
				brush,
				stroke / r,
				roundStroke.Get());
		}
	}

	// Muted slash: bottom-left to top-right across the whole glyph.
	if (tier <= 0)
	{
		renderTarget->DrawLine(
			D2D1::Point2F(cx - size * 0.38f, cy + size * 0.40f),
			D2D1::Point2F(cx + size * 0.40f, cy - size * 0.40f),
			brush,
			stroke,
			roundStroke.Get());
	}
}

// Concentric wifi arcs, bottom-centred like the Adwaita network-wireless
// symbol. bars 0..4 lights that many tiers; offline swaps the whole glyph
// for the base dot plus a slash.
void D2DContext::DrawSymbolicWifi(
	float    cx,
	float    cy,
	float    size,
	int      bars,
	bool     offline,
	unsigned rgb,
	float    alpha)
{
	if (!renderTarget || !unitVolumeArc) return;
	const float stroke = size * 0.115f;

	// Arc centre sits near the bottom of the glyph box so the fan fills the
	// icon square vertically around cy.
	const float pivotX = cx;
	const float pivotY = cy + size * 0.44f;

	if (!offline)
	{
		auto *litBrush = SolidBrush(Color::FromHex(rgb, alpha));
		auto *dimBrush = SolidBrush(Color::FromHex(rgb, alpha * 0.30f));
		if (!litBrush || !dimBrush) return;
		// Bottom dot (the zero-th tier).
		FillCircle(pivotX, pivotY - size * 0.07f, size * 0.08f, rgb, alpha);
		for (int i = 0; i < 3; ++i)
		{
			const float r     = size * (0.34f + 0.24f * static_cast<float>(i));
			const bool  lit   = bars >= i + 2; // bars 2,3,4 light arcs 0,1,2
			auto        guard = PushTransform(
				D2D1::Matrix3x2F::Rotation(-90.f) *
				D2D1::Matrix3x2F::Scale(D2D1::SizeF(r, r)) *
				D2D1::Matrix3x2F::Translation(pivotX, pivotY));
			renderTarget->DrawGeometry(
				unitVolumeArc.Get(),
				lit ? litBrush : dimBrush,
				stroke / r,
				roundStroke.Get());
		}
	}
	else
	{
		auto *brush = SolidBrush(Color::FromHex(rgb, alpha));
		if (!brush) return;
		FillCircle(pivotX, pivotY - size * 0.07f, size * 0.08f, rgb, alpha);
		renderTarget->DrawLine(
			D2D1::Point2F(cx - size * 0.40f, cy + size * 0.30f),
			D2D1::Point2F(cx + size * 0.42f, cy - size * 0.44f),
			brush,
			stroke,
			roundStroke.Get());
	}
}

// Wired link: two opposing horizontal arrows — the universal ethernet-port
// abstraction in symbolic-icon language.
void D2DContext::DrawSymbolicEthernet(
	float    cx,
	float    cy,
	float    size,
	unsigned rgb,
	float    alpha)
{
	if (!renderTarget) return;
	const float stroke = size * 0.11f;
	const float half   = size * 0.34f;
	const float head   = size * 0.16f;
	const float rowY1  = cy - size * 0.14f;
	const float rowY2  = cy + size * 0.14f;

	// Top arrow pointing right.
	DrawLine(cx - half, rowY1, cx + half, rowY1, rgb, alpha, stroke);
	DrawLine(cx + half - head, rowY1 - head, cx + half, rowY1, rgb, alpha, stroke);
	DrawLine(cx + half - head, rowY1 + head, cx + half, rowY1, rgb, alpha, stroke);
	// Bottom arrow pointing left.
	DrawLine(cx + half, rowY2, cx - half, rowY2, rgb, alpha, stroke);
	DrawLine(cx - half + head, rowY2 - head, cx - half, rowY2, rgb, alpha, stroke);
	DrawLine(cx - half + head, rowY2 + head, cx - half, rowY2, rgb, alpha, stroke);
}

// Horizontal battery with proportional fill; charging overlays the lightning
// bolt. percent in [0,100].
void D2DContext::DrawSymbolicBattery(
	float    cx,
	float    cy,
	float    size,
	int      percent,
	bool     charging,
	unsigned rgb,
	float    alpha)
{
	if (!renderTarget) return;
	const float bodyW = size * 0.78f;
	const float bodyH = size * 0.50f;
	Rect        body{cx - bodyW * 0.5f - size * 0.05f, cy - bodyH * 0.5f, bodyW, bodyH};
	const float shellR = bodyH * 0.26f;
	const float stroke = size * 0.095f;

	DrawRoundRect(body, shellR, rgb, alpha, stroke);
	// Positive nub on the right edge.
	const float nubW = size * 0.085f;
	const float nubH = bodyH * 0.42f;
	FillRoundRect(
		{body.Right() + stroke * 0.5f, cy - nubH * 0.5f, nubW, nubH},
		nubH * 0.32f,
		rgb,
		alpha);

	// Fill level inside the shell.
	const float innerPad = stroke + size * 0.035f;
	Rect        inner    = body.Inset(innerPad);
	const float frac     = (std::clamp)(static_cast<float>(percent) / 100.f, 0.f, 1.f);
	inner.w              *= frac;
	if (inner.w > 1.5f)
		FillRoundRect(
			inner,
			(std::max)(0.8f, (std::min)(shellR - innerPad * 0.5f, inner.h * 0.45f)),
			rgb,
			alpha);

	if (charging && unitBolt)
	{
		auto *brush = SolidBrush(Color::FromHex(rgb, alpha));
		if (!brush) return;
		const float boltH = bodyH + size * 0.10f;
		const float boltW = boltH * 0.62f;
		auto        guard = PushTransform(
			D2D1::Matrix3x2F::Scale(D2D1::SizeF(boltW, boltH)) *
			D2D1::Matrix3x2F::Translation(
				cx - boltW * 0.5f - size * 0.05f,
				cy - boltH * 0.5f));
		renderTarget->FillGeometry(unitBolt.Get(), brush);
	}
}

// Brightness sun: filled core plus eight short rays.
void D2DContext::DrawSymbolicBrightness(
	float    cx,
	float    cy,
	float    size,
	unsigned rgb,
	float    alpha)
{
	if (!renderTarget) return;
	FillCircle(cx, cy, size * 0.20f, rgb, alpha);
	const float r0     = size * 0.33f;
	const float r1     = size * 0.47f;
	const float stroke = size * 0.105f;
	for (int i = 0; i < 8; ++i)
	{
		const float a = static_cast<float>(i) * (std::numbers::pi_v<float> / 4.f) -
				std::numbers::pi_v<float> / 2.f;
		DrawLine(
			cx + std::cos(a) * r0,
			cy + std::sin(a) * r0,
			cx + std::cos(a) * r1,
			cy + std::sin(a) * r1,
			rgb,
			alpha,
			stroke);
	}
}

// Adwaita input-keyboard-symbolic: rounded frame with two key rows + spacebar.
void D2DContext::DrawSymbolicKeyboard(
	float    cx,
	float    cy,
	float    size,
	unsigned rgb,
	float    alpha)
{
	if (!renderTarget) return;
	const float w      = size * 0.90f;
	const float h      = size * 0.66f;
	const float stroke = size * 0.10f;
	Rect        frame{cx - w * 0.5f, cy - h * 0.5f, w, h};
	DrawRoundRect(frame, size * 0.14f, rgb, alpha, stroke);

	const float padX  = size * 0.13f;
	const float keyW  = size * 0.11f;
	const float keyH  = size * 0.10f;
	const float row1Y = frame.y + size * 0.16f;
	const float row2Y = row1Y + keyH + size * 0.07f;
	const float span  = w - 2.f * padX - keyW;
	for (int i = 0; i < 4; ++i)
	{
		const float kx = frame.x + padX + span * (static_cast<float>(i) / 3.f);
		FillRoundRect({kx, row1Y, keyW, keyH}, keyH * 0.28f, rgb, alpha);
	}
	for (int i = 0; i < 3; ++i)
	{
		const float kx = frame.x + padX + size * 0.08f + (w - 2.f * padX - size * 0.16f -
			keyW) * (static_cast<float>(i) / 2.f);
		FillRoundRect({kx, row2Y, keyW, keyH}, keyH * 0.28f, rgb, alpha);
	}
	const float spaceW = w * 0.48f;
	FillRoundRect(
		{cx - spaceW * 0.5f, frame.Bottom() - size * 0.19f, spaceW, keyH * 0.9f},
		keyH * 0.30f,
		rgb,
		alpha);
}

bool D2DContext::DrawExeIcon(
	Rect              rect,
	std::wstring_view exePath,
	float             alpha,
	int               iconIndex)
{
	auto *bmp = IconBitmap(exePath, iconIndex);
	if (!bmp || !renderTarget) return false;
	renderTarget->DrawBitmap(bmp, rect, alpha, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
	return true;
}

bool D2DContext::DrawFileIcon(
	Rect              rect,
	std::wstring_view path,
	bool              isDirectory,
	float             alpha)
{
	auto *bmp = ShellFileIconBitmap(path, isDirectory);
	if (!bmp || !renderTarget) return false;
	renderTarget->DrawBitmap(bmp, rect, alpha, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
	return true;
}

bool D2DContext::DrawSvgWallpaperCover(Rect rect, UINT resourceId, float alpha)
{
	auto *bmp = SvgWallpaperBitmap(resourceId, rect.w, rect.h);
	if (!bmp || !renderTarget) return false;
	renderTarget->DrawBitmap(bmp, rect, alpha, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
	return true;
}

bool D2DContext::DrawBitmap(Rect rect, ID2D1Bitmap *bitmap, float alpha)
{
	if (!renderTarget || !bitmap || rect.w <= 0.f || rect.h <= 0.f) return false;
	renderTarget->DrawBitmap(bitmap, rect, alpha, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
	return true;
}

Microsoft::WRL::ComPtr<ID2D1Bitmap> D2DContext::CreateBitmapFromMemory(
	const void *bgraPixels,
	UINT        width,
	UINT        height)
{
	Microsoft::WRL::ComPtr<ID2D1Bitmap> bitmap;
	if (!renderTarget || !bgraPixels || width == 0 || height == 0)
		return bitmap;
	const D2D1_SIZE_U            size{width, height};
	const D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
		D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
	if (FAILED(renderTarget->CreateBitmap(size, bgraPixels, width * 4, &props, &bitmap)))
		bitmap.Reset();
	return bitmap;
}

void D2DContext::DrawLabel(
	Rect              rect,
	std::wstring_view text,
	float             fontSize,
	const Paint &     paint,
	TextAlign         align,
	FontWeight        weight)
{
	if (!renderTarget) return;
	auto *brush  = ResolveBrush(paint, rect);
	auto *format = Format(fontSize, weight, align);
	if (brush && format)
		renderTarget->DrawTextW(
			text.data(),
			static_cast<UINT32>(text.size()),
			format,
			rect,
			brush,
			D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void D2DContext::DrawLabelMono(
	Rect              rect,
	std::wstring_view text,
	float             fontSize,
	unsigned          rgb,
	float             alpha,
	TextAlign         align)
{
	if (!renderTarget) return;
	auto *brush  = ResolveBrush(Paint{Color::FromHex(rgb, alpha)}, rect);
	auto *format = FormatMono(fontSize, align);
	if (brush && format)
		renderTarget->DrawTextW(
			text.data(),
			static_cast<UINT32>(text.size()),
			format,
			rect,
			brush,
			D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

// ---------------------------------------------------------------------------
// Tier 1 nine-slice soft shadows (shell.shadow). 100% pure D2D 1.0.
// ---------------------------------------------------------------------------

bool D2DContext::DrawShadowWithCache(Rect base, float radius, const ShadowSpec &spec)
{
	const float sigma = spec.blurRadius * 0.5f;
	if (sigma <= 0.01f)
	{
		// Degenerate blur: an offset solid copy is the exact limit case.
		FillRoundRect(base, radius, spec.color);
		return true;
	}

	// Clamp the corner radius to what the base rect can actually carry, then
	// look up (or rasterize once) the matching separable-gaussian patch.
	const float r = (std::max)(
		0.f,
		(std::min)(radius, (std::min)(base.w, base.h) * 0.5f));
	auto lookup = shadowCache.Get(renderTarget.Get(), r, sigma, currentDpi);
	if (!lookup.mask) return false;

	const float padDip = lookup.padDip;
	Rect        outer  = base;
	outer.x            -= padDip;
	outer.y            -= padDip;
	outer.w            += 2.f * padDip;
	outer.h            += 2.f * padDip;

	ID2D1Brush *brush = ResolveBrush(Paint{spec.color}, outer);
	if (!brush) return false;
	DrawShadowSlices(
		renderTarget.Get(),
		lookup.mask,
		brush,
		outer,
		lookup.sliceDip,
		lookup.patchPx,
		lookup.slicePx);
	return true;
}

void D2DContext::DrawShadow(Rect rect, float radius, const ShadowSpec &spec)
{
	if (!renderTarget || spec.color.a <= 0.001f) return;

	Rect base = rect.Expand(spec.spread, spec.spread);
	base.x    += spec.offsetX;
	base.y    += spec.offsetY;
	if (base.w <= 0.5f || base.h <= 0.5f) return;
	const float radiusClamped = (std::max)(
		0.f,
		(std::min)(radius + spec.spread, (std::min)(base.w, base.h) * 0.5f));

	if (!spec.excludeInterior)
	{
		DrawShadowWithCache(base, radiusClamped, spec);
		return;
	}

	// Translucent surfaces must not show their own shadow bleeding through the
	// fill. Build outer-minus-inner geometry (XOR is winding-agnostic) and use
	// it as the mask of a pooled layer.
	if (!d2dFactory)
	{
		DrawShadowWithCache(base, radiusClamped, spec);
		return;
	}
	Microsoft::WRL::ComPtr<ID2D1RectangleGeometry> outerGeom;
	Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> innerGeom;
	Microsoft::WRL::ComPtr<ID2D1PathGeometry> combined;
	const float scale = (std::max)(currentDpi / 96.f, 0.25f);
	const float sigma = spec.blurRadius * 0.5f;
	const float padDip = std::ceil(3.0f * sigma * scale) / scale + 1.f;
	Rect outer = base;
	outer.x -= padDip;
	outer.y -= padDip;
	outer.w += 2.f * padDip;
	outer.h += 2.f * padDip;

	bool ok = SUCCEEDED(
		d2dFactory->CreateRectangleGeometry(outer, outerGeom.GetAddressOf()));
	ok = ok && SUCCEEDED(
		d2dFactory->CreateRoundedRectangleGeometry(
			D2D1::RoundedRect(rect, radius, radius), innerGeom.GetAddressOf()));
	if (ok)
		ok = SUCCEEDED(d2dFactory->CreatePathGeometry(combined.GetAddressOf()));
	if (ok)
	{
		Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
		ok = SUCCEEDED(combined->Open(sink.GetAddressOf()));
		if (ok)
		{
			HRESULT hr = outerGeom->CombineWithGeometry(
				innerGeom.Get(),
				D2D1_COMBINE_MODE_XOR,
				nullptr,
				sink.Get());
			HRESULT hrClose = sink->Close();
			ok              = SUCCEEDED(hr) && SUCCEEDED(hrClose);
		}
	}

	if (!ok)
	{
		DrawShadowWithCache(base, radiusClamped, spec);
		return;
	}

	ScopedOpacity maskLayer(*this, 1.f, combined.Get());
	if (!maskLayer)
	{
		DrawShadowWithCache(base, radiusClamped, spec);
		return;
	}
	DrawShadowWithCache(base, radiusClamped, spec);
}

void D2DContext::DrawElevation(Rect rect, float radius, Elevation level, float intensity)
{
	if (level == Elevation::None || intensity <= 0.001f) return;
	ShadowSpec key, ambient;
	ResolveElevation(level, key, ambient);
	ambient.color = ambient.color.MulAlpha(intensity);
	key.color     = key.color.MulAlpha(intensity);
	DrawShadow(rect, radius, ambient);
	DrawShadow(rect, radius, key);
}
