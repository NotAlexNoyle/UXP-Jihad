/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "Hal.h"
#include "mozilla/Atomics.h"
#include "mozilla/dom/ScreenOrientation.h"
#include "nsIScreenManager.h"
#include "nsServiceManagerUtils.h"

namespace mozilla {
namespace hal_impl {

// JIHAD (T-841): quarters the picture is turned clockwise on the glass, as the
// embedder says; -1 until it does. The tablet's own way up is portrait. (The
// camera's thread asks as well.)
static Atomic<int> sTurned(-1);

void
EnableScreenConfigurationNotifications()
{
}

void
DisableScreenConfigurationNotifications()
{
}

void
GetCurrentScreenConfiguration(hal::ScreenConfiguration* aScreenConfiguration)
{
  nsresult rv;
  nsCOMPtr<nsIScreenManager> screenMgr =
    do_GetService("@mozilla.org/gfx/screenmanager;1", &rv);
  if (NS_FAILED(rv)) {
    NS_ERROR("Can't find nsIScreenManager!");
    return;
  }

  nsIntRect rect;
  int32_t colorDepth, pixelDepth;
  dom::ScreenOrientationInternal orientation;
  nsCOMPtr<nsIScreen> screen;

  screenMgr->GetPrimaryScreen(getter_AddRefs(screen));
  screen->GetRect(&rect.x, &rect.y, &rect.width, &rect.height);
  screen->GetColorDepth(&colorDepth);
  screen->GetPixelDepth(&pixelDepth);
  orientation = rect.width >= rect.height
                ? dom::eScreenOrientation_LandscapePrimary
                : dom::eScreenOrientation_PortraitPrimary;

  // How the tablet is held is no matter of the window's shape: over a raised
  // keyboard an upright one is wider than high.
  static const dom::ScreenOrientationInternal kTurned[] = {
    dom::eScreenOrientation_PortraitPrimary,
    dom::eScreenOrientation_LandscapePrimary,
    dom::eScreenOrientation_PortraitSecondary,
    dom::eScreenOrientation_LandscapeSecondary
  };
  if (sTurned >= 0) {
    orientation = kTurned[sTurned];
  }

  *aScreenConfiguration =
      hal::ScreenConfiguration(rect, orientation, sTurned > 0 ? sTurned * 90 : 0,
                               colorDepth, pixelDepth);
}

bool
LockScreenOrientation(const dom::ScreenOrientationInternal& aOrientation)
{
  return false;
}

void
UnlockScreenOrientation()
{
}

} // namespace hal_impl
} // namespace mozilla

extern "C" MOZ_EXPORT void
JihadScreenTurned(int aQuarters)
{
  using namespace mozilla;
  if (aQuarters < 0 || aQuarters > 3 || aQuarters == hal_impl::sTurned) {
    return;
  }
  hal_impl::sTurned = aQuarters;
  hal::ScreenConfiguration config;
  hal_impl::GetCurrentScreenConfiguration(&config);
  hal::NotifyScreenConfigurationChange(config);
}

// The same, asked by the camera (T-787): 0 where nobody has said anything.
extern "C" int
JihadScreenQuarters()
{
  const int turned = mozilla::hal_impl::sTurned;
  return turned < 0 ? 0 : turned;
}
