module;
#include <Windows.h>
#include <d2d1.h>
#include <wrl/client.h>
#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

export module shell.svg;

export Microsoft::WRL::ComPtr<ID2D1Bitmap> RasterizeEmbeddedSvg(
	ID2D1Factory *     factory,
	ID2D1RenderTarget *hostTarget,
	UINT               resourceId,
	float              widthDip,
	float              heightDip);

// Rasterizes in-memory SVG markup, aspect-preserving contain-fit onto a
// transparent backing (Quick Look preview). Reports the parsed viewBox
// dimensions (the 1920x1080 fallback applies when no viewBox is present).
export Microsoft::WRL::ComPtr<ID2D1Bitmap> RasterizeSvgMemory(
	ID2D1Factory *     factory,
	ID2D1RenderTarget *hostTarget,
	std::string_view   xml,
	float              maxW,
	float              maxH,
	float &            outVbW,
	float &            outVbH);

module :private;

namespace
{
	struct SvgStop
	{
		float    offset{};
		unsigned rgb{};
		float    alpha{1.f};
	};

	struct SvgGradient
	{
		bool                 radial{false};
		float                x1{0.f},  y1{0.f},  x2{1.f}, y2{0.f};
		float                cx{0.5f}, cy{0.5f}, r{0.5f};
		std::vector<SvgStop> stops;
	};

	struct BrushCacheKey
	{
		unsigned rgb;
		float    alpha;
	};

	struct GroupState
	{
		D2D1_MATRIX_3X2_F ctm{};
		std::string       fill;
		float             opacity{1.f};
	};

	struct SvgDrawContext
	{
		ID2D1Factory *                               factory{};
		ID2D1RenderTarget *                          rt{};
		Microsoft::WRL::ComPtr<ID2D1StrokeStyle>     roundStroke;
		std::unordered_map<std::string, SvgGradient> gradients;
		std::vector<std::pair<BrushCacheKey, Microsoft::WRL::ComPtr<
			ID2D1SolidColorBrush> > > solidBrushes;

		ID2D1SolidColorBrush *GetSolidBrush(unsigned rgb, float alpha)
		{
			alpha = (std::clamp)(alpha, 0.f, 1.f);
			for (auto &[key, brush]: solidBrushes)
			{
				if (key.rgb == rgb && key.alpha == alpha)
					return brush.Get();
			}
			Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush;
			if (FAILED(rt->CreateSolidColorBrush(D2D1::ColorF(rgb, alpha), &brush)))
				return nullptr;
			solidBrushes.push_back({{rgb, alpha}, brush});
			return brush.Get();
		}

		Microsoft::WRL::ComPtr<ID2D1Brush> CreatePaintBrush(
			std::string_view   spec,
			float              alpha,
			const D2D1_RECT_F &bounds)
		{
			if (spec.empty() || spec == "none")
				return nullptr;

			if (spec.starts_with("url(#"))
			{
				size_t end = spec.find(')', 5);
				if (end == std::string_view::npos) return nullptr;
				std::string id(spec.substr(5, end - 5));
				auto        it = gradients.find(id);
				if (it == gradients.end() || it->second.stops.empty())
					return nullptr;

				const auto &                    g = it->second;
				std::vector<D2D1_GRADIENT_STOP> d2dStops;
				d2dStops.reserve(g.stops.size());
				for (const auto &s: g.stops)
					d2dStops.push_back({s.offset, D2D1::ColorF(s.rgb, s.alpha * alpha)});

				Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> collection;
				if (FAILED(
					rt->CreateGradientStopCollection(
						d2dStops.data(),
						static_cast<UINT32>(d2dStops.size()),
						D2D1_GAMMA_2_2,
						D2D1_EXTEND_MODE_CLAMP,
						&collection)))
					return nullptr;

				float bw = (std::max)(1.f, bounds.right - bounds.left);
				float bh = (std::max)(1.f, bounds.bottom - bounds.top);

				if (!g.radial)
				{
					Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> lgb;
					if (SUCCEEDED(
						rt->CreateLinearGradientBrush(
							D2D1::LinearGradientBrushProperties(
								D2D1::Point2F(
									bounds.left + g.x1 * bw,
									bounds.top + g.y1 * bh),
								D2D1::Point2F(
									bounds.left + g.x2 * bw,
									bounds.top + g.y2 * bh)),
							collection.Get(),
							&lgb)))
						return lgb;
					return nullptr;
				}

				Microsoft::WRL::ComPtr<ID2D1RadialGradientBrush> rgbBrush;
				if (SUCCEEDED(
					rt->CreateRadialGradientBrush(
						D2D1::RadialGradientBrushProperties(
							D2D1::Point2F(
								bounds.left + g.cx * bw,
								bounds.top + g.cy * bh),
							D2D1::Point2F(0.f, 0.f),
							g.r * bw,
							g.r * bh),
						collection.Get(),
						&rgbBrush)))
					return rgbBrush;
				return nullptr;
			}

			if (spec.front() == '#' && spec.size() == 7)
			{
				unsigned rgb = 0;
				auto     res = std::from_chars(spec.data() + 1, spec.data() + 7, rgb, 16);
				if (res.ec == std::errc{})
					return GetSolidBrush(rgb, alpha);
			}
			return nullptr;
		}
	};

	static std::string_view Trim(std::string_view s)
	{
		while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.
				remove_prefix(1);
		while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.
				remove_suffix(1);
		return s;
	}

	static float ParseFloat(std::string_view s, float fallback = 0.f)
	{
		s = Trim(s);
		if (s.empty()) return fallback;
		std::string tmp(s);
		char *      end = nullptr;
		float       v   = std::strtof(tmp.c_str(), &end);
		return end != tmp.c_str() ? v : fallback;
	}

	static float ParsePctOrUnit(std::string_view s, float fallback = 0.f)
	{
		s = Trim(s);
		if (s.empty()) return fallback;
		if (s.back() == '%')
			return ParseFloat(s.substr(0, s.size() - 1), fallback * 100.f) * 0.01f;
		return ParseFloat(s, fallback);
	}

	static unsigned ParseHexColor(std::string_view s, unsigned fallback = 0)
	{
		s = Trim(s);
		if (s.size() == 7 && s.front() == '#')
		{
			unsigned rgb = fallback;
			std::from_chars(s.data() + 1, s.data() + 7, rgb, 16);
			return rgb;
		}
		return fallback;
	}

	static std::string_view GetAttr(std::string_view tag, std::string_view name)
	{
		size_t pos = 0;
		while (pos < tag.size())
		{
			size_t found = tag.find(name, pos);
			if (found == std::string_view::npos) return {};
			bool okBefore = found > 0 && (std::isspace(
				static_cast<unsigned char>(tag[found - 1])) || tag[found - 1] == '<');
			size_t after = found + name.size();
			if (okBefore && after < tag.size() && tag[after] == '=')
			{
				size_t qStart = after + 1;
				if (qStart < tag.size() && (tag[qStart] == '"' || tag[qStart] == '\''))
				{
					char   quote = tag[qStart];
					size_t qEnd  = tag.find(quote, qStart + 1);
					if (qEnd != std::string_view::npos)
						return tag.substr(qStart + 1, qEnd - qStart - 1);
				}
			}
			pos = after;
		}
		return {};
	}

	static std::vector<float> ParseFloatList(std::string_view str)
	{
		std::vector<float> vals;
		const char *       p   = str.data();
		const char *       end = p + str.size();
		while (p < end)
		{
			while (p < end && (std::isspace(static_cast<unsigned char>(*p)) || *p == ','))
				++p;
			if (p >= end) break;
			char *nxt = nullptr;
			float v   = std::strtof(p, &nxt);
			if (nxt == p) break;
			p = nxt;
			vals.push_back(v);
		}
		return vals;
	}

	static std::vector<D2D1_POINT_2F> ParsePointList(std::string_view pointsStr)
	{
		auto                       nums = ParseFloatList(pointsStr);
		std::vector<D2D1_POINT_2F> pts;
		pts.reserve(nums.size() / 2);
		for (size_t i = 0; i + 1 < nums.size(); i += 2)
			pts.push_back(D2D1::Point2F(nums[i], nums[i + 1]));
		return pts;
	}

	static D2D1_MATRIX_3X2_F ParseTransform(std::string_view str)
	{
		D2D1_MATRIX_3X2_F result = D2D1::Matrix3x2F::Identity();
		size_t            pos    = 0;
		while (pos < str.size())
		{
			size_t lp = str.find('(', pos);
			if (lp == std::string_view::npos) break;
			size_t rp = str.find(')', lp + 1);
			if (rp == std::string_view::npos) break;

			std::string_view  op   = Trim(str.substr(pos, lp - pos));
			auto              args = ParseFloatList(str.substr(lp + 1, rp - lp - 1));
			D2D1_MATRIX_3X2_F step = D2D1::Matrix3x2F::Identity();

			if (op == "translate" && !args.empty())
			{
				float tx = args[0];
				float ty = args.size() >= 2 ? args[1] : 0.f;
				step     = D2D1::Matrix3x2F::Translation(tx, ty);
			}
			else if (op == "scale" && !args.empty())
			{
				float sx = args[0];
				float sy = args.size() >= 2 ? args[1] : sx;
				step     = D2D1::Matrix3x2F::Scale(sx, sy);
			}
			else if (op == "rotate" && !args.empty())
			{
				D2D1_POINT_2F center = args.size() >= 3
					                       ? D2D1::Point2F(args[1], args[2])
					                       : D2D1::Point2F(0.f, 0.f);
				step = D2D1::Matrix3x2F::Rotation(args[0], center);
			}
			else if (op == "matrix" && args.size() >= 6)
			{
				step = D2D1::Matrix3x2F(
					args[0],
					args[1],
					args[2],
					args[3],
					args[4],
					args[5]);
			}

			// SVG applies transform list right-to-left; in D2D row-vector order that is step * result
			result = step * result;
			pos    = rp + 1;
		}
		return result;
	}

	static void ExpandBounds(D2D1_RECT_F &b, float x, float y)
	{
		b.left   = (std::min)(b.left, x);
		b.top    = (std::min)(b.top, y);
		b.right  = (std::max)(b.right, x);
		b.bottom = (std::max)(b.bottom, y);
	}

	static bool BuildPolygonGeometry(
		ID2D1Factory *                             factory,
		const std::vector<D2D1_POINT_2F> &         pts,
		Microsoft::WRL::ComPtr<ID2D1PathGeometry> &outGeom,
		D2D1_RECT_F &                              outBounds)
	{
		if (pts.size() < 3) return false;
		if (FAILED(factory->CreatePathGeometry(&outGeom))) return false;
		Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
		if (FAILED(outGeom->Open(&sink))) return false;

		outBounds = {pts[0].x, pts[0].y, pts[0].x, pts[0].y};
		sink->BeginFigure(pts[0], D2D1_FIGURE_BEGIN_FILLED);
		for (size_t i = 1; i < pts.size(); ++i)
		{
			sink->AddLine(pts[i]);
			ExpandBounds(outBounds, pts[i].x, pts[i].y);
		}
		sink->EndFigure(D2D1_FIGURE_END_CLOSED);
		return SUCCEEDED(sink->Close());
	}

	// Open-figure variant for <polyline>: same geometry pipeline but the figure
	// stays open so strokes do not close the loop. Filling an open figure is
	// still meaningful — D2D implicitly closes it, matching the SVG spec.
	static bool BuildPolylineGeometry(
		ID2D1Factory *                             factory,
		const std::vector<D2D1_POINT_2F> &         pts,
		Microsoft::WRL::ComPtr<ID2D1PathGeometry> &outGeom,
		D2D1_RECT_F &                              outBounds)
	{
		if (pts.size() < 2) return false;
		if (FAILED(factory->CreatePathGeometry(&outGeom))) return false;
		Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
		if (FAILED(outGeom->Open(&sink))) return false;

		outBounds = {pts[0].x, pts[0].y, pts[0].x, pts[0].y};
		sink->BeginFigure(pts[0], D2D1_FIGURE_BEGIN_FILLED);
		for (size_t i = 1; i < pts.size(); ++i)
		{
			sink->AddLine(pts[i]);
			ExpandBounds(outBounds, pts[i].x, pts[i].y);
		}
		sink->EndFigure(D2D1_FIGURE_END_OPEN);
		return SUCCEEDED(sink->Close());
	}

	static bool BuildPathGeometryMLZ(
		ID2D1Factory *                             factory,
		std::string_view                           d,
		bool                                       evenOdd,
		Microsoft::WRL::ComPtr<ID2D1PathGeometry> &outGeom,
		D2D1_RECT_F &                              outBounds)
	{
		if (FAILED(factory->CreatePathGeometry(&outGeom))) return false;
		Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
		if (FAILED(outGeom->Open(&sink))) return false;
		if (evenOdd) sink->SetFillMode(D2D1_FILL_MODE_ALTERNATE);

		outBounds = {
			(std::numeric_limits<float>::max)(),
			(std::numeric_limits<float>::max)(),
			std::numeric_limits<float>::lowest(),
			std::numeric_limits<float>::lowest(),
		};

		const char *p       = d.data();
		const char *end     = p + d.size();
		auto        skipSep = [&]()
		{
			while (p < end && (std::isspace(static_cast<unsigned char>(*p)) || *p == ','))
				++p;
		};
		auto nextFloat = [&](float &out) -> bool
		{
			skipSep();
			if (p >= end) return false;
			char *nxt = nullptr;
			out       = std::strtof(p, &nxt);
			if (nxt == p) return false;
			p = nxt;
			return true;
		};

		bool inFigure = false;
		char cmd      = 0;
		while (p < end)
		{
			skipSep();
			if (p >= end) break;
			if (std::isalpha(static_cast<unsigned char>(*p)))
				cmd = *p++;

			if (cmd == 'M' || cmd == 'L')
			{
				float x{}, y{};
				if (!nextFloat(x) || !nextFloat(y)) break;
				ExpandBounds(outBounds, x, y);
				if (cmd == 'M')
				{
					if (inFigure) sink->EndFigure(D2D1_FIGURE_END_OPEN);
					sink->BeginFigure(D2D1::Point2F(x, y), D2D1_FIGURE_BEGIN_FILLED);
					inFigure = true;
					cmd      = 'L';
				}
				else
				{
					if (!inFigure)
					{
						sink->BeginFigure(D2D1::Point2F(x, y), D2D1_FIGURE_BEGIN_FILLED);
						inFigure = true;
					}
					else
					{
						sink->AddLine(D2D1::Point2F(x, y));
					}
				}
			}
			else if (cmd == 'Z' || cmd == 'z')
			{
				if (inFigure)
				{
					sink->EndFigure(D2D1_FIGURE_END_CLOSED);
					inFigure = false;
				}
				cmd = 0;
			}
			else
			{
				++p;
			}
		}
		if (inFigure)
			sink->EndFigure(D2D1_FIGURE_END_OPEN);

		if (outBounds.left > outBounds.right) return false;
		return SUCCEEDED(sink->Close());
	}
} // namespace

namespace
{
	// Shared rasterization core: cover-fit with opaque backdrop for the embedded
	// wallpaper, contain-fit with transparent backing for Quick Look previews.
	Microsoft::WRL::ComPtr<ID2D1Bitmap> RasterizeSvgXmlCore(
		ID2D1Factory *     factory,
		ID2D1RenderTarget *hostTarget,
		std::string_view   xml,
		float              widthDip,
		float              heightDip,
		bool               containMode,
		bool               opaqueBackdrop,
		float *            outVbW,
		float *            outVbH)
	{
		if (!factory || !hostTarget || widthDip <= 0.f || heightDip <= 0.f)
			return nullptr;

		Microsoft::WRL::ComPtr<ID2D1BitmapRenderTarget> compatTarget;
		if (FAILED(
			hostTarget->CreateCompatibleRenderTarget(
				D2D1::SizeF(widthDip, heightDip),
				&compatTarget)))
			return nullptr;

		SvgDrawContext ctx;
		ctx.factory = factory;
		ctx.rt      = compatTarget.Get();
		factory->CreateStrokeStyle(
			D2D1::StrokeStyleProperties(
				D2D1_CAP_STYLE_ROUND,
				D2D1_CAP_STYLE_ROUND,
				D2D1_CAP_STYLE_ROUND,
				D2D1_LINE_JOIN_ROUND),
			nullptr,
			0,
			&ctx.roundStroke);

		float                   vbX        = 0.f, vbY = 0.f, vbW = 1920.f, vbH = 1080.f;
		bool                    inDefs     = false;
		bool                    inGradient = false;
		std::string             curGradientId;
		SvgGradient             curGradient;
		std::vector<GroupState> groupStack;

		compatTarget->BeginDraw();
		compatTarget->Clear(
			opaqueBackdrop ? D2D1::ColorF(0x12141D, 1.f) : D2D1::ColorF(0x000000, 0.f));
		compatTarget->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

		auto initGroupStack = [&]()
		{
			if (!groupStack.empty()) return;
			float scale = containMode
				              ? (std::min)(widthDip / vbW, heightDip / vbH)
				              : (std::max)(widthDip / vbW, heightDip / vbH);
			float             tx   = (widthDip - vbW * scale) * 0.5f - vbX * scale;
			float             ty   = (heightDip - vbH * scale) * 0.5f - vbY * scale;
			D2D1_MATRIX_3X2_F root =
					D2D1::Matrix3x2F::Scale(D2D1::SizeF(scale, scale)) *
					D2D1::Matrix3x2F::Translation(tx, ty);
			groupStack.push_back({root, {}, 1.f});
			compatTarget->SetTransform(root);
		};

		size_t pos = 0;
		while (pos < xml.size())
		{
			size_t lt = xml.find('<', pos);
			if (lt == std::string_view::npos) break;
			if (xml.substr(lt).starts_with("<!--"))
			{
				size_t cEnd = xml.find("-->", lt + 4);
				pos         = (cEnd == std::string_view::npos) ? xml.size() : (cEnd + 3);
				continue;
			}
			size_t gt = xml.find('>', lt + 1);
			if (gt == std::string_view::npos) break;
			pos = gt + 1;

			std::string_view tag = Trim(xml.substr(lt + 1, gt - lt - 1));
			if (tag.empty() || tag.front() == '?') continue;

			if (tag.front() == '/')
			{
				std::string_view closeName = Trim(tag.substr(1));
				if (closeName == "defs") inDefs = false;
				else if ((closeName == "linearGradient" || closeName == "radialGradient")
					&& inGradient)
				{
					ctx.gradients[curGradientId] = std::move(curGradient);
					inGradient                   = false;
				}
				else if (closeName == "g" && !inDefs && groupStack.size() > 1)
				{
					groupStack.pop_back();
					compatTarget->SetTransform(groupStack.back().ctm);
				}
				continue;
			}

			bool selfClosing = tag.back() == '/';
			if (selfClosing) tag.remove_suffix(1);

			size_t nameEnd = 0;
			while (nameEnd < tag.size() && !std::isspace(
				static_cast<unsigned char>(tag[nameEnd])))
				++nameEnd;
			std::string_view name = tag.substr(0, nameEnd);

			if (name == "svg")
			{
				auto vb = GetAttr(tag, "viewBox");
				if (!vb.empty())
				{
					auto pts = ParsePointList(vb);
					if (pts.size() >= 2)
					{
						vbX = pts[0].x;
						vbY = pts[0].y;
						vbW = (std::max)(1.f, pts[1].x);
						vbH = (std::max)(1.f, pts[1].y);
					}
				}
				continue;
			}

			if (name == "defs")
			{
				if (!selfClosing) inDefs = true;
				continue;
			}

			if (name == "linearGradient" || name == "radialGradient")
			{
				curGradientId      = std::string(GetAttr(tag, "id"));
				curGradient        = SvgGradient{};
				curGradient.radial = (name == "radialGradient");
				if (!curGradient.radial)
				{
					curGradient.x1 = ParsePctOrUnit(GetAttr(tag, "x1"), 0.f);
					curGradient.y1 = ParsePctOrUnit(GetAttr(tag, "y1"), 0.f);
					curGradient.x2 = ParsePctOrUnit(GetAttr(tag, "x2"), 1.f);
					curGradient.y2 = ParsePctOrUnit(GetAttr(tag, "y2"), 0.f);
				}
				else
				{
					curGradient.cx = ParsePctOrUnit(GetAttr(tag, "cx"), 0.5f);
					curGradient.cy = ParsePctOrUnit(GetAttr(tag, "cy"), 0.5f);
					curGradient.r  = ParsePctOrUnit(GetAttr(tag, "r"), 0.5f);
				}
				inGradient = !selfClosing;
				if (selfClosing && !curGradientId.empty())
					ctx.gradients[curGradientId] = std::move(curGradient);
				continue;
			}

			if (name == "stop" && inGradient)
			{
				SvgStop stop{};
				stop.offset = ParsePctOrUnit(GetAttr(tag, "offset"), 0.f);
				stop.rgb    = ParseHexColor(GetAttr(tag, "stop-color"), 0x000000);
				stop.alpha  = ParseFloat(GetAttr(tag, "stop-opacity"), 1.f);
				curGradient.stops.push_back(stop);
				continue;
			}

			if (inDefs) continue;

			if (name == "g")
			{
				initGroupStack();
				if (!selfClosing)
				{
					GroupState next = groupStack.back();
					auto       tf   = GetAttr(tag, "transform");
					if (!tf.empty())
						next.ctm = ParseTransform(tf) * next.ctm;
					auto gFill = GetAttr(tag, "fill");
					if (!gFill.empty())
						next.fill = std::string(gFill);
					auto gOp = GetAttr(tag, "opacity");
					if (!gOp.empty())
						next.opacity *= ParseFloat(gOp, 1.f);
					groupStack.push_back(std::move(next));
					compatTarget->SetTransform(groupStack.back().ctm);
				}
				continue;
			}

			initGroupStack();
			const auto &curState = groupStack.back();

			auto resolveFill = [&](std::string_view localFill) -> std::string_view
			{
				return localFill.empty() ? std::string_view(curState.fill) : localFill;
			};

			if (name == "rect")
			{
				float       rx = ParseFloat(GetAttr(tag, "x"), 0.f);
				float       ry = ParseFloat(GetAttr(tag, "y"), 0.f);
				float       rw = ParseFloat(GetAttr(tag, "width"), vbW);
				float       rh = ParseFloat(GetAttr(tag, "height"), vbH);
				D2D1_RECT_F bounds{rx, ry, rx + rw, ry + rh};
				float       fillOp = curState.opacity * ParseFloat(
					GetAttr(tag, "fill-opacity"),
					1.f) * ParseFloat(GetAttr(tag, "opacity"), 1.f);
				if (auto brush = ctx.CreatePaintBrush(
					resolveFill(GetAttr(tag, "fill")),
					fillOp,
					bounds))
					compatTarget->FillRectangle(bounds, brush.Get());
				continue;
			}

			if (name == "circle")
			{
				float cx = ParseFloat(GetAttr(tag, "cx"), 0.f);
				float cy = ParseFloat(GetAttr(tag, "cy"), 0.f);
				float cr = ParseFloat(GetAttr(tag, "r"), 0.f);
				if (cr > 0.f)
				{
					D2D1_ELLIPSE ellipse = D2D1::Ellipse(D2D1::Point2F(cx, cy), cr, cr);
					D2D1_RECT_F  bounds{cx - cr, cy - cr, cx + cr, cy + cr};
					float        baseOp = curState.opacity * ParseFloat(
						GetAttr(tag, "opacity"),
						1.f);
					float fillOp = ParseFloat(GetAttr(tag, "fill-opacity"), 1.f) * baseOp;
					if (auto brush = ctx.CreatePaintBrush(
						resolveFill(GetAttr(tag, "fill")),
						fillOp,
						bounds))
						compatTarget->FillEllipse(ellipse, brush.Get());

					auto strokeSpec = GetAttr(tag, "stroke");
					if (!strokeSpec.empty() && strokeSpec != "none")
					{
						float strokeOp = ParseFloat(
							GetAttr(tag, "stroke-opacity"),
							1.f) * baseOp;
						float strokeWidth = ParseFloat(GetAttr(tag, "stroke-width"), 1.f);
						if (auto strokeBrush = ctx.CreatePaintBrush(
							strokeSpec,
							strokeOp,
							bounds))
							compatTarget->DrawEllipse(
								ellipse,
								strokeBrush.Get(),
								strokeWidth);
					}
				}
				continue;
			}

			if (name == "line")
			{
				float x1         = ParseFloat(GetAttr(tag, "x1"), 0.f);
				float y1         = ParseFloat(GetAttr(tag, "y1"), 0.f);
				float x2         = ParseFloat(GetAttr(tag, "x2"), 0.f);
				float y2         = ParseFloat(GetAttr(tag, "y2"), 0.f);
				auto  strokeSpec = GetAttr(tag, "stroke");
				if (!strokeSpec.empty() && strokeSpec != "none")
				{
					D2D1_RECT_F bounds{
						(std::min)(x1, x2),
						(std::min)(y1, y2),
						(std::max)(x1, x2),
						(std::max)(y1, y2)
					};
					float strokeOp = curState.opacity * ParseFloat(
								GetAttr(tag, "opacity"),
								1.f)
							* ParseFloat(GetAttr(tag, "stroke-opacity"), 1.f);
					float strokeWidth = ParseFloat(GetAttr(tag, "stroke-width"), 1.f);
					if (auto strokeBrush = ctx.CreatePaintBrush(
						strokeSpec,
						strokeOp,
						bounds))
					{
						bool roundCap = GetAttr(tag, "stroke-linecap") == "round";
						compatTarget->DrawLine(
							D2D1::Point2F(x1, y1),
							D2D1::Point2F(x2, y2),
							strokeBrush.Get(),
							strokeWidth,
							roundCap ? ctx.roundStroke.Get() : nullptr);
					}
				}
				continue;
			}

			if (name == "polyline")
			{
				Microsoft::WRL::ComPtr<ID2D1PathGeometry> geom;
				D2D1_RECT_F                               bounds{};
				if (!BuildPolylineGeometry(
					factory,
					ParsePointList(GetAttr(tag, "points")),
					geom,
					bounds) || !geom)
					continue;

				float baseOp = curState.opacity * ParseFloat(
					GetAttr(tag, "opacity"),
					1.f);
				float fillOp = ParseFloat(GetAttr(tag, "fill-opacity"), 1.f) * baseOp;
				if (auto fillBrush = ctx.CreatePaintBrush(
					resolveFill(GetAttr(tag, "fill")),
					fillOp,
					bounds))
					compatTarget->FillGeometry(geom.Get(), fillBrush.Get());

				auto strokeSpec = GetAttr(tag, "stroke");
				if (!strokeSpec.empty() && strokeSpec != "none")
				{
					float strokeOp = ParseFloat(
						GetAttr(tag, "stroke-opacity"),
						1.f) * baseOp;
					float strokeWidth = ParseFloat(GetAttr(tag, "stroke-width"), 1.f);
					if (auto strokeBrush = ctx.CreatePaintBrush(
						strokeSpec,
						strokeOp,
						bounds))
					{
						bool roundJoin = GetAttr(tag, "stroke-linejoin") == "round";
						compatTarget->DrawGeometry(
							geom.Get(),
							strokeBrush.Get(),
							strokeWidth,
							roundJoin ? ctx.roundStroke.Get() : nullptr);
					}
				}
				continue;
			}

			if (name == "polygon" || name == "path")
			{
				Microsoft::WRL::ComPtr<ID2D1PathGeometry> geom;
				D2D1_RECT_F                               bounds{};
				bool                                      built = false;
				if (name == "polygon")
				{
					built = BuildPolygonGeometry(
						factory,
						ParsePointList(GetAttr(tag, "points")),
						geom,
						bounds);
				}
				else
				{
					bool evenOdd = GetAttr(tag, "fill-rule") == "evenodd";
					built        = BuildPathGeometryMLZ(
						factory,
						GetAttr(tag, "d"),
						evenOdd,
						geom,
						bounds);
				}
				if (!built || !geom) continue;

				float baseOp = curState.opacity * ParseFloat(
					GetAttr(tag, "opacity"),
					1.f);
				float fillOp = ParseFloat(GetAttr(tag, "fill-opacity"), 1.f) * baseOp;
				if (auto fillBrush = ctx.CreatePaintBrush(
					resolveFill(GetAttr(tag, "fill")),
					fillOp,
					bounds))
					compatTarget->FillGeometry(geom.Get(), fillBrush.Get());

				auto strokeSpec = GetAttr(tag, "stroke");
				if (!strokeSpec.empty() && strokeSpec != "none")
				{
					float strokeOp = ParseFloat(
						GetAttr(tag, "stroke-opacity"),
						1.f) * baseOp;
					float strokeWidth = ParseFloat(GetAttr(tag, "stroke-width"), 1.f);
					if (auto strokeBrush = ctx.CreatePaintBrush(
						strokeSpec,
						strokeOp,
						bounds))
					{
						bool roundJoin = GetAttr(tag, "stroke-linejoin") == "round";
						compatTarget->DrawGeometry(
							geom.Get(),
							strokeBrush.Get(),
							strokeWidth,
							roundJoin ? ctx.roundStroke.Get() : nullptr);
					}
				}
			}
		}

		if (FAILED(compatTarget->EndDraw()))
			return nullptr;

		if (outVbW) *outVbW = vbW;
		if (outVbH) *outVbH = vbH;

		Microsoft::WRL::ComPtr<ID2D1Bitmap> result;
		if (FAILED(compatTarget->GetBitmap(&result)))
			return nullptr;
		return result;
	}
} // namespace

Microsoft::WRL::ComPtr<ID2D1Bitmap> RasterizeEmbeddedSvg(
	ID2D1Factory *     factory,
	ID2D1RenderTarget *hostTarget,
	UINT               resourceId,
	float              widthDip,
	float              heightDip)
{
	if (!factory || !hostTarget || widthDip <= 0.f || heightDip <= 0.f)
		return nullptr;

	HMODULE hMod  = GetModuleHandleW(nullptr);
	HRSRC   hRes  = FindResourceW(hMod, MAKEINTRESOURCEW(resourceId), RT_RCDATA);
	HGLOBAL hData = hRes ? LoadResource(hMod, hRes) : nullptr;
	DWORD   size  = hRes ? SizeofResource(hMod, hRes) : 0;
	void *  bytes = hData ? LockResource(hData) : nullptr;
	if (!bytes || size == 0)
		return nullptr;

	return RasterizeSvgXmlCore(
		factory,
		hostTarget,
		std::string_view(static_cast<const char *>(bytes), size),
		widthDip,
		heightDip,
		false,
		true,
		nullptr,
		nullptr);
}

Microsoft::WRL::ComPtr<ID2D1Bitmap> RasterizeSvgMemory(
	ID2D1Factory *     factory,
	ID2D1RenderTarget *hostTarget,
	std::string_view   xml,
	float              maxW,
	float              maxH,
	float &            outVbW,
	float &            outVbH)
{
	outVbW = 0.f;
	outVbH = 0.f;
	if (!factory || !hostTarget || xml.empty() || maxW <= 0.f || maxH <= 0.f)
		return nullptr;
	return RasterizeSvgXmlCore(
		factory,
		hostTarget,
		xml,
		maxW,
		maxH,
		true,
		false,
		&outVbW,
		&outVbH);
}
