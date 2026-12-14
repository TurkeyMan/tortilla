#pragma once
#include <CoreFoundation/CoreFoundation.h>
extern "C" {
using CGImageRef = struct CGImage*;
using CGContextRef = struct CGContext*;
using CGColorSpaceRef = struct CGColorSpace*;
struct CGRect { double x, y, width, height; };
inline CGRect CGRectMake(double x, double y, double width, double height) { return {x, y, width, height}; }
constexpr uint32_t kCGBitmapByteOrder32Little = 2 << 12;
constexpr uint32_t kCGImageAlphaPremultipliedFirst = 2;
extern const CFStringRef kCGColorSpaceSRGB;
CGColorSpaceRef CGColorSpaceCreateWithName(CFStringRef);
CGContextRef CGBitmapContextCreate(void*, size_t, size_t, size_t, size_t, CGColorSpaceRef, uint32_t);
void CGContextDrawImage(CGContextRef, CGRect, CGImageRef);
void CGColorSpaceRelease(CGColorSpaceRef);
void CGContextRelease(CGContextRef);
void CGImageRelease(CGImageRef);
}
