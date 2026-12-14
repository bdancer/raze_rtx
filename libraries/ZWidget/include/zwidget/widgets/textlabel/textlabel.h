
#pragma once

#include "../../core/widget.h"
#include "../../core/palette.h"

enum TextLabelAlignment
{
	Left,
	Center,
	Right
};

class TextLabel : public Widget
{
public:
	TextLabel(Widget* parent = nullptr);

	void SetText(const std::string& value);
	const std::string& GetText() const;

	void SetTextAlignment(TextLabelAlignment alignment);
	TextLabelAlignment GetTextAlignment() const;

	void SetTextColor(const Colorf& color);

	double GetPreferredWidth() const;
	double GetPreferredHeight() const;

protected:
	void OnPaint(Canvas* canvas) override;

private:
	std::string text;
	TextLabelAlignment textAlignment = TextLabelAlignment::Left;
	Colorf textColor = Palette::Paper();
};
