#pragma once
#include <CoreGraphics/CoreGraphics.h>
extern "C" {
using CGImageSourceRef = struct CGImageSource*;
extern const CFStringRef kCGImagePropertyPixelWidth;
extern const CFStringRef kCGImagePropertyPixelHeight;
CGImageSourceRef CGImageSourceCreateWithData(CFDataRef, CFDictionaryRef);
CFDictionaryRef CGImageSourceCopyPropertiesAtIndex(CGImageSourceRef, size_t, CFDictionaryRef);
CGImageRef CGImageSourceCreateImageAtIndex(CGImageSourceRef, size_t, CFDictionaryRef);
}
