module;

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include <Windows.h>
#include <d2d1.h>
#include <wrl/client.h>

export module shell.shadow;

import shell.layout;
import shell.color;

// ---------------------------------------------------------------------------
// shell.shadow — Tier 1 soft shadows in 100% pure Direct2D 1.0.
//
// A shadow patch is rasterized once on the CPU (anti-aliased rounded-rect
// coverage blurred with a separable Gaussian kernel), uploaded as a tiny
// DXGI_FORMAT_A8_UNORM bitmap and then drawn nine-slice style through
// ID2D1RenderTarget::FillOpacityMask. Because the mask carries only alpha,
// animating shadow colour or opacity costs zero texture rebuilds — the same
// cached patch is re-tinted every frame through the shared solid brush.
//
// Patch geometry (the part that is easy to get wrong):
//
//   padPx   = ceil(3σ·scale)     gaussian truncation radius in pixels
//   rPx     = ceil(radius·scale) corner radius in pixels
//   Hs      = rPx + padPx        half-extent of the rasterized reference shape
//   slicePx = rPx + padPx        corner slice width == Hs
//   N       = 2·(Hs + padPx) + 1 patch edge length (odd, 1px center plateau)
//
// The rasterized shape is a rounded rect whose boundary sits exactly padPx
// inside the patch on every side, leaving room for the full 3σ blur tail.
// Its straight edges span 2·padPx per side, so within the entire corner slice
// joint column the vertical/horizontal blur profiles are x/y-invariant
// half-plane convolutions — the exact property nine-slice stretching needs
// for seamless joints. The corner slice ends precisely at the arc tangent.
// ---------------------------------------------------------------------------

export struct ShadowPatch
{
	int                  size{0};     // bitmap edge length in pixels (odd)
	int                  slicePx{0};  // corner slice width in pixels (rPx + padPx)
	int                  padPx{0};    // gaussian truncation padding in pixels
	float                sliceDip{0}; // corner slice width in DIPs
	float                padDip{0};   // blur padding in DIPs
	float                scaleQ{1.f}; // quantized pixel scale used for rasterization
	std::vector<uint8_t> alpha;       // row-major coverage, size*size bytes
};

// Quantize the pixel scale to 0.25 steps so the cache does not fragment on
// fractional DPI transitions, then rasterize + blur the patch entirely on CPU.
export float QuantizeShadowScale(float dpiScale)
{
	return (std::max)(0.25f, std::round(dpiScale * 4.f) / 4.f);
}

// Normalized 1D gaussian kernel truncated at 3 sigma, kernel size 2r+1.
export std::vector<float> BuildGaussianKernel(float sigma)
{
	if (sigma <= 0.01f)
		return {1.f};
	const int          radius = static_cast<int>(std::ceil(3.0f * sigma));
	std::vector<float> kernel(static_cast<size_t>(radius) * 2 + 1);
	float              sum = 0.f;
	for (int k = -radius; k <= radius; ++k)
	{
		const float w = std::exp(-(static_cast<float>(k) * k) / (2.f * sigma * sigma));
		kernel[static_cast<size_t>(k + radius)] = w;
		sum += w;
	}
	for (float &w: kernel)
		w /= sum;
	return kernel;
}

// Two-pass separable convolution over a row-major uint8 buffer.
// Edge pixels are clamp-replicated, which is exactly what a shadow patch
// wants: coverage outside the patch is identically zero.
export void SeparableBlur(
	std::vector<uint8_t> &    buffer,
	int                       width,
	int                       height,
	const std::vector<float> &kernel)
{
	const int          radius = static_cast<int>(kernel.size()) / 2;
	std::vector<float> pass1(static_cast<size_t>(width) * height);
	std::vector<float> pass2(static_cast<size_t>(width) * height);

	for (int y = 0; y < height; ++y)
	{
		for (int x = 0; x < width; ++x)
		{
			float acc = 0.f;
			for (int k = -radius; k <= radius; ++k)
			{
				const int sx = (std::clamp)(x + k, 0, width - 1);
				acc += kernel[static_cast<size_t>(k + radius)] * buffer[static_cast<
					size_t>(y) * width + sx];
			}
			pass1[static_cast<size_t>(y) * width + x] = acc;
		}
	}
	for (int y = 0; y < height; ++y)
	{
		for (int x = 0; x < width; ++x)
		{
			float acc = 0.f;
			for (int k = -radius; k <= radius; ++k)
			{
				const int sy = (std::clamp)(y + k, 0, height - 1);
				acc += kernel[static_cast<size_t>(k + radius)] * pass1[static_cast<size_t>
					(sy) * width + x];
			}
			pass2[static_cast<size_t>(y) * width + x] = acc;
		}
	}
	for (size_t i = 0; i < buffer.size(); ++i)
		buffer[i] = static_cast<uint8_t>((std::clamp)(pass2[i] + 0.5f, 0.f, 255.f));
}

// Rasterize the anti-aliased coverage of the reference rounded box and blur
// it with the separable kernel. See the geometry comment at the top of the
// module for the meaning of every derived size.
export ShadowPatch BuildShadowPatch(float radiusDip, float sigmaDip, float dpiScale)
{
	ShadowPatch patch;
	patch.scaleQ = QuantizeShadowScale(dpiScale);

	const float scale   = patch.scaleQ;
	const float sigmaPx = (std::max)(sigmaDip, 0.f) * scale;
	const float rPxF    = (std::max)(radiusDip, 0.f) * scale;
	const int   rPx     = static_cast<int>(std::ceil(rPxF));

	patch.padPx    = static_cast<int>(std::ceil(3.0f * sigmaPx));
	patch.slicePx  = rPx + patch.padPx;
	patch.size     = 2 * (patch.slicePx + patch.padPx) + 1;
	patch.sliceDip = static_cast<float>(patch.slicePx) / scale;
	patch.padDip   = static_cast<float>(patch.padPx) / scale;

	const int   n      = patch.size;
	const float center = static_cast<float>(n / 2); // integer exact: (N-1)/2
	patch.alpha.assign(static_cast<size_t>(n) * n, 0);

	// Reference shape: rounded rect with half-extent hw = rPx + padPx and
	// corner radius rPx. The shape edge is therefore padPx inside the patch
	// boundary, giving the gaussian tail its full room on every side while
	// keeping a straight-edge span of 2·padPx per side.
	const float hw = static_cast<float>(rPx + patch.padPx);
	const float rf = static_cast<float>(rPx);
	for (int y = 0; y < n; ++y)
	{
		for (int x = 0; x < n; ++x)
		{
			const float px = std::fabs(static_cast<float>(x) - center);
			const float py = std::fabs(static_cast<float>(y) - center);
			// signed distance to the rounded-box boundary (Inigo Quilez form)
			const float qx = (std::max)(px - hw + rf, 0.f);
			const float qy = (std::max)(py - hw + rf, 0.f);
			const float inX = (std::min)(px - hw + rf, 0.f);
			const float inY = (std::min)(py - hw + rf, 0.f);
			const float sd = std::sqrt(qx * qx + qy * qy) + (std::max)(inX, inY) - rf;
			const float cov = (std::clamp)(0.5f - sd, 0.f, 1.f);
			patch.alpha[static_cast<size_t>(y) * n + x] = static_cast<uint8_t>(cov * 255.f
				+ 0.5f);
		}
	}

	const auto kernel = BuildGaussianKernel(sigmaPx);
	if (kernel.size() > 1)
		SeparableBlur(patch.alpha, n, n, kernel);
	return patch;
}

// ---------------------------------------------------------------------------
// Fixed-capacity LRU cache of device-dependent A8 mask bitmaps.
// Keys are 0.5-DIP quantized so continuous float animation values cannot
// mint an unbounded number of entries, and the LRU cap (64) bounds the worst
// case anyway. Must be Reset() whenever the render target is discarded.
// ---------------------------------------------------------------------------

export struct ShadowPatchKey
{
	uint16_t radiusQ{0}; // radiusDip * 2
	uint16_t sigmaQ{0};  // sigmaDip  * 2
	uint16_t dpiQ{0};    // scale     * 4

	bool operator==(const ShadowPatchKey &) const = default;
};

export class ShadowPatchCache
{
public:
	struct Lookup
	{
		ID2D1Bitmap *mask{nullptr};
		float        sliceDip{0.f};
		float        padDip{0.f};
		int          patchPx{0};
		int          slicePx{0};
	};

	// dpi here is the render target dpi (e.g. 96/120/144); radius/sigma in DIP.
	Lookup Get(ID2D1RenderTarget *rt, float radiusDip, float sigmaDip, float dpi)
	{
		if (!rt) return {};
		const float scale  = (std::max)(dpi / 96.f, 0.25f);
		const float scaleQ = QuantizeShadowScale(scale);

		ShadowPatchKey key{
			static_cast<uint16_t>((std::clamp)(
				std::round(radiusDip * 2.f),
				0.f,
				65535.f)),
			static_cast<uint16_t>((std::clamp)(std::round(sigmaDip * 2.f), 0.f, 65535.f)),
			static_cast<uint16_t>((std::clamp)(std::round(scaleQ * 4.f), 0.f, 65535.f)),
		};

		++clock;
		for (auto &entry: entries)
		{
			if (entry.key == key)
			{
				entry.lastUse = clock;
				return {
					entry.mask.Get(),
					entry.sliceDip,
					entry.padDip,
					entry.patchPx,
					entry.slicePx
				};
			}
		}

		// Quantized radius/sigma are the cache identity — rasterize those, not
		// the raw input, so a hit is pixel-identical to a miss.
		const float radiusQ = static_cast<float>(key.radiusQ) / 2.f;
		const float sigmaQ  = static_cast<float>(key.sigmaQ) / 2.f;
		ShadowPatch patch   = BuildShadowPatch(radiusQ, sigmaQ, scaleQ);
		if (patch.size <= 0) return {};

		// The bitmap is created at exactly 96 DPI so that FillOpacityMask
		// src rectangles are unambiguous bitmap pixels (DIPs == pixels),
		// regardless of how the API interprets the coordinate space.
		Microsoft::WRL::ComPtr<ID2D1Bitmap> mask;
		const auto                          props = D2D1::BitmapProperties(
			D2D1::PixelFormat(DXGI_FORMAT_A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
			96.f,
			96.f);
		const HRESULT hr = rt->CreateBitmap(
			D2D1::SizeU(static_cast<UINT32>(patch.size), static_cast<UINT32>(patch.size)),
			patch.alpha.data(),
			static_cast<UINT32>(patch.size),
			&props,
			mask.GetAddressOf());
		if (FAILED(hr) || !mask) return {};

		if (entries.size() >= kCapacity)
		{
			// evict the least recently used entry
			size_t oldest = 0;
			for (size_t i = 1; i < entries.size(); ++i)
				if (entries[i].lastUse < entries[oldest].lastUse) oldest = i;
			entries.erase(entries.begin() + static_cast<std::ptrdiff_t>(oldest));
		}

		Entry entry;
		entry.key      = key;
		entry.lastUse  = clock;
		entry.mask     = mask;
		entry.sliceDip = patch.sliceDip;
		entry.padDip   = patch.padDip;
		entry.patchPx  = patch.size;
		entry.slicePx  = patch.slicePx;
		entries.push_back(std::move(entry));
		return {mask.Get(), patch.sliceDip, patch.padDip, patch.size, patch.slicePx};
	}

	void Reset()
	{
		entries.clear();
	}

private:
	struct Entry
	{
		ShadowPatchKey                      key{};
		uint64_t                            lastUse{0};
		Microsoft::WRL::ComPtr<ID2D1Bitmap> mask;
		float                               sliceDip{0.f};
		float                               padDip{0.f};
		int                                 patchPx{0};
		int                                 slicePx{0};
	};

	static constexpr size_t kCapacity = 64;
	std::vector<Entry>      entries;
	uint64_t                clock{0};
};

// ---------------------------------------------------------------------------
// Nine-slice mask drawing.
//
//   +--------+----------------+--------+
//   | TL     | T (stretched)  | TR     |
//   +--------+----------------+--------+
//   | L      | C (stretched)  | R      |
//   +--------+----------------+--------+
//   | BL     | B (stretched)  | BR     |
//   +--------+----------------+--------+
//
// `outer` is the final bounding box of the shadow in DIPs. Corners are drawn
// 1:1; edges stretch the single center column/row of the patch; the interior
// stretches the single center pixel. FillOpacityMask requires the aliased
// antialias mode in D2D 1.0, so the caller's AA mode is saved and restored.
// ---------------------------------------------------------------------------

export void DrawShadowSlices(
	ID2D1RenderTarget *rt,
	ID2D1Bitmap *      mask,
	ID2D1Brush *       brush,
	Rect               outer,
	float              sliceDip,
	int                patchPx,
	int                slicePx)
{
	if (!rt || !mask || !brush || outer.w <= 0.f || outer.h <= 0.f || slicePx <= 0)
		return;

	const float sdx = (std::min)(sliceDip, outer.w * 0.5f);
	const float sdy = (std::min)(sliceDip, outer.h * 0.5f);
	const float cw  = outer.w - 2.f * sdx; // center strip width  (may be 0)
	const float ch  = outer.h - 2.f * sdy; // center strip height (may be 0)
	const float eps = 0.5f;                // half-DIP overlap against hairline seams

	const int   cx    = (patchPx - 1) / 2; // center pixel row/column
	const float cxf   = static_cast<float>(cx);
	const float sp    = static_cast<float>(slicePx);
	const float right = static_cast<float>(patchPx - slicePx);
	// right/bottom corner origin

	const D2D1_ANTIALIAS_MODE prevAA = rt->GetAntialiasMode();
	rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);

	auto piece = [&](
		float dx,
		float dy,
		float dw,
		float dh,
		float sx,
		float sy,
		float sw,
		float sh)
	{
		if (dw <= 0.f || dh <= 0.f) return;
		D2D1_RECT_F dst = D2D1::RectF(dx, dy, dx + dw, dy + dh);
		D2D1_RECT_F src = D2D1::RectF(sx, sy, sx + sw, sy + sh);
		rt->FillOpacityMask(mask, brush, D2D1_OPACITY_MASK_CONTENT_GRAPHICS, &dst, &src);
	};

	const float x0 = outer.x,           y0 = outer.y;
	const float x1 = outer.x + outer.w, y1 = outer.y + outer.h;

	// corners — 1:1 native scale
	piece(x0, y0, sdx, sdy, 0.f, 0.f, sp, sp);
	piece(x1 - sdx, y0, sdx, sdy, right, 0.f, sp, sp);
	piece(x0, y1 - sdy, sdx, sdy, 0.f, right, sp, sp);
	piece(x1 - sdx, y1 - sdy, sdx, sdy, right, right, sp, sp);

	// edges — the center column/row carries the exact half-plane blur profile
	piece(x0 + sdx - eps, y0, cw + 2.f * eps, sdy, cxf, 0.f, 1.f, sp);         // top
	piece(x0 + sdx - eps, y1 - sdy, cw + 2.f * eps, sdy, cxf, right, 1.f, sp); // bottom
	piece(x0, y0 + sdy - eps, sdx, ch + 2.f * eps, 0.f, cxf, sp, 1.f);         // left
	piece(x1 - sdx, y0 + sdy - eps, sdx, ch + 2.f * eps, right, cxf, sp, 1.f); // right

	// center plateau — the single fully covered pixel stretched over the interior
	piece(x0 + sdx, y0 + sdy, cw, ch, cxf, cxf, 1.f, 1.f);

	rt->SetAntialiasMode(prevAA);
}
