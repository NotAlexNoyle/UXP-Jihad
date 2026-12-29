/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef nsPicoService_h
#define nsPicoService_h

#include "mozilla/Monitor.h"
#include "mozilla/StaticPtr.h"
#include "mozilla/TimeStamp.h"
#include "mozilla/UniquePtr.h"
#include "nsCOMPtr.h"
#include "nsIObserver.h"
#include "nsISpeechService.h"
#include "nsIThread.h"
#include "nsITimer.h"
#include "nsRefPtrHashtable.h"
#include "nsThreadUtils.h"

namespace mozilla {

class SharedBuffer;

namespace dom {

class PicoVoice;
class PicoJob;

typedef void* pico_System;
typedef void* pico_Resource;
typedef void* pico_Engine;

/* Speech from SVOX Pico (Jihad T-850). The library and its voices lie in "speech" beside the engine. Which voices there are is
 * read when a page first asks for one; the library and a voice are loaded when one speaks and let go when it has been quiet.
 * One text is spoken at a time; the registry keeps the others waiting. */
class nsPicoService final : public nsIObserver,
                            public nsISpeechService,
                            public nsITimerCallback
{
  friend class PicoJob;

public:
  NS_DECL_THREADSAFE_ISUPPORTS
  NS_DECL_NSISPEECHSERVICE
  NS_DECL_NSIOBSERVER
  NS_DECL_NSITIMERCALLBACK

  nsPicoService();

  static already_AddRefed<nsPicoService> GetInstanceForService();
  static void Shutdown();

private:
  ~nsPicoService();

  // On the main thread
  void AddVoices();
  void Over(PicoJob* aJob);
  void End();

  // On the speech thread
  bool LoadEngine(PicoVoice* aVoice);
  void UnloadEngine();

  nsRefPtrHashtable<nsStringHashKey, PicoVoice> mVoices;
  nsCOMPtr<nsIThread> mThread;
  nsCOMPtr<nsITimer> mTimer;
  RefPtr<PicoJob> mJob;
  bool mAsked;
  bool mEnded;

  // The speech thread's own
  RefPtr<PicoVoice> mLoaded;
  UniquePtr<uint8_t[]> mMemory;
  pico_System mSystem;
  pico_Engine mEngine;
  pico_Resource mTa;
  pico_Resource mSg;

  static StaticRefPtr<nsPicoService> sSingleton;

  // On the main thread (review 64): quiet begins when the last text's sound is over, not when its last sample was
  // made; and after it the thread goes too
  void Rest();
  void Retire(uint32_t aTurn);
  RefPtr<PicoJob> mLast;
  uint32_t mTurn;
};

} // namespace dom
} // namespace mozilla

#endif
