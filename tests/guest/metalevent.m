// SPDX-License-Identifier: GPL-3.0-or-later

// Pass a shared event to a second Metal client, via a Mach send right inherited at spawn.
// eventPort and newSharedEventWithMachPort: are the reims-graphics bundle's Metal SPI.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
#include <spawn.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

@protocol EventPort <MTLSharedEvent>
- (mach_port_t)eventPort;
@end

@protocol EventDevice <MTLDevice>
- (id<MTLSharedEvent>)newSharedEventWithMachPort:(mach_port_t)port;
@end

static int fail(const char* step) {
  fprintf(stderr, "metalevent: %s failed\n", step);
  return 1;
}

static int child(id<EventDevice> device) {
  mach_port_array_t ports = NULL;
  mach_msg_type_number_t count = 0;
  if (mach_ports_lookup(mach_task_self(), &ports, &count) || !count || !MACH_PORT_VALID(ports[0]))
    return fail("look up the inherited port");
  id<MTLSharedEvent> event = [device newSharedEventWithMachPort:ports[0]];
  mach_port_deallocate(mach_task_self(), ports[0]);
  vm_deallocate(mach_task_self(), (vm_address_t)ports, count * sizeof(*ports));
  if (!event || event.signaledValue != 41) return fail("import the initial value");
  event.signaledValue = 42;
  if (![event waitUntilSignaledValue:43 timeoutMS:10000]) return fail("wait for the parent's GPU signal");
  return 0;
}

int main(int argc, char** argv) {
  @autoreleasepool {
    id<EventDevice> device = (id<EventDevice>)MTLCreateSystemDefaultDevice();
    if (!device) return fail("open the device");
    if (argc == 2) return child(device);
    id<EventPort> event = (id<EventPort>)[device newSharedEvent];
    event.signaledValue = 41;
    mach_port_t port = [event eventPort];
    if (!MACH_PORT_VALID(port) || mach_ports_register(mach_task_self(), &port, 1))
      return fail("export the event");
    char* args[] = {argv[0], "--child", NULL};
    pid_t pid;
    int err = posix_spawn(&pid, argv[0], NULL, NULL, args, environ);
    mach_ports_register(mach_task_self(), NULL, 0);
    if (err) return fail("spawn a second client");
    BOOL reached = [event waitUntilSignaledValue:42 timeoutMS:15000];
    if (reached) {
      id<MTLCommandQueue> queue = [device newCommandQueue];
      id<MTLCommandBuffer> command = [queue commandBuffer];
      [command encodeSignalEvent:event value:43];
      [command commit];
      [command waitUntilCompleted];
      if (command.status != MTLCommandBufferStatusCompleted) reached = NO;
    }
    int status;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status))
      return fail("second client");
    if (!reached || event.signaledValue != 43) return fail("round trip");
  }
  puts("metalevent: done");
  return 0;
}
