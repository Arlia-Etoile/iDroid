// SPDX-License-Identifier: GPL-3.0-or-later
#import "Sync.h"
#import <objc/message.h>
#import <objc/runtime.h>
#include <errno.h>
#include <string.h>

extern const char* _Block_signature(void*);

@implementation SyncService {
  NSXPCInterface* interface;
  NSXPCInterface* clients;  // if they are told anything
  NSMutableArray* connections;
  NSXPCListener* listener;
  NSXPCListener* unnamed;
  SyncService* alive;  // for as long as the daemon
}
- (void)serve:(NSString*)name with:(NSXPCInterface*)itsInterface telling:(NSXPCInterface*)theirInterface {
  if (!itsInterface) return;
  interface = itsInterface;
  clients = theirInterface;
  connections = [NSMutableArray new];
  alive = self;
  listener = ((NSXPCListener* (*)(id, SEL, NSString*))objc_msgSend)([NSXPCListener alloc], @selector(initWithMachServiceName:), name);
  listener.delegate = self;
  [listener resume];
}
- (bool)serves:(NSXPCConnection*)connection { return true; }
- (NSArray*)connections {
  @synchronized(self) { return [connections copy]; }
}
- (id)anonymous {
  if (!unnamed) {
    unnamed = [NSXPCListener anonymousListener];
    unnamed.delegate = self;
    [unnamed resume];
  }
  return unnamed.endpoint;
}
- (BOOL)listener:(NSXPCListener*)its shouldAcceptNewConnection:(NSXPCConnection*)connection {
  if (![self serves:connection]) return NO;
  connection.exportedInterface = interface;
  connection.exportedObject = self;
  if (clients) {
    connection.remoteObjectInterface = clients;
    __weak NSXPCConnection* its = connection;
    connection.invalidationHandler = ^{
      @synchronized(self) { [connections removeObject:its]; }
    };
    @synchronized(self) { [connections addObject:connection]; }
  }
  [connection resume];
  return YES;
}
// What is not answered is refused, for some of it is waited for.
- (NSMethodSignature*)methodSignatureForSelector:(SEL)selector {
  NSMethodSignature* known = [super methodSignatureForSelector:selector];
  if (known) return known;
  const char* types = protocol_getMethodDescription(interface.protocol, selector, YES, YES).types;
  return types ? [NSMethodSignature signatureWithObjCTypes:types] : nil;
}
- (void)decline:(NSInvocation*)message {
  NSMethodSignature* signature = message.methodSignature;
  for (NSUInteger i = 2; i < signature.numberOfArguments; ++i) {
    if (strcmp([signature getArgumentTypeAtIndex:i], "@?")) continue;
    __unsafe_unretained id block = nil;
    [message getArgument:&block atIndex:i];
    const char* types = _Block_signature((__bridge void*)block);
    if (!types) return;
    NSMethodSignature* its = [NSMethodSignature signatureWithObjCTypes:types];
    NSInvocation* reply = [NSInvocation invocationWithMethodSignature:its];
    NSError* error = [NSError errorWithDomain:NSPOSIXErrorDomain code:ENOTSUP userInfo:nil];
    if (its.numberOfArguments > 1) [reply setArgument:&error atIndex:its.numberOfArguments - 1];
    [reply invokeWithTarget:block];
  }
}
- (void)forwardInvocation:(NSInvocation*)message {
  NSMethodSignature* signature = message.methodSignature;
#ifdef IDROID_SYNC_DEBUG
  tell(@{@"type" : @"dbg-xpc", @"sel" : NSStringFromSelector(message.selector)});
#endif
  for (NSUInteger i = 2; i < signature.numberOfArguments; ++i)
    if (!strcmp([signature getArgumentTypeAtIndex:i], "@?")) [[NSXPCConnection currentConnection] invalidate];
}
@end
