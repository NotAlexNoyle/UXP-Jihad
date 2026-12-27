/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "CDMTransport.h"

#include "CDMValues.h"
#include "CdmWay.h"
#include "MediaData.h"
#include "mozilla/ClearOnShutdown.h"
#include "mozilla/EMEUtils.h"
#include "mozilla/FloatingPoint.h"
#include "mozilla/SharedThreadPool.h"
#include "mozilla/StaticPtr.h"
#include "mozilla/TimeStamp.h"
#include "nsAppDirectoryServiceDefs.h"
#include "nsDirectoryServiceDefs.h"
#include "nsDirectoryServiceUtils.h"
#include "nsIFile.h"
#include "nsITimer.h"
#include "nsRefPtrHashtable.h"
#include "nsThreadUtils.h"
#include "prthread.h"
#include <stdio.h>
#include <sys/statvfs.h>
#include <sys/wait.h>

// The daemon's side of the decryption helper: a hard-float process with one
// module in it (CdmWire.h). It is started when a page first uses the key
// system and ended kIdleMs after the last page that did.

namespace mozilla {

namespace {

const uint32_t kIdleMs = 20000;
const uint32_t kPingMs = 10000;
const uint32_t kSilentMostMs = 60000;        // a licence alone keeps the module for 5 s on the device
const uint64_t kRoom = 20 * 1024 * 1024;     // to be free in memory's folder at the start
const char kRuntime[] = "cdm-runtime";       // beside the engine's own files
const char kLoader[] = "ld-linux-armhf.so.3";
const char kHelper[] = "jihad-cdm-helper";

class HelperTransport;

// One run of the helper: the way to it and its process. A thread of its own
// reads what the helper says, and waits for the process at the end.
struct HelperRun final
{
  NS_INLINE_DECL_THREADSAFE_REFCOUNTING(HelperRun)

  CdmWay mWay;
  TimeStamp mStart;

private:
  ~HelperRun() {}
};

// Used on its own thread, but for Get() and Thread().
class Helper final : public nsITimerCallback
{
public:
  NS_DECL_THREADSAFE_ISUPPORTS

  static already_AddRefed<Helper> Get(const nsACString& aPath, const nsAString& aKeySystem);

  Helper(std::vector<std::string>&& aCommand)
    : mCommand(Move(aCommand))
    , mPool(SharedThreadPool::Get(NS_LITERAL_CSTRING("CDMHelper"), 1))
    , mLastNumber(0)
    , mAskedSincePing(false)
  {
    memset(&mCount, 0, sizeof(mCount));
  }

  nsIEventTarget* Thread() { return mPool; }

  // The instance's number; 0 when the helper cannot be started.
  uint32_t Join(HelperTransport* aTransport);
  void Leave(uint32_t aNumber);
  void End();
  // As if the helper had ended by itself: every page that uses it is told.
  void Stop()
  {
    if (mRun) {
      shutdown(mRun->mWay.Socket(), SHUT_RDWR);
    }
  }

  // Calls of a run that is over are lost; its end is told to every transport.
  void Send(uint32_t aWhat, uint32_t aNumber, uint32_t aId, const void* aA = nullptr, size_t aABytes = 0,
            const void* aB = nullptr, size_t aBBytes = 0)
  {
    if (mRun) {
      if (!mRun->mWay.Send(aWhat, aNumber, aId, aA, aABytes, aB, aBBytes)) {
        // It is gone, or this is no message: either way nothing answers it.
        Stop();
      }
      mCount.mSaid += sizeof(CdmHead) + aABytes + aBBytes;
      mAskedSincePing = true;
    }
  }

  // Places are the instance's until the helper has answered, or has ended the
  // instance: it may still be writing there.
  struct Given { uint32_t mNumber; uint32_t mWhat; uint32_t mId; CdmPlace mPlace; TimeStamp mAsked; };
  uint8_t* Take(uint32_t aBytes, uint32_t aNumber, uint32_t aWhat, uint32_t aId, CdmPlace* aPlace)
  {
    uint8_t* at = mRun ? mRun->mWay.Take(aBytes, aPlace) : nullptr;
    if (at) {
      mGiven.AppendElement(Given{ aNumber, aWhat, aId, *aPlace, TimeStamp::Now() });
      mCount.mShared += aBytes;
    }
    return at;
  }
  // What stands at aAnswer, when that is within the place of the question.
  const uint8_t* Look(uint32_t aNumber, uint32_t aWhat, uint32_t aId, const CdmPlace& aAnswer);
  void Give(uint32_t aNumber, uint32_t aWhat, uint32_t aId);
  const uint8_t* LookAtPicture(const CdmPlace& aPlace) { return mRun ? mRun->mWay.LookAtPicture(aPlace) : nullptr; }

  NS_IMETHOD Notify(nsITimer* aTimer) override
  {
    if (aTimer == mPing) {
      Ping();
    } else if (!mTransports.Count()) {
      End();
    }
    return NS_OK;
  }

private:
  ~Helper() {}

  bool Start();
  static void Read(void* aStart);
  void Heard(HelperRun* aRun, const CdmHead& aHead, const nsTArray<uint8_t>& aBody);
  void Gone(HelperRun* aRun);
  void SayCount();
  // A helper that hangs in its module says nothing, and its socket stays open.
  // While it is used it is asked now and then whether it hears.
  void Ping();

  // One use of the helper, from its first instance to its last: what went
  // through it, and how long the samples were away, in quarters of a
  // millisecond.
  struct Count { uint32_t mSamples; uint32_t mPictures; uint64_t mSaid; uint64_t mShared; uint32_t mAway[400]; };
  Count mCount;

  struct Reader
  {
    RefPtr<Helper> mHelper;
    RefPtr<HelperRun> mRun;
  };

  const std::vector<std::string> mCommand;
  RefPtr<SharedThreadPool> mPool;
  RefPtr<HelperRun> mRun;
  nsRefPtrHashtable<nsUint32HashKey, HelperTransport> mTransports;
  nsTArray<Given> mGiven;
  uint32_t mLastNumber;
  nsCOMPtr<nsITimer> mIdle;
  nsCOMPtr<nsITimer> mPing;
  TimeStamp mPingSent;           // null when it was answered
  bool mAskedSincePing;
};

NS_IMPL_ISUPPORTS(Helper, nsITimerCallback)

// Main thread. At the engine's end every helper is told to end.
struct Helpers
{
  ~Helpers()
  {
    for (auto& each : mAll) {
      RefPtr<Helper> helper = each.mHelper;
      nsCOMPtr<nsIRunnable> task = NS_NewRunnableFunction([helper] () { helper->End(); });
      helper->Thread()->Dispatch(task.forget(), NS_DISPATCH_NORMAL);
    }
  }
  struct Each { nsCString mPath; nsString mKeySystem; RefPtr<Helper> mHelper; };
  nsTArray<Each> mAll;
};
StaticAutoPtr<Helpers> sHelpers;

template<typename T>
bool
Cut(const uint8_t*& aBody, uint32_t& aBytes, T* aOut)
{
  if (aBytes < sizeof(T)) {
    return false;
  }
  memcpy(aOut, aBody, sizeof(T));
  aBody += sizeof(T);
  aBytes -= sizeof(T);
  return true;
}

class HelperTransport final : public CDMTransport
{
public:
  NS_INLINE_DECL_THREADSAFE_REFCOUNTING(HelperTransport, override)

  explicit HelperTransport(Helper* aHelper)
    : mHelper(aHelper)
    , mListener(nullptr)
    , mNumber(0)
  {
  }

  nsIEventTarget* Thread() override { return mHelper->Thread(); }

  void Init(CDMTransportListener* aListener) override
  {
    mListener = aListener;
    mNumber = mHelper->Join(this);
    if (!mNumber) {
      mListener->Initialized(false);
      return;
    }
    mHelper->Send(kCdmOpen, mNumber, 0);
  }

  void Close() override
  {
    mListener = nullptr;
    if (mNumber) {
      mHelper->Leave(mNumber);
      mNumber = 0;
    }
  }

  void SetServerCertificate(uint32_t aPromiseId, const nsTArray<uint8_t>& aCertificate) override
  {
    mHelper->Send(kCdmCertificate, mNumber, aPromiseId, aCertificate.Elements(), aCertificate.Length());
  }

  void GetStatusForPolicy(uint32_t aPromiseId, uint32_t aMinHdcpVersion) override
  {
    CdmPolicyAsk ask = { aMinHdcpVersion };
    mHelper->Send(kCdmPolicy, mNumber, aPromiseId, &ask, sizeof(ask));
  }

  void CreateSession(uint32_t aPromiseId, const nsCString& aInitDataType,
                     const nsTArray<uint8_t>& aInitData) override
  {
    CdmInit init = { aInitDataType.EqualsLiteral("webm") ? 2u : aInitDataType.EqualsLiteral("keyids") ? 1u : 0u };
    mHelper->Send(kCdmCreateSession, mNumber, aPromiseId, &init, sizeof(init), aInitData.Elements(), aInitData.Length());
  }

  void UpdateSession(uint32_t aPromiseId, const nsCString& aSessionId,
                     const nsTArray<uint8_t>& aResponse) override
  {
    CdmUpdate update;
    uint8_t* at = mHelper->Take(aResponse.Length(), mNumber, kCdmUpdateSession, aPromiseId, &update.licence);
    if (!at) {
      mListener->PromiseRejected(aPromiseId, NS_ERROR_DOM_QUOTA_EXCEEDED_ERR, NS_LITERAL_CSTRING("The response is too large"));
      return;
    }
    memcpy(at, aResponse.Elements(), aResponse.Length());
    mHelper->Send(kCdmUpdateSession, mNumber, aPromiseId, &update, sizeof(update), aSessionId.get(), aSessionId.Length());
  }

  void CloseSession(uint32_t aPromiseId, const nsCString& aSessionId) override
  {
    mHelper->Send(kCdmCloseSession, mNumber, aPromiseId, aSessionId.get(), aSessionId.Length());
  }

  void Decrypt(uint32_t aId, MediaRawData* aSample) override
  {
    CdmPlace place;
    if (!Put(aSample, kCdmDecrypt, aId, &place)) {
      mListener->Decrypted(aId, GenericErr, nullptr, 0);
      return;
    }
    mHelper->Send(kCdmDecrypt, mNumber, aId, &place, sizeof(place));
  }

  void OpenDecoder(uint32_t aId, uint32_t aDecoder, const CDMDecoderConfig& aConfig) override
  {
    CdmDecoderAsk ask = { aDecoder, 0, aConfig.mProfile, aConfig.mWidth, aConfig.mHeight };
    switch (aConfig.mCodec) {
      case CDMDecoderConfig::H264: ask.codec = kCdmH264; break;
      case CDMDecoderConfig::VP8: ask.codec = kCdmVp8; break;
      case CDMDecoderConfig::VP9: ask.codec = kCdmVp9; break;
    }
    mHelper->Send(kCdmOpenDecoder, mNumber, aId, &ask, sizeof(ask));
  }

  void Decode(uint32_t aId, uint32_t aDecoder, uint32_t aRun, MediaRawData* aSample) override
  {
    CdmDecodeAsk ask = { aDecoder, aRun, { 0, 0 } };
    if (aSample && !Put(aSample, kCdmDecode, aId, &ask.sample)) {
      mListener->Decoded(aId, GenericErr, nullptr);
      return;
    }
    mHelper->Send(kCdmDecode, mNumber, aId, &ask, sizeof(ask));
  }

  void ResetDecoder(uint32_t aDecoder) override
  {
    CdmDecoder which = { aDecoder };
    mHelper->Send(kCdmResetDecoder, mNumber, 0, &which, sizeof(which));
  }

  void CloseDecoder(uint32_t aDecoder) override
  {
    CdmDecoder which = { aDecoder };
    mHelper->Send(kCdmCloseDecoder, mNumber, 0, &which, sizeof(which));
  }

  // One message of the helper's for this instance.
  void Heard(const CdmHead& aHead, const uint8_t* aBody, uint32_t aBytes)
  {
    if (!mListener) {
      return;
    }
    auto text = [] (const uint8_t* aAt, uint32_t aLength) { return nsCString(reinterpret_cast<const char*>(aAt), aLength); };
    switch (aHead.what) {
      case kCdmInitialized: {
        CdmFlag ok;
        mListener->Initialized(Cut(aBody, aBytes, &ok) && ok.value);
        return;
      }
      case kCdmPromiseKept:
        mListener->PromiseResolved(aHead.id);
        return;
      case kCdmPromiseStatus: {
        CdmFlag status;
        if (Cut(aBody, aBytes, &status)) {
          mListener->PromiseResolvedWithStatus(aHead.id, ToKeyStatus(cdm::KeyStatus(status.value)));
        }
        return;
      }
      case kCdmPromiseSession:
        mListener->SessionCreated(aHead.id, text(aBody, aBytes));
        return;
      case kCdmPromiseBroken: {
        CdmBroken broken;
        if (Cut(aBody, aBytes, &broken)) {
          mListener->PromiseRejected(aHead.id, ToNsresult(cdm::Exception(broken.exception)), text(aBody, aBytes));
        }
        return;
      }
      case kCdmMessage: {
        CdmMessageSay say;
        if (Cut(aBody, aBytes, &say) && say.sessionBytes <= aBytes) {
          mListener->SessionMessage(text(aBody, say.sessionBytes), ToMessageType(cdm::MessageType(say.type)),
                                    aBody + say.sessionBytes, aBytes - say.sessionBytes);
        }
        return;
      }
      case kCdmKeys: {
        CdmKeysSay say;
        if (!Cut(aBody, aBytes, &say) || say.sessionBytes > aBytes) {
          return;
        }
        nsCString session = text(aBody, say.sessionBytes);
        aBody += say.sessionBytes;
        aBytes -= say.sessionBytes;
        nsTArray<CDMKeyInfo> keys;
        CdmKey key;
        for (uint32_t i = 0; i < say.keys && Cut(aBody, aBytes, &key) && key.idBytes <= aBytes; i++) {
          CDMKeyInfo* info = keys.AppendElement();
          info->mKeyId.AppendElements(aBody, key.idBytes);
          info->mStatus = ToKeyStatus(cdm::KeyStatus(key.status));
          aBody += key.idBytes;
          aBytes -= key.idBytes;
        }
        mListener->SessionKeysChanged(session, keys);
        return;
      }
      case kCdmExpiration: {
        CdmExpirationSay say;
        if (Cut(aBody, aBytes, &say)) {
          mListener->SessionExpiration(text(aBody, aBytes), say.milliseconds ? double(say.milliseconds) : UnspecifiedNaN<double>());
        }
        return;
      }
      case kCdmClosed:
        mListener->SessionClosed(text(aBody, aBytes));
        return;
      case kCdmDecrypted: {
        CdmDone done = { cdm::kDecryptError, { 0, 0 } };
        Cut(aBody, aBytes, &done);
        const uint8_t* data = done.status == cdm::kSuccess ? mHelper->Look(aHead.instance, kCdmDecrypt, aHead.id, done.place) : nullptr;
        mListener->Decrypted(aHead.id, data ? Ok : done.status == cdm::kNoKey ? NoKeyErr : GenericErr, data, data ? done.place.size : 0);
        return;
      }
      case kCdmDecoderOpened: {
        CdmFlag status;
        mListener->DecoderOpened(aHead.id, Cut(aBody, aBytes, &status) && status.value == cdm::kSuccess);
        return;
      }
      case kCdmDecoded: {
        CdmPictureSay say;
        if (!Cut(aBody, aBytes, &say)) {
          say.status = cdm::kDecodeError;
        }
        CDMPicture picture;
        const bool good = say.status == cdm::kSuccess && Look(say, &picture);
        mListener->Decoded(aHead.id, good ? Ok : say.status == cdm::kNeedMoreData ? NeedsMore : say.status == cdm::kNoKey ? NoKeyErr : GenericErr,
                           good ? &picture : nullptr);
        return;
      }
    }
  }

  void Terminated()
  {
    mNumber = 0;
    if (mListener) {
      mListener->Terminated();
    }
  }

private:
  ~HelperTransport() { MOZ_ASSERT(!mListener, "Close() was not called"); }

  // Writes the sample with its map into a place of the shared memory.
  bool Put(MediaRawData* aSample, uint32_t aWhat, uint32_t aId, CdmPlace* aPlace)
  {
    const CryptoSample& crypto = aSample->mCrypto;
    // The module takes a sample without a vector for a clear one.
    const bool encrypted = HasEncryptedBytes(crypto);
    if (encrypted && (crypto.mIV.IsEmpty() || crypto.mKeyId.IsEmpty())) {
      return false;
    }
    CdmSample sample;
    sample.keyIdBytes = encrypted ? crypto.mKeyId.Length() : 0;
    sample.ivBytes = encrypted ? crypto.mIV.Length() : 0;
    sample.subsamples = encrypted ? std::min(crypto.mPlainSizes.Length(), crypto.mEncryptedSizes.Length()) : 0;
    sample.bytes = aSample->Size();
    sample.time = aSample->mTime;

    CheckedInt<uint32_t> bytes = sample.subsamples;
    bytes *= sizeof(CdmPiece);
    bytes += sizeof(sample);
    bytes += sample.keyIdBytes;
    bytes += sample.ivBytes;
    bytes += sample.bytes;
    uint8_t* at = bytes.isValid() ? mHelper->Take(bytes.value(), mNumber, aWhat, aId, aPlace) : nullptr;
    if (!at) {
      return false;
    }
    memcpy(at, &sample, sizeof(sample));
    at += sizeof(sample);
    memcpy(at, crypto.mKeyId.Elements(), sample.keyIdBytes);
    at += sample.keyIdBytes;
    memcpy(at, crypto.mIV.Elements(), sample.ivBytes);
    at += sample.ivBytes;
    for (uint32_t i = 0; i < sample.subsamples; i++) {
      CdmPiece piece = { crypto.mPlainSizes[i], crypto.mEncryptedSizes[i] };
      memcpy(at, &piece, sizeof(piece));
      at += sizeof(piece);
    }
    memcpy(at, aSample->Data(), sample.bytes);
    return true;
  }

  // The helper is another process: what it says of a picture is believed as
  // far as the shared memory goes.
  bool Look(const CdmPictureSay& aSay, CDMPicture* aPicture)
  {
    const uint8_t* at = mHelper->LookAtPicture(aSay.place);
    if (!at || !aSay.width || !aSay.height || aSay.width > 4096 || aSay.height > 4096) {
      return false;
    }
    for (uint32_t i = 0; i < 3; i++) {
      const uint32_t columns = i ? (aSay.width + 1) / 2 : aSay.width;
      const uint32_t rows = i ? (aSay.height + 1) / 2 : aSay.height;
      const CdmPlane& plane = aSay.planes[i];
      // Whole rows are read of it.
      if (plane.row < columns || uint64_t(plane.offset) + uint64_t(plane.row) * rows > aSay.place.size) {
        return false;
      }
      aPicture->mData[i] = at + plane.offset;
      aPicture->mStride[i] = plane.row;
    }
    aPicture->mWidth = aSay.width;
    aPicture->mHeight = aSay.height;
    aPicture->mTime = aSay.time;
    return true;
  }

  RefPtr<Helper> mHelper;
  CDMTransportListener* mListener;
  uint32_t mNumber;
};

// Switched off: no helper goes on with the module, whoever plays.
static void
WidevineSwitched(const char*, void*)
{
  if (!sHelpers || Preferences::GetBool("media.eme.widevine.enabled", false)) {
    return;
  }
  for (auto& each : sHelpers->mAll) {
    if (IsWidevineKeySystem(each.mKeySystem)) {
      RefPtr<Helper> helper = each.mHelper;
      nsCOMPtr<nsIRunnable> task = NS_NewRunnableFunction([helper] () { helper->Stop(); });
      helper->Thread()->Dispatch(task.forget(), NS_DISPATCH_NORMAL);
    }
  }
}

/* static */ already_AddRefed<Helper>
Helper::Get(const nsACString& aPath, const nsAString& aKeySystem)
{
  MOZ_ASSERT(NS_IsMainThread());
  if (sHelpers) {
    for (auto& each : sHelpers->mAll) {
      if (each.mPath == aPath && each.mKeySystem == aKeySystem) {
        return do_AddRef(each.mHelper);
      }
    }
  }

  std::vector<std::string> command;
  // A test's own words for the helper on a computer that cannot run it itself.
  if (const char* words = getenv("JIHAD_CDM_COMMAND")) {
    nsAutoCString all(words);
    char* rest = all.BeginWriting();
    while (char* word = strtok_r(rest, " ", &rest)) {
      command.push_back(word);
    }
  } else {
    nsCOMPtr<nsIFile> dir;
    nsAutoCString path;
    if (NS_FAILED(NS_GetSpecialDirectory(NS_GRE_DIR, getter_AddRefs(dir))) ||
        NS_FAILED(dir->AppendNative(nsDependentCString(kRuntime))) || NS_FAILED(dir->GetNativePath(path))) {
      return nullptr;
    }
    const std::string runtime(path.get());
    command = { runtime + "/" + kLoader, "--library-path", runtime, runtime + "/" + kHelper };
  }
  if (command.empty() || access(command[0].c_str(), X_OK)) {
    return nullptr;
  }
  command.push_back(nsCString(aPath).get());
  command.push_back("--system");
  command.push_back(NS_ConvertUTF16toUTF8(aKeySystem).get());

  if (!sHelpers) {
    sHelpers = new Helpers();
    ClearOnShutdown(&sHelpers, ShutdownPhase::Shutdown);
    Preferences::RegisterCallback(WidevineSwitched, "media.eme.widevine.enabled");
  }
  RefPtr<Helper> helper = new Helper(Move(command));
  sHelpers->mAll.AppendElement(Helpers::Each{ nsCString(aPath), nsString(aKeySystem), helper });
  return helper.forget();
}

uint32_t
Helper::Join(HelperTransport* aTransport)
{
  if (mIdle) {
    mIdle->Cancel();
    mIdle = nullptr;
  }
  if (!mRun && !Start()) {
    return 0;
  }
  mTransports.Put(++mLastNumber, aTransport);
  return mLastNumber;
}

void
Helper::Leave(uint32_t aNumber)
{
  Send(kCdmClose, aNumber, 0);
  mTransports.Remove(aNumber);
  if (!mRun || mTransports.Count()) {
    return;
  }
  SayCount();
  mIdle = do_CreateInstance(NS_TIMER_CONTRACTID);
  if (!mIdle || NS_FAILED(mIdle->SetTarget(mPool)) ||
      NS_FAILED(mIdle->InitWithCallback(this, kIdleMs, nsITimer::TYPE_ONE_SHOT))) {
    End();
  }
}

void
Helper::SayCount()
{
  if (mCount.mSamples) {
    auto away = [this] (uint32_t aOfThousand) {
      uint64_t left = (uint64_t(mCount.mSamples) * aOfThousand + 999) / 1000;
      size_t i = 0;
      while (i < ArrayLength(mCount.mAway) - 1 && left > mCount.mAway[i]) {
        left -= mCount.mAway[i++];
      }
      return (i + 1) / 4.0;
    };
    fprintf(stderr, "[jihad-cdm] helper %d: %u samples decrypted, %u pictures decoded; %.0f bytes in the shared memory, %.0f in messages (%.1f %%); "
            "there and back within %.2f ms at the middle, %.2f ms at 99 of 100, %.2f ms at the longest\n",
            int(mRun->mWay.Pid()), mCount.mSamples, mCount.mPictures, double(mCount.mShared), double(mCount.mSaid),
            100.0 * mCount.mSaid / (mCount.mShared + mCount.mSaid), away(500), away(990), away(1000));
  }
  memset(&mCount, 0, sizeof(mCount));
}

bool
Helper::Start()
{
  RefPtr<HelperRun> run = new HelperRun();
  run->mStart = TimeStamp::Now();
  const char* const memory = "/tmp";
  struct statvfs room;
  if (!statvfs(memory, &room) && uint64_t(room.f_bavail) * room.f_frsize < kRoom) {
    fprintf(stderr, "[jihad-cdm] the helper is not started: %s is full\n", memory);
    return false;
  }
  if (!run->mWay.Start(mCommand, memory)) {
    fprintf(stderr, "[jihad-cdm] the helper is not started\n");
    return false;
  }
  Reader* reader = new Reader{ this, run };
  // It ends with the process it reads from, which nobody waits for here.
  if (!PR_CreateThread(PR_SYSTEM_THREAD, Read, reader, PR_PRIORITY_NORMAL, PR_GLOBAL_THREAD,
                       PR_UNJOINABLE_THREAD, 128 * 1024)) {
    delete reader;
    run->mWay.End();
    return false;
  }
  fprintf(stderr, "[jihad-cdm] helper %d started\n", int(run->mWay.Pid()));
  mRun = run;
  mPing = do_CreateInstance(NS_TIMER_CONTRACTID);
  if (mPing && (NS_FAILED(mPing->SetTarget(mPool)) ||
                NS_FAILED(mPing->InitWithCallback(this, kPingMs, nsITimer::TYPE_REPEATING_SLACK)))) {
    mPing = nullptr;
  }
  return true;
}

void
Helper::Ping()
{
  if (!mRun) {
    return;
  }
  if (!mPingSent.IsNull()) {
    if ((TimeStamp::Now() - mPingSent).ToMilliseconds() > kSilentMostMs) {
      fprintf(stderr, "[jihad-cdm] helper %d does not answer: it is ended\n", int(mRun->mWay.Pid()));
      Stop();
    }
    return;
  }
  if (mAskedSincePing) {
    mPingSent = TimeStamp::Now();
    Send(kCdmPing, 0, 0);
    mAskedSincePing = false;
  }
}

void
Helper::End()
{
  if (mIdle) {
    mIdle->Cancel();
    mIdle = nullptr;
  }
  if (mPing) {
    mPing->Cancel();
    mPing = nullptr;
  }
  mPingSent = TimeStamp();
  mAskedSincePing = false;
  if (!mRun) {
    return;
  }
  // The helper ends when its socket is closed, and so does its reader. The
  // memory goes with the run's last owner.
  shutdown(mRun->mWay.Socket(), SHUT_RDWR);
  mRun = nullptr;
  mGiven.Clear();
}

/* static */ void
Helper::Read(void* aReader)
{
  PR_SetCurrentThreadName("CDMHelperRead");
  UniquePtr<Reader> reader(static_cast<Reader*>(aReader));
  RefPtr<Helper> helper = reader->mHelper;
  RefPtr<HelperRun> run = reader->mRun;
  CdmHead head;
  const uint8_t* body;
  bool bad = false;
  while (!bad && run->mWay.Wait(-1)) {
    while (run->mWay.Next(&head, &body, &bad)) {
      nsTArray<uint8_t> copy;
      copy.AppendElements(body, head.bytes);
      const CdmHead said = head;
      nsCOMPtr<nsIRunnable> task = NS_NewRunnableFunction([helper, run, said, copy] () { helper->Heard(run, said, copy); });
      helper->Thread()->Dispatch(task.forget(), NS_DISPATCH_NORMAL);
    }
  }
  nsCOMPtr<nsIRunnable> task = NS_NewRunnableFunction([helper, run] () { helper->Gone(run); });
  helper->Thread()->Dispatch(task.forget(), NS_DISPATCH_NORMAL);

  shutdown(run->mWay.Socket(), SHUT_RDWR);
  const pid_t pid = run->mWay.Pid();
  int status = 0;
  pid_t ended = 0;
  for (int i = 0; i < 60 && !(ended = waitpid(pid, &status, WNOHANG)); i++) {
    usleep(50000);
  }
  if (!ended) {   // it does not hear
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
  }
  fprintf(stderr, "[jihad-cdm] helper %d ended (%s %d)\n", int(pid), WIFSIGNALED(status) ? "signal" : "exit",
          WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status));
}

const uint8_t*
Helper::Look(uint32_t aNumber, uint32_t aWhat, uint32_t aId, const CdmPlace& aAnswer)
{
  for (const Given& given : mGiven) {
    if (given.mNumber == aNumber && given.mWhat == aWhat && given.mId == aId) {
      return mRun ? mRun->mWay.Look(aAnswer, given.mPlace) : nullptr;
    }
  }
  return nullptr;
}

void
Helper::Give(uint32_t aNumber, uint32_t aWhat, uint32_t aId)
{
  for (size_t i = mGiven.Length(); i--;) {
    const Given& given = mGiven[i];
    if (given.mNumber == aNumber && (!aWhat || (given.mWhat == aWhat && given.mId == aId))) {
      if (aWhat == kCdmDecrypt || aWhat == kCdmDecode) {
        const double ms = (TimeStamp::Now() - given.mAsked).ToMilliseconds();
        mCount.mSamples++;
        mCount.mAway[std::min(size_t(ms * 4), ArrayLength(mCount.mAway) - 1)]++;
      }
      if (mRun) {
        mRun->mWay.Give(given.mPlace);
      }
      mGiven.RemoveElementAt(i);
    }
  }
}

void
Helper::Heard(HelperRun* aRun, const CdmHead& aHead, const nsTArray<uint8_t>& aBody)
{
  if (aRun != mRun) {
    return;
  }
  mCount.mSaid += sizeof(aHead) + aBody.Length();
  if (aHead.what == kCdmReady) {
    const uint8_t* body = aBody.Elements();
    uint32_t bytes = aBody.Length();
    CdmReadySay say = { 0, 0 };
    if (!Cut(body, bytes, &say) || say.wire != kCdmWireVersion) {
      fprintf(stderr, "[jihad-cdm] the helper speaks another version (%u)\n", say.wire);
      shutdown(mRun->mWay.Socket(), SHUT_RDWR);
      return;
    }
    fprintf(stderr, "[jihad-cdm] helper %d ready after %.0f ms: module %s\n", int(mRun->mWay.Pid()),
            (TimeStamp::Now() - mRun->mStart).ToMilliseconds(), nsCString(reinterpret_cast<const char*>(body), bytes).get());
    return;
  }
  if (aHead.what == kCdmPing) {
    mPingSent = TimeStamp();
    return;
  }
  if (aHead.what == kCdmEnded) {
    Give(aHead.instance, 0, 0);
    return;
  }
  RefPtr<HelperTransport> transport = mTransports.GetWeak(aHead.instance);
  if (transport) {
    transport->Heard(aHead, aBody.Elements(), aBody.Length());
  }
  if (aHead.what == kCdmDecrypted) {
    Give(aHead.instance, kCdmDecrypt, aHead.id);
  } else if (aHead.what == kCdmDecoded) {
    Give(aHead.instance, kCdmDecode, aHead.id);
    // The picture was copied, or nobody wants it any more.
    const uint8_t* body = aBody.Elements();
    uint32_t bytes = aBody.Length();
    CdmPictureSay say;
    if (Cut(body, bytes, &say) && say.status == cdm::kSuccess) {
      mCount.mPictures++;
      Send(kCdmPictureTaken, aHead.instance, 0, &say.place, sizeof(say.place));
    }
  } else if (aHead.what == kCdmPromiseKept || aHead.what == kCdmPromiseBroken) {
    Give(aHead.instance, kCdmUpdateSession, aHead.id);
  }
}

void
Helper::Gone(HelperRun* aRun)
{
  if (aRun != mRun) {
    return;
  }
  fprintf(stderr, "[jihad-cdm] the helper is gone, with %u in use\n", mTransports.Count());
  End();
  nsTArray<RefPtr<HelperTransport>> all;
  for (auto iter = mTransports.Iter(); !iter.Done(); iter.Next()) {
    all.AppendElement(iter.Data());
  }
  mTransports.Clear();
  for (auto& transport : all) {
    transport->Terminated();
  }
}

} // namespace

already_AddRefed<CDMTransport>
CreateHelperTransport(const nsACString& aPath, const nsAString& aKeySystem)
{
  RefPtr<Helper> helper = Helper::Get(aPath, aKeySystem);
  if (!helper) {
    return nullptr;
  }
  RefPtr<CDMTransport> transport = new HelperTransport(helper);
  return transport.forget();
}

} // namespace mozilla
