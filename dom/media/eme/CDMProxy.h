/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef CDMProxy_h_
#define CDMProxy_h_

#include "mozilla/Atomics.h"
#include "mozilla/CDMCaps.h"
#include "mozilla/CDMTransport.h"
#include "MediaData.h"
#include "mozilla/MozPromise.h"
#include "mozilla/dom/MediaKeys.h"
#include "nsDataHashtable.h"
#include "nsRefPtrHashtable.h"

#include <functional>

namespace mozilla {

struct DecodeResult {
  DecodeResult(DecryptStatus aStatus, MediaData* aPicture)
    : mStatus(aStatus)
    , mPicture(aPicture)
  {}
  DecryptStatus mStatus;
  RefPtr<MediaData> mPicture;   // with Ok, and only then
};

struct DecryptResult {
  DecryptResult(DecryptStatus aStatus, MediaRawData* aSample)
    : mStatus(aStatus)
    , mSample(aSample)
  {}
  DecryptStatus mStatus;
  RefPtr<MediaRawData> mSample;
};

// The engine's end of one instance of a content decryption module: the page's
// MediaKeys object on the main thread and the decoders' samples on their
// threads on one side, the module's transport on its own thread on the other.
//
// Promises cross as ids. MediaKeys keeps the promises and settles them.
class CDMProxy final : private CDMTransportListener
{
  typedef dom::PromiseId PromiseId;

public:
  NS_INLINE_DECL_THREADSAFE_REFCOUNTING(CDMProxy)

  typedef MozPromise<DecryptResult, DecryptResult, /* IsExclusive = */ true> DecryptPromise;
  typedef MozPromise<bool, bool, /* IsExclusive = */ true> OpenDecoderPromise;
  typedef MozPromise<DecodeResult, DecodeResult, /* IsExclusive = */ true> DecodePromise;
  // Makes the engine's picture of the module's, on the transport's thread.
  typedef std::function<already_AddRefed<MediaData>(const CDMPicture&)> PictureMaker;

  // Main thread only, down to Shutdown().
  CDMProxy(dom::MediaKeys* aKeys, const nsAString& aKeySystem);

  // Starts the module. Ends in MediaKeys::OnCDMCreated() or in the promise's
  // rejection.
  void Init(PromiseId aPromiseId);

  // Ends in MediaKeySession::SetSessionId() for the pending session with this
  // token and the promise's resolution, or in its rejection.
  void CreateSession(uint32_t aToken, PromiseId aPromiseId, const nsAString& aInitDataType,
                     nsTArray<uint8_t>&& aInitData);

  void SetServerCertificate(PromiseId aPromiseId, nsTArray<uint8_t>&& aCertificate);

  void GetStatusForPolicy(PromiseId aPromiseId, uint32_t aMinHdcpVersion);

  void UpdateSession(const nsAString& aSessionId, PromiseId aPromiseId, nsTArray<uint8_t>&& aResponse);

  // The session's closing is told by MediaKeySession::OnClosed().
  void CloseSession(const nsAString& aSessionId, PromiseId aPromiseId);

  // The MediaKeys object is not called after this.
  void Shutdown();

  // Any thread. The sample is decrypted in place.
  RefPtr<DecryptPromise> Decrypt(MediaRawData* aSample);

  // Whether pictures are decoded by the module itself. Widevine's hands out no
  // decrypted H.264; what it plays, its own decoder has decoded.
  bool DecodesPictures() const;

  // Any thread. The module's picture decoder (CDMTransport.h). All of them are
  // done in the order of the calls. The number is a new one with each call; a
  // promise is only ever resolved.
  RefPtr<OpenDecoderPromise> OpenDecoder(const CDMDecoderConfig& aConfig, uint32_t* aDecoder);
  RefPtr<DecodePromise> Decode(uint32_t aDecoder, uint32_t aRun, MediaRawData* aSample, PictureMaker&& aMake);
  void ResetDecoder(uint32_t aDecoder);
  void CloseDecoder(uint32_t aDecoder);

  // Any thread.
  const nsString& KeySystem() const { return mKeySystem; }
  CDMCaps& Capabilites() { return mCapabilites; }

private:
  struct DecryptJob
  {
    NS_INLINE_DECL_THREADSAFE_REFCOUNTING(DecryptJob)

    explicit DecryptJob(MediaRawData* aSample) : mSample(aSample) {}

    RefPtr<MediaRawData> mSample;
    MozPromiseHolder<DecryptPromise> mPromise;

  private:
    ~DecryptJob() {}
  };

  struct DecodeJob
  {
    NS_INLINE_DECL_THREADSAFE_REFCOUNTING(DecodeJob)

    RefPtr<MediaRawData> mSample;
    PictureMaker mMake;
    MozPromiseHolder<DecodePromise> mPromise;

  private:
    ~DecodeJob() {}
  };

  struct OpenJob
  {
    NS_INLINE_DECL_THREADSAFE_REFCOUNTING(OpenJob)

    MozPromiseHolder<OpenDecoderPromise> mPromise;

  private:
    ~OpenJob() {}
  };

  ~CDMProxy();

  // Main thread: runs aCall on the transport's thread if the module is still
  // there then, and rejects the promise if it is not.
  template<typename Call>
  void Ask(PromiseId aPromiseId, Call aCall);

  // The transport's thread: runs aCall with the MediaKeys object on the main
  // thread if it is still there then.
  template<typename Call>
  void Tell(Call aCall);

  // The transport's thread.
  void EndModule();
  void AbortJobs();

  // CDMTransportListener
  void Initialized(bool aSuccess) override;
  void SessionCreated(uint32_t aPromiseId, const nsCString& aSessionId) override;
  void PromiseResolved(uint32_t aPromiseId) override;
  void PromiseResolvedWithStatus(uint32_t aPromiseId, dom::MediaKeyStatus aStatus) override;
  void PromiseRejected(uint32_t aPromiseId, nsresult aException, const nsCString& aMessage) override;
  void SessionMessage(const nsCString& aSessionId, dom::MediaKeyMessageType aType,
                      const uint8_t* aMessage, uint32_t aLength) override;
  void SessionKeysChanged(const nsCString& aSessionId, const nsTArray<CDMKeyInfo>& aKeys) override;
  void SessionExpiration(const nsCString& aSessionId, double aExpiration) override;
  void SessionClosed(const nsCString& aSessionId) override;
  void Decrypted(uint32_t aId, DecryptStatus aStatus, const uint8_t* aData, uint32_t aLength) override;
  void DecoderOpened(uint32_t aId, bool aSuccess) override;
  void Decoded(uint32_t aId, DecryptStatus aStatus, const CDMPicture* aPicture) override;
  void Terminated() override;

  const nsString mKeySystem;
  Atomic<uint32_t> mLastDecoder;
  CDMCaps mCapabilites;

  // Set in Init(), before any other thread knows this object.
  RefPtr<CDMTransport> mTransport;

  // Main thread. Not owning: the MediaKeys object calls Shutdown() before it
  // goes.
  dom::MediaKeys* mKeys;
  PromiseId mCreatePromiseId;

  // The transport's thread.
  bool mModuleRuns;
  uint32_t mLastJobId;
  nsRefPtrHashtable<nsUint32HashKey, DecryptJob> mJobs;
  nsRefPtrHashtable<nsUint32HashKey, DecodeJob> mDecodeJobs;
  nsRefPtrHashtable<nsUint32HashKey, OpenJob> mOpenJobs;
  nsDataHashtable<nsUint32HashKey, uint32_t> mSessionTokens;
};

} // namespace mozilla

#endif // CDMProxy_h_
