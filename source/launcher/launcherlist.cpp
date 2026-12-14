#include "launcherlist.h"
#include <zwidget/core/canvas.h>
#include <zwidget/core/font.h>
#include <zwidget/core/palette.h>
#include <zwidget/widgets/scrollbar/scrollbar.h>
#include <algorithm>
#include <cmath>

static const double kRowHeight = 24.0, kSectionHeight = 24.0;

static std::shared_ptr<Font> Mono()
{
	static auto font = Font::Create("ibmplexmono", 11.0);
	return font;
}

// A five-pointed star, filled or as an outline: the fonts have no ★.
static void DrawStar(Canvas* canvas, double cx, double cy, bool filled, const Colorf& color)
{
	Point p[10];
	for (int i = 0; i < 10; i++)
	{
		const double pi = 3.14159265358979, r = (i & 1) ? 2.7 : 6.3, a = -pi / 2 + i * pi / 5;
		p[i] = Point(cx + r * cos(a), cy + r * sin(a));
	}
	if (!filled)
	{
		for (int i = 0; i < 10; i++) canvas->line(p[i], p[(i + 1) % 10], color);
		return;
	}
	for (double y = cy - 6.3; y <= cy + 6.3; y += 0.5)		// scanlines
	{
		std::vector<double> xs;
		for (int i = 0; i < 10; i++)
		{
			const Point& a = p[i]; const Point& b = p[(i + 1) % 10];
			if ((a.y <= y) != (b.y <= y)) xs.push_back(a.x + (y - a.y) / (b.y - a.y) * (b.x - a.x));
		}
		std::sort(xs.begin(), xs.end());
		for (size_t i = 0; i + 1 < xs.size(); i += 2) canvas->fillRect(Rect::xywh(xs[i], y, xs[i + 1] - xs[i], 0.5), color);
	}
}

LauncherList::LauncherList(Widget* parent) : Widget(parent)
{
	SetNoncontentSizes(1.0, 1.0, 1.0, 1.0);
	scrollbar = new Scrollbar(this);
	scrollbar->FuncScroll = [=]() { Update(); };
}

void LauncherList::SetRows(std::vector<Row> newRows, bool keepScroll)
{
	rows = std::move(newRows);
	tops.clear();
	double y = 0.0;
	for (auto& r : rows) { tops.push_back(y); y += r.section ? kSectionHeight : kRowHeight; }
	tops.push_back(y);
	hot = -1;
	const double was = scrollbar->GetPosition();
	UpdateRanges();
	scrollbar->SetPosition(keepScroll ? std::min(was, scrollbar->GetMax()) : 0.0);
	Update();
}

double LauncherList::Top(size_t row) const
{
	return tops[row] - scrollbar->GetPosition();
}

int LauncherList::RowAt(double y) const
{
	y += scrollbar->GetPosition();
	for (size_t i = 0; i + 1 < tops.size(); i++) if (y >= tops[i] && y < tops[i + 1]) return (int)i;
	return -1;
}

void LauncherList::UpdateRanges()
{
	scrollbar->SetRanges(GetHeight(), tops.empty() ? 0.0 : tops.back());
	scrollbar->SetLineStep(kRowHeight);
}

void LauncherList::ScrollTo(size_t row)
{
	// its section header too, when it is the first row under one
	const double top = tops[row] - (row > 0 && rows[row - 1].section ? kSectionHeight : 0.0), bottom = tops[row + 1];
	if (top < scrollbar->GetPosition()) scrollbar->SetPosition(top);
	else if (bottom > scrollbar->GetPosition() + GetHeight()) scrollbar->SetPosition(std::max(bottom - GetHeight(), 0.0));
	Update();
}

void LauncherList::Select(int id)
{
	selected = id;
	for (size_t i = 0; i < rows.size(); i++) if (!rows[i].section && rows[i].id == id) ScrollTo(i);
	Update();
}

void LauncherList::Move(int delta)
{
	std::vector<size_t> items;
	size_t at = 0;
	for (size_t i = 0; i < rows.size(); i++)
	{
		if (rows[i].section) continue;
		if (rows[i].id == selected) at = items.size();
		items.push_back(i);
	}
	if (items.empty()) return;
	const int next = std::clamp((int)at + delta, 0, (int)items.size() - 1);
	selected = rows[items[next]].id;
	ScrollTo(items[next]);
	if (OnSelect) OnSelect(selected);
}

void LauncherList::OnGeometryChanged()
{
	const double sw = scrollbar->GetPreferredWidth();
	scrollbar->SetFrameGeometry(Rect::xywh(GetWidth() - sw, 0.0, sw, GetHeight()));
	UpdateRanges();
}

void LauncherList::OnPaintFrame(Canvas* canvas)
{
	const double w = GetFrameGeometry().width, h = GetFrameGeometry().height;
	canvas->fillRect(Rect::xywh(0.0, 0.0, w, h), Palette::Line());
	canvas->fillRect(Rect::xywh(1.0, 1.0, w - 2.0, h - 2.0), Palette::Panel());
}

void LauncherList::OnPaint(Canvas* canvas)
{
	const double w = GetWidth() - scrollbar->GetPreferredWidth();
	const double base = canvas->verticalTextAlign().baseline;
	auto mono = Mono();
	for (size_t i = 0; i < rows.size(); i++)
	{
		const Row& r = rows[i];
		const double top = Top(i), h = tops[i + 1] - tops[i];
		if (top + h < 0.0 || top > GetHeight()) continue;
		const double textY = top + (h - canvas->verticalTextAlign().bottom) * 0.5 + base;
		if (r.section)
		{
			canvas->fillRect(Rect::xywh(0.0, top, w, h), Palette::Raise());
			std::string caps = r.text;
			for (auto& c : caps) c = (char)toupper((unsigned char)c);
			canvas->drawText(mono, Point(12.0, textY - 1.0), caps, Palette::Muted());
			const std::string n = std::to_string(r.count);
			canvas->drawText(mono, Point(w - 12.0 - canvas->measureText(mono, n).width, textY - 1.0), n, Palette::Muted());
			continue;
		}
		if (r.id == selected)
		{
			canvas->fillRect(Rect::xywh(0.0, top, w, h), Palette::Selected());
			canvas->fillRect(Rect::xywh(0.0, top, 3.0, h), Palette::Signal());
		}
		else if ((int)i == hot) canvas->fillRect(Rect::xywh(0.0, top, w, h), Palette::Hover());

		DrawStar(canvas, 17.0, top + h * 0.5, r.star, r.star ? Palette::Signal() : Palette::Dim());

		// right to left: the tag, the author, then the name in what is left
		double right = w - 12.0;
		const double tagWidth = 58.0;
		const double tw = canvas->measureText(mono, r.tag).width;
		canvas->drawText(mono, Point(right - tw, textY - 1.0), r.tag, r.tag == "GAME" ? Palette::Paper() : Palette::Muted());
		right -= tagWidth + 10.0;
		if (!r.author.empty())
		{
			const double aw = std::min(canvas->measureText(r.author).width, 170.0);
			canvas->pushClip(Rect::xywh(right - aw, top, aw, h));
			canvas->drawText(Point(right - aw, textY), Palette::Dim(), r.author);
			canvas->popClip();
			right -= aw + 12.0;
		}
		const double x0 = 32.0;
		canvas->pushClip(Rect::xywh(x0, top, std::max(right - x0, 0.0), h));
		const Colorf ink = r.bad ? Palette::Dim() : Palette::Paper();
		double x = x0;
		size_t start = 0;
		while (start < r.text.size())		// runs of plain and matched text
		{
			const bool lit = std::find(r.hits.begin(), r.hits.end(), (int)start) != r.hits.end();
			size_t end = start + 1;
			while (end < r.text.size() && (std::find(r.hits.begin(), r.hits.end(), (int)end) != r.hits.end()) == lit) end++;
			const std::string run = r.text.substr(start, end - start);
			canvas->drawText(Point(x, textY), lit ? Palette::Signal() : ink, run);
			x += canvas->measureText(run).width;
			start = end;
		}
		if (r.bad) canvas->fillRect(Rect::xywh(x0, top + h * 0.5, x - x0, 1.0), Palette::Dim());
		if (r.count > 1)
		{
			const std::string n = "\xC3\x97" + std::to_string(r.count);		// ×2
			canvas->drawText(mono, Point(x + 7.0, textY - 1.0), n, Palette::Signal());
		}
		canvas->popClip();
	}
	if (rows.empty())
		canvas->drawText(Point(16.0, 30.0), Palette::Dim(), "Nothing matches. Folders for mods and maps are set in Options.");
}

bool LauncherList::OnMouseDown(const Point& pos, int key)
{
	SetFocus();
	if (key != IK_LeftMouse) return true;
	const int row = RowAt(pos.y);
	if (row < 0 || rows[row].section) return true;
	if (pos.x < 30.0)		// the star
	{
		if (OnStar) OnStar(rows[row].id);
		return true;
	}
	selected = rows[row].id;
	ScrollTo(row);
	if (OnSelect) OnSelect(selected);
	return true;
}

bool LauncherList::OnMouseDoubleclick(const Point& pos, int key)
{
	const int row = RowAt(pos.y);
	if (key == IK_LeftMouse && pos.x >= 30.0 && row >= 0 && !rows[row].section && OnActivate) OnActivate(rows[row].id);
	return true;
}

bool LauncherList::OnMouseWheel(const Point& pos, EInputKey key)
{
	const double step = kRowHeight * 3.0;
	if (key == IK_MouseWheelUp) scrollbar->SetPosition(std::max(scrollbar->GetPosition() - step, 0.0));
	else if (key == IK_MouseWheelDown) scrollbar->SetPosition(std::min(scrollbar->GetPosition() + step, scrollbar->GetMax()));
	Update();
	return true;
}

void LauncherList::OnMouseMove(const Point& pos)
{
	const int row = RowAt(pos.y);
	if (row != hot) { hot = row; Update(); }
}

void LauncherList::OnMouseLeave()
{
	hot = -1;
	Update();
}

void LauncherList::OnKeyDown(EInputKey key)
{
	const int page = std::max((int)(GetHeight() / kRowHeight) - 1, 1);
	if (key == IK_Down) Move(1);
	else if (key == IK_Up) Move(-1);
	else if (key == IK_PageDown) Move(page);
	else if (key == IK_PageUp) Move(-page);
	else if (key == IK_Enter && OnActivate && selected >= 0) OnActivate(selected);
}

void LauncherList::OnKeyChar(std::string chars)
{
	if (OnTyped && !chars.empty() && (unsigned char)chars[0] >= 32) OnTyped(chars);
}

/////////////////////////////////////////////////////////////////////////////

LauncherChip::LauncherChip(Widget* parent, const std::string& text) : Widget(parent), text(text)
{
}

double LauncherChip::GetPreferredWidth()
{
	Canvas* canvas = GetCanvas();		// none until the page is in the window
	return (canvas ? canvas->measureText(text).width : text.size() * 7.0) + 20.0;
}

void LauncherChip::OnPaint(Canvas* canvas)
{
	const double w = GetWidth(), h = GetHeight();
	const Colorf edge = on ? Palette::Paper() : Palette::Graphite();
	canvas->fillRect(Rect::xywh(0.0, 0.0, w, 1.0), edge);
	canvas->fillRect(Rect::xywh(0.0, h - 1.0, w, 1.0), edge);
	canvas->fillRect(Rect::xywh(0.0, 0.0, 1.0, h), edge);
	canvas->fillRect(Rect::xywh(w - 1.0, 0.0, 1.0, h), edge);
	const double y = (h - canvas->verticalTextAlign().bottom) * 0.5 + canvas->verticalTextAlign().baseline;
	canvas->drawText(Point(10.0, y), on ? Palette::Paper() : Palette::Muted(), text);
}

bool LauncherChip::OnMouseDown(const Point& pos, int key)
{
	if (key == IK_LeftMouse && OnClick) OnClick();
	return true;
}

/////////////////////////////////////////////////////////////////////////////

void LauncherClear::OnPaint(Canvas* canvas)
{
	const double cx = GetWidth() * 0.5, cy = GetHeight() * 0.5;
	const Colorf c = hot ? Palette::Paper() : Palette::Muted();
	for (double t = -4.0; t < 4.0; t += 0.25)		// as the window's close X: the canvas draws no diagonal lines
	{
		canvas->fillRect(Rect::xywh(cx + t, cy + t, 1.0, 1.0), c);
		canvas->fillRect(Rect::xywh(cx + t, cy - t - 1.0, 1.0, 1.0), c);
	}
}

bool LauncherClear::OnMouseDown(const Point& pos, int key)
{
	if (key == IK_LeftMouse && OnClick) OnClick();
	return true;
}

/////////////////////////////////////////////////////////////////////////////

void LauncherNotes::Add(const std::string& text, int tone)
{
	lines.push_back({ text, tone });
	Update();
}

void LauncherNotes::OnPaint(Canvas* canvas)
{
	const Colorf tones[] = { Palette::Paper(), Palette::Muted(), Palette::Dim(), Palette::Signal() };
	double y = canvas->verticalTextAlign().baseline;
	for (auto& l : lines)
	{
		canvas->drawText(Point(0.0, y), tones[std::clamp(l.second, 0, 3)], l.first);
		y += 17.0;
	}
}
