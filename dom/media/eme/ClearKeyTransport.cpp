/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "CDMTransport.h"

#include "CDMValues.h"
#include "MediaData.h"
#include "clearkey/ClearKeyModule.h"
#include "mozilla/EMEUtils.h"
#include "mozilla/FloatingPoint.h"
#include "mozilla/SharedThreadPool.h"
#include "mozilla/TimeStamp.h"
#include "prtime.h"

namespace mozilla {

namespace {

class HostBuffer final : public cdm::Buffer
{
public:
  static HostBuffer* Create(uint32_t aCapacity)
  {
    HostBuffer* buffer = new HostBuffer();
    if (!buffer->mData.SetLength(aCapacity, fallible)) {
      delete buffer;
      return nullptr;
    }
    // The module takes the size it asked for as the size it has.
    buffer->mSize = aCapacity;
    return buffer;
  }

  void Destroy() override { delete this; }
  uint32_t Capacity() const override { return mData.Length(); }
  uint8_t* Data() override { return mData.Elements(); }
  void SetSize(uint32_t aSize) override { mSize = std::min(aSize, Capacity()); }
  uint32_t Size() const override { return mSize; }

private:
  HostBuffer() : mSize(0) {}
  ~HostBuffer() {}

  FallibleTArray<uint8_t> mData;
  uint32_t mSize;
};

class HostBlock final : public cdm::DecryptedBlock
{
public:
  HostBlock() : mBuffer(nullptr), mTimestamp(0) {}
  ~HostBlock()
  {
    if (mBuffer) {
      mBuffer->Destroy();
    }
  }

  void SetDecryptedBuffer(cdm::Buffer* aBuffer) override { mBuffer = aBuffer; }
  cdm::Buffer* DecryptedBuffer() override { return mBuffer; }
  void SetTimestamp(int64_t aTimestamp) override { mTimestamp = aTimestamp; }
  int64_t Timestamp() const override { return mTimestamp; }

private:
  cdm::Buffer* mBuffer;
  int64_t mTimestamp;
};

} // namespace

// The host answers what the ClearKey module asks: memory, the time and where
// its answers go. The rest of the interface (timers, storage, output
// protection) belongs to modules that keep licences or watch outputs; this one
// never asks for it, and no other module is run here.
class ClearKeyTransport final : public CDMTransport
                              , private cdm::Host_10
{
public:
  NS_INLINE_DECL_THREADSAFE_REFCOUNTING(ClearKeyTransport, override)

  ClearKeyTransport()
    : mListener(nullptr)
    , mModule(nullptr)
    // One thread for every ClearKey instance: they share a table of keys.
    , mPool(SharedThreadPool::Get(NS_LITERAL_CSTRING("ClearKey"), 1))
  {
  }

  nsIEventTarget* Thread() override { return mPool; }

  void Init(CDMTransportListener* aListener) override
  {
    mListener = aListener;
    mModule = CreateClearKeyModule(this);
    mModule->Initialize(false, false, false);
  }

  void Close() override
  {
    if (mModule) {
      mModule->Destroy();
      mModule = nullptr;
    }
    mListener = nullptr;
  }

  void SetServerCertificate(uint32_t aPromiseId, const nsTArray<uint8_t>& aCertificate) override
  {
    mModule->SetServerCertificate(aPromiseId, aCertificate.Elements(), aCertificate.Length());
  }

  void GetStatusForPolicy(uint32_t aPromiseId, uint32_t aMinHdcpVersion) override
  {
    cdm::Policy policy;
    policy.min_hdcp_version = ToHdcpVersion(aMinHdcpVersion);
    mModule->GetStatusForPolicy(aPromiseId, policy);
  }

  void CreateSession(uint32_t aPromiseId, const nsCString& aInitDataType,
                     const nsTArray<uint8_t>& aInitData) override
  {
    cdm::InitDataType type = aInitDataType.EqualsLiteral("webm") ? cdm::kWebM :
                             aInitDataType.EqualsLiteral("keyids") ? cdm::kKeyIds : cdm::kCenc;
    mModule->CreateSessionAndGenerateRequest(aPromiseId, cdm::kTemporary, type,
                                             aInitData.Elements(), aInitData.Length());
  }

  void UpdateSession(uint32_t aPromiseId, const nsCString& aSessionId,
                     const nsTArray<uint8_t>& aResponse) override
  {
    mModule->UpdateSession(aPromiseId, aSessionId.get(), aSessionId.Length(),
                           aResponse.Elements(), aResponse.Length());
  }

  void CloseSession(uint32_t aPromiseId, const nsCString& aSessionId) override
  {
    mModule->CloseSession(aPromiseId, aSessionId.get(), aSessionId.Length());
  }

  // This module has no decoder: the engine's decode what it decrypts.
  void OpenDecoder(uint32_t aId, uint32_t, const CDMDecoderConfig&) override { mListener->DecoderOpened(aId, false); }
  void Decode(uint32_t aId, uint32_t, uint32_t, MediaRawData*) override { mListener->Decoded(aId, GenericErr, nullptr); }
  void ResetDecoder(uint32_t) override {}
  void CloseDecoder(uint32_t) override {}

  void Decrypt(uint32_t aId, MediaRawData* aSample) override
  {
    const CryptoSample& crypto = aSample->mCrypto;
    if (HasEncryptedBytes(crypto) && crypto.mIV.IsEmpty()) {
      mListener->Decrypted(aId, GenericErr, nullptr, 0);
      return;
    }
    AutoTArray<cdm::SubsampleEntry, 16> subsamples;
    size_t count = std::min(crypto.mPlainSizes.Length(), crypto.mEncryptedSizes.Length());
    for (size_t i = 0; i < count; i++) {
      cdm::SubsampleEntry entry;
      entry.clear_bytes = crypto.mPlainSizes[i];
      entry.cipher_bytes = crypto.mEncryptedSizes[i];
      subsamples.AppendElement(entry);
    }

    cdm::InputBuffer_2 input = {};
    input.data = aSample->Data();
    input.data_size = aSample->Size();
    input.encryption_scheme = cdm::EncryptionScheme::kCenc;
    input.key_id = crypto.mKeyId.Elements();
    input.key_id_size = crypto.mKeyId.Length();
    input.iv = crypto.mIV.Elements();
    // The module takes a sample without a vector for a clear one.
    input.iv_size = HasEncryptedBytes(crypto) ? crypto.mIV.Length() : 0;
    input.subsamples = subsamples.Elements();
    input.num_subsamples = subsamples.Length();
    input.timestamp = aSample->mTime;

    HostBlock block;
    cdm::Status status = mModule->Decrypt(input, &block);
    cdm::Buffer* buffer = block.DecryptedBuffer();
    if (status == cdm::kSuccess && buffer) {
      mListener->Decrypted(aId, Ok, buffer->Data(), buffer->Size());
    } else {
      mListener->Decrypted(aId, status == cdm::kNoKey ? NoKeyErr : GenericErr, nullptr, 0);
    }
  }

private:
  ~ClearKeyTransport() { MOZ_ASSERT(!mModule, "Close() was not called"); }

  // cdm::Host_10
  cdm::Buffer* Allocate(uint32_t aCapacity) override { return HostBuffer::Create(aCapacity); }

  void SetTimer(int64_t aDelay, void* aContext) override { MOZ_ASSERT(false); }

  cdm::Time GetCurrentWallTime() override { return double(PR_Now()) / PR_USEC_PER_SEC; }

  void OnInitialized(bool aSuccess) override { mListener->Initialized(aSuccess); }

  void OnResolveKeyStatusPromise(uint32_t aPromiseId, cdm::KeyStatus aStatus) override
  {
    mListener->PromiseResolvedWithStatus(aPromiseId, ToKeyStatus(aStatus));
  }

  void OnResolveNewSessionPromise(uint32_t aPromiseId, const char* aSessionId, uint32_t aLength) override
  {
    mListener->SessionCreated(aPromiseId, nsCString(aSessionId, aLength));
  }

  void OnResolvePromise(uint32_t aPromiseId) override { mListener->PromiseResolved(aPromiseId); }

  void OnRejectPromise(uint32_t aPromiseId, cdm::Exception aException, uint32_t aSystemCode,
                       const char* aMessage, uint32_t aLength) override
  {
    mListener->PromiseRejected(aPromiseId, ToNsresult(aException), nsCString(aMessage, aLength));
  }

  void OnSessionMessage(const char* aSessionId, uint32_t aSessionIdLength, cdm::MessageType aType,
                        const char* aMessage, uint32_t aLength) override
  {
    mListener->SessionMessage(nsCString(aSessionId, aSessionIdLength), ToMessageType(aType),
                              reinterpret_cast<const uint8_t*>(aMessage), aLength);
  }

  void OnSessionKeysChange(const char* aSessionId, uint32_t aSessionIdLength, bool aHasNewUsableKey,
                           const cdm::KeyInformation* aKeys, uint32_t aCount) override
  {
    nsTArray<CDMKeyInfo> keys;
    for (uint32_t i = 0; i < aCount; i++) {
      CDMKeyInfo* key = keys.AppendElement();
      key->mKeyId.AppendElements(aKeys[i].key_id, aKeys[i].key_id_size);
      key->mStatus = ToKeyStatus(aKeys[i].status);
    }
    mListener->SessionKeysChanged(nsCString(aSessionId, aSessionIdLength), keys);
  }

  void OnExpirationChange(const char* aSessionId, uint32_t aSessionIdLength, cdm::Time aTime) override
  {
    mListener->SessionExpiration(nsCString(aSessionId, aSessionIdLength),
                                 aTime ? aTime * 1000 : UnspecifiedNaN<double>());
  }

  void OnSessionClosed(const char* aSessionId, uint32_t aSessionIdLength) override
  {
    mListener->SessionClosed(nsCString(aSessionId, aSessionIdLength));
  }

  void SendPlatformChallenge(const char*, uint32_t, const char*, uint32_t) override { MOZ_ASSERT(false); }
  void EnableOutputProtection(uint32_t) override { MOZ_ASSERT(false); }
  void QueryOutputProtectionStatus() override { MOZ_ASSERT(false); }
  void OnDeferredInitializationDone(cdm::StreamType, cdm::Status) override { MOZ_ASSERT(false); }
  cdm::FileIO* CreateFileIO(cdm::FileIOClient*) override { return nullptr; }
  void RequestStorageId(uint32_t) override { MOZ_ASSERT(false); }

  CDMTransportListener* mListener;
  cdm::ContentDecryptionModule_10* mModule;
  RefPtr<SharedThreadPool> mPool;
};

already_AddRefed<CDMTransport>
CreateClearKeyTransport()
{
  RefPtr<CDMTransport> transport = new ClearKeyTransport();
  return transport.forget();
}

} // namespace mozilla
