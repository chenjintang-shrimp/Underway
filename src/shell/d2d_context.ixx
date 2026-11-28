//
// Created by jimmy on 2026/11/27.
//
module;
#include <Windows.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <numbers>
#include <string>
#include <string_view>
#include <vector>

export module shell.d2d;
import shell.layout;
import shell.svg;

export enum class TextAlign { Left, Center, Right };
export enum class FontWeight { Regular, Medium, SemiBold, Bold };

export struct D2DContext
{
	Microsoft::WRL::ComPtr<ID2D1Factory1>       d2dFactory;
	Microsoft::WRL::ComPtr<IDWriteFactory>      dwFactory;
	Microsoft::WRL::ComPtr<IWICImagingFactory>  wicFactory;
	Microsoft::WRL::ComPtr<ID2D1StrokeStyle>    roundStroke;
	Microsoft::WRL::ComPtr<ID2D1PathGeometry>   unitPowerArc;

	Microsoft::WRL::ComPtr<ID3D11Device>        d3dDevice;
	Microsoft::WRL::ComPtr<ID2D1Device>         d2dDevice;
	Microsoft::WRL::ComPtr<ID2D1DeviceContext>  d2dContext;
	Microsoft::WRL::ComPtr<IDXGISwapChain1>     swapChain;
	Microsoft::WRL::ComPtr<ID2D1Bitmap1>        targetBitmap;
	UINT64                                      epoch{1};

	HRESULT InitIndependent();
	HRESULT EnsureTarget(HWND hwnd);
	void    Resize(UINT width, UINT height);
	void    SetDpi(float dpi);
	bool    BeginFrame(HWND hwnd);
	void    EndFrame();
	void    Clear(unsigned rgb, float alpha = 1.f);

	void FillRect(Rect rect, unsigned rgb, float alpha = 1.f);
	void FillRoundRect(Rect rect, float radius, unsigned rgb, float alpha = 1.f);
	void DrawRoundRect(Rect rect, float radius, unsigned rgb, float alpha = 1.f, float stroke = 1.f);

	void FillCircle(float cx, float cy, float r, unsigned rgb, float alpha = 1.f);
	void DrawCircle(float cx, float cy, float r, unsigned rgb, float alpha = 1.f, float stroke = 1.5f);
	void DrawLine(float x1, float y1, float x2, float y2, unsigned rgb, float alpha = 1.f, float stroke = 1.5f);
	void DrawPowerGlyph(float cx, float cy, float size, unsigned rgb, float alpha = 0.92f, float stroke = 1.7f);

	bool DrawExeIcon(Rect rect, std::wstring_view exePath, float alpha = 1.f);
	bool DrawSvgWallpaperCover(Rect rect, UINT resourceId, float alpha = 1.f);

	void DrawLabel(Rect rect, std::wstring_view text, float fontSize, unsigned rgb,
		float alpha = 1.f, TextAlign align = TextAlign::Left, FontWeight weight = FontWeight::Regular);
	float MeasureTextWidth(std::wstring_view text, float fontSize, FontWeight weight = FontWeight::Regular);

private:
	struct BrushEntry
	{
		unsigned                                     rgb;
		float                                        alpha;
		Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush;
	};
	struct FormatEntry
	{
		float                                     size;
		FontWeight                                weight;
		TextAlign                                 align;
		Microsoft::WRL::ComPtr<IDWriteTextFormat> format;
	};
	struct IconEntry
	{
		std::wstring                        path;
		Microsoft::WRL::ComPtr<ID2D1Bitmap> bitmap;
		bool                                tried{false};
	};
	struct SvgWallpaperEntry
	{
		UINT                                id;
		float                               w{};
		float                               h{};
		Microsoft::WRL::ComPtr<ID2D1Bitmap> bitmap;
	};

	std::vector<BrushEntry>        brushes;
	std::vector<FormatEntry>       formats;
	std::vector<IconEntry>         icons;
	std::vector<SvgWallpaperEntry> svgWallpapers;
	HWND                           boundHwnd{nullptr};

	HRESULT               BindSwapChainTarget(HWND hwnd);
	ID2D1SolidColorBrush* Brush(unsigned rgb, float alpha);
	IDWriteTextFormat*    Format(float size, FontWeight weight, TextAlign align);
	ID2D1Bitmap*          IconBitmap(std::wstring_view exePath);
	ID2D1Bitmap*          SvgWallpaperBitmap(UINT resourceId, float w, float h);
	void                  DiscardTarget();
};

module :private;

static DWRITE_FONT_WEIGHT ToDWriteWeight(FontWeight weight)
{
	switch (weight)
	{
		case FontWeight::Medium:   return DWRITE_FONT_WEIGHT_MEDIUM;
		case FontWeight::SemiBold: return DWRITE_FONT_WEIGHT_SEMI_BOLD;
		case FontWeight::Bold:     return DWRITE_FONT_WEIGHT_BOLD;
		default:                   return DWRITE_FONT_WEIGHT_REGULAR;
	}
}

HRESULT D2DContext::InitIndependent()
{
	HRESULT hr = D2D1CreateFactory(
		D2D1_FACTORY_TYPE_SINGLE_THREADED,
		__uuidof(ID2D1Factory1),
		nullptr,
		reinterpret_cast<void**>(d2dFactory.GetAddressOf()));
	if (FAILED(hr)) return hr;

	d2dFactory->CreateStrokeStyle(
		D2D1::StrokeStyleProperties(
			D2D1_CAP_STYLE_ROUND,
			D2D1_CAP_STYLE_ROUND,
			D2D1_CAP_STYLE_ROUND,
			D2D1_LINE_JOIN_ROUND),
		nullptr, 0, roundStroke.GetAddressOf());

	if (SUCCEEDED(d2dFactory->CreatePathGeometry(unitPowerArc.GetAddressOf())))
	{
		Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
		if (SUCCEEDED(unitPowerArc->Open(&sink)))
		{
			constexpr float kDegToRad = std::numbers::pi_v<float> / 180.f;
			float a0 = -52.f * kDegToRad;
			float a1 = (-52.f + 284.f) * kDegToRad;
			sink->BeginFigure(D2D1::Point2F(std::cos(a0), std::sin(a0)), D2D1_FIGURE_BEGIN_HOLLOW);
			sink->AddArc(D2D1::ArcSegment(
				D2D1::Point2F(std::cos(a1), std::sin(a1)),
				D2D1::SizeF(1.f, 1.f),
				0.f,
				D2D1_SWEEP_DIRECTION_CLOCKWISE,
				D2D1_ARC_SIZE_LARGE));
			sink->EndFigure(D2D1_FIGURE_END_OPEN);
			sink->Close();
		}
	}

	CoCreateInstance(
		CLSID_WICImagingFactory,
		nullptr,
		CLSCTX_INPROC_SERVER,
		__uuidof(IWICImagingFactory),
		reinterpret_cast<void**>(wicFactory.GetAddressOf()));

	return DWriteCreateFactory(
		DWRITE_FACTORY_TYPE_SHARED,
		__uuidof(IDWriteFactory),
		reinterpret_cast<IUnknown**>(dwFactory.GetAddressOf()));
}

HRESULT D2DContext::BindSwapChainTarget(HWND hwnd)
{
	if (!swapChain || !d2dContext) return E_UNEXPECTED;

	Microsoft::WRL::ComPtr<IDXGISurface> backBuffer;
	HRESULT hr = swapChain->GetBuffer(0, __uuidof(IDXGISurface), reinterpret_cast<void**>(backBuffer.GetAddressOf()));
	if (FAILED(hr)) return hr;

	float dpi = static_cast<float>(GetDpiForWindow(hwnd));
	D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
		D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
		D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
		dpi,
		dpi);

	hr = d2dContext->CreateBitmapFromDxgiSurface(backBuffer.Get(), &props, targetBitmap.GetAddressOf());
	if (FAILED(hr)) return hr;

	d2dContext->SetTarget(targetBitmap.Get());
	d2dContext->SetDpi(dpi, dpi);
	d2dContext->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
	d2dContext->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
	return S_OK;
}

HRESULT D2DContext::EnsureTarget(HWND hwnd)
{
	if (swapChain && d2dContext && targetBitmap) return S_OK;
	if (!d2dFactory) return E_UNEXPECTED;

	boundHwnd = hwnd;

	static constexpr D3D_FEATURE_LEVEL kLevels[] = {
		D3D_FEATURE_LEVEL_11_1,
		D3D_FEATURE_LEVEL_11_0,
		D3D_FEATURE_LEVEL_10_1,
		D3D_FEATURE_LEVEL_10_0,
	};

	UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
	HRESULT hr = D3D11CreateDevice(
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
		if (FAILED(hr)) return hr;
	}

	Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
	hr = d3dDevice.As(&dxgiDevice);
	if (FAILED(hr)) return hr;

	hr = d2dFactory->CreateDevice(dxgiDevice.Get(), d2dDevice.GetAddressOf());
	if (FAILED(hr)) return hr;

	hr = d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, d2dContext.GetAddressOf());
	if (FAILED(hr)) return hr;

	Microsoft::WRL::ComPtr<IDXGIAdapter> dxgiAdapter;
	hr = dxgiDevice->GetAdapter(dxgiAdapter.GetAddressOf());
	if (FAILED(hr)) return hr;

	Microsoft::WRL::ComPtr<IDXGIFactory2> dxgiFactory;
	hr = dxgiAdapter->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(dxgiFactory.GetAddressOf()));
	if (FAILED(hr)) return hr;

	RECT rc{};
	GetClientRect(hwnd, &rc);
	UINT w = static_cast<UINT>((std::max)(1L, rc.right - rc.left));
	UINT h = static_cast<UINT>((std::max)(1L, rc.bottom - rc.top));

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
	desc.AlphaMode          = DXGI_ALPHA_MODE_IGNORE;

	hr = dxgiFactory->CreateSwapChainForHwnd(d3dDevice.Get(), hwnd, &desc, nullptr, nullptr, swapChain.GetAddressOf());
	if (FAILED(hr)) return hr;

	dxgiFactory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
	return BindSwapChainTarget(hwnd);
}

void D2DContext::DiscardTarget()
{
	brushes.clear();
	icons.clear();
	svgWallpapers.clear();
	if (d2dContext) d2dContext->SetTarget(nullptr);
	targetBitmap.Reset();
	swapChain.Reset();
	d2dContext.Reset();
	d2dDevice.Reset();
	d3dDevice.Reset();
	++epoch;
}

void D2DContext::Resize(UINT width, UINT height)
{
	if (!swapChain || !d2dContext || width == 0 || height == 0) return;
	d2dContext->SetTarget(nullptr);
	targetBitmap.Reset();

	HRESULT hr = swapChain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0);
	if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || FAILED(hr))
	{
		DiscardTarget();
		return;
	}
	if (FAILED(BindSwapChainTarget(boundHwnd)))
		DiscardTarget();
}

void D2DContext::SetDpi(float dpi)
{
	if (d2dContext)
		d2dContext->SetDpi(dpi, dpi);
}

bool D2DContext::BeginFrame(HWND hwnd)
{
	if (FAILED(EnsureTarget(hwnd))) return false;
	d2dContext->BeginDraw();
	return true;
}

void D2DContext::EndFrame()
{
	if (!d2dContext || !swapChain) return;

	HRESULT hr = d2dContext->EndDraw();
	if (hr == D2DERR_RECREATE_TARGET)
	{
		DiscardTarget();
		return;
	}

	// SyncInterval = 1 enforces hardware VSync via DXGI Flip Model
	hr = swapChain->Present(1, 0);
	if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
		DiscardTarget();
}

void D2DContext::Clear(unsigned rgb, float alpha)
{
	if (d2dContext)
		d2dContext->Clear(D2D1::ColorF(rgb, alpha));
}

ID2D1SolidColorBrush* D2DContext::Brush(unsigned rgb, float alpha)
{
	if (!d2dContext) return nullptr;
	for (auto& entry : brushes)
		if (entry.rgb == rgb && entry.alpha == alpha) return entry.brush.Get();

	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush;
	if (FAILED(d2dContext->CreateSolidColorBrush(D2D1::ColorF(rgb, alpha), &brush))) return nullptr;
	brushes.push_back({rgb, alpha, brush});
	return brush.Get();
}

IDWriteTextFormat* D2DContext::Format(float size, FontWeight weight, TextAlign align)
{
	if (!dwFactory) return nullptr;
	for (auto& entry : formats)
		if (entry.size == size && entry.weight == weight && entry.align == align) return entry.format.Get();

	Microsoft::WRL::ComPtr<IDWriteTextFormat> format;
	if (FAILED(dwFactory->CreateTextFormat(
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
		align == TextAlign::Center ? DWRITE_TEXT_ALIGNMENT_CENTER :
		align == TextAlign::Right  ? DWRITE_TEXT_ALIGNMENT_TRAILING :
		                             DWRITE_TEXT_ALIGNMENT_LEADING);
	format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
	format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
	formats.push_back({size, weight, align, format});
	return format.Get();
}

ID2D1Bitmap* D2DContext::IconBitmap(std::wstring_view exePath)
{
	if (!d2dContext || !wicFactory) return nullptr;
	for (auto& entry : icons)
		if (entry.path == exePath) return entry.bitmap.Get();

	IconEntry entry{};
	entry.path  = std::wstring(exePath);
	entry.tried = true;

	HICON hIcon = nullptr;
	UINT  extracted = PrivateExtractIconsW(entry.path.c_str(), 0, 64, 64, &hIcon, nullptr, 1, 0);
	if (extracted > 0 && hIcon)
	{
		Microsoft::WRL::ComPtr<IWICBitmap> wicBmp;
		if (SUCCEEDED(wicFactory->CreateBitmapFromHICON(hIcon, &wicBmp)))
		{
			Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
			if (SUCCEEDED(wicFactory->CreateFormatConverter(&converter)) &&
				SUCCEEDED(converter->Initialize(
					wicBmp.Get(),
					GUID_WICPixelFormat32bppPBGRA,
					WICBitmapDitherTypeNone,
					nullptr,
					0.f,
					WICBitmapPaletteTypeCustom)))
			{
				d2dContext->CreateBitmapFromWicBitmap(converter.Get(), nullptr, entry.bitmap.GetAddressOf());
			}
		}
		DestroyIcon(hIcon);
	}

	ID2D1Bitmap* result = entry.bitmap.Get();
	icons.push_back(std::move(entry));
	return result;
}

ID2D1Bitmap* D2DContext::SvgWallpaperBitmap(UINT resourceId, float w, float h)
{
	if (!d2dFactory || !d2dContext || w <= 0.f || h <= 0.f) return nullptr;
	for (auto& entry : svgWallpapers)
	{
		if (entry.id == resourceId)
		{
			if (entry.w == w && entry.h == h && entry.bitmap)
				return entry.bitmap.Get();
			entry.w      = w;
			entry.h      = h;
			entry.bitmap = RasterizeEmbeddedSvg(d2dFactory.Get(), d2dContext.Get(), resourceId, w, h);
			return entry.bitmap.Get();
		}
	}

	SvgWallpaperEntry entry{};
	entry.id     = resourceId;
	entry.w      = w;
	entry.h      = h;
	entry.bitmap = RasterizeEmbeddedSvg(d2dFactory.Get(), d2dContext.Get(), resourceId, w, h);
	ID2D1Bitmap* result = entry.bitmap.Get();
	svgWallpapers.push_back(std::move(entry));
	return result;
}

void D2DContext::FillRect(Rect rect, unsigned rgb, float alpha)
{
	if (auto* brush = Brush(rgb, alpha))
		d2dContext->FillRectangle(rect, brush);
}

void D2DContext::FillRoundRect(Rect rect, float radius, unsigned rgb, float alpha)
{
	if (auto* brush = Brush(rgb, alpha))
		d2dContext->FillRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), brush);
}

void D2DContext::DrawRoundRect(Rect rect, float radius, unsigned rgb, float alpha, float stroke)
{
	if (auto* brush = Brush(rgb, alpha))
		d2dContext->DrawRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), brush, stroke);
}

void D2DContext::FillCircle(float cx, float cy, float r, unsigned rgb, float alpha)
{
	if (auto* brush = Brush(rgb, alpha))
		d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), brush);
}

void D2DContext::DrawCircle(float cx, float cy, float r, unsigned rgb, float alpha, float stroke)
{
	if (auto* brush = Brush(rgb, alpha))
		d2dContext->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), brush, stroke, roundStroke.Get());
}

void D2DContext::DrawLine(float x1, float y1, float x2, float y2, unsigned rgb, float alpha, float stroke)
{
	if (auto* brush = Brush(rgb, alpha))
		d2dContext->DrawLine(D2D1::Point2F(x1, y1), D2D1::Point2F(x2, y2), brush, stroke, roundStroke.Get());
}

void D2DContext::DrawPowerGlyph(float cx, float cy, float size, unsigned rgb, float alpha, float stroke)
{
	if (!d2dContext || !unitPowerArc) return;
	auto* brush = Brush(rgb, alpha);
	if (!brush) return;

	float r = size * 0.40f;
	D2D1_MATRIX_3X2_F prev{};
	d2dContext->GetTransform(&prev);

	D2D1_MATRIX_3X2_F xform =
		D2D1::Matrix3x2F::Scale(D2D1::SizeF(r, r)) *
		D2D1::Matrix3x2F::Translation(cx, cy + size * 0.04f);
	d2dContext->SetTransform(xform * prev);
	d2dContext->DrawGeometry(unitPowerArc.Get(), brush, stroke / r, roundStroke.Get());
	d2dContext->SetTransform(prev);

	d2dContext->DrawLine(
		D2D1::Point2F(cx, cy - r * 1.08f),
		D2D1::Point2F(cx, cy + size * 0.02f),
		brush, stroke, roundStroke.Get());
}

bool D2DContext::DrawExeIcon(Rect rect, std::wstring_view exePath, float alpha)
{
	auto* bmp = IconBitmap(exePath);
	if (!bmp) return false;
	d2dContext->DrawBitmap(bmp, rect, alpha, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
	return true;
}

bool D2DContext::DrawSvgWallpaperCover(Rect rect, UINT resourceId, float alpha)
{
	auto* bmp = SvgWallpaperBitmap(resourceId, rect.w, rect.h);
	if (!bmp) return false;
	d2dContext->DrawBitmap(bmp, rect, alpha, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
	return true;
}

void D2DContext::DrawLabel(Rect rect, std::wstring_view text, float fontSize, unsigned rgb,
	float alpha, TextAlign align, FontWeight weight)
{
	auto* brush  = Brush(rgb, alpha);
	auto* format = Format(fontSize, weight, align);
	if (brush && format)
		d2dContext->DrawTextW(
			text.data(),
			static_cast<UINT32>(text.size()),
			format,
			rect,
			brush,
			D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

float D2DContext::MeasureTextWidth(std::wstring_view text, float fontSize, FontWeight weight)
{
	if (text.empty() || !dwFactory) return 0.f;
	auto* format = Format(fontSize, weight, TextAlign::Left);
	if (!format) return 0.f;
	Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
	if (FAILED(dwFactory->CreateTextLayout(text.data(), static_cast<UINT32>(text.size()), format, 100000.f, 1000.f, &layout))) return 0.f;
	DWRITE_TEXT_METRICS metrics{};
	return SUCCEEDED(layout->GetMetrics(&metrics)) ? metrics.widthIncludingTrailingWhitespace : 0.f;
}
