#pragma once

#include <zwidget/core/widget.h>
#include <functional>

class ImageBox;
class TextLabel;

class LauncherBanner : public Widget
{
public:
	LauncherBanner(Widget* parent);
	void UpdateLanguage();

	double GetPreferredHeight() const;
	bool IsCaption(const Point& pos);		// moves the window: the banner, not its buttons

	std::function<void()> OnMinimize, OnClose;

private:
	void OnGeometryChanged() override;

	ImageBox* Logo = nullptr;
	TextLabel* VersionLabel = nullptr;
	class LauncherCaption* Caption = nullptr;
};
