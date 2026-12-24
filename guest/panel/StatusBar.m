// SPDX-License-Identifier: GPL-3.0-or-later
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <string.h>

// Observed in SpringBoard on 24B156. The fixed-notch provider knows the iPhones' own screens
// and returns Nil for any other, such as 780x1688 at 2x or 1080x2400 at 3x, which leaves a bar
// without a clock. Lay such a screen out as the iPhone nearest in points across: Split1080 is
// 375 points wide, Split1170 390 and Split1284 428.
struct Rect { double x, y, width, height; };
static Class (*originalProvider)(id, SEL, id, id);
static Class small, medium, large;

static Class fallback(id screen) {
  struct Rect r = ((struct Rect (*)(id, SEL))objc_msgSend)(screen, sel_registerName("bounds"));
  double across = r.width < r.height ? r.width : r.height;
  return across < 383 ? small : across < 409 ? medium : large;
}

static Class provider(id self, SEL cmd, id screen, id info) {
  return originalProvider(self, cmd, screen, info) ?: fallback(screen);
}

__attribute__((constructor)) static void installStatusBar(void) {
  @autoreleasepool {
    Class fixed = NSClassFromString(@"STUIStatusBarVisualProvider_FixedSplit");
    medium = NSClassFromString(@"STUIStatusBarVisualProvider_Split1170");
    if (!fixed || !medium) return;
    small = NSClassFromString(@"STUIStatusBarVisualProvider_Split1080") ?: medium;
    large = NSClassFromString(@"STUIStatusBarVisualProvider_Split1284") ?: medium;
    SEL selectProvider = NSSelectorFromString(@"visualProviderSubclassForScreen:visualProviderInfo:");
    Method method = class_getInstanceMethod(object_getClass(fixed), selectProvider);
    if (!method || strcmp(method_getTypeEncoding(method), "#32@0:8@16@24")) return;
    originalProvider = (void *)method_setImplementation(method, (IMP)provider);
  }
}
