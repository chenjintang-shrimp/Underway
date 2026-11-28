module;
#include <Windows.h>
#include <d2d1.h>
#include <algorithm>

export module shell.layout;

export struct Rect
{
	float x{}, y{}, w{}, h{};

	static Rect FromSize(float width, float height) { return {0.f, 0.f, width, height}; }
	operator D2D1_RECT_F() const { return {x, y, x + w, y + h}; }

	float Right() const { return x + w; }
	float Bottom() const { return y + h; }
	float CenterX() const { return x + w * 0.5f; }
	float CenterY() const { return y + h * 0.5f; }

	Rect Inset(float pad) const { return Inset(pad, pad); }
	Rect Inset(float hx, float vy) const
	{
		return {x + hx, y + vy, (std::max)(0.f, w - 2.f * hx), (std::max)(0.f, h - 2.f * vy)};
	}
	Rect Expand(float pad) const { return {x - pad, y - pad, w + 2.f * pad, h + 2.f * pad}; }
	Rect Offset(float dx, float dy) const { return {x + dx, y + dy, w, h}; }
	Rect Center(float width, float height) const
	{
		return {x + (w - width) * 0.5f, y + (h - height) * 0.5f, width, height};
	}
	bool Contains(float px, float py) const
	{
		return px >= x && px < x + w && py >= y && py < y + h;
	}

	Rect TakeTop(float height, float gap = 0.f)
	{
		height = (std::clamp)(height, 0.f, h);
		Rect result{x, y, w, height};
		float used = (std::min)(h, height + (std::max)(0.f, gap));
		y += used;
		h -= used;
		return result;
	}
	Rect TakeBottom(float height, float gap = 0.f)
	{
		height = (std::clamp)(height, 0.f, h);
		Rect result{x, y + h - height, w, height};
		h -= (std::min)(h, height + (std::max)(0.f, gap));
		return result;
	}
	Rect TakeLeft(float width, float gap = 0.f)
	{
		width = (std::clamp)(width, 0.f, w);
		Rect result{x, y, width, h};
		float used = (std::min)(w, width + (std::max)(0.f, gap));
		x += used;
		w -= used;
		return result;
	}
	Rect TakeRight(float width, float gap = 0.f)
	{
		width = (std::clamp)(width, 0.f, w);
		Rect result{x + w - width, y, width, h};
		w -= (std::min)(w, width + (std::max)(0.f, gap));
		return result;
	}
	Rect GridCell(int cols, int rows, int index, float gap = 0.f) const
	{
		if (cols <= 0 || rows <= 0 || index < 0) return {};
		const int row = index / cols;
		if (row >= rows) return {};
		gap = (std::max)(0.f, gap);
		float cw = (std::max)(0.f, (w - gap * (cols - 1)) / cols);
		float ch = (std::max)(0.f, (h - gap * (rows - 1)) / rows);
		return {x + (index % cols) * (cw + gap), y + row * (ch + gap), cw, ch};
	}
};

export struct RowLayout
{
	Rect remaining;
	static RowLayout Inside(Rect rect, float horizontalPad, float verticalPad)
	{
		return {rect.Inset(horizontalPad, verticalPad)};
	}
	Rect NextLeft(float width, float gap = 0.f) { return remaining.TakeLeft(width, gap); }
	Rect NextRight(float width, float gap = 0.f) { return remaining.TakeRight(width, gap); }
};

export struct ColumnLayout
{
	Rect remaining;
	static ColumnLayout Inside(Rect rect, float horizontalPad, float verticalPad)
	{
		return {rect.Inset(horizontalPad, verticalPad)};
	}
	Rect NextTop(float height, float gap = 0.f) { return remaining.TakeTop(height, gap); }
	Rect NextBottom(float height, float gap = 0.f) { return remaining.TakeBottom(height, gap); }
};
