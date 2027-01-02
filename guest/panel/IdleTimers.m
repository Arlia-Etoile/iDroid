// SPDX-License-Identifier: GPL-3.0-or-later
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <math.h>
#include <os/lock.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>

// SpringBoard keeps three idle timers running continuously on an unlocked Home Screen:
// 1. SBUIPreciseClockTimer polls NSCalendar at 15 Hz (and 60 Hz near the minute boundary) just
//    to fire minute-rollover handlers once per minute. Pause its CADisplayLink while more than
//    600 ms remain before the next minute and wake it 500 ms before rollover with a dispatch timer.
// 2. _UIMotionEffectEngine drops to a 15-30 Hz slow mode when stationary instead of pausing its
//    CADisplayLink, even when the device lies flat or the host pauses sensors while backgrounded.
//    Pause its CADisplayLink after sustained stillness (after UIKit's own slow-mode step-down)
//    and resume immediately when updateWithEvent: observes real motion again.
// 3. SBHClockApplicationIconImageView schedules a 1 Hz second-hand tick even while the Android
//    display panel is detached/backgrounded, triggering a backboardd + GPU composite every second.
//    Watch kern.idroid.panel_visible.wait on a dedicated thread and pause the clock icon ticks
//    while hidden, snapping to the current time and resuming immediately when the panel returns.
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

// --- SBHClockApplicationIconImageView pause while panel is hidden -----------------------------

struct PanelVisibleState {
  uint32_t generation;
  uint32_t visible;
};
_Static_assert(sizeof(struct PanelVisibleState) == 8, "kern.idroid.panel_visible.wait layout");

static _Atomic bool g_panelVisible = true;
static BOOL (*g_origClockShouldAnimate)(id, SEL);
static void (*g_origClockResetTickTimer)(id, SEL);
static SEL g_selReevaluateAnimation;
static SEL g_selUpdateUnanimated;
static NSHashTable *g_clockIcons;  // main thread only

static void trackClockIcon(id icon) {
  if (!icon || ![NSThread isMainThread]) return;
  if (!g_clockIcons) g_clockIcons = [[NSHashTable weakObjectsHashTable] retain];
  [g_clockIcons addObject:icon];
}

static BOOL clockShouldAnimate(id self, SEL cmd) {
  trackClockIcon(self);
  if (!atomic_load_explicit(&g_panelVisible, memory_order_acquire)) return NO;
  return g_origClockShouldAnimate(self, cmd);
}

static void clockResetTickTimer(id self, SEL cmd) {
  trackClockIcon(self);
  if (!atomic_load_explicit(&g_panelVisible, memory_order_acquire)) return;
  g_origClockResetTickTimer(self, cmd);
}

static void applyClockPanelVisibilityOnMain(void) {
  if (!g_clockIcons) return;
  const bool visible = atomic_load_explicit(&g_panelVisible, memory_order_acquire);
  NSArray *icons = [g_clockIcons allObjects];
  for (id icon in icons) {
    if (visible) SEND(void)(icon, g_selUpdateUnanimated);
    SEND(void)(icon, g_selReevaluateAnimation);
  }
}

static void *panelVisibilityWatcherMain(void *arg) {
  (void)arg;
  pthread_setname_np("idroid.panel-vis");
  uint32_t seen = 0;
  for (;;) {
    struct PanelVisibleState state = {0, 0};
    uint32_t req[2] = {seen, (uint32_t)-1};
    size_t len = sizeof state;
    errno = 0;
    if (sysctlbyname("kern.idroid.panel_visible.wait", &state, &len, req, sizeof req) != 0) {
      if (errno == EAGAIN || errno == EINTR) continue;
      break;
    }
    // Older kernels treat unknown sysctlbyname writes as no-ops and leave state zeroed.
    if (len != sizeof state || state.generation == 0) break;
    if (state.generation == seen) continue;
    seen = state.generation;
    const bool vis = state.visible != 0;
    if (atomic_exchange_explicit(&g_panelVisible, vis, memory_order_acq_rel) != vis) {
      dispatch_async(dispatch_get_main_queue(), ^{
        applyClockPanelVisibilityOnMain();
      });
    }
  }
  // Leave the clock ticking if the watcher exits on an older kernel.
  if (!atomic_exchange_explicit(&g_panelVisible, true, memory_order_acq_rel)) {
    dispatch_async(dispatch_get_main_queue(), ^{
      applyClockPanelVisibilityOnMain();
    });
  }
  return NULL;
}

static void startPanelVisibilityWatcher(void) {
  pthread_t tid;
  pthread_attr_t attr;
  if (pthread_attr_init(&attr) != 0) return;
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  (void)pthread_create(&tid, &attr, panelVisibilityWatcherMain, NULL);
  pthread_attr_destroy(&attr);
}

static void installClockIconPauseHook(void) {
  Class clockIcon = NSClassFromString(@"SBHClockApplicationIconImageView");
  Method shouldAnimate = typedMethod(clockIcon, "_shouldAnimateClock", "B16@0:8");
  Method resetTick = typedMethod(clockIcon, "_resetTickTimer", "v16@0:8");
  if (!shouldAnimate || !resetTick ||
      !typedMethod(clockIcon, "_reevaluateAnimationState", "v16@0:8") ||
      !typedMethod(clockIcon, "updateUnanimated", "v16@0:8"))
    return;
  g_selReevaluateAnimation = sel_registerName("_reevaluateAnimationState");
  g_selUpdateUnanimated = sel_registerName("updateUnanimated");
  g_origClockShouldAnimate = (void *)method_setImplementation(shouldAnimate, (IMP)clockShouldAnimate);
  g_origClockResetTickTimer = (void *)method_setImplementation(resetTick, (IMP)clockResetTickTimer);
  startPanelVisibilityWatcher();
}

__attribute__((constructor)) static void installSpringBoardIdleTimers(void) {
  @autoreleasepool {
    Class displayLink = NSClassFromString(@"CADisplayLink");
    if (typedMethod(displayLink, "isPaused", "B16@0:8") &&
        typedMethod(displayLink, "setPaused:", "v20@0:8B16")) {
      g_selIsPaused = sel_registerName("isPaused");
      g_selSetPaused = sel_registerName("setPaused:");
      installClockTimerHook();
      installMotionIdleHook();
    }
    installClockIconPauseHook();
  }
}
