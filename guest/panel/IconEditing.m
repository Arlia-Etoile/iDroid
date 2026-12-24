// SPDX-License-Identifier: GPL-3.0-or-later
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <string.h>

// Holding an icon starts editing and a drag, and the picture stands still until SpringBoard has
// done both. Two parts of that need not be waited for: the remove buttons of icons that are not
// on the screen (24B156 makes those of every page, of Today View and of all the App Library
// first), and the start of druid, the process that draws drags, which launchd puts off until
// the first one.
struct Box { double x, y, width, height; };
#define TELL(type, ...) ((type(*)(id, SEL, ##__VA_ARGS__))objc_msgSend)
static id ask(id object, const char *name) { return TELL(id)(object, sel_registerName(name)); }

static void (*originalUpdate)(id, SEL, id, BOOL);
static id waiting;  // lists and their icons, in turn
static SEL update;

static BOOL shown(id view) {
  id window = ask(view, "window");
  if (!window) return NO;
  struct Box own = TELL(struct Box)(view, sel_registerName("bounds")), all = TELL(struct Box)(window, sel_registerName("bounds"));
  own = TELL(struct Box, struct Box, id)(view, sel_registerName("convertRect:toView:"), own, nil);
  return own.x < all.width && own.x + own.width > 0 && own.y < all.height && own.y + own.height > 0;
}

static unsigned long count(id array) { return TELL(unsigned long)(array, sel_registerName("count")); }
static id at(id array, unsigned long i) { return TELL(id, unsigned long)(array, sel_registerName("objectAtIndex:"), i); }

// One icon at a time, so that frames go out in between, but a page that has come onto the screen
// at once. Each call sets what holds by then.
static void catchUp(void *unused) {
  unsigned long next = 0, all = count(waiting);
  while (next < all && !shown(at(waiting, next))) next += 2;
  BOOL seen = next < all;
  if (!seen) next = 0;
  id list = at(waiting, next), icons = at(waiting, next + 1), icon = ask(icons, "lastObject");
  if (seen) originalUpdate(list, update, icons, NO);
  if (icon && !seen) {
    originalUpdate(list, update, TELL(id, id)((id)NSClassFromString(@"NSArray"), sel_registerName("arrayWithObject:"), icon), NO);
    ask(icons, "removeLastObject");
  } else {
    TELL(void, unsigned long)(waiting, sel_registerName("removeObjectAtIndex:"), next + 1);
    TELL(void, unsigned long)(waiting, sel_registerName("removeObjectAtIndex:"), next);
  }
  if (count(waiting))
    dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 4 * NSEC_PER_MSEC), dispatch_get_main_queue(), NULL, catchUp);
}

static void updateHere(id self, SEL cmd, id icons, BOOL animated) {
  if (!icons || !TELL(BOOL, id)(icons, sel_registerName("isKindOfClass:"), (id)NSClassFromString(@"NSArray")) || shown(self)) {
    originalUpdate(self, cmd, icons, animated);
    return;
  }
  unsigned long all = count(waiting);
  for (unsigned long i = 0; i < all; i += 2) {
    if (at(waiting, i) != self) continue;
    TELL(void, id)(at(waiting, i + 1), sel_registerName("removeObjectsInArray:"), icons);
    TELL(void, id)(at(waiting, i + 1), sel_registerName("addObjectsFromArray:"), icons);
    return;
  }
  BOOL idle = !all;
  id own = ask(icons, "mutableCopy");
  TELL(void, id)(waiting, sel_registerName("addObject:"), self);
  TELL(void, id)(waiting, sel_registerName("addObject:"), own);
  ask(own, "release");
  if (idle) dispatch_async_f(dispatch_get_main_queue(), NULL, catchUp);
}

extern kern_return_t bootstrap_look_up(mach_port_t, const char *, mach_port_t *);
static void startDruid(void *unused) {
  // launchd starts the service for any message. This one is empty, and druid drops it.
  mach_msg_header_t message = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0), .msgh_size = sizeof message};
  if (bootstrap_look_up(bootstrap_port, "com.apple.DragUI.druid.source", &message.msgh_remote_port)) return;
  mach_msg(&message, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof message, 0, MACH_PORT_NULL, 100, MACH_PORT_NULL);
  mach_port_deallocate(mach_task_self(), message.msgh_remote_port);
}

__attribute__((constructor)) static void installIconEditing(void) {
  @autoreleasepool {
    update = sel_registerName("_updateEditingStateForIcons:animated:");
    Method method = class_getInstanceMethod(NSClassFromString(@"SBIconListView"), update);
    if (method && !strcmp(method_getTypeEncoding(method), "v28@0:8@16B24")) {
      waiting = ask(ask((id)NSClassFromString(@"NSMutableArray"), "alloc"), "init");
      originalUpdate = (void *)method_setImplementation(method, (IMP)updateHere);
    }
    dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 8 * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), NULL, startDruid);
  }
}
