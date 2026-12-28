# SPDX-License-Identifier: GPL-3.0-or-later
"""Which way DisplayOut has the library present, and that no way holds the render thread for the GPU."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]

# What display_out.hpp takes from the NDK and the library: a reader that gives no image.
ANDROID = r'''
#pragma once
#include <cstdint>
#include <cstddef>
struct AHardwareBuffer; struct ANativeWindow; struct AImage; struct AImageReader;
struct AHardwareBuffer_Desc { uint32_t width, height, layers, format; uint64_t usage; uint32_t stride, rfu0; uint64_t rfu1; };
enum : uint64_t {
  AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN = 3, AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE = 1 << 8,
  AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER = 1 << 9, AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY = 1 << 11,
};
enum { ADATASPACE_SRGB, AIMAGE_FORMAT_RGBA_8888 };
enum media_status_t { AMEDIA_OK };
struct AImageReader_ImageListener { void* context; void (*onImageAvailable)(void*, AImageReader*); };
struct AImageReader_BufferRemovedListener { void* context; void (*onBufferRemoved)(void*, AImageReader*, AHardwareBuffer*); };
inline void AHardwareBuffer_acquire(AHardwareBuffer*) {}
inline void AHardwareBuffer_release(AHardwareBuffer*) {}
inline void AHardwareBuffer_describe(const AHardwareBuffer*, AHardwareBuffer_Desc*) {}
inline int AHardwareBuffer_sendHandleToUnixSocket(const AHardwareBuffer*, int) { return 0; }
inline int ANativeWindow_setBuffersDataSpace(ANativeWindow*, int) { return 0; }
inline media_status_t AImageReader_newWithUsage(int, int, int, uint64_t, int, AImageReader** r) {
  *r = reinterpret_cast<AImageReader*>(8); return AMEDIA_OK;
}
inline media_status_t AImageReader_getWindow(AImageReader*, ANativeWindow** w) {
  *w = reinterpret_cast<ANativeWindow*>(8); return AMEDIA_OK;
}
inline media_status_t AImageReader_setImageListener(AImageReader*, AImageReader_ImageListener*) { return AMEDIA_OK; }
inline media_status_t AImageReader_setBufferRemovedListener(AImageReader*, AImageReader_BufferRemovedListener*) { return AMEDIA_OK; }
inline media_status_t AImageReader_acquireNextImageAsync(AImageReader*, AImage** i, int*) { *i = nullptr; return AMEDIA_OK; }
inline void AImageReader_delete(AImageReader*) {}
inline void AImage_deleteAsync(AImage*, int) {}
inline media_status_t AImage_getTimestamp(const AImage*, int64_t*) { return AMEDIA_OK; }
inline media_status_t AImage_getHardwareBuffer(const AImage*, AHardwareBuffer**) { return AMEDIA_OK; }
typedef void (*RvgAndroidAhbReleaseFn)(void*, int32_t, bool);
struct RvgAndroidAhbSink {
  uint32_t struct_size; void* ctx; uint32_t width, height; uint64_t usage; uint32_t max_images;
  void (*present)(void*, const void*, void*, int32_t, int64_t, RvgAndroidAhbReleaseFn, void*);
  void (*retire_ring)(void*, const void*);
};
inline bool rvg_android_replace_native_window(void*) { return false; }
'''
HEADERS = ('android/data_space.h', 'android/hardware_buffer.h', 'android/native_window.h',
           'media/NdkImageReader.h', 'reims_vgpu.h')

# Prints "reader", "ring" (its present came back before the frame's fence) or "ring held".
MAIN = r'''
#include "display_out.hpp"
#include <cstdio>
static void say(const char*, ...) {}
static void released(void*, int32_t fence, bool) { if (fence >= 0) close(fence); }
int main() {
  signal(SIGPIPE, SIG_IGN);
  auto* out = new DisplayOut(say);
  if (!out->start(64, 64, "exit 1 #")) return 2;
  const RvgAndroidAhbSink sink = out->ahb_sink();
  if (!sink.present) { puts("reader"); fflush(stdout); _exit(0); }
  int fence[2];
  if (pipe(fence) != 0) return 2;
  std::atomic<bool> signalled{false};
  std::thread gpu([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    signalled = true;
    (void)!write(fence[1], "", 1);  // the reading end may be closed by now
  });
  sink.present(sink.ctx, &fence, reinterpret_cast<void*>(8), fence[0], 1, released, nullptr);
  puts(signalled ? "ring held" : "ring");
  fflush(stdout);
  gpu.join();
  _exit(0);
}
'''


@unittest.skipUnless(sys.platform.startswith('linux'), 'gpu-host is a Linux program')
class PresentPath(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.dir = tempfile.TemporaryDirectory()
        base = Path(cls.dir.name)
        for name in HEADERS:
            (base / name).parent.mkdir(exist_ok=True)
            (base / name).write_text('#pragma once\n#include "ndk.h"\n')
        (base / 'ndk.h').write_text(ANDROID)
        (base / 'main.cpp').write_text('#include <csignal>\n' + MAIN)
        cls.program = base / 'present-path'
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-O1', '-pthread', '-I', base,
                        '-I', ROOT / 'gpu/host', '-I', ROOT / 'kernel', base / 'main.cpp', '-o', cls.program,
                        '-ldl'], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.dir.cleanup()

    def way(self, driver=None, asked=None):
        env = {k: v for k, v in os.environ.items() if not k.startswith('IDROID_')}
        if driver:
            env['IDROID_VULKAN_DRIVER_NAME'] = driver
        if asked is not None:
            env['IDROID_PRESENT_RING'] = asked
        return subprocess.run([self.program], env=env, check=True, timeout=20, stdout=subprocess.PIPE,
                              text=True).stdout.strip()

    def test_panvk_keeps_the_image_reader(self):
        self.assertEqual(self.way('libvulkan_panfrost.so'), 'reader')

    def test_other_drivers_present_the_ring(self):
        self.assertEqual(self.way(), 'ring')
        self.assertEqual(self.way('libvulkan_freedreno.so'), 'ring')

    def test_either_way_can_be_asked_for(self):
        self.assertEqual(self.way(asked='0'), 'reader')
        self.assertEqual(self.way('libvulkan_panfrost.so', ''), 'reader')
        # The wait that keeps PanVK off the ring.
        self.assertEqual(self.way('libvulkan_panfrost.so', '1'), 'ring held')


if __name__ == '__main__':
    unittest.main()
