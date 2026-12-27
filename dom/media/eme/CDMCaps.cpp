/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "mozilla/CDMCaps.h"

namespace mozilla {

CDMCaps::CDMCaps()
  : mMutex("CDMCaps")
{
}

CDMCaps::~CDMCaps()
{
}

CDMCaps::AutoLock::AutoLock(CDMCaps& aInstance)
  : mData(aInstance)
  , mLock(aInstance.mMutex)
{
}

// Keys with MediaKeyStatus::Usable, MediaKeyStatus::Output_downscaled,
// or MediaKeyStatus::Output_restricted status can be used by the CDM
// to decrypt or decrypt-and-decode samples.
static bool
IsUsableStatus(dom::MediaKeyStatus aStatus)
{
  return aStatus == dom::MediaKeyStatus::Usable ||
         aStatus == dom::MediaKeyStatus::Output_restricted ||
         aStatus == dom::MediaKeyStatus::Output_downscaled;
}

bool
CDMCaps::AutoLock::IsKeyUsable(const CencKeyId& aKeyId)
{
  for (const KeyStatus& key : mData.mKeyStatuses) {
    if (key.mId == aKeyId && IsUsableStatus(key.mStatus)) {
      return true;
    }
  }
  return false;
}

bool
CDMCaps::AutoLock::SetKeyStatus(const CencKeyId& aKeyId,
                                const nsAString& aSessionId,
                                dom::MediaKeyStatus aStatus)
{
  KeyStatus* known = nullptr;
  for (KeyStatus& key : mData.mKeyStatuses) {
    if (key.mId == aKeyId && key.mSessionId.Equals(aSessionId)) {
      known = &key;
      break;
    }
  }
  if (known) {
    if (known->mStatus == aStatus) {
      return false;
    }
    known->mStatus = aStatus;
  } else {
    KeyStatus* key = mData.mKeyStatuses.AppendElement();
    key->mId = aKeyId;
    key->mSessionId = aSessionId;
    key->mStatus = aStatus;
  }

  if (IsUsableStatus(aStatus)) {
    for (size_t i = 0; i < mData.mWaiters.Length();) {
      if (mData.mWaiters[i].mKeyId == aKeyId) {
        mData.mWaiters[i].mQueue->Dispatch(mData.mWaiters[i].mTask.forget());
        mData.mWaiters.RemoveElementAt(i);
      } else {
        i++;
      }
    }
  }
  return true;
}

void
CDMCaps::AutoLock::NotifyWhenKeyIdUsable(const CencKeyId& aKey,
                                         TaskQueue* aQueue,
                                         already_AddRefed<nsIRunnable> aTask)
{
  MOZ_ASSERT(!IsKeyUsable(aKey));
  WaitForKey* waiter = mData.mWaiters.AppendElement();
  waiter->mKeyId = aKey;
  waiter->mQueue = aQueue;
  waiter->mTask = aTask;
}

void
CDMCaps::AutoLock::GetKeyStatusesForSession(const nsAString& aSessionId,
                                            nsTArray<KeyStatus>& aOutKeyStatuses)
{
  for (const KeyStatus& key : mData.mKeyStatuses) {
    if (key.mSessionId.Equals(aSessionId)) {
      aOutKeyStatuses.AppendElement(key);
    }
  }
}

bool
CDMCaps::AutoLock::RemoveKeysForSession(const nsAString& aSessionId)
{
  bool changed = false;
  for (size_t i = mData.mKeyStatuses.Length(); i-- > 0;) {
    if (mData.mKeyStatuses[i].mSessionId.Equals(aSessionId)) {
      mData.mKeyStatuses.RemoveElementAt(i);
      changed = true;
    }
  }
  return changed;
}

} // namespace mozilla
