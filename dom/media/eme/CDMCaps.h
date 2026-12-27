/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef CDMCaps_h_
#define CDMCaps_h_

#include "mozilla/Attributes.h"
#include "mozilla/Mutex.h"
#include "mozilla/TaskQueue.h"
#include "mozilla/dom/MediaKeyStatusMapBinding.h" // For MediaKeyStatus
#include "nsString.h"
#include "nsTArray.h"

namespace mozilla {

typedef nsTArray<uint8_t> CencKeyId;

// The keys of one content decryption module and their statuses, for the
// page's side and for the decoders. Must be locked to access state.
class CDMCaps {
public:
  CDMCaps();
  ~CDMCaps();

  struct KeyStatus {
    CencKeyId mId;
    nsString mSessionId;
    dom::MediaKeyStatus mStatus;
  };

  // Locks the CDMCaps. It must be locked to access its shared state.
  // Threadsafe when locked.
  class MOZ_STACK_CLASS AutoLock {
  public:
    explicit AutoLock(CDMCaps& aKeyCaps);

    // True if the key can decrypt in any session.
    bool IsKeyUsable(const CencKeyId& aKeyId);

    // Returns true if the key's status changed.
    bool SetKeyStatus(const CencKeyId& aKeyId,
                      const nsAString& aSessionId,
                      dom::MediaKeyStatus aStatus);

    void GetKeyStatusesForSession(const nsAString& aSessionId,
                                  nsTArray<KeyStatus>& aOutKeyStatuses);

    // Returns true if the session had a key.
    bool RemoveKeysForSession(const nsAString& aSessionId);

    // Dispatches aTask to aQueue, once, when the key becomes usable.
    void NotifyWhenKeyIdUsable(const CencKeyId& aKey,
                               TaskQueue* aQueue,
                               already_AddRefed<nsIRunnable> aTask);
  private:
    // Not taking a strong ref, since this should be allocated on the stack.
    CDMCaps& mData;
    MutexAutoLock mLock;
  };

private:
  struct WaitForKey {
    CencKeyId mKeyId;
    RefPtr<TaskQueue> mQueue;
    nsCOMPtr<nsIRunnable> mTask;
  };

  Mutex mMutex;

  nsTArray<KeyStatus> mKeyStatuses;

  nsTArray<WaitForKey> mWaiters;

  // It is not safe to copy this object.
  CDMCaps(const CDMCaps&) = delete;
  CDMCaps& operator=(const CDMCaps&) = delete;
};

} // namespace mozilla

#endif
