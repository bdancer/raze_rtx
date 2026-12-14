#pragma once

#include <zwidget/core/widget.h>
#include <functional>
#include <string>
#include <vector>

class Scrollbar;

// The launcher's one list: section headers, then rows with a favourite star, the
// name (search matches in orange), its author, a kind tag and a copies count.
class LauncherList : public Widget
{
public:
	struct Row
	{
		bool section = false;		// a header: text, and count on the right
		int id = -1;				// the caller's entry; -1 for a header
		std::string text, author, tag;
		std::vector<int> hits;		// byte offsets into text drawn in orange
		int count = 0;				// a header's entries, a row's copies
		bool star = false, bad = false;
	};

	LauncherList(Widget* parent);

	void SetRows(std::vector<Row> rows, bool keepScroll = false);
	void Select(int id);			// and scroll to it
	int Selected() const { return selected; }
	void Move(int delta);			// rows, skipping headers; for the arrow keys in the search box

	std::function<void(int id)> OnSelect, OnActivate, OnStar;
	std::function<void(const std::string& chars)> OnTyped;		// letters typed while the list has the focus

protected:
	void OnPaint(Canvas* canvas) override;
	void OnPaintFrame(Canvas* canvas) override;
	bool OnMouseDown(const Point& pos, int key) override;
	bool OnMouseDoubleclick(const Point& pos, int key) override;
	bool OnMouseWheel(const Point& pos, EInputKey key) override;
	void OnMouseMove(const Point& pos) override;
	void OnMouseLeave() override;
	void OnKeyDown(EInputKey key) override;
	void OnKeyChar(std::string chars) override;
	void OnGeometryChanged() override;

private:
	double Top(size_t row) const;
	int RowAt(double y) const;
	void ScrollTo(size_t row);
	void UpdateRanges();

	Scrollbar* scrollbar = nullptr;
	std::vector<Row> rows;
	std::vector<double> tops;	// each row's y, then the total height
	int selected = -1, hot = -1;
};

// A small toggle in a row of filters: "All", "Maps", ...
class LauncherChip : public Widget
{
public:
	LauncherChip(Widget* parent, const std::string& text);
	void SetOn(bool value) { on = value; Update(); }
	double GetPreferredWidth();
	std::function<void()> OnClick;

protected:
	void OnPaint(Canvas* canvas) override;
	bool OnMouseDown(const Point& pos, int key) override;

private:
	std::string text;
	bool on = false;
};

// The x at the right end of the search box that empties it.
class LauncherClear : public Widget
{
public:
	LauncherClear(Widget* parent) : Widget(parent) {}
	std::function<void()> OnClick;

protected:
	void OnPaint(Canvas* canvas) override;
	bool OnMouseDown(const Point& pos, int key) override;
	void OnMouseMove(const Point& pos) override { if (!hot) { hot = true; Update(); } }
	void OnMouseLeave() override { hot = false; Update(); }

private:
	bool hot = false;
};

// Lines of text in given colours: the selected entry's folders, why it cannot run, ...
class LauncherNotes : public Widget
{
public:
	LauncherNotes(Widget* parent) : Widget(parent) {}
	void Clear() { lines.clear(); Update(); }
	void Add(const std::string& text, int tone);	// 0 paper, 1 muted, 2 dim, 3 signal
	double GetPreferredHeight() const { return lines.size() * 17.0; }

protected:
	void OnPaint(Canvas* canvas) override;

private:
	std::vector<std::pair<std::string, int>> lines;
};
