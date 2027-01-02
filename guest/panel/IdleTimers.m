// SPDX-License-Identifier: GPL-3.0-or-later
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dispatch/dispatch.h>
#include <math.h>
#include <os/lock.h>
#include <string.h>
#include <time.h>

// SpringBoard keeps two CADisplayLinks running continuously on an unlocked idle Home Screen:
// 1. SBUIPreciseClockTimer polls NSCalendar at 15 Hz (and 60 Hz near the minute boundary) just
//    to fire minute-rollover handlers once per minute. Pause its CADisplayLink while more than
//    600 ms remain before the next minute and wake it 500 ms before rollover with a dispatch timer.
// 2. _UIMotionEffectEngine drops to a 15-30 Hz slow mode when stationary instead of pausing its
//    CADisplayLink, even when the device lies flat or the host pauses sensors while backgrounded.
//    Pause its CADisplayLink after sustained stillness (after UIKit's own slow-mode step-down)
//    and resume immediately when updateWithEvent: observes real motion again.
// Every private class, ivar and method encoding is verified at startup before installing hooks.

#define SEND(type, ...) ((type(*)(id, SEL, ##__VA_ARGS__))objc_msgSend)

static SEL g_selIsPaused;
static SEL g_selSetPaused;
static SEL g_selTimestamp;
static SEL g_selVelocity;

static BOOL displayLinkPaused(id link) {
  return SEND(BOOL)(link, g_selIsPaused);
}

static void setDisplayLinkPaused(id link, BOOL paused) {
  SEND(void, BOOL)(link, g_selSetPaused, paused);
}

static Method typedMethod(Class cls, const char *name, const char *encoding) {
  if (!cls) return NULL;
  Method m = class_getInstanceMethod(cls, sel_registerName(name));
  return m && !strcmp(method_getTypeEncoding(m), encoding) ? m : NULL;
}

// --- SBUIPreciseClockTimer minute-aligned sleep -----------------------------------------------

static Ivar g_clockLinkIvar;
static void (*g_origClockUpdateInterval)(id, SEL, double);
static void (*g_origClockUpdateLink)(id, SEL);
static char g_clockBoxKey;

@interface IDroidClockWakeBox : NSObject {
 @public
  dispatch_source_t timer;
  NSHashTable *weakOwner;
}
- (void)cancelTimer;
@end

@implementation IDroidClockWakeBox
- (void)cancelTimer {
  if (timer) {
    dispatch_source_cancel(timer);
    dispatch_release(timer);
    timer = NULL;
  }
}
- (void)dealloc {
  [self cancelTimer];
  [weakOwner release];
  [super dealloc];
}
@end

static IDroidClockWakeBox *clockWakeBox(id owner, BOOL create) {
  IDroidClockWakeBox *box = objc_getAssociatedObject(owner, &g_clockBoxKey);
  if (!box && create) {
    box = [[IDroidClockWakeBox alloc] init];
    box->weakOwner = [[NSHashTable weakObjectsHashTable] retain];
    [box->weakOwner addObject:owner];
    objc_setAssociatedObject(owner, &g_clockBoxKey, box, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    [box release];
  }
  return box;
}

static void clockUpdateDisplayLink(id self, SEL cmd) {
  g_origClockUpdateLink(self, cmd);
  if (!object_getIvar(self, g_clockLinkIvar)) {
    IDroidClockWakeBox *box = clockWakeBox(self, NO);
    if (box) [box cancelTimer];
  }
}

static void clockUpdateIntervalForSeconds(id self, SEL cmd, double secondsPastMinute) {
  g_origClockUpdateInterval(self, cmd, secondsPastMinute);
  id link = object_getIvar(self, g_clockLinkIvar);
  if (!link) {
    IDroidClockWakeBox *box = clockWakeBox(self, NO);
    if (box) [box cancelTimer];
    return;
  }
  // Stay unpaused during the final 600 ms before the minute boundary so rollover stays frame-exact.
  if (!(secondsPastMinute >= 0.0 && secondsPastMinute < 59.4)) {
    IDroidClockWakeBox *box = clockWakeBox(self, NO);
    if (box) [box cancelTimer];
    if (displayLinkPaused(link)) setDisplayLinkPaused(link, NO);
    return;
  }
  double delaySec = 59.5 - secondsPastMinute;
  if (delaySec < 0.1) delaySec = 0.1;
  if (delaySec > 59.5) delaySec = 59.5;
  setDisplayLinkPaused(link, YES);

  IDroidClockWakeBox *box = clockWakeBox(self, YES);
  if (!box->timer) {
    NSHashTable *weakOwner = box->weakOwner;
    dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    if (!t) {
      setDisplayLinkPaused(link, NO);
      return;
    }
    dispatch_source_set_event_handler(t, ^{
      id owner = [weakOwner anyObject];
      if (!owner) return;
      id curLink = object_getIvar(owner, g_clockLinkIvar);
      if (curLink && displayLinkPaused(curLink)) setDisplayLinkPaused(curLink, NO);
    });
    box->timer = t;
    dispatch_resume(t);
  }
  dispatch_time_t when = dispatch_time(DISPATCH_TIME_NOW, (int64_t)(delaySec * (double)NSEC_PER_SEC));
  dispatch_source_set_timer(box->timer, when, DISPATCH_TIME_FOREVER, 50ULL * NSEC_PER_MSEC);
}

static void installClockTimerHook(void) {
  Class cls = NSClassFromString(@"SBUIPreciseClockTimer");
  Method updateInterval = typedMethod(cls, "_updateDisplayLinkFrameIntervalForSecondsPastMinute:", "v24@0:8d16");
  Method updateLink = typedMethod(cls, "_updateDisplayLink", "v16@0:8");
  Ivar ivar = cls ? class_getInstanceVariable(cls, "_displayLink") : NULL;
  const char *ivarType = ivar ? ivar_getTypeEncoding(ivar) : NULL;
  if (!updateInterval || !updateLink || !ivarType || strcmp(ivarType, "@\"CADisplayLink\"")) return;
  g_clockLinkIvar = ivar;
  g_origClockUpdateLink = (void *)method_setImplementation(updateLink, (IMP)clockUpdateDisplayLink);
  g_origClockUpdateInterval = (void *)method_setImplementation(updateInterval, (IMP)clockUpdateIntervalForSeconds);
}

// --- _UIMotionEffectEngine stillness DisplayLink pause ----------------------------------------

static void (*g_origMotionHandle)(id, SEL, id);
static void (*g_origMotionUpdateEvent)(id, SEL, id);
static char g_motionBoxKey;
static os_unfair_lock g_motionAssocLock = OS_UNFAIR_LOCK_INIT;

static const uint64_t kMotionStillTimeoutNs = 2500000000ULL;  // 2.5 s (after UIKit's slow-mode transition)
static const double kMotionVelocityThreshold = 0.002;         // rad/s above stationary sensor noise
static const double kMotionCumulativeThreshold = 0.005;       // ~0.3 deg drift wakes slow tilts

static uint64_t uptimeNs(void) {
  return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

@interface IDroidMotionIdleBox : NSObject {
 @public
  os_unfair_lock lock;
  uint64_t lastMovedNs;
  id lastEvent;
  id pausedEvent;
  NSHashTable *pausedLinks;
}
@end

@implementation IDroidMotionIdleBox
- (instancetype)init {
  if ((self = [super init])) {
    lock = OS_UNFAIR_LOCK_INIT;
    lastMovedNs = uptimeNs();
    pausedLinks = [[NSHashTable weakObjectsHashTable] retain];
  }
  return self;
}
- (void)dealloc {
  [lastEvent release];
  [pausedEvent release];
  [pausedLinks release];
  [super dealloc];
}
@end

static IDroidMotionIdleBox *retainMotionIdleBox(id engine) {
  os_unfair_lock_lock(&g_motionAssocLock);
  IDroidMotionIdleBox *box = objc_getAssociatedObject(engine, &g_motionBoxKey);
  if (!box) {
    box = [[IDroidMotionIdleBox alloc] init];
    objc_setAssociatedObject(engine, &g_motionBoxKey, box, OBJC_ASSOCIATION_RETAIN);
    [box release];
  }
  [box retain];
  os_unfair_lock_unlock(&g_motionAssocLock);
  return box;
}

static void motionUpdateWithEvent(id self, SEL cmd, id event) {
  g_origMotionUpdateEvent(self, cmd, event);
  if (!event) return;

  @autoreleasepool {
    IDroidMotionIdleBox *box = retainMotionIdleBox(self);
    id wakeLink = nil;
    os_unfair_lock_lock(&box->lock);
    BOOL moved = NO;
    if (!box->lastEvent) {
      moved = YES;
    } else {
      double tNew = SEND(double)(event, g_selTimestamp);
      double tPrev = SEND(double)(box->lastEvent, g_selTimestamp);
      if (tNew > tPrev) {
        double v = SEND(double, id)(event, g_selVelocity, box->lastEvent);
        if (isfinite(v) && fabs(v) > kMotionVelocityThreshold) moved = YES;
      }
      if (!moved && box->pausedEvent) {
        double tBase = SEND(double)(box->pausedEvent, g_selTimestamp);
        if (tNew > tBase) {
          double vCum = SEND(double, id)(event, g_selVelocity, box->pausedEvent);
          if (isfinite(vCum) && fabs(vCum) * (tNew - tBase) > kMotionCumulativeThreshold) moved = YES;
        }
      }
    }
    if (box->lastEvent != event) {
      [box->lastEvent release];
      box->lastEvent = [event retain];
    }
    if (moved) {
      box->lastMovedNs = uptimeNs();
      id link = [box->pausedLinks anyObject];
      if (link) {
        wakeLink = [link retain];
        [box->pausedLinks removeAllObjects];
        [box->pausedEvent release];
        box->pausedEvent = nil;
      }
    }
    os_unfair_lock_unlock(&box->lock);
    [box release];

    if (wakeLink) {
      if ([NSThread isMainThread]) {
        setDisplayLinkPaused(wakeLink, NO);
      } else {
        dispatch_async(dispatch_get_main_queue(), ^{
          setDisplayLinkPaused(wakeLink, NO);
        });
      }
      [wakeLink release];
    }
  }
}

static void motionHandleLatestDeviceMotion(id self, SEL cmd, id displayLink) {
  g_origMotionHandle(self, cmd, displayLink);
  if (!displayLink || displayLinkPaused(displayLink)) return;

  IDroidMotionIdleBox *box = retainMotionIdleBox(self);
  BOOL shouldPause = NO;
  os_unfair_lock_lock(&box->lock);
  uint64_t now = uptimeNs();
  if (now >= box->lastMovedNs && (now - box->lastMovedNs) >= kMotionStillTimeoutNs) {
    [box->pausedLinks removeAllObjects];
    [box->pausedLinks addObject:displayLink];
    if (box->pausedEvent != box->lastEvent) {
      [box->pausedEvent release];
      box->pausedEvent = [box->lastEvent retain];
    }
    shouldPause = YES;
  }
  os_unfair_lock_unlock(&box->lock);
  [box release];

  if (shouldPause) setDisplayLinkPaused(displayLink, YES);
}

static void installMotionIdleHook(void) {
  Class engine = NSClassFromString(@"_UIMotionEffectEngine");
  Class event = NSClassFromString(@"_UIMotionEffectEvent");
  Method handle = typedMethod(engine, "_handleLatestDeviceMotion:", "v24@0:8@16");
  Method update = typedMethod(engine, "updateWithEvent:", "v24@0:8@16");
  if (!handle || !update || !typedMethod(event, "timestamp", "d16@0:8") ||
      !typedMethod(event, "velocityRelativeToPreviousEvent:", "d24@0:8@16"))
    return;
  g_selTimestamp = sel_registerName("timestamp");
  g_selVelocity = sel_registerName("velocityRelativeToPreviousEvent:");
  g_origMotionHandle = (void *)method_setImplementation(handle, (IMP)motionHandleLatestDeviceMotion);
  g_origMotionUpdateEvent = (void *)method_setImplementation(update, (IMP)motionUpdateWithEvent);
}

__attribute__((constructor)) static void installSpringBoardIdleTimers(void) {
  @autoreleasepool {
    Class displayLink = NSClassFromString(@"CADisplayLink");
    if (!typedMethod(displayLink, "isPaused", "B16@0:8") ||
        !typedMethod(displayLink, "setPaused:", "v20@0:8B16"))
      return;
    g_selIsPaused = sel_registerName("isPaused");
    g_selSetPaused = sel_registerName("setPaused:");
    installClockTimerHook();
    installMotionIdleHook();
  }
}
