// SPDX-License-Identifier: GPL-3.0-or-later
#import "Sync.h"
#include <dlfcn.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static const char* const kSocket = "/private/var/tmp/idroid-sync.sock";
static const uint32_t kMost = 16 << 20;  // bytes of a message

static NSMutableDictionary<NSString*, void (^)(NSDictionary*)>* handlers;
static NSMutableArray<void (^)(void)>* greetings;
static NSMutableSet* clients;            // file descriptors; main queue
static dispatch_queue_t writing;

void onMessage(NSString* type, void (^handler)(NSDictionary*)) { handlers[type] = [handler copy]; }
void onChange(NSString* type, void (^handler)(NSDictionary*)) {
  void (^apply)(NSDictionary*) = [handler copy];
  onMessage(type, ^(NSDictionary* message) {
    NSString* key = [@"last." stringByAppendingString:type];
    if ([message isEqual:[kept() dictionaryForKey:key]]) return;
    apply(message);
    [kept() setObject:message forKey:key];
  });
}
void onConnect(void (^handler)(void)) { [greetings addObject:[handler copy]]; }

static bool transfer(int fd, void* data, size_t size, bool sending) {
  for (char* p = data; size;) {
    ssize_t n = sending ? write(fd, p, size) : read(fd, p, size);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    p += n;
    size -= n;
  }
  return true;
}

void tell(NSDictionary* message) {
  NSData* json = [NSJSONSerialization dataWithJSONObject:message options:0 error:nil];
  if (!json) return;
  dispatch_async(dispatch_get_main_queue(), ^{
    for (NSNumber* client in clients) {
      const int fd = client.intValue;
      dispatch_async(writing, ^{
        uint32_t size = (uint32_t)json.length;
        if (!transfer(fd, &size, sizeof size, true) || !transfer(fd, (void*)json.bytes, size, true))
          shutdown(fd, SHUT_RDWR);  // its reader ends
      });
    }
  });
}

static void serve(int fd) {
  dispatch_async(dispatch_get_main_queue(), ^{
    [clients addObject:@(fd)];
    for (void (^greet)(void) in greetings) greet();
  });
  for (uint32_t size; transfer(fd, &size, sizeof size, false) && size <= kMost;) {
    @autoreleasepool {
      void* bytes = malloc(size);
      if (!bytes || !transfer(fd, bytes, size, false)) {
        free(bytes);
        break;
      }
      NSDictionary* message = [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytesNoCopy:bytes length:size]
                                                              options:0
                                                                error:nil];
      if (![message isKindOfClass:[NSDictionary class]]) continue;
      dispatch_async(dispatch_get_main_queue(), ^{
        void (^handler)(NSDictionary*) = handlers[message[@"type"] ?: @""];
        @try {
          if (handler) handler(message);
        } @catch (NSException* e) {
          NSLog(@"idroid-sync: %@: %@", message[@"type"], e.name);  // another iOS's interface
        }
      });
    }
  }
  dispatch_async(dispatch_get_main_queue(), ^{
    [clients removeObject:@(fd)];
    dispatch_async(writing, ^{ close(fd); });
  });
}

static void listenForever(void) {
  const int server = socket(AF_UNIX, SOCK_STREAM, 0);
  struct sockaddr_un address = {.sun_family = AF_UNIX};
  strlcpy(address.sun_path, kSocket, sizeof address.sun_path);
  unlink(kSocket);
  if (server < 0 || bind(server, (void*)&address, sizeof address) || chmod(kSocket, 0600) || listen(server, 4)) {
    NSLog(@"idroid-sync: %s: %s", kSocket, strerror(errno));
    exit(0);
  }
  for (;;) {
    const int fd = accept(server, NULL, NULL);
    if (fd < 0) {
      if (errno != EINTR) sleep(1);
      continue;
    }
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ serve(fd); });
  }
}

static bool load(const char* directory, const char* name) {
  char path[256];
  snprintf(path, sizeof path, "/System/Library/%s/%s.framework/%s", directory, name, name);
  return dlopen(path, RTLD_NOW) != NULL;
}
bool framework(const char* name) { return load("PrivateFrameworks", name); }
bool publicFramework(const char* name) { return load("Frameworks", name); }

void* function(const char* name) { return dlsym(RTLD_DEFAULT, name); }

NSUserDefaults* kept(void) {
  static NSUserDefaults* defaults;
  if (!defaults) defaults = [[NSUserDefaults alloc] initWithSuiteName:@"dev.idroid.sync"];
  return defaults;
}

int main(void) {
  signal(SIGPIPE, SIG_IGN);
  @autoreleasepool {
    handlers = [NSMutableDictionary new];
    greetings = [NSMutableArray new];
    clients = [NSMutableSet new];
    writing = dispatch_queue_create("dev.idroid.sync.write", DISPATCH_QUEUE_SERIAL);
#ifdef IDROID_SYNC_DEBUG
    extern void startDebug(void);
    startDebug();
#endif
    startCalls();
    startMessages();
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ listenForever(); });
  }
  [[NSRunLoop mainRunLoop] run];
  return 0;
}
