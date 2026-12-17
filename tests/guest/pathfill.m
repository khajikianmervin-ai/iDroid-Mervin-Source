// SPDX-License-Identifier: GPL-3.0-or-later

// Draw the same arrow at eight scales into one surface. The path renderer
// accumulates signed coverage and reads it back in the same render pass.
// On Adreno 840 the first arrow was intact, the rest streaked to the right.
// CGIOSurfaceContext interfaces from WebKit's WebCore/platform/graphics/cocoa/IOSurface.mm.
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <stdio.h>

typedef CGContextRef (*CreateContext)(IOSurfaceRef, size_t, size_t, size_t, size_t,
                                      CGColorSpaceRef, CGBitmapInfo, CFDictionaryRef);
typedef CGImageRef (*Snapshot)(CGContextRef);
enum { width = 512, height = 64 };

int main(void) {
  @autoreleasepool {
    if (!MTLCreateSystemDefaultDevice()) return 1;
    CreateContext create = dlsym(RTLD_DEFAULT, "CGIOSurfaceContextCreateWithOptions");
    Snapshot snapshot = dlsym(RTLD_DEFAULT, "CGIOSurfaceContextCreateImage");
    if (!create || !snapshot) return 2;
    NSDictionary* props = @{
      (id)kIOSurfaceWidth : @(width), (id)kIOSurfaceHeight : @(height),
      (id)kIOSurfaceBytesPerElement : @4, (id)kIOSurfacePixelFormat : @((uint32_t)'BGRA'),
    };
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    if (!surface) return 3;
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGBitmapInfo format = kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst;
    CGContextRef ctx = create(surface, width, height, 8, 32, space, format,
                              (__bridge CFDictionaryRef)@{@"useWebKitBehavior" : @YES});
    if (!ctx) return 4;
    CGRect bounds = CGRectMake(0, 0, width, height);
    CGContextSetRGBFillColor(ctx, 1, 1, 1, 1);
    CGContextFillRect(ctx, bounds);
    CGContextSetRGBFillColor(ctx, 0, 0.62, 0.26, 1);
    for (int i = 0; i < 8; ++i) {
      CGContextSaveGState(ctx);
      CGContextTranslateCTM(ctx, 64 * i + 32, 32);
      CGFloat scale = 1 - 0.045 * i;
      CGContextScaleCTM(ctx, scale, scale);
      CGContextMoveToPoint(ctx, 1, 25);
      CGContextAddLineToPoint(ctx, 24, -24);
      CGContextAddLineToPoint(ctx, -3, -13);
      CGContextAddLineToPoint(ctx, -28, -23);
      CGContextClosePath(ctx);
      CGContextFillPath(ctx);
      CGContextRestoreGState(ctx);
    }
    CGContextFlush(ctx);
    CGImageRef image = snapshot(ctx);
    if (!image) return 5;
    static uint8_t pixels[height][width][4];
    CGContextRef bitmap = CGBitmapContextCreate(pixels, width, height, 8, width * 4, space, format);
    if (!bitmap) return 6;
    CGContextDrawImage(bitmap, bounds, image);
    CGContextRelease(bitmap);
    CGImageRelease(image);
    CGContextRelease(ctx);
    CGColorSpaceRelease(space);
    CFRelease(surface);

    // Sample well inside the arrow and outside its right edge, away from antialiasing.
    int wrong = 0;
    for (int i = 0; i < 8; ++i) {
      for (int y = 29; y < 35; ++y) {
        if (pixels[y][64 * i + 32][2] > 32 || pixels[y][64 * i + 49][2] < 223) ++wrong;
      }
    }
    printf("pathfill: %d wrong rows of 48\n", wrong);
    if (wrong) return 7;
  }
  puts("done");
  return 0;
}
