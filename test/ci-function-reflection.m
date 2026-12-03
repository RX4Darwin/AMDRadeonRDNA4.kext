// On-device regression for the Core Image string-kernel path used by ImageKit.
// clang -fobjc-arc test/ci-function-reflection.m -framework CoreImage -framework Metal -framework Foundation -o /tmp/ci-reflection
#import <CoreImage/CoreImage.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>

int main(void)
{
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) {
            fprintf(stderr, "A Metal device is required.\n");
            return 1;
        }
        // Preview uses this older API when preparing a PNG for display on Tahoe.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        CIColorKernel *kernel = [CIColorKernel kernelWithString:@"kernel vec4 swapRB(__sample p) { return p.bgra; }"];
#pragma clang diagnostic pop
        const uint8_t input[] = {51, 102, 153, 255, 25, 50, 75, 128, 0, 0, 0, 0};
        CIImage *image = [CIImage imageWithBitmapData:[NSData dataWithBytes:input length:sizeof input]
                                         bytesPerRow:sizeof input size:CGSizeMake(3, 1)
                                              format:kCIFormatRGBA8 colorSpace:nil];
        CIImage *output = [kernel applyWithExtent:image.extent arguments:@[image]];
        if (!output) {
            fprintf(stderr, "Could not create or apply the Core Image color kernel.\n");
            return 1;
        }
        CIContext *context = [CIContext contextWithMTLDevice:device options:@{kCIContextWorkingColorSpace:NSNull.null}];
        uint8_t actual[sizeof input] = {0};
        [context render:output toBitmap:actual rowBytes:sizeof actual bounds:image.extent format:kCIFormatRGBA8 colorSpace:nil];
        const uint8_t expected[] = {153, 102, 51, 255, 75, 50, 25, 128, 0, 0, 0, 0};
        for (size_t i = 0; i < sizeof actual; ++i) {
            if (abs((int)actual[i] - expected[i]) > 1) {
                fprintf(stderr, "Byte %zu: expected %u, got %u on %s\n", i, expected[i], actual[i], device.name.UTF8String);
                return 1;
            }
        }
        printf("PASS: Core Image string kernel, opaque, translucent and transparent pixels on %s\n", device.name.UTF8String);
    }
    return 0;
}
