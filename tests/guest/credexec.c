// SPDX-License-Identifier: GPL-3.0-or-later

// A credential context belongs to the program that made it: a fork's child, and an image that
// execve or POSIX_SPAWN_SETEXEC puts in the program's place, find nothing under its name. Both
// Mac (kernel/acm_password.h) and iOS (kernel/acm.h) contexts keep a 32-byte seed that must be
// readable before fork/exec and unavailable after.
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

static io_connect_t manager(void) {
  io_connect_t conn = 0;
  io_service_t service =
      IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleCredentialManager"));
  if (!service || IOServiceOpen(service, mach_task_self(), 0, &conn)) return 0;
  return conn;
}

// A command, by its id, about a context.
static kern_return_t command(io_connect_t conn, uint8_t id, const void* body, size_t size, uint8_t* out,
                             size_t* room) {
  uint8_t request[64] = {'D', 'R', 'C', 'S', id, 0, 0, 2};
  memcpy(request + 8, body, size);
  return IOConnectCallStructMethod(conn, 0, request, 8 + size, out, room);
}

static int make(uint8_t context[16]) {
  uint8_t out[21];
  size_t room = sizeof out;
  io_connect_t conn = manager();
  if (!conn || command(conn, 0x24, "", 0, out, &room) || room != sizeof out) return 0;
  memcpy(context, out, 16);
  return 1;
}

// Whether the context has a seed here. -1: the manager does not answer.
static int has_seed(const uint8_t context[16]) {
  uint8_t body[25] = {0}, out[128];
  size_t room = sizeof out;
  memcpy(body, context, 16);
  body[16] = 0x0d;
  io_connect_t conn = manager();
  if (!conn) return -1;
  const kern_return_t kr = command(conn, 0x29, body, sizeof body, out, &room);
  if (kr == (kern_return_t)0xe00002f0) return 0;  // kIOReturnNotFound
  if (kr) return -1;
  return room == 32;
}

enum { kFork, kExec, kSetexec };

// The exit status of a child that asks for a context made before the step: 0, it is not there.
static int after(int step, char* self) {
  uint8_t context[16];
  if (!make(context)) return -1;
  pid_t child = fork();
  if (child == 0) {
    if (step == kFork) _exit(has_seed(context) != 0);
    // Its own: the parent's went with the fork.
    if (!make(context) || has_seed(context) != 1) _exit(2);
    char name[33];
    for (int i = 0; i < 16; ++i) snprintf(name + 2 * i, 3, "%02x", context[i]);
    char* args[] = {self, "seed", name, NULL};
    if (step == kExec) {
      execv(self, args);
      _exit(5);
    }
    posix_spawnattr_t attr;
    if (posix_spawnattr_init(&attr) || posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETEXEC)) _exit(3);
    posix_spawn(NULL, self, NULL, &attr, args, environ);
    _exit(4);
  }
  int status = 0;
  return child > 0 && waitpid(child, &status, 0) == child ? status : -1;
}

int main(int argc, char** argv) {
  uint8_t context[16];
  if (argc == 3 && !strcmp(argv[1], "seed")) {
    for (int i = 0; i < 16; ++i) {
      const char byte[3] = {argv[2][2 * i], argv[2][2 * i + 1], 0};
      context[i] = (uint8_t)strtoul(byte, NULL, 16);
    }
    return has_seed(context) != 0;
  }
  if (!make(context)) {
    puts("FAIL no context");
    return 1;
  }
  const int seed = has_seed(context);
  int failed = seed != 1;
  printf("a context's seed: %s%s\n",
         seed > 0 ? "readable" : seed ? "no answer" : "none", failed ? " FAIL" : "");
  const char* const names[] = {"fork", "execve", "POSIX_SPAWN_SETEXEC"};
  for (int step = kFork; step <= kSetexec; ++step) {
    const int status = after(step, argv[0]);
    printf("%s: %s (%d)\n", names[step], status ? "FAIL" : "ok", status);
    failed |= status != 0;
  }
  if (failed) return 1;
  puts("done");
  return 0;
}
