#pragma once

#include <memory>
#include <string>

enum class ImageFormat
{
	R8G8B8A8,
	B8G8R8A8
};

class Image
{
public:
	virtual ~Image() = default;

	// In pixels. Divide by GetScale() for the size on screen at 100%.
	virtual int GetWidth() const = 0;
	virtual int GetHeight() const = 0;
	virtual double GetScale() const = 0;
	virtual ImageFormat GetFormat() const = 0;
	virtual void* GetData() const = 0;

	static std::shared_ptr<Image> Create(int width, int height, ImageFormat format, const void* data, double scale = 1.0);
	// dpiscale: how many pixels of the image make one unit on screen at 100%, 2.0 for an @2x picture.
	static std::shared_ptr<Image> LoadResource(const std::string& resourcename, double dpiscale = 1.0);
};
