/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "JihadOmxCore.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "mozilla/Atomics.h"

namespace mozilla {
namespace jihadomx {

// The only core this module knows. webOS 3.0.5 and webOS CE 3.1.0 both have it.
static const char kCorePath[] = "/usr/lib/libOmxCore.so";

static pthread_mutex_t sCoreLock = PTHREAD_MUTEX_INITIALIZER;
static bool sCoreLoaded = false;
static Core sCore;

static Atomic<bool> sTokenHeld(false);

// mozilla::Atomic has no 64-bit type on a 32-bit target: a lock of its own.
static pthread_mutex_t sDeclineLock = PTHREAD_MUTEX_INITIALIZER;
static int64_t sDeclineUntilMs = 0;
// Under sDeclineLock too.
static uint32_t sOpenFailuresInARow = 0;
static const uint32_t kMaxFailedContainers = 32;
static const void* sFailedContainers[kMaxFailedContainers];
static uint32_t sFailedContainerCount = 0;

int64_t
NowMs()
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return int64_t(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

void
Log(const char* aFormat, ...)
{
  char line[512];
  va_list args;
  va_start(args, aFormat);
  vsnprintf(line, sizeof(line), aFormat, args);
  va_end(args);
  fprintf(stderr, "[jihad-omx] %s\n", line);
}

bool
TraceOn()
{
  static int sTrace = -1;
  if (sTrace < 0) {
    sTrace = getenv("JIHAD_OMX_TRACE") ? 1 : 0;
  }
  return sTrace == 1;
}

const Core*
LoadCore()
{
  pthread_mutex_lock(&sCoreLock);
  if (!sCoreLoaded) {
    const int64_t t0 = NowMs();
    // RTLD_GLOBAL as tools/device/omx-probe does: the core loads the
    // component's library by itself and that library may look for the core's
    // symbols. The handle is never closed.
    void* lib = dlopen(kCorePath, RTLD_NOW | RTLD_GLOBAL);
    if (!lib) {
      Log("core: dlopen %s failed: %s", kCorePath, dlerror());
    } else {
      typedef OMX_ERRORTYPE (*InitFn)(void);
      InitFn init = (InitFn)dlsym(lib, "OMX_Init");
      sCore.mGetHandle =
        (OMX_ERRORTYPE (*)(OMX_HANDLETYPE*, OMX_STRING, OMX_PTR,
                           OMX_CALLBACKTYPE*))dlsym(lib, "OMX_GetHandle");
      sCore.mFreeHandle =
        (OMX_ERRORTYPE (*)(OMX_HANDLETYPE))dlsym(lib, "OMX_FreeHandle");
      if (!init || !sCore.mGetHandle || !sCore.mFreeHandle) {
        Log("core: %s lacks OMX_Init, OMX_GetHandle or OMX_FreeHandle",
            kCorePath);
      } else {
        const OMX_ERRORTYPE r = init();
        if (r != OMX_ErrorNone) {
          Log("core: OMX_Init failed: 0x%x", unsigned(r));
        } else {
          sCoreLoaded = true;
          Log("core: %s loaded, OMX_Init ok, %lld ms", kCorePath,
              (long long)(NowMs() - t0));
        }
      }
    }
  }
  const Core* core = sCoreLoaded ? &sCore : nullptr;
  pthread_mutex_unlock(&sCoreLock);
  return core;
}

bool
TakeToken()
{
  return sTokenHeld.compareExchange(false, true);
}

void
ReleaseToken()
{
  sTokenHeld = false;
}

bool
TokenHeld()
{
  return sTokenHeld;
}

void
DeclineFor(int64_t aMs, const char* aWhy)
{
  const int64_t until = NowMs() + aMs;
  pthread_mutex_lock(&sDeclineLock);
  // The later of the two times is kept.
  if (until > sDeclineUntilMs) {
    sDeclineUntilMs = until;
  }
  pthread_mutex_unlock(&sDeclineLock);
  Log("no hardware decoding for the next %lld ms: %s", (long long)aMs, aWhy);
}

bool
Declining()
{
  pthread_mutex_lock(&sDeclineLock);
  const int64_t until = sDeclineUntilMs;
  pthread_mutex_unlock(&sDeclineLock);
  return NowMs() < until;
}

void
DeclineAfterOpenFailure()
{
  pthread_mutex_lock(&sDeclineLock);
  const uint32_t failures = ++sOpenFailuresInARow;
  pthread_mutex_unlock(&sDeclineLock);
  const int64_t ms = failures <= 1 ? 2000 : failures == 2 ? 10000 : 60000;
  Log("the hardware could not be opened, %u time(s) in a row", failures);
  DeclineFor(ms, "the hardware could not be opened");
}

void
NoteOpenSuccess()
{
  pthread_mutex_lock(&sDeclineLock);
  sOpenFailuresInARow = 0;
  pthread_mutex_unlock(&sDeclineLock);
}

void
RememberFailedContainer(const void* aContainer)
{
  if (!aContainer) {
    return;
  }
  pthread_mutex_lock(&sDeclineLock);
  bool known = false;
  for (uint32_t i = 0; i < kMaxFailedContainers; i++) {
    if (sFailedContainers[i] == aContainer) {
      known = true;
      break;
    }
  }
  if (!known) {
    // The oldest entry gives way once the list is full.
    sFailedContainers[sFailedContainerCount % kMaxFailedContainers] =
      aContainer;
    sFailedContainerCount++;
  }
  pthread_mutex_unlock(&sDeclineLock);
  if (!known) {
    Log("this video (container %p) stays with software from now on",
        aContainer);
  }
}

bool
IsFailedContainer(const void* aContainer)
{
  if (!aContainer) {
    return false;
  }
  bool known = false;
  pthread_mutex_lock(&sDeclineLock);
  for (uint32_t i = 0; i < kMaxFailedContainers; i++) {
    if (sFailedContainers[i] == aContainer) {
      known = true;
      break;
    }
  }
  pthread_mutex_unlock(&sDeclineLock);
  return known;
}

} // namespace jihadomx
} // namespace mozilla
