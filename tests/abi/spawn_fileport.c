// SPDX-License-Identifier: GPL-3.0-or-later

// launchd can pass the same connected socket as both stdin and stdout using
// fileport actions. Exercise the Darwin libSystem SPI on XNU and ikernel.
#include <fcntl.h>
#include <mach/mach.h>
#include <spawn.h>
#include <stdlib.h>
#include <sys/socket.h>

#include "abi.h"

extern int fileport_makeport(int, mach_port_t*);
extern int posix_spawn_file_actions_add_fileportdup2_np(posix_spawn_file_actions_t*, mach_port_t, int);
extern char** environ;

static int check_stdio(void) {
  char c;
  if (fcntl(0, F_GETFD) != 0 || fcntl(1, F_GETFD) != 0) return 1;
  if (recv(0, &c, 1, MSG_DONTWAIT) != 1) return 2;
  return send(1, &c, 1, 0) == 1 ? 0 : 3;
}

static int spawn(char* program, int fd, int flags, int invalid, pid_t* child) {
  mach_port_t port;
  if (fileport_makeport(fd, &port)) _exit(1);
  close(fd);  // the sender need not have an fd for this socket at spawn time
  posix_spawn_file_actions_t actions;
  posix_spawnattr_t attr;
  posix_spawnattr_init(&attr);
  posix_spawnattr_setflags(&attr, flags);
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_add_fileportdup2_np(&actions, port, 0);
  posix_spawn_file_actions_add_fileportdup2_np(&actions, invalid ? mach_task_self() : port, 1);
  char* args[] = {program, "check", NULL};
  int error = posix_spawn(child, program, &actions, &attr, args, environ);
  mach_port_deallocate(mach_task_self(), port);
  posix_spawn_file_actions_destroy(&actions);
  posix_spawnattr_destroy(&attr);
  return error;
}

static void run(char* program, const char* key, int flags, int invalid) {
  int pair[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) || write(pair[1], "x", 1) != 1) _exit(1);
  pid_t child = -1;
  int error = 0;
  if (flags & POSIX_SPAWN_SETEXEC) {
    child = fork();
    if (child < 0) _exit(1);
    if (!child) _exit(spawn(program, pair[0], flags, invalid, NULL));
    close(pair[0]);
  } else {
    error = spawn(program, pair[0], flags, invalid, &child);
  }
  int status, result = -1;
  if (!error && waitpid(child, &status, 0) == child && WIFEXITED(status)) result = WEXITSTATUS(status);
  char reply = 0;
  int echoed = recv(pair[1], &reply, 1, MSG_DONTWAIT) == 1 && reply == 'x';
  REC(key, "spawn=%d child=%d echo=%d", error, result, echoed);
  close(pair[1]);
}

// A parent-side close of any descriptor for the file would drop this lock.
static void locked_file(char* program) {
  char path[] = "/tmp/spawn-fileport-XXXXXX";
  int fd = mkstemp(path);
  if (fd < 0) _exit(1);
  unlink(path);
  struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
  mach_port_t port;
  if (fcntl(fd, F_SETLK, &lock) || fileport_makeport(fd, &port)) _exit(1);
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_addclose(&actions, 0);
  posix_spawn_file_actions_add_fileportdup2_np(&actions, port, 0);
  char* args[] = {program, "lock", NULL};
  pid_t child;
  int error = posix_spawn(&child, program, &actions, NULL, args, environ);
  mach_port_deallocate(mach_task_self(), port);
  int status, result = -1;
  if (!error && waitpid(child, &status, 0) == child && WIFEXITED(status)) result = WEXITSTATUS(status);
  REC("parent lock", "spawn=%d child=%d", error, result);
  posix_spawn_file_actions_destroy(&actions);
  close(fd);
}

// SETEXEC must not close a transient duplicate of the locked file. Keep the
// original fd open across exec and replace an unrelated, occupied slot.
static void setexec_lock(char* program) {
  pid_t child = fork();
  if (child < 0) _exit(1);
  if (!child) {
    char path[] = "/tmp/spawn-setexec-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0 || unlink(path) || fcntl(fd, F_SETFD, 0)) _exit(1);
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    mach_port_t port;
    if (fcntl(fd, F_SETLK, &lock) || fileport_makeport(fd, &port)) _exit(2);
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETEXEC);
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addclose(&actions, 0);  // leave a hole below the target
    posix_spawn_file_actions_addopen(&actions, 42, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_add_fileportdup2_np(&actions, port, 42);
    char number[24];
    snprintf(number, sizeof number, "%d", fd);
    char* args[] = {program, "survivor", number, NULL};
    _exit(posix_spawn(NULL, program, &actions, &attr, args, environ));
  }
  int status, result = -1;
  if (waitpid(child, &status, 0) == child && WIFEXITED(status)) result = WEXITSTATUS(status);
  REC("setexec lock", "child=%d", result);
}

int main(int argc, char** argv) {
  if (argc == 3) {
    if (fcntl(atoi(argv[2]), F_GETFD) < 0 || fcntl(42, F_GETFD) != 0) return 3;
    pid_t observer = fork();
    if (observer < 0) return 4;
    if (observer) {
      int status;
      return waitpid(observer, &status, 0) == observer && WIFEXITED(status) ? WEXITSTATUS(status) : 5;
    }
  }
  if (argc == 3 || (argc > 1 && argv[1][0] == 'l')) {
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    if (fcntl(argc == 3 ? 42 : 0, F_GETLK, &lock)) return 1;
    return lock.l_type == F_WRLCK && lock.l_pid == getppid() ? 0 : 2;
  }
  if (argc > 1) return check_stdio();
  run(argv[0], "stdio", 0, 0);
  run(argv[0], "cloexec default", POSIX_SPAWN_CLOEXEC_DEFAULT, 0);
  run(argv[0], "setexec", POSIX_SPAWN_SETEXEC | POSIX_SPAWN_CLOEXEC_DEFAULT, 0);
  run(argv[0], "not a fileport", 0, 1);
  locked_file(argv[0]);
  setexec_lock(argv[0]);
  ABI_END();
  return 0;
}
