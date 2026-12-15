// SPDX-License-Identifier: GPL-3.0-or-later
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <string.h>

// SpringBoard application and launch metadata selectors observed on iOS 27.2.1.
@interface NSObject (PhoneCanvas)
- (id)info;
- (NSUInteger)_supportedTypeForClassicModeNone;
- (BOOL)supportsDeviceFamily:(NSUInteger)family;
- (BOOL)usesSplashBoard;
- (id)sdkVersion;
@end

static NSInteger (*classicMode)(id, SEL);

static BOOL hasEncoding(Class cls, SEL sel, const char *encoding) {
  Method m = class_getInstanceMethod(cls, sel);
  return m && strcmp(method_getTypeEncoding(m), encoding) == 0;
}

static NSInteger phoneCanvas(id app, SEL cmd) {
  NSInteger mode = classicMode(app, cmd);
  // An unrecognized phone canvas (e.g. 390x868) has no native type bit.
  // SpringBoard falls back to the 375x812 iPhone X canvas even for adaptive
  // apps. Keep its other choices, including the older fixed-aspect modes.
  const NSInteger phoneX = 6;
  if (mode != phoneX || [app _supportedTypeForClassicModeNone]) return mode;
  id info = [app info];
  id sdk = [info sdkVersion];
  if ([info supportsDeviceFamily:1] && [info usesSplashBoard] &&
      [sdk isKindOfClass:[NSString class]] && [(NSString *)sdk integerValue] >= 11)
    return 0;  // native scene bounds
  return mode;
}

__attribute__((constructor)) static void installPhoneCanvas(void) {
  const char *name = getprogname();
  if (!name || strcmp(name, "SpringBoard")) return;
  Class app = objc_lookUpClass("SBApplication");
  Class info = objc_lookUpClass("SBApplicationInfo");
  Method method = class_getInstanceMethod(app, sel_registerName("_classicModeFromSupportedTypes"));
  if (!method || strcmp(method_getTypeEncoding(method), "q16@0:8") ||
      !hasEncoding(app, @selector(_supportedTypeForClassicModeNone), "Q16@0:8") ||
      !hasEncoding(app, @selector(info), "@16@0:8") ||
      !hasEncoding(info, @selector(supportsDeviceFamily:), "B24@0:8Q16") ||
      !hasEncoding(info, @selector(usesSplashBoard), "B16@0:8") ||
      !hasEncoding(info, @selector(sdkVersion), "@16@0:8"))
    return;
  classicMode = (void *)method_setImplementation(method, (IMP)phoneCanvas);
}
