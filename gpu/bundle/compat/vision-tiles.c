// SPDX-License-Identifier: GPL-2.0-or-later OR LGPL-3.0-or-later

// The iDroid client lacks the indexed variant of the tile-region selector
// that CoreRE calls on its render encoder. The current client cannot create
// tile pipelines. Its non-indexed region method reports this unsupported
// operation without taking down the window server. Use that same path for
// a layer of the single virtual display. Never replace a native implementation.
//
// Objective-C runtime ABI: objc/runtime.h. Sizes and regions are the same
// NSUInteger triples as in the reims graphics wire. No SDK needed.
#ifndef __arm64e__
#error This extension must be compiled for the arm64e runtime
#endif
// NDK r29's ld64.lld drops the Mach CPU subtype at link time. Carry
// Clang's arm64e ABI through the link for fwprep to check before signing.
__attribute__((used, section("__TEXT,__vision_abi")))
static const unsigned int tileAbi = 0x80000002;

typedef struct { unsigned long width, height, depth; } Size;
typedef struct { unsigned long x, y, z; } Origin;
typedef struct { Origin origin; Size size; } Region;
typedef void (*Imp)(void);
typedef void (*DispatchRegion)(void *, void *, Size, Region);
extern void *objc_lookUpClass(const char *);
extern void *sel_registerName(const char *);
extern void *class_getInstanceMethod(void *, void *);
extern Imp method_getImplementation(void *);
extern _Bool class_addMethod(void *, void *, Imp, const char *);

static DispatchRegion dispatch;
static void *regionSelector;

static void dispatchLayer(void *self, void *cmd, Size size, Region region, unsigned long layer) {
    (void)cmd;
    (void)layer;
    dispatch(self, regionSelector, size, region);
}

__attribute__((constructor)) static void registerTileDispatch(void) {
    void *encoder = objc_lookUpClass("RgfxRenderCommandEncoder");
    void *selector = sel_registerName("dispatchThreadsPerTile:inRegion:withRenderTargetArrayIndex:");
    if (!encoder || class_getInstanceMethod(encoder, selector)) return;
    regionSelector = sel_registerName("dispatchThreadsPerTile:inRegion:");
    void *method = class_getInstanceMethod(encoder, regionSelector);
    if (!method) return;
    dispatch = (DispatchRegion)method_getImplementation(method);
    class_addMethod(encoder, selector, (Imp)dispatchLayer,
                    "v@:{MTLSize=QQQ}{MTLRegion={MTLOrigin=QQQ}{MTLSize=QQQ}}Q");
}
