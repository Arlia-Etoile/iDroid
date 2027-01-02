// SPDX-License-Identifier: GPL-3.0-or-later
//
// The keyboards of a capture session count as one (app/jni/keygrab.c): a key is down in the
// guest from its first press on any of them until none holds it. Pipes stand in for evdev nodes.
#define _GNU_SOURCE  // pipe2
#include <errno.h>
#include <linux/input.h>
#include <stdarg.h>
#include <string.h>
#include <sys/ioctl.h>

#define MOCK_FD 9999

static struct {
  struct input_id id;
  unsigned char ev[(EV_CNT + 7) / 8];
  unsigned char keys[(KEY_CNT + 7) / 8];
  unsigned char rel[(REL_CNT + 7) / 8];
  unsigned char abs[(ABS_CNT + 7) / 8];
  int fail_rel;
  int fail_abs;
} mock_dev;

static int mock_ioctl(int fd, unsigned long req, ...) {
  va_list ap;
  va_start(ap, req);
  if (fd != MOCK_FD) {
    if (req == (unsigned long)EVIOCGRAB) {
      int grab = va_arg(ap, int);
      va_end(ap);
      return (ioctl)(fd, req, grab);
    }
    void *arg = va_arg(ap, void *);
    va_end(ap);
    return (ioctl)(fd, req, arg);
  }
  void *arg = va_arg(ap, void *);
  va_end(ap);
  if (req == (unsigned long)EVIOCGID) {
    memcpy(arg, &mock_dev.id, sizeof mock_dev.id);
    return 0;
  }
  if (req == (unsigned long)EVIOCGBIT(0, sizeof mock_dev.ev)) {
    memcpy(arg, mock_dev.ev, sizeof mock_dev.ev);
    return (int)sizeof mock_dev.ev;
  }
  if (req == (unsigned long)EVIOCGBIT(EV_KEY, sizeof mock_dev.keys)) {
    memcpy(arg, mock_dev.keys, sizeof mock_dev.keys);
    return (int)sizeof mock_dev.keys;
  }
  if (req == (unsigned long)EVIOCGBIT(EV_REL, sizeof mock_dev.rel)) {
    if (mock_dev.fail_rel) {
      errno = EIO;
      return -1;
    }
    memcpy(arg, mock_dev.rel, sizeof mock_dev.rel);
    return (int)sizeof mock_dev.rel;
  }
  if (req == (unsigned long)EVIOCGBIT(EV_ABS, sizeof mock_dev.abs)) {
    if (mock_dev.fail_abs) {
      errno = EIO;
      return -1;
    }
    memcpy(arg, mock_dev.abs, sizeof mock_dev.abs);
    return (int)sizeof mock_dev.abs;
  }
  errno = ENOTTY;
  return -1;
}

#define ioctl mock_ioctl
#define main keygrab_main
#include "../../app/jni/keygrab.c"
#undef main
#undef ioctl
#include <assert.h>

static int out;  // what the helper prints

static int plug(int slot) {
  int p[2];
  assert(pipe2(p, O_NONBLOCK | O_CLOEXEC) == 0);
  devices[slot] = (struct device){.fd = p[0], .grabbed = 1, .tag = 7, .since = 1};
  return p[1];
}

static void send_event(int slot, int to, unsigned short type, int code, int value) {
  struct input_event e = {.type = type, .code = (unsigned short)code, .value = value};
  e.input_event_sec = 1;
  assert(write(to, &e, sizeof e) == sizeof e);
  readable(&devices[slot]);
}

static void key(int slot, int to, int code, int value) {
  send_event(slot, to, EV_KEY, code, value);
}

static void set_bit(unsigned char *bits, int code) {
  bits[code / 8] |= (unsigned char)(1u << (code % 8));
}

static void mock_alpha_keyboard(unsigned short bustype) {
  memset(&mock_dev, 0, sizeof mock_dev);
  mock_dev.id.bustype = bustype;
  set_bit(mock_dev.ev, EV_KEY);
  set_bit(mock_dev.keys, KEY_A);
  set_bit(mock_dev.keys, KEY_Z);
  set_bit(mock_dev.keys, KEY_SPACE);
  set_bit(mock_dev.keys, KEY_ENTER);
}

static int is_allowed_abs(int code) {
  return code == ABS_VOLUME || code == ABS_MISC || code == ABS_HAT0X || code == ABS_HAT0Y;
}

static void test_axis_filters(void) {
  unsigned char abs[BITS(ABS_CNT)] = {0};
  assert(keyboard_abs(abs));
  set_bit(abs, ABS_VOLUME);
  assert(keyboard_abs(abs));
  set_bit(abs, ABS_MISC);
  set_bit(abs, ABS_HAT0X);
  set_bit(abs, ABS_HAT0Y);
  assert(keyboard_abs(abs));
  for (int code = 0; code < ABS_CNT; ++code) {
    if (is_allowed_abs(code)) continue;
    unsigned char only[BITS(ABS_CNT)] = {0}, with_kbd[BITS(ABS_CNT)] = {0};
    set_bit(only, code);
    set_bit(with_kbd, ABS_VOLUME);
    set_bit(with_kbd, ABS_MISC);
    set_bit(with_kbd, ABS_HAT0X);
    set_bit(with_kbd, ABS_HAT0Y);
    set_bit(with_kbd, code);
    assert(!keyboard_abs(only));
    assert(!keyboard_abs(with_kbd));
  }

  unsigned char rel[BITS(REL_CNT)] = {0};
  assert(keyboard_rel(rel));
  set_bit(rel, REL_HWHEEL);
  assert(keyboard_rel(rel));
  memset(rel, 0, sizeof rel);
  set_bit(rel, REL_HWHEEL_HI_RES);
  assert(keyboard_rel(rel));
  set_bit(rel, REL_HWHEEL);
  assert(keyboard_rel(rel));
  for (int code = 0; code < REL_CNT; ++code) {
    if (code == REL_HWHEEL || code == REL_HWHEEL_HI_RES) continue;
    unsigned char only[BITS(REL_CNT)] = {0}, with_pan[BITS(REL_CNT)] = {0};
    set_bit(only, code);
    set_bit(with_pan, REL_HWHEEL);
    set_bit(with_pan, REL_HWHEEL_HI_RES);
    set_bit(with_pan, code);
    assert(!keyboard_rel(only));
    assert(!keyboard_rel(with_pan));
  }

  // End-to-end is_keyboard() / has_keys() checks across representative evdev nodes.
  mock_alpha_keyboard(BUS_USB);
  assert(is_keyboard(MOCK_FD));

  // BLE HOGP keyboard with merged Consumer Control (ABS_VOLUME only).
  mock_alpha_keyboard(BUS_BLUETOOTH);
  set_bit(mock_dev.ev, EV_ABS);
  set_bit(mock_dev.abs, ABS_VOLUME);
  assert(is_keyboard(MOCK_FD));

  // Reported PMO P75 BT2 Keyboard bitmap (issue #6467 comment 8297814143):
  // EV_KEY (alpha + BTN_MISC), EV_REL (REL_HWHEEL | REL_HWHEEL_HI_RES),
  // EV_ABS (ABS_HAT0X | ABS_HAT0Y | ABS_VOLUME | ABS_MISC).
  mock_alpha_keyboard(BUS_BLUETOOTH);
  set_bit(mock_dev.keys, BTN_MISC);
  set_bit(mock_dev.ev, EV_REL);
  set_bit(mock_dev.rel, REL_HWHEEL);
  set_bit(mock_dev.rel, REL_HWHEEL_HI_RES);
  set_bit(mock_dev.ev, EV_ABS);
  set_bit(mock_dev.abs, ABS_HAT0X);
  set_bit(mock_dev.abs, ABS_HAT0Y);
  set_bit(mock_dev.abs, ABS_VOLUME);
  set_bit(mock_dev.abs, ABS_MISC);
  assert(is_keyboard(MOCK_FD));

  // Failed EVIOCGBIT(EV_ABS / EV_REL) must fail closed.
  mock_dev.fail_abs = 1;
  assert(!is_keyboard(MOCK_FD));
  mock_dev.fail_abs = 0;
  mock_dev.fail_rel = 1;
  assert(!is_keyboard(MOCK_FD));
  mock_dev.fail_rel = 0;

  // Separate PMO P75 BT2 Mouse node must stay rejected.
  memset(&mock_dev, 0, sizeof mock_dev);
  mock_dev.id.bustype = BUS_BLUETOOTH;
  set_bit(mock_dev.ev, EV_KEY);
  set_bit(mock_dev.keys, BTN_MOUSE);
  set_bit(mock_dev.keys, BTN_RIGHT);
  set_bit(mock_dev.ev, EV_REL);
  set_bit(mock_dev.rel, REL_X);
  set_bit(mock_dev.rel, REL_Y);
  set_bit(mock_dev.rel, REL_WHEEL);
  set_bit(mock_dev.rel, REL_HWHEEL);
  set_bit(mock_dev.rel, REL_WHEEL_HI_RES);
  set_bit(mock_dev.rel, REL_HWHEEL_HI_RES);
  assert(!is_keyboard(MOCK_FD));

  // Combined keyboard + mouse (REL_X / REL_Y or BTN_MOUSE) must stay rejected.
  mock_alpha_keyboard(BUS_BLUETOOTH);
  set_bit(mock_dev.ev, EV_REL);
  set_bit(mock_dev.rel, REL_X);
  set_bit(mock_dev.rel, REL_Y);
  assert(!is_keyboard(MOCK_FD));

  mock_alpha_keyboard(BUS_BLUETOOTH);
  set_bit(mock_dev.keys, BTN_MOUSE);
  assert(!is_keyboard(MOCK_FD));

  // Combined keyboard + touchpad / touchscreen / stylus must stay rejected.
  mock_alpha_keyboard(BUS_BLUETOOTH);
  set_bit(mock_dev.ev, EV_ABS);
  set_bit(mock_dev.abs, ABS_VOLUME);
  set_bit(mock_dev.abs, ABS_MT_POSITION_X);
  assert(!is_keyboard(MOCK_FD));

  mock_alpha_keyboard(BUS_BLUETOOTH);
  set_bit(mock_dev.ev, EV_ABS);
  set_bit(mock_dev.abs, ABS_X);
  set_bit(mock_dev.abs, ABS_Y);
  assert(!is_keyboard(MOCK_FD));

  mock_alpha_keyboard(BUS_BLUETOOTH);
  set_bit(mock_dev.keys, BTN_TOUCH);
  assert(!is_keyboard(MOCK_FD));

  // Genuine game controllers must stay rejected even with hat axes or keyboard keys:
  // 1) Standard gamepad with analog sticks, triggers, hat, and BTN_GAMEPAD (no alpha keys).
  memset(&mock_dev, 0, sizeof mock_dev);
  mock_dev.id.bustype = BUS_BLUETOOTH;
  set_bit(mock_dev.ev, EV_KEY);
  set_bit(mock_dev.keys, BTN_GAMEPAD);
  set_bit(mock_dev.keys, BTN_EAST);
  set_bit(mock_dev.ev, EV_ABS);
  set_bit(mock_dev.abs, ABS_X);
  set_bit(mock_dev.abs, ABS_Y);
  set_bit(mock_dev.abs, ABS_RX);
  set_bit(mock_dev.abs, ABS_RY);
  set_bit(mock_dev.abs, ABS_HAT0X);
  set_bit(mock_dev.abs, ABS_HAT0Y);
  assert(!is_keyboard(MOCK_FD));

  // 2) Digital-only controller with ABS_HAT0X/Y + BTN_GAMEPAD and keyboard keys.
  mock_alpha_keyboard(BUS_BLUETOOTH);
  set_bit(mock_dev.keys, BTN_GAMEPAD);
  set_bit(mock_dev.ev, EV_ABS);
  set_bit(mock_dev.abs, ABS_HAT0X);
  set_bit(mock_dev.abs, ABS_HAT0Y);
  assert(!is_keyboard(MOCK_FD));

  // 3) Joystick / D-pad controller with BTN_JOYSTICK or BTN_DPAD_UP and keyboard keys.
  mock_alpha_keyboard(BUS_BLUETOOTH);
  set_bit(mock_dev.keys, BTN_JOYSTICK);
  set_bit(mock_dev.ev, EV_ABS);
  set_bit(mock_dev.abs, ABS_HAT0X);
  assert(!is_keyboard(MOCK_FD));

  mock_alpha_keyboard(BUS_BLUETOOTH);
  set_bit(mock_dev.keys, BTN_DPAD_UP);
  set_bit(mock_dev.ev, EV_ABS);
  set_bit(mock_dev.abs, ABS_HAT0X);
  assert(!is_keyboard(MOCK_FD));

  // 4) Analog trigger / stick controller with keyboard keys (e.g. chatpad combo).
  mock_alpha_keyboard(BUS_BLUETOOTH);
  set_bit(mock_dev.ev, EV_ABS);
  set_bit(mock_dev.abs, ABS_HAT0X);
  set_bit(mock_dev.abs, ABS_RZ);
  assert(!is_keyboard(MOCK_FD));

  // Consumer-control-only node (ABS_VOLUME without alphabetic keys) must stay rejected.
  memset(&mock_dev, 0, sizeof mock_dev);
  mock_dev.id.bustype = BUS_BLUETOOTH;
  set_bit(mock_dev.ev, EV_KEY);
  set_bit(mock_dev.ev, EV_ABS);
  set_bit(mock_dev.keys, KEY_VOLUMEUP);
  set_bit(mock_dev.keys, KEY_VOLUMEDOWN);
  set_bit(mock_dev.abs, ABS_VOLUME);
  assert(!is_keyboard(MOCK_FD));
}

static void expect(const char *want) {
  char got[256];
  fflush(stdout);
  ssize_t n = read(out, got, sizeof got - 1);
  got[n > 0 ? n : 0] = 0;
  if (strcmp(got, want) == 0) return;
  fprintf(stderr, "keygrabtest: got \"%s\", want \"%s\"\n", got, want);
  exit(1);
}

int main(void) {
  assert(keyboard_bus((struct input_id){.bustype = BUS_USB}));
  assert(keyboard_bus((struct input_id){.bustype = BUS_BLUETOOTH}));
  assert(keyboard_bus((struct input_id){.bustype = BUS_VIRTUAL, .vendor = 0x15d9, .product = 0x00a3}));
  assert(!keyboard_bus((struct input_id){.bustype = BUS_VIRTUAL, .vendor = 0x15d9, .product = 0x00a4}));
  assert(!keyboard_bus((struct input_id){.bustype = BUS_VIRTUAL, .vendor = 0x0001, .product = 0x00a3}));
  assert(!keyboard_bus((struct input_id){.bustype = BUS_VIRTUAL}));
  test_axis_filters();

  int p[2];
  assert(pipe2(p, O_NONBLOCK) == 0 && dup2(p[1], 1) == 1);
  out = p[0];
  assert(!has_keys(out));  // non-evdev fd fails closed
  for (int i = 0; i < MAX_DEVICES; ++i) devices[i].fd = -1;
  int a = plug(0), b = plug(1);

  send_event(0, a, EV_ABS, ABS_VOLUME, 1);
  send_event(0, a, EV_REL, REL_HWHEEL, 1);
  expect("");  // consumer axis events on a grabbed keyboard are ignored

  key(0, a, KEY_LEFTCTRL, 1);
  expect("k 7 29 1\n");
  key(1, b, KEY_LEFTCTRL, 1);
  key(0, a, KEY_LEFTCTRL, 0);
  expect("");  // still held on the other
  key(1, b, KEY_C, 1);
  expect("k 7 46 1\n");
  key(0, a, KEY_LEFTCTRL, 1);
  drop(&devices[1]);  // unplugged: only what it alone held is up
  expect("k 7 46 0\n");
  key(0, a, KEY_LEFTCTRL, 0);
  expect("k 7 29 0\n");

  b = plug(1);
  key(0, a, KEY_LEFTSHIFT, 1);
  key(1, b, KEY_LEFTSHIFT, 1);
  expect("k 7 42 1\n");
  session = 0;  // the session ends: one release, whatever the number of keyboards
  apply_grabs();
  expect("k 7 42 0\nn 0\n");
  fprintf(stderr, "keygrabtest: ok\n");
  return 0;
}
