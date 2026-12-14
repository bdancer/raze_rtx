
#include "widgets/imagebox/imagebox.h"

ImageBox::ImageBox(Widget* parent) : Widget(parent)
{
}

double ImageBox::GetPreferredHeight() const
{
	if (image)
		return image->GetHeight() / image->GetScale();
	else
		return 0.0;
}

void ImageBox::SetImage(std::shared_ptr<Image> newImage)
{
	if (image != newImage)
	{
		image = newImage;
		Update();
	}
}

void ImageBox::OnPaint(Canvas* canvas)
{
	if (image)
	{
		canvas->drawImage(image, Point((GetWidth() - image->GetWidth() / image->GetScale()) * 0.5, (GetHeight() - image->GetHeight() / image->GetScale()) * 0.5));
	}
}
