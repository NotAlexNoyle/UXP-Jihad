/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "EMEDecoderModule.h"

#include "MP4Decoder.h"
#include "MediaInfo.h"
#include "ImageContainer.h"
#include "MediaTimer.h"
#include "VPXDecoder.h"
#include "mozilla/Atomics.h"
#include "mozilla/CDMProxy.h"
#include "mozilla/Vector.h"
#include "mozilla/layers/KnowsCompositor.h"
#include "mp4_demuxer/AnnexB.h"

namespace mozilla {

// What the wrappers below do about keys. A sample whose key is not usable waits
// for it. A sample the module has no key for although it calls that key usable
// is given to it again after a pause: the module may have heard of a change
// that this side has not. After kRefusedMost of that it is an error.
class KeyedDecoder : public MediaDataDecoder
{
protected:
  KeyedDecoder(CDMProxy* aProxy, TaskQueue* aTaskQueue, MediaDataDecoderCallback* aCallback)
    : mCallback(aCallback)
    , mTaskQueue(aTaskQueue)
    , mProxy(aProxy)
  {
  }

  virtual void Advance() = 0;

  bool HasKeyOrAwaitsIt(const nsTArray<uint8_t>& aKeyId)
  {
    CDMCaps::AutoLock caps(mProxy->Capabilites());
    if (caps.IsKeyUsable(aKeyId)) {
      return true;
    }
    if (!mAwaited.Contains(aKeyId)) {
      mAwaited.AppendElement(aKeyId);
      RefPtr<KeyedDecoder> self(this);
      nsTArray<uint8_t> key(aKeyId);
      nsCOMPtr<nsIRunnable> task = NS_NewRunnableFunction([self, key] () { self->KeyCame(key); });
      caps.NotifyWhenKeyIdUsable(aKeyId, mTaskQueue, task.forget());
    }
    // Told for each sample: the reader forgets it with each picture it gets.
    mCallback->WaitingForKey();
    return false;
  }

  // The module had no key for aSample. False when that is an error now.
  bool MayAskAgain(const MediaRawData* aSample)
  {
    if (HasEncryptedBytes(aSample->mCrypto)) {
      CDMCaps::AutoLock caps(mProxy->Capabilites());
      if (!caps.IsKeyUsable(aSample->mCrypto.mKeyId)) {
        mRefusedSince = TimeStamp();
        return true;
      }
    }
    const TimeStamp now = TimeStamp::Now();
    if (mRefusedSince.IsNull()) {
      mRefusedSince = now;
    }
    if ((now - mRefusedSince).ToMilliseconds() > kRefusedMost) {
      return false;
    }
    if (!mPause.Exists()) {
      if (!mTimer) {
        mTimer = new MediaTimer();
      }
      mPause.Begin(mTimer->WaitUntil(now + TimeDuration::FromMilliseconds(kPause), __func__)->Then(
        mTaskQueue, __func__, this,
        &KeyedDecoder::PauseOver,
        &KeyedDecoder::PauseOver));
    }
    return true;
  }

  bool Pauses() const { return mPause.Exists(); }
  void KeyWorked() { mRefusedSince = TimeStamp(); }
  void ForgetPause()
  {
    mPause.DisconnectIfExists();
    mRefusedSince = TimeStamp();
  }

  MediaDataDecoderCallback* mCallback;
  RefPtr<TaskQueue> mTaskQueue;
  RefPtr<CDMProxy> mProxy;       // null after Shutdown()

private:
  static const uint32_t kPause = 100;
  static const uint32_t kRefusedMost = 3000;

  void KeyCame(const nsTArray<uint8_t>& aKeyId)
  {
    MOZ_ASSERT(mTaskQueue->IsCurrentThreadIn());
    mAwaited.RemoveElement(aKeyId);
    if (mProxy) {
      Advance();
    }
  }

  void PauseOver(bool)
  {
    MOZ_ASSERT(mTaskQueue->IsCurrentThreadIn());
    mPause.Complete();
    Advance();
  }

  nsTArray<nsTArray<uint8_t>> mAwaited;
  TimeStamp mRefusedSince;       // null when the module did not refuse
  RefPtr<MediaTimer> mTimer;
  MozPromiseRequestHolder<MediaTimerPromise> mPause;
};

// Decrypts samples and hands them to a decoder, in the order they came. A
// sample whose key is not usable waits for it, and every later sample, a clear
// one too, waits behind it. A clear sample does not go to the module: Widevine
// says of one that comes before its first key that it has no key for it.
//
// Everything here runs on the reader's task queue.
class EMEDecryptor : public KeyedDecoder {
  typedef MozPromiseRequestHolder<CDMProxy::DecryptPromise> DecryptRequest;

public:
  EMEDecryptor(MediaDataDecoder* aDecoder,
               MediaDataDecoderCallback* aCallback,
               CDMProxy* aProxy,
               TaskQueue* aTaskQueue)
    : KeyedDecoder(aProxy, aTaskQueue, aCallback)
    , mDecoder(aDecoder)
    , mDrainPending(false)
  {
  }

  RefPtr<InitPromise> Init() override
  {
    return mDecoder->Init();
  }

  void Input(MediaRawData* aSample) override
  {
    MOZ_ASSERT(mTaskQueue->IsCurrentThreadIn());
    if (!mDecoder) {
      return;
    }
    Place* place = mLine.AppendElement(new Place(aSample))->get();
    place->mClear = !HasEncryptedBytes(aSample->mCrypto);
    Advance();
  }

  void Flush() override
  {
    MOZ_ASSERT(mTaskQueue->IsCurrentThreadIn());
    LeaveLine();
    mDrainPending = false;
    mDecoder->Flush();
  }

  void Drain() override
  {
    MOZ_ASSERT(mTaskQueue->IsCurrentThreadIn());
    mDrainPending = true;
    Advance();
  }

  void Shutdown() override
  {
    MOZ_ASSERT(mTaskQueue->IsCurrentThreadIn());
    LeaveLine();
    mDecoder->Shutdown();
    mDecoder = nullptr;
    mProxy = nullptr;
    mCallback = nullptr;
  }

  bool IsHardwareAccelerated(nsACString& aFailureReason) const override
  {
    return mDecoder->IsHardwareAccelerated(aFailureReason);
  }

  const char* GetDescriptionName() const override
  {
    return mDecoder->GetDescriptionName();
  }

  void SetSeekThreshold(const media::TimeUnit& aTime) override
  {
    mDecoder->SetSeekThreshold(aTime);
  }

private:
  // A sample in the line to the decoder.
  struct Place {
    explicit Place(MediaRawData* aSample)
      : mSample(aSample)
      , mClear(false)
      , mSent(false)
    {
    }
    RefPtr<MediaRawData> mSample;
    bool mClear;
    bool mSent;
    DecryptRequest mRequest;
  };

  // Sends what can be decrypted, up to the first sample whose key is missing,
  // and hands on what is clear, up to the first sample that is not.
  void Advance() override
  {
    for (size_t i = 0; i < mLine.Length() && !Pauses(); i++) {
      Place* place = mLine[i];
      if (place->mClear || place->mSent) {
        continue;
      }
      if (!HasKeyOrAwaitsIt(place->mSample->mCrypto.mKeyId)) {
        break;
      }
      place->mSent = true;
      place->mRequest.Begin(mProxy->Decrypt(place->mSample)->Then(
        mTaskQueue, __func__, this,
        &EMEDecryptor::Decrypted,
        &EMEDecryptor::Decrypted));
    }

    while (!mLine.IsEmpty() && mLine[0]->mClear) {
      RefPtr<MediaRawData> sample = mLine[0]->mSample;
      mLine.RemoveElementAt(0);
      if (sample->mCrypto.mValid) {
        // Its decoder is to take it for what it is now.
        nsAutoPtr<MediaRawDataWriter> writer(sample->CreateWriter());
        writer->mCrypto = CryptoSample();
      }
      mDecoder->Input(sample);
    }

    if (mDrainPending && mLine.IsEmpty()) {
      mDrainPending = false;
      mDecoder->Drain();
    }
  }

  void Decrypted(const DecryptResult& aResult)
  {
    MOZ_ASSERT(mTaskQueue->IsCurrentThreadIn());
    size_t i = 0;
    while (i < mLine.Length() && mLine[i]->mSample != aResult.mSample) {
      i++;
    }
    MOZ_RELEASE_ASSERT(i < mLine.Length(), "Disconnected decrypts do not come here");
    Place* place = mLine[i];
    place->mRequest.Complete();

    if (aResult.mStatus == NoKeyErr) {
      // The key went after the sample was sent. The sample waits where it is
      // in the line.
      if (!MayAskAgain(place->mSample)) {
        mCallback->Error(MediaResult(NS_ERROR_DOM_MEDIA_FATAL_ERR,
                                     RESULT_DETAIL("a usable key does not decrypt")));
        return;
      }
      place->mSent = false;
      Advance();
      return;
    }
    if (aResult.mStatus != Ok) {
      mCallback->Error(MediaResult(NS_ERROR_DOM_MEDIA_FATAL_ERR,
                                   RESULT_DETAIL("decrypt status %u", uint32_t(aResult.mStatus))));
      return;
    }

    KeyWorked();
    place->mClear = true;
    Advance();
  }

  // The samples are the reader's copies: it does not come back to them.
  void LeaveLine()
  {
    for (auto& place : mLine) {
      place->mRequest.DisconnectIfExists();
    }
    mLine.Clear();
    ForgetPause();
  }

  // Null after Shutdown().
  RefPtr<MediaDataDecoder> mDecoder;
  nsTArray<nsAutoPtr<Place>> mLine;
  bool mDrainPending;
};

// The module's own picture decoder, for a module that does not hand out what it
// decrypts. Samples go to it in the order they came, clear ones too, no more
// than kAhead before their answers. A sample whose key is not usable waits for
// it, and every later one behind it.
//
// Everything here runs on the reader's task queue.
class EMEVideoDecoder : public KeyedDecoder {
  typedef MozPromiseRequestHolder<CDMProxy::OpenDecoderPromise> OpenRequest;
  typedef MozPromiseRequestHolder<CDMProxy::DecodePromise> DecodeRequest;

public:
  EMEVideoDecoder(const CreateDecoderParams& aParams, const CDMDecoderConfig& aConfig, CDMProxy* aProxy)
    : KeyedDecoder(aProxy, AbstractThread::GetCurrent()->AsTaskQueue(), aParams.mCallback)
    , mInfo(aParams.VideoConfig())
    , mConfig(aConfig)
    , mImageContainer(aParams.mImageContainer)
    , mKnowsCompositor(aParams.mKnowsCompositor)
    , mDecoder(0)
    , mRun(0)
    , mUnanswered(0)
    , mDrainPending(false)
  {
  }

  RefPtr<InitPromise> Init() override
  {
    RefPtr<InitPromise> promise = mInitPromise.Ensure(__func__);
    mOpenRequest.Begin(mProxy->OpenDecoder(mConfig, &mDecoder)->Then(
      mTaskQueue, __func__, this,
      &EMEVideoDecoder::Opened,
      &EMEVideoDecoder::Opened));
    return promise;
  }

  void Input(MediaRawData* aSample) override
  {
    MOZ_ASSERT(mTaskQueue->IsCurrentThreadIn());
    if (!mProxy) {
      return;
    }
    if (mConfig.mCodec == CDMDecoderConfig::H264 && !ToStartCodes(aSample)) {
      mCallback->Error(MediaResult(NS_ERROR_DOM_MEDIA_DECODE_ERR,
                                   RESULT_DETAIL("the units of a sample are not found")));
      return;
    }
    mLine.AppendElement(aSample);
    mUnanswered++;
    Advance();
  }

  void Flush() override
  {
    MOZ_ASSERT(mTaskQueue->IsCurrentThreadIn());
    LeaveLine();
    mDrainPending = false;
    mProxy->ResetDecoder(mDecoder);
  }

  void Drain() override
  {
    MOZ_ASSERT(mTaskQueue->IsCurrentThreadIn());
    mDrainPending = true;
    Advance();
  }

  void Shutdown() override
  {
    MOZ_ASSERT(mTaskQueue->IsCurrentThreadIn());
    LeaveLine();
    mOpenRequest.DisconnectIfExists();
    mInitPromise.RejectIfExists(NS_ERROR_DOM_MEDIA_CANCELED, __func__);
    if (mProxy) {
      mProxy->CloseDecoder(mDecoder);
      mProxy = nullptr;
    }
    mCallback = nullptr;
  }

  const char* GetDescriptionName() const override
  {
    return "content decryption module video decoder";
  }

private:
  static const uint32_t kAhead = 2;

  // What a picture is told of beside its time.
  struct About { int64_t mTime; int64_t mDuration; int64_t mOffset; int64_t mTimecode; bool mKeyframe; };

  // A sample at the module, or none: a picture that is asked of it at the end.
  struct Sent {
    explicit Sent(MediaRawData* aSample) : mSample(aSample) {}
    RefPtr<MediaRawData> mSample;
    DecodeRequest mRequest;
  };

  void Opened(bool aSuccess)
  {
    mOpenRequest.Complete();
    if (aSuccess) {
      mInitPromise.Resolve(TrackInfo::kVideoTrack, __func__);
    } else {
      mInitPromise.Reject(MediaResult(NS_ERROR_DOM_MEDIA_FATAL_ERR,
                                      RESULT_DETAIL("the module has no decoder for this")), __func__);
    }
  }

  void Advance() override
  {
    // What was refused for its key is sent again once all of it is back.
    while (mLost.IsEmpty() && !Pauses() && mSent.Length() < kAhead && !mLine.IsEmpty()) {
      MediaRawData* sample = mLine[0];
      if (HasEncryptedBytes(sample->mCrypto) && !HasKeyOrAwaitsIt(sample->mCrypto.mKeyId)) {
        break;
      }
      mAbout.AppendElement(About{ sample->mTime, sample->mDuration, sample->mOffset, sample->mTimecode, sample->mKeyframe });
      Send(sample);
      mLine.RemoveElementAt(0);
    }
    if (mDrainPending && mLost.IsEmpty() && mLine.IsEmpty() && mSent.IsEmpty()) {
      Send(nullptr);
    }
    // The reader hears once for each sample that there is room for another.
    while (mUnanswered && !mDrainPending && mLost.IsEmpty() && mLine.IsEmpty() && mSent.Length() < kAhead) {
      mUnanswered--;
      mCallback->InputExhausted();
    }
  }

  void Send(MediaRawData* aSample)
  {
    Sent* sent = mSent.AppendElement(new Sent(aSample))->get();
    const VideoInfo info = mInfo;
    RefPtr<layers::ImageContainer> container = mImageContainer;
    RefPtr<layers::KnowsCompositor> compositor = mKnowsCompositor;
    sent->mRequest.Begin(mProxy->Decode(mDecoder, mRun, aSample,
      [info, container, compositor] (const CDMPicture& aPicture) { return Copy(info, container, compositor, aPicture); })->Then(
        mTaskQueue, __func__, this,
        &EMEVideoDecoder::Decoded,
        &EMEVideoDecoder::Decoded));
  }

  // On the transport's thread: the module's picture is gone afterwards.
  static already_AddRefed<MediaData>
  Copy(const VideoInfo& aInfo, layers::ImageContainer* aContainer, layers::KnowsCompositor* aCompositor, const CDMPicture& aPicture)
  {
    VideoData::YCbCrBuffer buffer;
    for (uint32_t i = 0; i < 3; i++) {
      VideoData::YCbCrBuffer::Plane& plane = buffer.mPlanes[i];
      plane.mData = const_cast<uint8_t*>(aPicture.mData[i]);
      plane.mStride = aPicture.mStride[i];
      plane.mWidth = i ? (aPicture.mWidth + 1) / 2 : aPicture.mWidth;
      plane.mHeight = i ? (aPicture.mHeight + 1) / 2 : aPicture.mHeight;
      plane.mOffset = plane.mSkip = 0;
    }
    VideoInfo info = aInfo;
    RefPtr<VideoData> data = VideoData::CreateAndCopyData(info, aContainer, 0, aPicture.mTime, 0, buffer, false, -1,
                                                          info.ScaledImageRect(aPicture.mWidth, aPicture.mHeight), aCompositor);
    return data.forget();
  }

  void Decoded(const DecodeResult& aResult)
  {
    MOZ_ASSERT(mTaskQueue->IsCurrentThreadIn());
    // The answers come in the order of the questions.
    nsAutoPtr<Sent> sent(mSent[0].forget());
    mSent.RemoveElementAt(0);
    sent->mRequest.Complete();

    switch (aResult.mStatus) {
      case Ok: {
        for (size_t i = 0; i < mAbout.Length(); i++) {
          const About& about = mAbout[i];
          if (about.mTime == aResult.mPicture->mTime) {
            aResult.mPicture->mDuration = about.mDuration;
            aResult.mPicture->mOffset = about.mOffset;
            aResult.mPicture->mTimecode = about.mTimecode;
            aResult.mPicture->mKeyframe = about.mKeyframe;
            mAbout.RemoveElementAt(i);
            break;
          }
        }
        KeyWorked();
        mCallback->Output(aResult.mPicture);
        break;
      }
      case NoKeyErr:
        // The key went after the sample was sent. Those sent after it come back
        // the same way; then all of them wait where they were in the line. To
        // the question for the pictures left over it says that there is none.
        if (sent->mSample) {
          mLost.AppendElement(sent->mSample);
          break;
        }
        // fall through
      case NeedsMore:
        if (sent->mSample) {
          KeyWorked();
        } else {
          mDrainPending = false;
          mAbout.Clear();
          for (; mUnanswered; mUnanswered--) {
            mCallback->InputExhausted();
          }
          mCallback->DrainComplete();
        }
        break;
      default:
        mCallback->Error(MediaResult(NS_ERROR_DOM_MEDIA_DECODE_ERR,
                                     RESULT_DETAIL("the module does not decode (%u)", uint32_t(aResult.mStatus))));
        return;
    }

    if (!mLost.IsEmpty() && mSent.IsEmpty()) {
      if (!MayAskAgain(mLost[0])) {
        mCallback->Error(MediaResult(NS_ERROR_DOM_MEDIA_FATAL_ERR,
                                     RESULT_DETAIL("a usable key does not decrypt")));
        return;
      }
      mAbout.TruncateLength(mAbout.Length() - std::min(mAbout.Length(), mLost.Length()));
      mLine.InsertElementsAt(0, mLost);
      mLost.Clear();
      mRun++;
    }
    Advance();
  }

  void LeaveLine()
  {
    ForgetPause();
    for (auto& sent : mSent) {
      sent->mRequest.DisconnectIfExists();
    }
    mSent.Clear();
    mLine.Clear();
    mLost.Clear();
    mAbout.Clear();
    mUnanswered = 0;
    mRun++;
  }

  // An MP4 file has each unit of an H.264 sample behind its length, and the
  // parameter sets beside the samples. A decoder of a module's takes each unit
  // behind a start code, and the sets before a picture that needs no other.
  // What is encrypted is moved as it is: the lengths are always clear, and four
  // bytes long here (H264Converter).
  bool ToStartCodes(MediaRawData* aSample)
  {
    const MediaByteBuffer* extra = mInfo.mExtraData;
    const uint32_t lengthBytes = 4;
    const uint8_t* const data = aSample->Data();
    const size_t size = aSample->Size();
    const bool encrypted = HasEncryptedBytes(aSample->mCrypto);
    CryptoSample crypto = aSample->mCrypto;
    const size_t pieces = std::min(crypto.mPlainSizes.Length(), crypto.mEncryptedSizes.Length());
    if (encrypted && !pieces) {
      return false;
    }

    Vector<uint8_t> units;
    if (!units.reserve(size + 256)) {
      return false;
    }
    if (aSample->mKeyframe && extra) {
      RefPtr<MediaByteBuffer> sets = mp4_demuxer::AnnexB::ConvertExtraDataToAnnexB(extra);
      if (!units.append(sets->Elements(), sets->Length())) {
        return false;
      }
    }
    const size_t before = units.length();

    size_t at = 0;
    size_t piece = 0;
    size_t pieceAt = 0;
    while (size - at > lengthBytes) {
      if (encrypted) {
        const nsTArray<uint32_t>* const cipher = &aSample->mCrypto.mEncryptedSizes;
        while (piece < pieces && at >= pieceAt + aSample->mCrypto.mPlainSizes[piece] + (*cipher)[piece]) {
          pieceAt += aSample->mCrypto.mPlainSizes[piece] + (*cipher)[piece];
          piece++;
        }
        if (piece == pieces || at + lengthBytes > pieceAt + aSample->mCrypto.mPlainSizes[piece]) {
          return false;
        }
      }
      uint32_t unit = 0;
      for (uint32_t i = 0; i < lengthBytes; i++) {
        unit = unit << 8 | data[at + i];
      }
      if (unit > size - at - lengthBytes) {
        return false;
      }
      static const uint8_t kStartCode[] = { 0, 0, 0, 1 };
      if (!units.append(kStartCode, 4) || !units.append(data + at + lengthBytes, unit)) {
        return false;
      }
      at += lengthBytes + unit;
    }
    if (!units.append(data + at, size - at)) {
      return false;
    }

    if (encrypted && before) {
      crypto.mPlainSizes.InsertElementAt(0, before);
      crypto.mEncryptedSizes.InsertElementAt(0, 0);
    }
    nsAutoPtr<MediaRawDataWriter> writer(aSample->CreateWriter());
    writer->mCrypto = crypto;
    return writer->Replace(units.begin(), units.length());
  }

  const VideoInfo mInfo;
  const CDMDecoderConfig mConfig;
  RefPtr<layers::ImageContainer> mImageContainer;
  RefPtr<layers::KnowsCompositor> mKnowsCompositor;
  uint32_t mDecoder;
  uint32_t mRun;
  MozPromiseHolder<InitPromise> mInitPromise;
  OpenRequest mOpenRequest;
  nsTArray<RefPtr<MediaRawData>> mLine;
  nsTArray<nsAutoPtr<Sent>> mSent;
  nsTArray<RefPtr<MediaRawData>> mLost;
  nsTArray<About> mAbout;        // of the samples whose picture has not come
  uint32_t mUnanswered;          // samples the reader has not heard of
  bool mDrainPending;
};

// The decoder for a film whose module decodes the pictures itself. As long as
// the pictures are clear the engine's own decoder takes them: that one may be
// hardware, and the module may be busy with a licence for seconds. From the
// first encrypted picture on the module's decoder takes all of them. There is
// no way back.
//
// Everything runs on the reader's task queue, but for what the engine's decoder
// says: that may come from any thread and goes straight on to the reader.
class EMELeadDecoder : public MediaDataDecoder, public MediaDataDecoderCallback {
public:
  EMELeadDecoder(const CreateDecoderParams& aParams, const CDMDecoderConfig& aConfig, CDMProxy* aProxy, PDMFactory* aPDM)
    : mInfo(aParams.VideoConfig())
    , mConfig(aConfig)
    , mImageContainer(aParams.mImageContainer)
    , mKnowsCompositor(aParams.mKnowsCompositor)
    , mDecodeQueue(aParams.mTaskQueue)
    , mOptions(aParams.mOptions)
    , mCallback(aParams.mCallback)
    , mTaskQueue(AbstractThread::GetCurrent()->AsTaskQueue())
    , mProxy(aProxy)
    , mPDM(aPDM)
    , mModule(false)
    , mLeadEnds(false)
    , mNeedsKeyframe(false)
    , mDrainPending(false)
    , mRun(0)
  {
  }

  RefPtr<InitPromise> Init() override
  {
    // The first sample tells which decoder it is to be.
    return InitPromise::CreateAndResolve(TrackInfo::kVideoTrack, __func__);
  }

  void Input(MediaRawData* aSample) override
  {
    MOZ_ASSERT(mTaskQueue->IsCurrentThreadIn());
    mLine.AppendElement(aSample);
    Advance();
  }

  void Flush() override
  {
    MOZ_ASSERT(mTaskQueue->IsCurrentThreadIn());
    mLine.Clear();
    mDrainPending = false;
    if (mDecoder && !mOpening.Exists()) {
      mDecoder->Flush();
    }
    mLeadEnds = false;
    mRun++;
  }

  void Drain() override
  {
    MOZ_ASSERT(mTaskQueue->IsCurrentThreadIn());
    mDrainPending = true;
    Advance();
  }

  void Shutdown() override
  {
    MOZ_ASSERT(mTaskQueue->IsCurrentThreadIn());
    mLine.Clear();
    mOpening.DisconnectIfExists();
    if (mDecoder) {
      mDecoder->Shutdown();
      mDecoder = nullptr;
    }
    mRun++;
    mProxy = nullptr;
    mPDM = nullptr;
    mCallback = nullptr;
  }

  bool IsHardwareAccelerated(nsACString& aFailureReason) const override
  {
    return mDecoder && mDecoder->IsHardwareAccelerated(aFailureReason);
  }

  const char* GetDescriptionName() const override
  {
    return mDecoder ? mDecoder->GetDescriptionName() : "decoder of a protected film";
  }

  void SetSeekThreshold(const media::TimeUnit& aTime) override
  {
    if (mDecoder && !mOpening.Exists()) {
      mDecoder->SetSeekThreshold(aTime);
    } else {
      mThreshold = Some(aTime);
    }
  }

  // MediaDataDecoderCallback, for the engine's decoder
  void Output(MediaData* aData) override { mCallback->Output(aData); }
  void Error(const MediaResult& aError) override { mCallback->Error(aError); }
  void InputExhausted() override { mCallback->InputExhausted(); }
  void ReleaseMediaResources() override { mCallback->ReleaseMediaResources(); }
  bool OnReaderTaskQueue() override { return mCallback->OnReaderTaskQueue(); }
  void DrainComplete() override
  {
    RefPtr<EMELeadDecoder> self(this);
    const uint32_t run = mRun;
    nsCOMPtr<nsIRunnable> task = NS_NewRunnableFunction([self, run] () {
      if (run == self->mRun) {
        self->Drained();
      }
    });
    mTaskQueue->Dispatch(task.forget());
  }

private:
  void Advance()
  {
    while (!mOpening.Exists() && !mLeadEnds && !mLine.IsEmpty()) {
      RefPtr<MediaRawData> sample = mLine[0];
      const bool encrypted = HasEncryptedBytes(sample->mCrypto);
      if (!mDecoder) {
        Open(encrypted);
        continue;
      }
      if (encrypted && !mModule) {
        // What the engine's decoder still has is shown first.
        mLeadEnds = true;
        mDecoder->Drain();
        return;
      }
      mLine.RemoveElementAt(0);
      if (mNeedsKeyframe && !sample->mKeyframe) {
        // It needs pictures that the module has not seen.
        mCallback->InputExhausted();
        continue;
      }
      mNeedsKeyframe = false;
      if (!mModule && sample->mCrypto.mValid) {
        nsAutoPtr<MediaRawDataWriter> writer(sample->CreateWriter());
        writer->mCrypto = CryptoSample();
      }
      mDecoder->Input(sample);
    }
    if (mDrainPending && !mOpening.Exists() && !mLeadEnds) {
      mDrainPending = false;
      if (mDecoder) {
        mDecoder->Drain();
      } else {
        mCallback->DrainComplete();
      }
    }
  }

  void Open(bool aModule)
  {
    if (!aModule) {
      mDecoder = mPDM->CreateDecoder({
        mInfo,
        mDecodeQueue.get(),
        static_cast<MediaDataDecoderCallback*>(this),
        mImageContainer.get(),
        mKnowsCompositor.get(),
        mOptions
      });
    }
    mModule = !mDecoder;
    if (mModule) {
      mDecoder = new EMEVideoDecoder({ mInfo, mCallback, mImageContainer.get(), mKnowsCompositor.get() }, mConfig, mProxy);
    }
    mNeedsKeyframe = true;
    mOpening.Begin(mDecoder->Init()->Then(
      mTaskQueue, __func__, this,
      &EMELeadDecoder::Opened,
      &EMELeadDecoder::NotOpened));
  }

  void Opened(TrackInfo::TrackType)
  {
    mOpening.Complete();
    if (mThreshold.isSome()) {
      mDecoder->SetSeekThreshold(mThreshold.ref());
      mThreshold.reset();
    }
    Advance();
  }

  void NotOpened(const MediaResult& aError)
  {
    mOpening.Complete();
    if (mModule) {
      mCallback->Error(aError);
      return;
    }
    mDecoder->Shutdown();
    mDecoder = nullptr;
    Open(true);
  }

  void Drained()
  {
    if (!mLeadEnds) {
      mCallback->DrainComplete();
      return;
    }
    mLeadEnds = false;
    mDecoder->Shutdown();
    mDecoder = nullptr;
    Advance();
  }

  const VideoInfo mInfo;
  const CDMDecoderConfig mConfig;
  RefPtr<layers::ImageContainer> mImageContainer;
  RefPtr<layers::KnowsCompositor> mKnowsCompositor;
  RefPtr<TaskQueue> mDecodeQueue;
  const CreateDecoderParams::OptionSet mOptions;
  MediaDataDecoderCallback* mCallback;
  RefPtr<TaskQueue> mTaskQueue;
  RefPtr<CDMProxy> mProxy;             // null after Shutdown(), and
  RefPtr<PDMFactory> mPDM;             // so is this
  RefPtr<MediaDataDecoder> mDecoder;   // the engine's, or
  bool mModule;                        // the module's
  MozPromiseRequestHolder<InitPromise> mOpening;
  nsTArray<RefPtr<MediaRawData>> mLine;
  Maybe<media::TimeUnit> mThreshold;
  bool mLeadEnds;                      // the engine's is asked for its last pictures
  bool mNeedsKeyframe;
  bool mDrainPending;
  Atomic<uint32_t> mRun;
};

EMEDecoderModule::EMEDecoderModule(CDMProxy* aProxy, PDMFactory* aPDM)
  : mProxy(aProxy)
  , mPDM(aPDM)
{
}

EMEDecoderModule::~EMEDecoderModule()
{
}

already_AddRefed<MediaDataDecoder>
EMEDecoderModule::CreateDecryptingDecoder(const CreateDecoderParams& aParams)
{
  MOZ_ASSERT(aParams.mConfig.mCrypto.mValid);

  RefPtr<MediaDataDecoder> decoder(mPDM->CreateDecoder(aParams));
  if (!decoder) {
    return nullptr;
  }

  RefPtr<MediaDataDecoder> decryptor(
    new EMEDecryptor(decoder, aParams.mCallback, mProxy,
                     AbstractThread::GetCurrent()->AsTaskQueue()));
  return decryptor.forget();
}

already_AddRefed<MediaDataDecoder>
EMEDecoderModule::CreateVideoDecoder(const CreateDecoderParams& aParams)
{
  if (mProxy->DecodesPictures()) {
    const VideoInfo& info = aParams.VideoConfig();
    const MediaByteBuffer* extra = info.mExtraData;
    CDMDecoderConfig config = { CDMDecoderConfig::H264, 0, uint32_t(info.mImage.width), uint32_t(info.mImage.height) };
    if (MP4Decoder::IsH264(info.mMimeType)) {
      config.mProfile = extra && extra->Length() > 1 ? (*extra)[1] : 0;
    } else {
      config.mCodec = VPXDecoder::IsVP8(info.mMimeType) ? CDMDecoderConfig::VP8 : CDMDecoderConfig::VP9;
    }
    RefPtr<MediaDataDecoder> decoder(new EMELeadDecoder(aParams, config, mProxy, mPDM));
    return decoder.forget();
  }
  return CreateDecryptingDecoder(aParams);
}

already_AddRefed<MediaDataDecoder>
EMEDecoderModule::CreateAudioDecoder(const CreateDecoderParams& aParams)
{
  return CreateDecryptingDecoder(aParams);
}

PlatformDecoderModule::ConversionRequired
EMEDecoderModule::DecoderNeedsConversion(const TrackInfo& aConfig) const
{
  if (aConfig.IsVideo() && MP4Decoder::IsH264(aConfig.mMimeType)) {
    return ConversionRequired::kNeedAVCC;
  } else {
    return ConversionRequired::kNeedNone;
  }
}

bool
EMEDecoderModule::SupportsMimeType(const nsACString& aMimeType,
                                   DecoderDoctorDiagnostics* aDiagnostics) const
{
  if (mProxy->DecodesPictures() && StringBeginsWith(aMimeType, NS_LITERAL_CSTRING("video/")) &&
      !MP4Decoder::IsH264(aMimeType) && !VPXDecoder::IsVPX(aMimeType)) {
    return false;
  }
  return mPDM->SupportsMimeType(aMimeType, aDiagnostics);
}

} // namespace mozilla
