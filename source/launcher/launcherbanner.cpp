
#include "launcherbanner.h"
#include "gstrings.h"
#include "version.h"
#include <zwidget/widgets/imagebox/imagebox.h>
#include <zwidget/widgets/textlabel/textlabel.h>
#include <zwidget/core/image.h>
#include <zwidget/core/canvas.h>
#include <zwidget/core/palette.h>
#include <cmath>

// Minimize and close on the banner's top-right corner, over a soft dark fade so they
// read over any picture: the window has no OS title bar (SetWindowCustomCaption).
class LauncherCaption : public Widget
{
public:
	static constexpr double kWidth = 150.0, kHeight = 56.0, kButton = 46.0, kButtonHeight = 32.0;
	LauncherCaption(LauncherBanner* banner) : Widget(banner), Banner(banner) {}

	int ButtonAt(const Point& pos) const		// 0 minimize, 1 close, -1 neither
	{
		if (pos.y < 0.0 || pos.y >= kButtonHeight) return -1;
		const double x = pos.x - (kWidth - 2.0 * kButton);
		return x < 0.0 ? -1 : x < kButton ? 0 : 1;
	}

protected:
	void OnPaint(Canvas* canvas) override
	{
		for (double y = 0.0; y < kHeight; y += 1.0)
		{
			const double fall = std::pow(1.0 - y / kHeight, 1.5);
			for (double x = 0.0; x < kWidth; x += 2.0)
			{
				const double a = 0.6 * std::min(1.0, x / (kWidth * 0.6)) * fall;
				canvas->fillRect(Rect::xywh(x, y, 2.0, 1.0), Colorf(21 / 255.0f, 21 / 255.0f, 26 / 255.0f, (float)a));
			}
		}
		for (int b = 0; b < 2; b++)
		{
			const double x0 = kWidth - (2 - b) * kButton;
			if (hot == b)
				canvas->fillRect(Rect::xywh(x0, 0.0, kButton, kButtonHeight), b == 1 ? Palette::Signal() : Colorf(1.0f, 1.0f, 1.0f, 0.12f));
			const double cx = x0 + kButton * 0.5, cy = kButtonHeight * 0.5;
			if (b == 0) canvas->fillRect(Rect::xywh(cx - 5.0, cy, 10.0, 1.0), Palette::Paper());
			else for (double t = -5.0; t < 5.0; t += 0.25)		// the X, as two lines of small squares
			{
				canvas->fillRect(Rect::xywh(cx + t, cy + t, 1.0, 1.0), Palette::Paper());
				canvas->fillRect(Rect::xywh(cx + t, cy - t - 1.0, 1.0, 1.0), Palette::Paper());
			}
		}
	}
	void OnMouseMove(const Point& pos) override { const int b = ButtonAt(pos); if (b != hot) { hot = b; Update(); } }
	void OnMouseLeave() override { hot = -1; Update(); }
	bool OnMouseUp(const Point& pos, int key) override
	{
		if (key != IK_LeftMouse) return true;
		const int b = ButtonAt(pos);
		hot = -1;
		Update();
		if (b == 0 && Banner->OnMinimize) Banner->OnMinimize();
		else if (b == 1 && Banner->OnClose) Banner->OnClose();
		return true;
	}
	bool OnMouseDown(const Point& pos, int key) override { return true; }

private:
	LauncherBanner* Banner;
	int hot = -1;
};

LauncherBanner::LauncherBanner(Widget* parent) : Widget(parent)
{
	Logo = new ImageBox(this);
	VersionLabel = new TextLabel(this);
	VersionLabel->SetTextAlignment(TextLabelAlignment::Right);
	Caption = new LauncherCaption(this);

	Logo->SetImage(Image::LoadResource("widgets/banner.png", 3.0));
}

void LauncherBanner::UpdateLanguage()
{
	FString versionText = GStrings.GetString("PICKER_VERSION");
	versionText.Substitute("%s", GetVersionString());
	VersionLabel->SetText(versionText.GetChars());
}

double LauncherBanner::GetPreferredHeight() const
{
	return Logo->GetPreferredHeight();
}

void LauncherBanner::OnGeometryChanged()
{
	Logo->SetFrameGeometry(0.0, 0.0, GetWidth(), Logo->GetPreferredHeight());
	VersionLabel->SetFrameGeometry(20.0, GetHeight() - 10.0 - VersionLabel->GetPreferredHeight(), GetWidth() - 40.0, VersionLabel->GetPreferredHeight());
	Caption->SetFrameGeometry(GetWidth() - LauncherCaption::kWidth, 0.0, LauncherCaption::kWidth, LauncherCaption::kHeight);
}

bool LauncherBanner::IsCaption(const Point& pos)
{
	if (pos.y < 0.0 || pos.y >= GetHeight()) return false;
	const Point inCaption(pos.x - (GetWidth() - LauncherCaption::kWidth), pos.y);
	return Caption->ButtonAt(inCaption) < 0;
}
