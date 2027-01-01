// SPDX-License-Identifier: GPL-3.0-or-later
// Replace an xattr target between the host operation and the guest notification.
#include <poll.h>
#include <sys/xattr.h>
#include <string>

#include "syscalls.h"

static int reuse = -1;
static const char* replacement;

extern "C" int __real_fsetxattr(int, const char*, const void*, size_t, int);
extern "C" int __wrap_fsetxattr(int fd, const char* key, const void* value, size_t size, int flags) {
  int rc = __real_fsetxattr(fd, key, value, size, flags);
  if (!rc && reuse >= 0) expect("reuse descriptor", dup2(reuse, fd), fd);
  return rc;
}

extern "C" int __real_removexattr(const char*, const char*);
extern "C" int __wrap_removexattr(const char* path, const char* key) {
  int rc = __real_removexattr(path, key);
  if (!rc && replacement) expect("replace path", rename(replacement, path), 0);
  return rc;
}

int main() {
  start("attributeeventtest");
  darwin::g_ios_documents = true;
  trap::init_ino_cache();
  fsevents::init();
  int error = 0;
  int8_t mask[fsevents::kTypes]{};
  mask[fsevents::kXattrModified] = mask[fsevents::kXattrRemoved] = 1;
  int watcher = fsevents::clone(mask, sizeof mask, 8, &error);
  if (watcher < 0) return 1;
  auto pending = [&] {
    pollfd p{watcher, POLLIN, 0};
    return poll(&p, 1, 0);
  };
  std::string base = path::root();
  for (auto part : {"/private", "/var", "/mobile", "/Library", "/CloudStorage"}) {
    base += part;
    if (mkdir(base.c_str(), 0700)) return 1;
  }
  std::string a = base + "/a", b = base + "/b";
  int fd = open(a.c_str(), O_CREAT | O_RDWR, 0600);
  int other = open(b.c_str(), O_CREAT | O_RDWR, 0600);
  if (fd < 0 || other < 0) return 1;
  const uint64_t buf = guest_pages(4096);
  const auto name = put_text(buf, "/private/var/mobile/Library/CloudStorage/a");
  const auto key = put_text(buf + 256, "com.example.mark");
  const auto value = put_text(buf + 512, "v");
  expect("invalid descriptor", call(B_fsetxattr, -1, key, value, 1).err, darwin::EBADF_);
  expect("failed update is silent", pending(), 0);
  reuse = other;
  expect("set through fd", call(B_fsetxattr, fd, key, value, 1).err, 0);
  reuse = -1;
  expect("no false update after dup2", pending(), 0);
  replacement = b.c_str();
  expect("remove by path", call(B_removexattr, name, key).err, 0);
  replacement = nullptr;
  expect("no false removal after rename", pending(), 0);
  expect("set on replacement", call(B_setxattr, name, key, value, 1).err, 0);
  expect("actual update delivered", pending(), 1);
  close(other);
  close(fd);
  close(watcher);
  return finish();
}
