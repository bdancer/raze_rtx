
#include "widgets/pushbutton/pushbutton.h"
#include "core/palette.h"

PushButton::PushButton(Widget* parent) : Widget(parent)
{
	SetNoncontentSizes(10.0, 5.0, 10.0, 5.0);
}

void PushButton::SetText(const std::string& value)
{
	if (text != value)
	{
		text = value;
		Update();
	}
}

const std::string& PushButton::GetText() const
{
	return text;
}

double PushButton::GetPreferredHeight() const
{
	return 30.0;
}

void PushButton::OnPaintFrame(Canvas* canvas)
{
	double w = GetFrameGeometry().width;
	double h = GetFrameGeometry().height;
	Colorf bordercolor = Palette::Graphite();
	Colorf buttoncolor = Palette::Ink();
	if (primary && IsEnabled())
	{
		buttoncolor = buttonDown ? Palette::SignalDown() : hot ? Palette::SignalHot() : Palette::Signal();
		bordercolor = buttoncolor;
	}
	else if (buttonDown)
		buttoncolor = Palette::Selected();
	else if (hot)
		buttoncolor = Palette::Raise();
	canvas->fillRect(Rect::xywh(0.0, 0.0, w, h), buttoncolor);
	canvas->fillRect(Rect::xywh(0.0, 0.0, w, 1.0), bordercolor);
	canvas->fillRect(Rect::xywh(0.0, h - 1.0, w, 1.0), bordercolor);
	canvas->fillRect(Rect::xywh(0.0, 0.0, 1.0, h - 0.0), bordercolor);
	canvas->fillRect(Rect::xywh(w - 1.0, 0.0, 1.0, h - 0.0), bordercolor);
}

void PushButton::OnPaint(Canvas* canvas)
{
	Rect box = canvas->measureText(text);
	canvas->drawText(Point((GetWidth() - box.width) * 0.5, GetHeight() - 5.0), !IsEnabled() ? Palette::Dim() : primary ? Colorf::fromRgba8(255, 255, 255) : Palette::Paper(), text);
}

void PushButton::OnMouseMove(const Point& pos)
{
	if (!hot)
	{
		hot = true;
		Update();
	}
}

bool PushButton::OnMouseDown(const Point& pos, int key)
{
	SetFocus();
	buttonDown = true;
	Update();
	return true;
}

bool PushButton::OnMouseUp(const Point& pos, int key)
{
	if (buttonDown)
	{
		buttonDown = false;
		hot = false;
		Repaint();
		Click();
	}
	return true;
}

void PushButton::OnMouseLeave()
{
	hot = false;
	buttonDown = false;
	Update();
}

void PushButton::OnKeyDown(EInputKey key)
{
	if (key == IK_Space || key == IK_Enter)
	{
		buttonDown = true;
		Update();
	}
}

void PushButton::OnKeyUp(EInputKey key)
{
	if (key == IK_Space || key == IK_Enter)
	{
		buttonDown = false;
		hot = false;
		Repaint();
		Click();
	}
}

void PushButton::Click()
{
	if (!IsEnabled()) return;
	if (OnClick)
		OnClick();
}
