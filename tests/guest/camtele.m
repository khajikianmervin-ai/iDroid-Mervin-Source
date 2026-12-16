// SPDX-License-Identifier: GPL-3.0-or-later

// Does the guest see the phone's telephoto, and can it capture from it? Lists the back
// cameras AVFoundation discovers, opens the telephoto one (AVCaptureDeviceTypeBuiltInTelephotoCamera)
// and reports a few frames' statistics. Run as a job of the booted system (like tone):
// cameracaptured is there to serve the capture session.
#include <Foundation/Foundation.h>
#include <AVFoundation/AVFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <objc/runtime.h>
#include <dlfcn.h>
#include <stdio.h>

static void print_device(AVCaptureDevice *d) {
  printf("camtele: device name=\"%s\" type=%s uid=%s model=%s\n",
         d.localizedName.UTF8String, d.deviceType.UTF8String,
         d.uniqueID.UTF8String, d.modelID.UTF8String);
  printf("camtele:   position=%ld activeFOV=%.1f activeFormat=%s\n",
         (long)d.position, d.activeFormat.videoFieldOfView,
         d.activeFormat.formatDescription ? "yes" : "no");
  if (d.virtualDeviceSwitchOverVideoZoomFactors.count)
    printf("camtele:   switchOver=%s\n", [[d.virtualDeviceSwitchOverVideoZoomFactors description] UTF8String]);
}

@interface CamTeleDelegate : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
@property(nonatomic) int frames;
@property(nonatomic) int width, height;
@property(nonatomic) double lumaSum, lumaSq;
@property(nonatomic, strong) dispatch_semaphore_t done;
@end
@implementation CamTeleDelegate
- (void)captureOutput:(AVCaptureOutput *)output
    didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
           fromConnection:(AVCaptureConnection *)connection {
  CVPixelBufferRef pixel = CMSampleBufferGetImageBuffer(sampleBuffer);
  if (!pixel) return;
  CVPixelBufferLockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly);
  size_t w = CVPixelBufferGetWidth(pixel), h = CVPixelBufferGetHeight(pixel);
  size_t stride = CVPixelBufferGetBytesPerRow(pixel);
  OSType fmt = CVPixelBufferGetPixelFormatType(pixel);
  const uint8_t *base = CVPixelBufferGetBaseAddress(pixel);
  double sum = 0, sq = 0;
  int n = 0;
  if (fmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
      fmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) {
    const uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pixel, 0);
    size_t ystride = CVPixelBufferGetBytesPerRowOfPlane(pixel, 0);
    for (size_t row = 0; row < h; row += 16) {
      for (size_t col = 0; col < w; col += 16) {
        double v = y[row * ystride + col];
        sum += v; sq += v * v; n++;
      }
    }
  } else if (base) {
    // BGRA: sample the green channel as brightness.
    for (size_t row = 0; row < h; row += 16) {
      for (size_t col = 0; col < w; col += 16) {
        double v = base[row * stride + col * 4 + 1];
        sum += v; sq += v * v; n++;
      }
    }
  }
  CVPixelBufferUnlockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly);
  if (n > 0 && self.frames < 5) {
    self.width = (int)w;
    self.height = (int)h;
    self.lumaSum = sum / n;
    self.lumaSq = sq / n;
    printf("camtele: frame %d %zux%zu fmt=%u mean=%.1f std=%.1f\n",
           self.frames + 1, w, h, (unsigned)fmt, self.lumaSum,
           self.lumaSq - self.lumaSum * self.lumaSum > 0
               ? sqrt(self.lumaSq - self.lumaSum * self.lumaSum) : 0.0);
  }
  self.frames++;
  if (self.frames >= 5) dispatch_semaphore_signal(self.done);
}
@end

int main(void) {
  @autoreleasepool {
    // RunAtLoad starts this beside launchd, before cameracaptured serves sessions.
    sleep(30);
    // What the system's camera capabilities say about this device (iPhone14,7).
    void* cui = dlopen("/System/Library/PrivateFrameworks/CameraUI.framework/CameraUI", RTLD_NOW);
    printf("camtele: CameraUI dlopen=%p\n", cui);
    if (cui) {
      Class capsClass = objc_getClass("CAMCaptureCapabilities");
      SEL capsSel = sel_registerName("capabilities");
      if (capsClass && [capsClass respondsToSelector:capsSel]) {
        NSInvocation* inv = [NSInvocation invocationWithMethodSignature:
            [capsClass methodSignatureForSelector:capsSel]];
        inv.target = (id)capsClass;
        inv.selector = capsSel;
        [inv invoke];
        __unsafe_unretained id caps = nil;
        [inv getReturnValue:&caps];
        printf("camtele: caps=%p\n", caps);
        const char* bools[] = {
          "isBackTripleCameraSupported", "isBackTelephotoSupported",
          "isBackDualSupported", "isBackWideDualSupported",
          "isBackSuperWideSupported", "isBackQuadraWideSupported",
          "isBackQuadraTeleSupported", NULL};
        for (int i = 0; caps && bools[i]; i++) {
          SEL s = sel_registerName(bools[i]);
          if (![caps respondsToSelector:s]) {
            printf("camtele: caps %s absent\n", bools[i]);
            continue;
          }
          NSInvocation* q = [NSInvocation invocationWithMethodSignature:
              [caps methodSignatureForSelector:s]];
          q.target = caps;
          q.selector = s;
          [q invoke];
          BOOL v = NO;
          [q getReturnValue:&v];
          printf("camtele: caps %s = %d\n", bools[i], v ? 1 : 0);
        }
        const char* dbls[] = {
          "wideDisplayZoomFactor", "superWideDisplayZoomFactor",
          "telephotoDisplayZoomFactor", "quadraWideDisplayZoomFactor",
          "quadraTeleDisplayZoomFactor", NULL};
        for (int i = 0; caps && dbls[i]; i++) {
          SEL s = sel_registerName(dbls[i]);
          if (![caps respondsToSelector:s]) {
            printf("camtele: caps %s absent\n", dbls[i]);
            continue;
          }
          NSInvocation* q = [NSInvocation invocationWithMethodSignature:
              [caps methodSignatureForSelector:s]];
          q.target = caps;
          q.selector = s;
          [q invoke];
          double v = 0;
          [q getReturnValue:&v];
          printf("camtele: caps %s = %.4f\n", dbls[i], v);
        }
      } else {
        printf("camtele: CAMCaptureCapabilities/capabilities missing\n");
      }
    }
    printf("camtele: camera authorization=%ld\n",
           (long)[AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo]);
    NSArray *types = @[
      AVCaptureDeviceTypeBuiltInWideAngleCamera,
      AVCaptureDeviceTypeBuiltInUltraWideCamera,
      AVCaptureDeviceTypeBuiltInTelephotoCamera,
      AVCaptureDeviceTypeBuiltInDualCamera,
      AVCaptureDeviceTypeBuiltInDualWideCamera,
      AVCaptureDeviceTypeBuiltInTripleCamera,
    ];
    AVCaptureDeviceDiscoverySession *discovery =
        [AVCaptureDeviceDiscoverySession discoverySessionWithDeviceTypes:types
                                                               mediaType:AVMediaTypeVideo
                                                                position:AVCaptureDevicePositionBack];
    printf("camtele: back devices: %lu\n", (unsigned long)discovery.devices.count);
    AVCaptureDevice *tele = nil;
    for (AVCaptureDevice *d in discovery.devices) {
      print_device(d);
      NSError *probeErr = nil;
      AVCaptureDeviceInput *probe = [AVCaptureDeviceInput deviceInputWithDevice:d error:&probeErr];
      printf("camtele:   input %s\n", probe ? "OK"
             : [[NSString stringWithFormat:@"FAIL %@(%ld) %@",
                 probeErr.domain, (long)probeErr.code, probeErr.localizedDescription] UTF8String]);
      if ([d.deviceType isEqualToString:AVCaptureDeviceTypeBuiltInTelephotoCamera]) {
        if (!tele) tele = d;
      }
    }
    if (!tele) {
      printf("camtele: RESULT FAIL no telephoto device\n");
      return 1;
    }
    printf("camtele: opening telephoto \"%s\"\n", tele.localizedName.UTF8String);
    NSError *err = nil;
    AVCaptureDeviceInput *input = [AVCaptureDeviceInput deviceInputWithDevice:tele error:&err];
    if (!input) {
      printf("camtele: RESULT FAIL input error: %s\n", err.localizedDescription.UTF8String);
      return 1;
    }
    AVCaptureSession *session = [[AVCaptureSession alloc] init];
    NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
    [nc addObserverForName:AVCaptureSessionRuntimeErrorNotification object:session queue:nil
                usingBlock:^(NSNotification *n) {
                  printf("camtele: session runtime error: %s\n", [[n.userInfo description] UTF8String]);
                }];
    [nc addObserverForName:AVCaptureSessionWasInterruptedNotification object:session queue:nil
                usingBlock:^(NSNotification *n) {
                  printf("camtele: session interrupted: %s\n", [[n.userInfo description] UTF8String]);
                }];
    [nc addObserverForName:AVCaptureSessionDidStartRunningNotification object:session queue:nil
                usingBlock:^(NSNotification *n) { printf("camtele: session did start running\n"); }];
    if (![session canAddInput:input]) {
      printf("camtele: RESULT FAIL cannot add input\n");
      return 1;
    }
    [session addInput:input];
    CamTeleDelegate *delegate = [[CamTeleDelegate alloc] init];
    delegate.done = dispatch_semaphore_create(0);
    AVCaptureVideoDataOutput *output = [[AVCaptureVideoDataOutput alloc] init];
    output.videoSettings = @{(id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)};
    dispatch_queue_t queue = dispatch_queue_create("camtele.frames", NULL);
    [output setSampleBufferDelegate:delegate queue:queue];
    if (![session canAddOutput:output]) {
      printf("camtele: RESULT FAIL cannot add output\n");
      return 1;
    }
    [session addOutput:output];
    [session startRunning];
    printf("camtele: startRunning done isRunning=%d\n", [session isRunning] ? 1 : 0);
    long waited = dispatch_semaphore_wait(delegate.done,
                                          dispatch_time(DISPATCH_TIME_NOW, 10LL * NSEC_PER_SEC));
    printf("camtele: wait done isRunning=%d\n", [session isRunning] ? 1 : 0);
    [session stopRunning];
    int frames = delegate.frames;
    double mean = delegate.lumaSum;
    double stddev = delegate.lumaSq - mean * mean > 0 ? sqrt(delegate.lumaSq - mean * mean) : 0.0;
    printf("camtele: frames=%d size=%dx%d mean=%.1f std=%.1f timeout=%s\n",
           frames, delegate.width, delegate.height, mean, stddev, waited ? "yes" : "no");
    if (frames < 1) {
      printf("camtele: RESULT FAIL no frames\n");
      return 1;
    }
    if (stddev < 2.0f) {
      printf("camtele: RESULT FAIL flat frame (stddev below 2)\n");
      return 1;
    }
    printf("camtele: RESULT OK telephoto captured %d frames\n", frames);
    printf("done\n");
    return 0;
  }
}
