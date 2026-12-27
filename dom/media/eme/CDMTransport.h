/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef CDMTransport_h_
#define CDMTransport_h_

#include "mozilla/dom/MediaKeyMessageEventBinding.h"
#include "mozilla/dom/MediaKeyStatusMapBinding.h"
#include "nsIEventTarget.h"
#include "nsISupportsImpl.h"
#include "nsString.h"
#include "nsTArray.h"

namespace mozilla {

class CryptoSample;
class MediaRawData;

enum DecryptStatus {
  Ok = 0,
  GenericErr = 1,
  NoKeyErr = 2,
  AbortedErr = 3,
  NeedsMore = 4,   // a decoder: no picture yet
};

// What a module's picture decoder is made for.
struct CDMDecoderConfig {
  enum Codec { H264, VP8, VP9 } mCodec;
  uint32_t mProfile;   // the stream's own number: 66, 77, 100...
  uint32_t mWidth;
  uint32_t mHeight;
};

// A picture of a module's decoder, I420.
struct CDMPicture {
  uint32_t mWidth;
  uint32_t mHeight;
  const uint8_t* mData[3];
  uint32_t mStride[3];
  int64_t mTime;
};

struct CDMKeyInfo {
  nsTArray<uint8_t> mKeyId;
  dom::MediaKeyStatus mStatus;
};

// False for a clear sample, and for one whose encryption data names no
// encrypted byte. Such a sample needs no key.
bool HasEncryptedBytes(const CryptoSample& aCrypto);

// The way from the engine to one instance of a content decryption module, and
// back: in the engine's own process for ClearKey, in the decryption helper's
// for a module that is a library. All calls of both classes are made on the
// thread the transport names.
class CDMTransportListener
{
public:
  virtual void Initialized(bool aSuccess) = 0;
  // The session of a CreateSession() call exists; its promise is settled.
  virtual void SessionCreated(uint32_t aPromiseId, const nsCString& aSessionId) = 0;
  virtual void PromiseResolved(uint32_t aPromiseId) = 0;
  virtual void PromiseResolvedWithStatus(uint32_t aPromiseId, dom::MediaKeyStatus aStatus) = 0;
  virtual void PromiseRejected(uint32_t aPromiseId, nsresult aException, const nsCString& aMessage) = 0;
  virtual void SessionMessage(const nsCString& aSessionId, dom::MediaKeyMessageType aType,
                              const uint8_t* aMessage, uint32_t aLength) = 0;
  virtual void SessionKeysChanged(const nsCString& aSessionId, const nsTArray<CDMKeyInfo>& aKeys) = 0;
  // In milliseconds since the epoch; NaN when the session does not expire.
  virtual void SessionExpiration(const nsCString& aSessionId, double aExpiration) = 0;
  virtual void SessionClosed(const nsCString& aSessionId) = 0;
  // aData is only good during the call.
  virtual void Decrypted(uint32_t aId, DecryptStatus aStatus, const uint8_t* aData, uint32_t aLength) = 0;
  virtual void DecoderOpened(uint32_t aId, bool aSuccess) = 0;
  // aPicture is null unless aStatus is Ok; it is only good during the call.
  virtual void Decoded(uint32_t aId, DecryptStatus aStatus, const CDMPicture* aPicture) = 0;
  // The module is gone; nothing more comes from it.
  virtual void Terminated() = 0;

protected:
  virtual ~CDMTransportListener() {}
};

class CDMTransport
{
public:
  NS_IMETHOD_(MozExternalRefCountType) AddRef(void) = 0;
  NS_IMETHOD_(MozExternalRefCountType) Release(void) = 0;

  // Any thread. The thread stays the same for the transport's life, and its
  // events run one after another.
  virtual nsIEventTarget* Thread() = 0;

  // The listener outlives the transport's use: Close() is the last call.
  virtual void Init(CDMTransportListener* aListener) = 0;
  virtual void Close() = 0;

  virtual void SetServerCertificate(uint32_t aPromiseId, const nsTArray<uint8_t>& aCertificate) = 0;
  // aMinHdcpVersion is in tenths (14 for 1.4), 0 for none.
  virtual void GetStatusForPolicy(uint32_t aPromiseId, uint32_t aMinHdcpVersion) = 0;
  virtual void CreateSession(uint32_t aPromiseId, const nsCString& aInitDataType,
                             const nsTArray<uint8_t>& aInitData) = 0;
  virtual void UpdateSession(uint32_t aPromiseId, const nsCString& aSessionId,
                             const nsTArray<uint8_t>& aResponse) = 0;
  virtual void CloseSession(uint32_t aPromiseId, const nsCString& aSessionId) = 0;
  // Answered by Decrypted() with the same id, in the call or later.
  virtual void Decrypt(uint32_t aId, MediaRawData* aSample) = 0;

  // The module's own picture decoder. An instance has one; aDecoder is the
  // caller's number for it, and a call for a number that was replaced by a
  // newer one does nothing. Answered by DecoderOpened().
  virtual void OpenDecoder(uint32_t aId, uint32_t aDecoder, const CDMDecoderConfig& aConfig) = 0;
  // Answered by Decoded(), in the order of the calls. Without a sample: a
  // picture the decoder still holds. When a sample's key is missing, those
  // after it of the same run fail the same way, since they build on it.
  virtual void Decode(uint32_t aId, uint32_t aDecoder, uint32_t aRun, MediaRawData* aSample) = 0;
  virtual void ResetDecoder(uint32_t aDecoder) = 0;
  virtual void CloseDecoder(uint32_t aDecoder) = 0;

protected:
  virtual ~CDMTransport() {}
};

// The ClearKey module in this process.
already_AddRefed<CDMTransport> CreateClearKeyTransport();
// The module at aPath in the helper process, which all its instances share.
// Main thread. Null when there is no helper.
already_AddRefed<CDMTransport> CreateHelperTransport(const nsACString& aPath,
                                                     const nsAString& aKeySystem);

} // namespace mozilla

#endif // CDMTransport_h_
