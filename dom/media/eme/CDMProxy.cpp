/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "mozilla/CDMProxy.h"

#include "MediaData.h"
#include "mozilla/EMEUtils.h"
#include "mozilla/PodOperations.h"
#include "mozilla/Preferences.h"
#include "mozilla/dom/MediaKeySession.h"
#include "nsNSSComponent.h"
#include "nsThreadUtils.h"

namespace mozilla {

using dom::MediaKeys;
using dom::MediaKeySession;

bool
HasEncryptedBytes(const CryptoSample& aCrypto)
{
  if (!aCrypto.mValid) {
    return false;
  }
  if (aCrypto.mEncryptedSizes.IsEmpty()) {
    // The whole sample is encrypted.
    return true;
  }
  for (uint32_t size : aCrypto.mEncryptedSizes) {
    if (size) {
      return true;
    }
  }
  return false;
}

CDMProxy::CDMProxy(MediaKeys* aKeys, const nsAString& aKeySystem)
  : mKeySystem(aKeySystem)
  , mLastDecoder(0)
  , mKeys(aKeys)
  , mCreatePromiseId(0)
  , mModuleRuns(false)
  , mLastJobId(0)
{
  MOZ_ASSERT(NS_IsMainThread());
}

CDMProxy::~CDMProxy()
{
  MOZ_ASSERT(!mModuleRuns);
}

template<typename Call>
void
CDMProxy::Ask(PromiseId aPromiseId, Call aCall)
{
  MOZ_ASSERT(NS_IsMainThread());
  RefPtr<CDMProxy> self(this);
  nsCOMPtr<nsIRunnable> task = NS_NewRunnableFunction([self, aPromiseId, aCall] () {
    if (self->mModuleRuns) {
      aCall(self->mTransport.get());
    } else {
      self->PromiseRejected(aPromiseId, NS_ERROR_DOM_INVALID_STATE_ERR,
                            NS_LITERAL_CSTRING("The content decryption module is gone"));
    }
  });
  mTransport->Thread()->Dispatch(task.forget(), NS_DISPATCH_NORMAL);
}

template<typename Call>
void
CDMProxy::Tell(Call aCall)
{
  RefPtr<CDMProxy> self(this);
  NS_DispatchToMainThread(NS_NewRunnableFunction([self, aCall] () {
    if (RefPtr<MediaKeys> keys = self->mKeys) {
      aCall(keys.get());
    }
  }));
}

void
CDMProxy::Init(PromiseId aPromiseId)
{
  MOZ_ASSERT(NS_IsMainThread());
  MOZ_ASSERT(!mTransport);

  // A module that is a library runs in the decryption helper. ClearKey is one
  // for the helper's own tests alone; otherwise it is the engine's, whose
  // cryptography is the engine's library.
  const bool clearKey = IsClearkeyKeySystem(mKeySystem);
  nsAdoptingCString module =
    Preferences::GetCString(clearKey ? "media.eme.clearkey.module" : "media.eme.widevine.module");
  if (!module.IsEmpty()) {
    mTransport = CreateHelperTransport(module, mKeySystem);
  } else if (clearKey && EnsureNSSInitializedChromeOrContent()) {
    mTransport = CreateClearKeyTransport();
  }
  if (!mTransport) {
    mKeys->RejectPromise(aPromiseId, NS_ERROR_DOM_NOT_SUPPORTED_ERR,
                         NS_LITERAL_CSTRING("No content decryption module for this key system"));
    return;
  }

  mCreatePromiseId = aPromiseId;
  RefPtr<CDMProxy> self(this);
  nsCOMPtr<nsIRunnable> task = NS_NewRunnableFunction([self] () {
    self->mModuleRuns = true;
    self->mTransport->Init(self);
  });
  mTransport->Thread()->Dispatch(task.forget(), NS_DISPATCH_NORMAL);
}

void
CDMProxy::CreateSession(uint32_t aToken, PromiseId aPromiseId, const nsAString& aInitDataType,
                        nsTArray<uint8_t>&& aInitData)
{
  RefPtr<CDMProxy> self(this);
  NS_ConvertUTF16toUTF8 type(aInitDataType);
  nsTArray<uint8_t> initData(Move(aInitData));
  Ask(aPromiseId, [self, aToken, aPromiseId, type, initData] (CDMTransport* aTransport) {
    self->mSessionTokens.Put(aPromiseId, aToken);
    aTransport->CreateSession(aPromiseId, type, initData);
  });
}

void
CDMProxy::SetServerCertificate(PromiseId aPromiseId, nsTArray<uint8_t>&& aCertificate)
{
  nsTArray<uint8_t> certificate(Move(aCertificate));
  Ask(aPromiseId, [aPromiseId, certificate] (CDMTransport* aTransport) {
    aTransport->SetServerCertificate(aPromiseId, certificate);
  });
}

void
CDMProxy::GetStatusForPolicy(PromiseId aPromiseId, uint32_t aMinHdcpVersion)
{
  Ask(aPromiseId, [aPromiseId, aMinHdcpVersion] (CDMTransport* aTransport) {
    aTransport->GetStatusForPolicy(aPromiseId, aMinHdcpVersion);
  });
}

void
CDMProxy::UpdateSession(const nsAString& aSessionId, PromiseId aPromiseId, nsTArray<uint8_t>&& aResponse)
{
  NS_ConvertUTF16toUTF8 sessionId(aSessionId);
  nsTArray<uint8_t> response(Move(aResponse));
  Ask(aPromiseId, [aPromiseId, sessionId, response] (CDMTransport* aTransport) {
    aTransport->UpdateSession(aPromiseId, sessionId, response);
  });
}

void
CDMProxy::CloseSession(const nsAString& aSessionId, PromiseId aPromiseId)
{
  NS_ConvertUTF16toUTF8 sessionId(aSessionId);
  Ask(aPromiseId, [aPromiseId, sessionId] (CDMTransport* aTransport) {
    aTransport->CloseSession(aPromiseId, sessionId);
  });
}

void
CDMProxy::Shutdown()
{
  MOZ_ASSERT(NS_IsMainThread());
  mKeys = nullptr;
  if (mTransport) {
    RefPtr<CDMProxy> self(this);
    nsCOMPtr<nsIRunnable> task = NS_NewRunnableFunction([self] () { self->EndModule(); });
    mTransport->Thread()->Dispatch(task.forget(), NS_DISPATCH_NORMAL);
  }
}

void
CDMProxy::EndModule()
{
  if (mModuleRuns) {
    mModuleRuns = false;
    mTransport->Close();
  }
  AbortJobs();
}

void
CDMProxy::AbortJobs()
{
  // Whoever waits for a sample must hear that it will not come.
  for (auto iter = mJobs.Iter(); !iter.Done(); iter.Next()) {
    iter.Data()->mPromise.Resolve(DecryptResult(AbortedErr, iter.Data()->mSample), __func__);
    iter.Remove();
  }
  for (auto iter = mDecodeJobs.Iter(); !iter.Done(); iter.Next()) {
    iter.Data()->mPromise.Resolve(DecodeResult(AbortedErr, nullptr), __func__);
    iter.Remove();
  }
  for (auto iter = mOpenJobs.Iter(); !iter.Done(); iter.Next()) {
    iter.Data()->mPromise.Resolve(false, __func__);
    iter.Remove();
  }
}

RefPtr<CDMProxy::DecryptPromise>
CDMProxy::Decrypt(MediaRawData* aSample)
{
  RefPtr<DecryptJob> job = new DecryptJob(aSample);
  RefPtr<DecryptPromise> promise = job->mPromise.Ensure(__func__);
  RefPtr<CDMProxy> self(this);
  nsCOMPtr<nsIRunnable> task = NS_NewRunnableFunction([self, job] () {
    if (!self->mModuleRuns) {
      job->mPromise.Resolve(DecryptResult(AbortedErr, job->mSample), __func__);
      return;
    }
    uint32_t id = ++self->mLastJobId;
    self->mJobs.Put(id, job);
    self->mTransport->Decrypt(id, job->mSample);
  });
  mTransport->Thread()->Dispatch(task.forget(), NS_DISPATCH_NORMAL);
  return promise;
}

void
CDMProxy::Decrypted(uint32_t aId, DecryptStatus aStatus, const uint8_t* aData, uint32_t aLength)
{
  RefPtr<DecryptJob> job;
  if (!mJobs.Remove(aId, getter_AddRefs(job))) {
    NS_WARNING("A decrypted sample nobody asked for");
    return;
  }
  // A sample that is left encrypted stays whole, so that it can be decrypted
  // later when its key is there again.
  if (aStatus == Ok) {
    nsAutoPtr<MediaRawDataWriter> writer(job->mSample->CreateWriter());
    if (aLength != job->mSample->Size() || (aLength && !writer->Data())) {
      aStatus = GenericErr;
    } else if (aLength) {
      PodCopy(writer->Data(), aData, aLength);
    }
  }
  job->mPromise.Resolve(DecryptResult(aStatus, job->mSample), __func__);
}

bool
CDMProxy::DecodesPictures() const
{
  return IsWidevineKeySystem(mKeySystem);
}

RefPtr<CDMProxy::OpenDecoderPromise>
CDMProxy::OpenDecoder(const CDMDecoderConfig& aConfig, uint32_t* aDecoder)
{
  RefPtr<OpenJob> job = new OpenJob();
  RefPtr<OpenDecoderPromise> promise = job->mPromise.Ensure(__func__);
  RefPtr<CDMProxy> self(this);
  const CDMDecoderConfig config = aConfig;
  const uint32_t decoder = *aDecoder = ++mLastDecoder;
  nsCOMPtr<nsIRunnable> task = NS_NewRunnableFunction([self, job, config, decoder] () {
    if (!self->mModuleRuns) {
      job->mPromise.Resolve(false, __func__);
      return;
    }
    uint32_t id = ++self->mLastJobId;
    self->mOpenJobs.Put(id, job);
    self->mTransport->OpenDecoder(id, decoder, config);
  });
  mTransport->Thread()->Dispatch(task.forget(), NS_DISPATCH_NORMAL);
  return promise;
}

void
CDMProxy::DecoderOpened(uint32_t aId, bool aSuccess)
{
  RefPtr<OpenJob> job;
  if (mOpenJobs.Remove(aId, getter_AddRefs(job))) {
    job->mPromise.Resolve(aSuccess, __func__);
  }
}

RefPtr<CDMProxy::DecodePromise>
CDMProxy::Decode(uint32_t aDecoder, uint32_t aRun, MediaRawData* aSample, PictureMaker&& aMake)
{
  RefPtr<DecodeJob> job = new DecodeJob();
  job->mSample = aSample;
  job->mMake = Move(aMake);
  RefPtr<DecodePromise> promise = job->mPromise.Ensure(__func__);
  RefPtr<CDMProxy> self(this);
  nsCOMPtr<nsIRunnable> task = NS_NewRunnableFunction([self, job, aDecoder, aRun] () {
    if (!self->mModuleRuns) {
      job->mPromise.Resolve(DecodeResult(AbortedErr, nullptr), __func__);
      return;
    }
    uint32_t id = ++self->mLastJobId;
    self->mDecodeJobs.Put(id, job);
    self->mTransport->Decode(id, aDecoder, aRun, job->mSample);
  });
  mTransport->Thread()->Dispatch(task.forget(), NS_DISPATCH_NORMAL);
  return promise;
}

void
CDMProxy::Decoded(uint32_t aId, DecryptStatus aStatus, const CDMPicture* aPicture)
{
  RefPtr<DecodeJob> job;
  if (!mDecodeJobs.Remove(aId, getter_AddRefs(job))) {
    return;
  }
  RefPtr<MediaData> picture;
  if (aStatus == Ok) {
    picture = aPicture ? job->mMake(*aPicture) : nullptr;
    if (!picture) {
      aStatus = GenericErr;
    }
  }
  job->mPromise.Resolve(DecodeResult(aStatus, picture), __func__);
}

void
CDMProxy::ResetDecoder(uint32_t aDecoder)
{
  RefPtr<CDMProxy> self(this);
  nsCOMPtr<nsIRunnable> task = NS_NewRunnableFunction([self, aDecoder] () {
    if (self->mModuleRuns) {
      self->mTransport->ResetDecoder(aDecoder);
    }
  });
  mTransport->Thread()->Dispatch(task.forget(), NS_DISPATCH_NORMAL);
}

void
CDMProxy::CloseDecoder(uint32_t aDecoder)
{
  RefPtr<CDMProxy> self(this);
  nsCOMPtr<nsIRunnable> task = NS_NewRunnableFunction([self, aDecoder] () {
    if (self->mModuleRuns) {
      self->mTransport->CloseDecoder(aDecoder);
    }
  });
  mTransport->Thread()->Dispatch(task.forget(), NS_DISPATCH_NORMAL);
}

void
CDMProxy::Initialized(bool aSuccess)
{
  PromiseId id = mCreatePromiseId;
  Tell([id, aSuccess] (MediaKeys* aKeys) {
    if (aSuccess) {
      aKeys->OnCDMCreated(id);
    } else {
      aKeys->RejectPromise(id, NS_ERROR_DOM_INVALID_STATE_ERR,
                           NS_LITERAL_CSTRING("The content decryption module did not start"));
    }
  });
}

void
CDMProxy::SessionCreated(uint32_t aPromiseId, const nsCString& aSessionId)
{
  uint32_t token = 0;
  if (!mSessionTokens.Get(aPromiseId, &token)) {
    NS_WARNING("A session nobody asked for");
    return;
  }
  mSessionTokens.Remove(aPromiseId);
  NS_ConvertUTF8toUTF16 sessionId(aSessionId);
  Tell([aPromiseId, token, sessionId] (MediaKeys* aKeys) {
    if (RefPtr<MediaKeySession> session = aKeys->GetPendingSession(token)) {
      session->SetSessionId(sessionId);
    }
    aKeys->ResolvePromise(aPromiseId);
  });
}

void
CDMProxy::PromiseResolved(uint32_t aPromiseId)
{
  Tell([aPromiseId] (MediaKeys* aKeys) { aKeys->ResolvePromise(aPromiseId); });
}

void
CDMProxy::PromiseResolvedWithStatus(uint32_t aPromiseId, dom::MediaKeyStatus aStatus)
{
  Tell([aPromiseId, aStatus] (MediaKeys* aKeys) { aKeys->ResolvePromiseWithStatus(aPromiseId, aStatus); });
}

void
CDMProxy::PromiseRejected(uint32_t aPromiseId, nsresult aException, const nsCString& aMessage)
{
  mSessionTokens.Remove(aPromiseId);
  nsCString message(aMessage);
  Tell([aPromiseId, aException, message] (MediaKeys* aKeys) {
    aKeys->RejectPromise(aPromiseId, aException, message);
  });
}

void
CDMProxy::SessionMessage(const nsCString& aSessionId, dom::MediaKeyMessageType aType,
                         const uint8_t* aMessage, uint32_t aLength)
{
  NS_ConvertUTF8toUTF16 sessionId(aSessionId);
  nsTArray<uint8_t> message;
  message.AppendElements(aMessage, aLength);
  Tell([sessionId, aType, message] (MediaKeys* aKeys) {
    if (RefPtr<MediaKeySession> session = aKeys->GetSession(sessionId)) {
      session->DispatchKeyMessage(aType, message);
    }
  });
}

void
CDMProxy::SessionKeysChanged(const nsCString& aSessionId, const nsTArray<CDMKeyInfo>& aKeys)
{
  NS_ConvertUTF8toUTF16 sessionId(aSessionId);
  bool changed = false;
  {
    CDMCaps::AutoLock caps(mCapabilites);
    for (const CDMKeyInfo& key : aKeys) {
      changed |= caps.SetKeyStatus(key.mKeyId, sessionId, key.mStatus);
    }
  }
  if (changed) {
    Tell([sessionId] (MediaKeys* aKeys) {
      if (RefPtr<MediaKeySession> session = aKeys->GetSession(sessionId)) {
        session->DispatchKeyStatusesChange();
      }
    });
  }
}

void
CDMProxy::SessionExpiration(const nsCString& aSessionId, double aExpiration)
{
  NS_ConvertUTF8toUTF16 sessionId(aSessionId);
  Tell([sessionId, aExpiration] (MediaKeys* aKeys) {
    if (RefPtr<MediaKeySession> session = aKeys->GetSession(sessionId)) {
      session->SetExpiration(aExpiration);
    }
  });
}

void
CDMProxy::SessionClosed(const nsCString& aSessionId)
{
  NS_ConvertUTF8toUTF16 sessionId(aSessionId);
  bool changed;
  {
    CDMCaps::AutoLock caps(mCapabilites);
    changed = caps.RemoveKeysForSession(sessionId);
  }
  Tell([sessionId, changed] (MediaKeys* aKeys) {
    if (RefPtr<MediaKeySession> session = aKeys->GetSession(sessionId)) {
      if (changed) {
        session->DispatchKeyStatusesChange();
      }
      session->OnClosed();
    }
  });
}

void
CDMProxy::Terminated()
{
  mModuleRuns = false;
  mTransport->Close();
  AbortJobs();
  Tell([] (MediaKeys* aKeys) { aKeys->Terminated(); });
}

} // namespace mozilla
