// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef IDROID_PKG_SPAWN_H
#define IDROID_PKG_SPAWN_H

#include <signal.h>
#include <spawn.h>

#ifdef __cplusplus
extern "C" {
#endif

// The tvOS SDK marks posix_spawn and its helpers unavailable even though libSystem exports them,
// so they are called under other names.
#ifdef __APPLE__
#define IDROID_LIBC_NAME(name) __asm__("_" name)
#else
#define IDROID_LIBC_NAME(name) __asm__(name)
#endif
int idroid_posix_spawn(pid_t*, const char*, const posix_spawn_file_actions_t*,
                       const posix_spawnattr_t*, char* const[], char* const[])
    IDROID_LIBC_NAME("posix_spawn");
int idroid_spawnattr_init(posix_spawnattr_t*) IDROID_LIBC_NAME("posix_spawnattr_init");
int idroid_spawnattr_destroy(posix_spawnattr_t*) IDROID_LIBC_NAME("posix_spawnattr_destroy");
int idroid_spawnattr_setflags(posix_spawnattr_t*, short) IDROID_LIBC_NAME("posix_spawnattr_setflags");
int idroid_spawnattr_setsigmask(posix_spawnattr_t*, const sigset_t*)
    IDROID_LIBC_NAME("posix_spawnattr_setsigmask");
#undef IDROID_LIBC_NAME

// posix_spawn for a caller on a dispatch worker, which has almost every signal blocked: the child
// would keep that mask, and a shell that waits for SIGCHLD would wait for ever. It starts with none.
// `flags` are further POSIX_SPAWN_ flags.
static inline int pkgSpawn(pid_t* pid, const char* path, const posix_spawn_file_actions_t* actions,
                           short flags, char* const argv[], char* const envp[]) {
  posix_spawnattr_t attr;
  int err = idroid_spawnattr_init(&attr);
  if (err) return err;
  sigset_t none;
  sigemptyset(&none);
  err = idroid_spawnattr_setsigmask(&attr, &none);
  if (!err) err = idroid_spawnattr_setflags(&attr, (short)(flags | POSIX_SPAWN_SETSIGMASK));
  if (!err) err = idroid_posix_spawn(pid, path, actions, &attr, argv, envp);
  idroid_spawnattr_destroy(&attr);
  return err;
}

#ifdef __cplusplus
}
#endif

#endif  // IDROID_PKG_SPAWN_H
