/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "mozilla/Hal.h"
#include "prtime.h"

using namespace mozilla::hal;

// The sensors belong to the program that embeds the engine: it is told which
// of them pages want, and hands their readings in.
static void (*sWant)(int aSensor, int aOn) = nullptr;
static uint32_t sOn = 0;

namespace mozilla {
namespace hal_impl {

void
EnableSensorNotifications(SensorType aSensor) {
  sOn |= 1u << aSensor;
  if (sWant) {
    sWant(aSensor, 1);
  }
}

void
DisableSensorNotifications(SensorType aSensor) {
  sOn &= ~(1u << aSensor);
  if (sWant) {
    sWant(aSensor, 0);
  }
}

}
}

// aWant is called on the main thread whenever a sensor (SensorType) gets its
// first listener or loses its last one, and at once for those wanted already.
extern "C" MOZ_EXPORT void
JihadSensorsWanted(void (*aWant)(int aSensor, int aOn))
{
  sWant = aWant;
  for (int i = 0; sWant && i < NUM_SENSOR_TYPE; i++) {
    if (sOn & (1u << i)) {
      sWant(i, 1);
    }
  }
}

// One reading, on the main thread; no values: the device has no such sensor.
extern "C" MOZ_EXPORT void
JihadSensorReading(int aSensor, const float* aValues, int aCount)
{
  if (aSensor < 0 || aSensor >= NUM_SENSOR_TYPE || !(sOn & (1u << aSensor))) {
    return;
  }
  SensorData data;
  data.sensor() = static_cast<SensorType>(aSensor);
  data.timestamp() = PR_Now();
  data.accuracy() = SENSOR_ACCURACY_HIGH;
  data.values().AppendElements(aValues, aCount);
  NotifySensorChange(data);
}
