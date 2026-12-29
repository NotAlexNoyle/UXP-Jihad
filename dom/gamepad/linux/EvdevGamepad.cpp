/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/*
 * EvdevGamepad: a Linux backend for the GamepadService that asks nothing but
 * the kernel. The files /dev/input/event* say what each device has (buttons and
 * axes by their names, not by their place in a row), inotify tells of a
 * controller that comes, and a read that fails of one that goes. It needs no
 * libudev, which webOS has in another version, and no event loop of a toolkit,
 * which a browser without windows does not run (LinuxGamepad.cpp needs both).
 *
 * The thread exists only while a page listens for controllers, and sleeps
 * until one of them is touched.
 */

#include <algorithm>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "mozilla/dom/Gamepad.h"
#include "mozilla/dom/GamepadMonitoring.h"
#include "mozilla/dom/GamepadPlatformService.h"
#include "mozilla/UniquePtr.h"
#include "nsTArray.h"
#include "prthread.h"

namespace {

using namespace mozilla;
using namespace mozilla::dom;

#define BITS_LONG (8 * sizeof(long))
#define LONGS_FOR(n) (((n) + BITS_LONG) / BITS_LONG)

bool
Has(const unsigned long* aBits, int aBit)
{
  return (aBits[aBit / BITS_LONG] >> (aBit % BITS_LONG)) & 1;
}

// Codes that newer headers name and older ones do not.
const int kDpadUp = 0x220;
const int kDpadDown = 0x221;
const int kDpadLeft = 0x222;
const int kDpadRight = 0x223;

// Smaller moves of a stick are its trembling.
const double kStill = 1.0 / 256;

// The standard layout: https://w3c.github.io/gamepad/#remapping
enum { kLeftTrigger = 6, kRightTrigger = 7, kUp = 12, kDown, kLeft, kRight,
       kStandardButtons = 17, kStandardAxes = 4 };

struct Axis {
  int code;         // ABS_*
  int min, max;
  int8_t axis;      // the page's axis, or -1
  int8_t button;    // the page's button, or -1; of a hat the lower one
  bool hat;         // two buttons, one for each way
  double sent;
  int flat;         // a stick's rest: so far from its middle it still stands
};

struct Button {
  int code;         // BTN_*
  int8_t button;
};

const size_t kNode = 32;
const uint32_t kButtons = 64;

struct Pad {
  int fd;
  char node[kNode]; // "event7"
  uint32_t index;
  bool woken;       // the person has touched it
  nsTArray<Axis> axes;
  nsTArray<Button> buttons;
  double value[kButtons];
  bool torn;        // the kernel lost some: nothing is believed up to the end of its report
};

class EvdevGamepads {
public:
  explicit EvdevGamepads(const RefPtr<GamepadPlatformService>& aService)
    : mService(aService), mThread(nullptr), mWatch(-1)
  {
    mStop[0] = mStop[1] = -1;
    // (another folder: the tests on a computer, where no controller is)
    const char* dir = getenv("JIHAD_INPUT_DIR");
    mDir = dir && *dir ? dir : "/dev/input";
  }

  bool Start();
  void Stop();

private:
  static void ThreadMain(void* aSelf) {
    static_cast<EvdevGamepads*>(aSelf)->Run();
  }
  void Run();
  void Look();
  void Open(const char* aNode);
  void Close(size_t aAt);
  bool Read(Pad& aPad);
  void Now(Pad& aPad, bool aTell);
  void Press(Pad& aPad, int aButton, double aValue, bool aTell);
  void Move(Pad& aPad, Axis& aAxis, int aValue, bool aTell);
  static bool Pulls(const Pad& aPad, const Axis& aAxis, int aValue);
  void Wake(Pad& aPad);

  RefPtr<GamepadPlatformService> mService;
  PRThread* mThread;
  const char* mDir;
  int mWatch;
  int mStop[2];
  nsTArray<UniquePtr<Pad>> mPads;
};

EvdevGamepads* gGamepads = nullptr;

bool
EvdevGamepads::Start()
{
  if (pipe(mStop)) {
    return false;
  }
  fcntl(mStop[0], F_SETFD, FD_CLOEXEC);
  fcntl(mStop[1], F_SETFD, FD_CLOEXEC);
  mThread = PR_CreateThread(PR_USER_THREAD, ThreadMain, this, PR_PRIORITY_NORMAL,
                            PR_GLOBAL_THREAD, PR_JOINABLE_THREAD, 64 * 1024);
  if (!mThread) {
    close(mStop[0]);
    close(mStop[1]);
    return false;
  }
  return true;
}

void
EvdevGamepads::Stop()
{
  close(mStop[1]);   // (the other end hangs up, which wakes the thread)
  PR_JoinThread(mThread);
  close(mStop[0]);
}

void
EvdevGamepads::Run()
{
  PR_SetCurrentThreadName("Gamepad");
  // Watched before it is looked through: one that comes between is seen twice,
  // and taken once.
  mWatch = inotify_init();
  if (mWatch >= 0) {
    fcntl(mWatch, F_SETFD, FD_CLOEXEC);
    fcntl(mWatch, F_SETFL, O_NONBLOCK);
    // (IN_ATTRIB: a node may come first and its permissions after it)
    inotify_add_watch(mWatch, mDir, IN_CREATE | IN_ATTRIB | IN_MOVED_TO);
  }
  Look();

  for (;;) {
    AutoTArray<struct pollfd, 8> fds;
    struct pollfd p = { mStop[0], POLLIN, 0 };
    fds.AppendElement(p);
    p.fd = mWatch;     // (poll passes over a negative one)
    fds.AppendElement(p);
    for (size_t i = 0; i < mPads.Length(); i++) {
      p.fd = mPads[i]->fd;
      fds.AppendElement(p);
    }
    if (poll(fds.Elements(), fds.Length(), -1) < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    if (fds[0].revents) {
      break;
    }
    bool gone = false;
    for (size_t i = fds.Length(); i-- > 2;) {
      if (fds[i].revents && !Read(*mPads[i - 2])) {
        Close(i - 2);
        gone = true;
      }
    }
    // (one that went may have left its name to another, which was passed over
    // as known when it came)
    if (fds[1].revents || gone) {
      alignas(struct inotify_event) char what[1024];
      while (read(mWatch, what, sizeof(what)) > 0) {
      }
      Look();
    }
  }

  while (!mPads.IsEmpty()) {
    close(mPads.LastElement()->fd);
    mPads.RemoveElementAt(mPads.Length() - 1);
  }
  if (mWatch >= 0) {
    close(mWatch);
  }
}

void
EvdevGamepads::Look()
{
  DIR* dir = opendir(mDir);
  if (!dir) {
    return;
  }
  while (struct dirent* e = readdir(dir)) {
    if (strncmp(e->d_name, "event", 5) || strlen(e->d_name) >= kNode) {
      continue;
    }
    bool known = false;
    for (size_t i = 0; i < mPads.Length() && !known; i++) {
      known = !strcmp(mPads[i]->node, e->d_name);
    }
    if (!known) {
      Open(e->d_name);
    }
  }
  closedir(dir);
}

void
EvdevGamepads::Open(const char* aNode)
{
  char path[256];
  snprintf(path, sizeof(path), "%s/%s", mDir, aNode);
  int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) {
    return;
  }

  unsigned long keys[LONGS_FOR(KEY_MAX)], abs[LONGS_FOR(ABS_MAX)];
  memset(keys, 0, sizeof(keys));
  memset(abs, 0, sizeof(abs));
  // A controller has the buttons of a joystick or of a gamepad and at least one
  // stick or cross. A touch screen, a keyboard, a pen or a mouse has not.
  if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) < 0 ||
      ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs)), abs) < 0 ||
      !(Has(keys, BTN_A) || Has(keys, BTN_TRIGGER) || Has(keys, BTN_1)) ||
      !((Has(abs, ABS_X) && Has(abs, ABS_Y)) || Has(abs, ABS_HAT0X) ||
        Has(keys, kDpadUp)) ||
      Has(keys, BTN_TOUCH) || Has(keys, BTN_TOOL_PEN)) {
    close(fd);
    return;
  }

  auto pad = MakeUnique<Pad>();
  pad->fd = fd;
  pad->woken = false;
  pad->torn = false;
  snprintf(pad->node, sizeof(pad->node), "%s", aNode);
  std::fill(pad->value, pad->value + kButtons, 0.0);

  struct input_id id;
  memset(&id, 0, sizeof(id));
  ioctl(fd, EVIOCGID, &id);
  char name[128] = "";
  if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) < 0 || !name[0]) {
    strcpy(name, "unknown");
  }
  name[sizeof(name) - 1] = 0;
  char said[160];
  snprintf(said, sizeof(said), "%04x-%04x-%s", id.vendor, id.product, name);

  auto axis = [&](int aCode, int aAxis, int aButton, bool aHat) {
    struct input_absinfo info;
    memset(&info, 0, sizeof(info));
    if (!Has(abs, aCode) || ioctl(fd, EVIOCGABS(aCode), &info) < 0 ||
        info.maximum <= info.minimum) {
      return false;
    }
    // (a rest wider than half the way to an end is no rest)
    double most = (double(info.maximum) - info.minimum) / 4;
    Axis a = { aCode, info.minimum, info.maximum, int8_t(aAxis), int8_t(aButton),
               aHat, 0, info.flat <= 0 ? 0 : info.flat > most ? int(most) : info.flat };
    pad->axes.AppendElement(a);
    return true;
  };
  auto button = [&](int aCode, int aButton) {
    if (!Has(keys, aCode)) {
      return false;
    }
    Button b = { aCode, int8_t(aButton) };
    pad->buttons.AppendElement(b);
    return true;
  };

  // The names can be believed when all of a gamepad's are there and BTN_C is
  // not: the kernel's general driver only counts through the names in a row,
  // A, B, C, X, and what it calls X is the fourth button of that maker.
  uint32_t buttons, axes;
  bool standard = Has(keys, BTN_A) && Has(keys, BTN_B) && Has(keys, BTN_X) &&
                  Has(keys, BTN_Y) && Has(keys, BTN_TL) && Has(keys, BTN_TR) &&
                  Has(keys, BTN_SELECT) && Has(keys, BTN_START) &&
                  !Has(keys, BTN_C) && !Has(keys, BTN_Z) &&
                  Has(abs, ABS_X) && Has(abs, ABS_Y) &&
                  Has(abs, ABS_RX) && Has(abs, ABS_RY);
  // Sony's DualShock 4 (and the DualSense after it, whose report begins alike)
  // without a driver of its own, the one controller known to work with the
  // TouchPad over Bluetooth: its buttons in the order of its report, square
  // first, the right stick on Z and RZ and the triggers on RX and RY.
  bool sony = id.vendor == 0x054c &&
              (id.product == 0x05c4 || id.product == 0x09cc ||
               id.product == 0x0ba0 || id.product == 0x0ce6) &&
              Has(keys, BTN_C) && Has(keys, BTN_A + 12) && Has(abs, ABS_X) &&
              Has(abs, ABS_Y) && Has(abs, ABS_Z) && Has(abs, ABS_RZ) &&
              Has(abs, ABS_RX) && Has(abs, ABS_RY) && Has(abs, ABS_HAT0X) &&
              Has(abs, ABS_HAT0Y);
  if (sony) {
    // (the seventh and eighth say again that a trigger is pulled)
    static const int8_t kPlace[] = { 2, 0, 1, 3, 4, 5, -1, -1, 8, 9, 10, 11, 16 };
    for (size_t i = 0; i < sizeof(kPlace); i++) {
      if (kPlace[i] >= 0) {
        button(BTN_A + int(i), kPlace[i]);
      }
    }
    axis(ABS_X, 0, -1, false);
    axis(ABS_Y, 1, -1, false);
    axis(ABS_Z, 2, -1, false);
    axis(ABS_RZ, 3, -1, false);
    axis(ABS_RX, -1, kLeftTrigger, false);
    axis(ABS_RY, -1, kRightTrigger, false);
    axis(ABS_HAT0X, -1, kLeft, true);
    axis(ABS_HAT0Y, -1, kUp, true);
    buttons = kStandardButtons;
    axes = kStandardAxes;
    standard = true;
  } else if (standard) {
    // 0x133 is the upper button of a Sony or Nintendo controller, whose drivers
    // go by the place; the others' go by the letter, and their X is on the left.
    bool byPlace = id.vendor == 0x054c || id.vendor == 0x057e;
    button(BTN_A, 0);
    button(BTN_B, 1);
    button(BTN_X, byPlace ? 3 : 2);
    button(BTN_Y, byPlace ? 2 : 3);
    button(BTN_TL, 4);
    button(BTN_TR, 5);
    button(BTN_SELECT, 8);
    button(BTN_START, 9);
    button(BTN_THUMBL, 10);
    button(BTN_THUMBR, 11);
    button(BTN_MODE, 16);
    axis(ABS_X, 0, -1, false);
    axis(ABS_Y, 1, -1, false);
    axis(ABS_RX, 2, -1, false);
    axis(ABS_RY, 3, -1, false);
    if (!axis(ABS_Z, -1, kLeftTrigger, false)) {
      button(BTN_TL2, kLeftTrigger);
    }
    if (!axis(ABS_RZ, -1, kRightTrigger, false)) {
      button(BTN_TR2, kRightTrigger);
    }
    if (!axis(ABS_HAT0X, -1, kLeft, true)) {
      button(kDpadLeft, kLeft);
      button(kDpadRight, kRight);
    }
    if (!axis(ABS_HAT0Y, -1, kUp, true)) {
      button(kDpadUp, kUp);
      button(kDpadDown, kDown);
    }
    buttons = kStandardButtons;
    axes = kStandardAxes;
  } else {
    // As the kernel's joystick interface counts them, which is what pages that
    // know a controller by its name expect of a browser on Linux.
    buttons = axes = 0;
    for (int c = BTN_JOYSTICK; c < KEY_MAX && buttons < kButtons; c++) {
      buttons += button(c, buttons);
    }
    for (int c = BTN_MISC; c < BTN_JOYSTICK && buttons < kButtons; c++) {
      buttons += button(c, buttons);
    }
    for (int c = 0; c < ABS_MT_SLOT && axes < 32; c++) {
      axes += axis(c, axes, -1, false);
    }
  }

  pad->index = mService->AddGamepad(said, standard ? GamepadMappingType::Standard
                                                   : GamepadMappingType::_empty,
                                    buttons, axes);
  // (how it lies there is no news: a page learns of it when it is touched)
  Now(*pad, false);
  mPads.AppendElement(mozilla::Move(pad));
}

void
EvdevGamepads::Close(size_t aAt)
{
  close(mPads[aAt]->fd);
  mService->RemoveGamepad(mPads[aAt]->index);
  mPads.RemoveElementAt(aAt);
}

// What is held down and where the sticks stand, asked of the kernel.
void
EvdevGamepads::Now(Pad& aPad, bool aTell)
{
  unsigned long keys[LONGS_FOR(KEY_MAX)];
  memset(keys, 0, sizeof(keys));
  if (ioctl(aPad.fd, EVIOCGKEY(sizeof(keys)), keys) >= 0) {
    for (auto& b : aPad.buttons) {
      Press(aPad, b.button, Has(keys, b.code), aTell);
    }
  }
  for (auto& a : aPad.axes) {
    struct input_absinfo info;
    if (ioctl(aPad.fd, EVIOCGABS(a.code), &info) >= 0) {
      Move(aPad, a, info.value, aTell);
    }
  }
}

void
EvdevGamepads::Press(Pad& aPad, int aButton, double aValue, bool aTell)
{
  if (aPad.value[aButton] == aValue) {
    return;
  }
  bool was = aPad.value[aButton] >= 0.5;
  aPad.value[aButton] = aValue;
  if (!aTell) {
    return;
  }
  if (aPad.woken) {
    mService->NewButtonEvent(aPad.index, aButton, aValue >= 0.5, aValue);
  } else if (!was && aValue >= 0.5) {
    Wake(aPad);
  }
}

void
EvdevGamepads::Move(Pad& aPad, Axis& aAxis, int aValue, bool aTell)
{
  double at = (double(aValue) - aAxis.min) / (double(aAxis.max) - aAxis.min);
  at = std::min(1.0, std::max(0.0, at));
  if (aAxis.hat) {
    int way = at < 0.25 ? -1 : at > 0.75 ? 1 : 0;
    // (left and right, up and down stand side by side in the standard's row)
    Press(aPad, aAxis.button, way < 0, aTell);
    Press(aPad, aAxis.button + 1, way > 0, aTell);
    return;
  }
  if (aAxis.axis < 0) {        // a trigger
    // (pulled or let go is told however small the step that did it)
    bool crosses = (at >= 0.5) != (aAxis.sent >= 0.5);
    if (at != aAxis.sent &&
        (crosses || at == 0 || at == 1 || fabs(at - aAxis.sent) >= kStill)) {
      aAxis.sent = at;
      Press(aPad, aAxis.button, at, aTell);
    }
    return;
  }
  // A range of an even number of steps has no middle: the two next to it are it.
  // A stick's rest is as wide as the kernel says (which the kernel's joystick
  // interface, and so a browser on Linux, takes for nought too), and its way is
  // counted from the rest's edge. A stick that trembles is not a person's hand.
  double half = (double(aAxis.max) - aAxis.min) / 2;
  double off = double(aValue) - aAxis.min - half;
  at = fabs(off) <= std::max(double(aAxis.flat), 0.5)
         ? 0
         : std::min(1.0, (fabs(off) - aAxis.flat) / (half - aAxis.flat)) * (off < 0 ? -1 : 1);
  if (at == aAxis.sent || (at != 0 && fabs(at) != 1 && fabs(at - aAxis.sent) < kStill)) {
    return;
  }
  aAxis.sent = at;
  // (a page learns of a controller by its first button, not by a stick)
  if (aTell && aPad.woken) {
    mService->NewAxisMoveEvent(aPad.index, aAxis.axis, at);
  }
}

// Whether a trigger at aValue is pulled where it was not, or let go where it was.
bool
EvdevGamepads::Pulls(const Pad& aPad, const Axis& aAxis, int aValue)
{
  double at = (double(aValue) - aAxis.min) / (double(aAxis.max) - aAxis.min);
  return (at >= 0.5) != (aPad.value[aAxis.button] >= 0.5);
}

bool
EvdevGamepads::Read(Pad& aPad)
{
  struct input_event ev[32];
  // A stick speaks up to a thousand times a second: of what is there to read,
  // only the last place of each axis is told.
  int last[ABS_CNT];
  bool moved[ABS_CNT] = { false };
  bool alive = true;
  for (;;) {
    ssize_t n = read(aPad.fd, ev, sizeof(ev));
    if (n <= 0) {
      alive = n < 0 && (errno == EAGAIN || errno == EINTR);
      break;
    }
    for (size_t i = 0; i < size_t(n) / sizeof(ev[0]); i++) {
      if (ev[i].type == EV_SYN && ev[i].code == 3) {     // SYN_DROPPED
        // What follows, up to the end of its report, is a torn report; and what
        // was read before is older than what the kernel will say.
        aPad.torn = true;
        std::fill(moved, moved + ABS_CNT, false);
      } else if (aPad.torn) {
        if (ev[i].type == EV_SYN && ev[i].code == 0) {   // SYN_REPORT
          aPad.torn = false;
          Now(aPad, true);
        }
      } else if (ev[i].type == EV_KEY && ev[i].value != 2) {
        for (auto& b : aPad.buttons) {
          if (b.code == ev[i].code) {
            Press(aPad, b.button, ev[i].value != 0, true);
          }
        }
      } else if (ev[i].type == EV_ABS && ev[i].code < ABS_CNT) {
        // (a cross's press and release may both be here, and a trigger's: told one by one)
        bool told = false;
        for (auto& a : aPad.axes) {
          if (a.code == ev[i].code && (a.hat || (a.axis < 0 && Pulls(aPad, a, ev[i].value)))) {
            Move(aPad, a, ev[i].value, true);
            told = true;
          }
        }
        last[ev[i].code] = ev[i].value;
        moved[ev[i].code] = !told;
      }
    }
  }
  if (alive) {
    for (auto& a : aPad.axes) {
      if (moved[a.code]) {
        Move(aPad, a, last[a.code], true);
      }
    }
  }
  return alive;
}

// The first button a person presses: from here on the page is told, and first
// of all how the controller stands (a button that was held when it came, a
// trigger half pulled, a stick that leans).
void
EvdevGamepads::Wake(Pad& aPad)
{
  aPad.woken = true;
  for (uint32_t b = 0; b < kButtons; b++) {
    if (aPad.value[b] != 0) {
      mService->NewButtonEvent(aPad.index, b, aPad.value[b] >= 0.5, aPad.value[b]);
    }
  }
  for (auto& a : aPad.axes) {
    if (a.axis >= 0 && a.sent != 0) {
      mService->NewAxisMoveEvent(aPad.index, a.axis, a.sent);
    }
  }
}

} // namespace

namespace mozilla {
namespace dom {

void StartGamepadMonitoring()
{
  if (gGamepads) {
    return;
  }
  RefPtr<GamepadPlatformService> service =
    GamepadPlatformService::GetParentService();
  if (!service) {
    return;
  }
  gGamepads = new EvdevGamepads(service);
  if (!gGamepads->Start()) {
    delete gGamepads;
    gGamepads = nullptr;
  }
}

void StopGamepadMonitoring()
{
  if (!gGamepads) {
    return;
  }
  gGamepads->Stop();
  delete gGamepads;
  gGamepads = nullptr;
}

} // namespace dom
} // namespace mozilla
