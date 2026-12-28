/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "WebrtcMediaDataDecoderCodec.h"

#include "CSFLog.h"
#include "ImageContainer.h"
#include "Layers.h"
#include "MediaData.h"
#include "MediaInfo.h"
#include "PDMFactory.h"
#include "PlatformDecoderModule.h"
#include "VideoUtils.h"
#include "mozilla/AbstractThread.h"
#include "mozilla/Atomics.h"
#include "mozilla/Mutex.h"
#include "mozilla/SharedThreadPool.h"
#include "mozilla/TaskQueue.h"
#include "mozilla/layers/ImageBridgeChild.h"
#include "webrtc/common_video/h264/sps_vui_rewriter.h"
#include "webrtc/common_video/interface/native_handle.h"
#include "webrtc/modules/video_coding/codecs/interface/video_codec_interface.h"
#include "webrtc/modules/video_coding/codecs/interface/video_error_codes.h"

namespace mozilla {

static const char* kDecoderLog = "WebrtcMediaDataDecoder";

// A finished picture on its way to the screen (VideoConduit's DeliverFrame
// looks for the layers::Image in the handle).
class ImageNativeHandle final : public webrtc::NativeHandle
{
public:
  explicit ImageNativeHandle(layers::Image* aImage)
    : mImage(aImage)
    , mCount(0)
  {}
  int32_t AddRef() override { return ++mCount; }
  int32_t Release() override
  {
    const int32_t count = --mCount;
    if (!count) {
      delete this;
    }
    return count;
  }
  void* GetHandle() override { return mImage.get(); }

private:
  ~ImageNativeHandle() {}
  RefPtr<layers::Image> mImage;
  Atomic<int32_t> mCount;
};

class WebrtcMediaDataDecoder::Core final : public MediaDataDecoderCallback
{
public:
  NS_INLINE_DECL_THREADSAFE_REFCOUNTING(Core)

  Core()
    : mTaskQueue(new TaskQueue(
        GetMediaThreadPool(MediaThreadType::PLATFORM_DECODER)))
    , mContainer(layers::LayerManager::CreateImageContainer(
        layers::ImageContainer::ASYNCHRONOUS))
    , mFactory(new PDMFactory())
    , mLock("WebrtcMediaDataDecoder")
    , mWhich(0)
    , mNeedKey(true)
    , mWaiting(0)
  {
    memset(mTimes, 0, sizeof(mTimes));
  }

  void SetCallback(webrtc::DecodedImageCallback* aCallback)
  {
    MutexAutoLock lock(mLock);
    mCallback = aCallback;
  }

  // The conduit's decoding thread.
  void Begin(uint32_t aWidth, uint32_t aHeight)
  {
    mNeedKey = true;
    RefPtr<Core> self = this;
    Queue(NS_NewRunnableFunction([self, aWidth, aHeight]() {
      self->CloseDecoder();
      self->mInfo = VideoInfo(aWidth, aHeight);
      self->mInfo.mMimeType = "video/avc";
    }));
  }

  int32_t Picture(const webrtc::EncodedImage& aImage, int64_t aRenderTimeMs)
  {
    const bool key = aImage._frameType == webrtc::kKeyFrame;
    if (mNeedKey) {
      // Nothing can be made of what builds on a picture that is not there. The
      // answer makes the conduit ask the far side for a key picture.
      if (!key || !aImage._completeFrame) {
        return WEBRTC_VIDEO_CODEC_ERROR;
      }
    }
    if (mWaiting >= kMaxWaiting) {
      // The decoder is that far behind: on from the next key picture.
      CSFLogError(kDecoderLog, "%u pictures wait: on from the next key picture",
                  uint32_t(mWaiting));
      mNeedKey = true;
      return WEBRTC_VIDEO_CODEC_ERROR;
    }
    // A stream whose headers do not say that its pictures come in the order
    // they are shown makes a decoder hold back as many as its level allows:
    // the TouchPad's 8 to 11, a third of a second. In a call none is out of
    // order.
    std::vector<uint8_t> stream;
    const bool rewritten = key &&
      webrtc::RewriteSpsVuiInAnnexB(aImage._buffer, aImage._length, &stream);
    RefPtr<MediaRawData> sample = rewritten
      ? new MediaRawData(stream.data(), stream.size())
      : new MediaRawData(aImage._buffer, aImage._length);
    if (!sample->Data()) {
      return WEBRTC_VIDEO_CODEC_MEMORY;
    }
    {
      MutexAutoLock lock(mLock);
      // The decoders want times that only grow; the stream's own go round.
      mTime += mHaveTime
        ? std::max<int64_t>(1, int64_t(int32_t(aImage._timeStamp - mTimestamp))
                                 * 1000 / 90)
        : 1;
      mHaveTime = true;
      mTimestamp = aImage._timeStamp;
      Time& time = mTimes[mNextTime++ % kTimes];
      time.mUs = mTime;
      time.mTimestamp = aImage._timeStamp;
      time.mRenderMs = aRenderTimeMs;
      sample->mTime = mTime;
      sample->mTimecode = mTime;
      sample->mDuration = 33333;
    }
    sample->mKeyframe = key;
    mNeedKey = false;
    mWaiting++;
    RefPtr<Core> self = this;
    Queue(NS_NewRunnableFunction([self, sample]() {
      self->mSamples.AppendElement(sample);
      self->Next();
    }));
    return WEBRTC_VIDEO_CODEC_OK;
  }

  void End()
  {
    mNeedKey = true;
    RefPtr<Core> self = this;
    Queue(NS_NewRunnableFunction([self]() { self->CloseDecoder(); }));
  }

  // The last word: after what was dispatched before it, the queue ends.
  void Shutdown()
  {
    SetCallback(nullptr);
    End();
    mTaskQueue->BeginShutdown();
  }

  // MediaDataDecoderCallback
  void Output(MediaData* aData) override
  {
    if (aData->mType != MediaData::VIDEO_DATA) {
      return;
    }
    VideoData* video = aData->As<VideoData>();
    if (!video->mImage) {
      return;
    }
    MutexAutoLock lock(mLock);
    const Time* time = nullptr;
    for (const Time& one : mTimes) {
      if (one.mUs && one.mUs == video->mTime) {
        time = &one;
      }
    }
    if (!time || !mCallback) {
      return;
    }
    const gfx::IntSize size = video->mImage->GetSize();
    webrtc::I420VideoFrame frame(new ImageNativeHandle(video->mImage),
                                 size.width, size.height, time->mTimestamp,
                                 time->mRenderMs);
    mCallback->Decoded(frame);
  }

  void Error(const MediaResult& aError) override
  {
    CSFLogError(kDecoderLog, "the decoder stopped: %s",
                aError.Description().get());
    mNeedKey = true;
    RefPtr<Core> self = this;
    const uint32_t which = mWhich;
    Queue(NS_NewRunnableFunction([self, which]() {
      if (which == self->mWhich) {
        self->CloseDecoder();
      }
    }));
  }

  void InputExhausted() override
  {
    RefPtr<Core> self = this;
    const uint32_t which = mWhich;
    Queue(NS_NewRunnableFunction([self, which]() {
      if (which == self->mWhich) {
        self->mBusy = false;
        self->Next();
      }
    }));
  }

  void DrainComplete() override {}

  bool OnReaderTaskQueue() override { return mTaskQueue->IsCurrentThreadIn(); }

private:
  ~Core() {}

  // (A decoder may have a last word when the queue has ended already.)
  void Queue(already_AddRefed<nsIRunnable> aRunnable)
  {
    mTaskQueue->Dispatch(Move(aRunnable),
                         AbstractThread::DontAssertDispatchSuccess);
  }

  static const uint32_t kMaxWaiting = 12;
  static const uint32_t kTimes = 32;
  struct Time
  {
    int64_t mUs;
    uint32_t mTimestamp;
    int64_t mRenderMs;
  };

  void Next()
  {
    MOZ_ASSERT(mTaskQueue->IsCurrentThreadIn());
    if (mBusy || mOpening || mSamples.IsEmpty()) {
      return;
    }
    if (!mDecoder && !OpenDecoder()) {
      return;
    }
    if (mOpening) {
      return;
    }
    RefPtr<MediaRawData> sample = mSamples[0];
    mSamples.RemoveElementAt(0);
    mWaiting--;
    mBusy = true;
    mDecoder->Input(sample);
  }

  bool OpenDecoder()
  {
    RefPtr<layers::KnowsCompositor> compositor =
      layers::ImageBridgeChild::GetSingleton();
    MediaResult error(NS_OK);
    mDecoder = mFactory->CreateDecoder(CreateDecoderParams(
      mInfo, mTaskQueue.get(), static_cast<MediaDataDecoderCallback*>(this),
      mContainer.get(), compositor.get(), &error,
      CreateDecoderParams::OptionSet(CreateDecoderParams::Option::LowLatency)));
    if (!mDecoder) {
      CSFLogError(kDecoderLog, "no decoder for H.264: %s",
                  error.Description().get());
      mNeedKey = true;
      Forget();
      return false;
    }
    mOpening = true;
    RefPtr<Core> self = this;
    RefPtr<MediaDataDecoder> decoder = mDecoder;
    mDecoder->Init()->Then(
      mTaskQueue.get(), __func__,
      [self, decoder](TrackInfo::TrackType) {
        if (self->mDecoder == decoder) {
          self->mOpening = false;
          self->Next();
        }
      },
      [self, decoder](MediaResult aError) {
        if (self->mDecoder == decoder) {
          self->mOpening = false;
          self->Error(aError);
        }
      });
    return true;
  }

  void Forget()
  {
    mWaiting -= mSamples.Length();
    mSamples.Clear();
  }

  void CloseDecoder()
  {
    MOZ_ASSERT(mTaskQueue->IsCurrentThreadIn());
    Forget();
    mBusy = false;
    mOpening = false;
    if (mDecoder) {
      mDecoder->Flush();
      mDecoder->Shutdown();
      mDecoder = nullptr;
    }
    // What it said before, and what is still on its way here, counts no more.
    mWhich++;
  }

  const RefPtr<TaskQueue> mTaskQueue;
  const RefPtr<layers::ImageContainer> mContainer;
  const RefPtr<PDMFactory> mFactory;

  // The task queue's own.
  VideoInfo mInfo;
  RefPtr<MediaDataDecoder> mDecoder;
  bool mBusy = false;
  bool mOpening = false;
  nsTArray<RefPtr<MediaRawData>> mSamples;

  Mutex mLock;
  webrtc::DecodedImageCallback* mCallback = nullptr;
  Time mTimes[kTimes];
  uint32_t mNextTime = 0;
  int64_t mTime = 0;
  uint32_t mTimestamp = 0;
  bool mHaveTime = false;

  // The decoder the callbacks speak for.
  Atomic<uint32_t> mWhich;
  Atomic<bool> mNeedKey;
  Atomic<uint32_t> mWaiting;
};

/* static */ bool
WebrtcMediaDataDecoder::Supported()
{
  RefPtr<PDMFactory> factory = new PDMFactory();
  return factory->SupportsMimeType(NS_LITERAL_CSTRING("video/avc"), nullptr);
}

WebrtcMediaDataDecoder::WebrtcMediaDataDecoder()
  : mCore(new Core())
{
}

WebrtcMediaDataDecoder::~WebrtcMediaDataDecoder()
{
  mCore->Shutdown();
}

int32_t
WebrtcMediaDataDecoder::InitDecode(const webrtc::VideoCodec* aSettings,
                                   int32_t aCores)
{
  if (!aSettings || aSettings->codecType != webrtc::kVideoCodecH264) {
    return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
  }
  mCore->Begin(aSettings->width, aSettings->height);
  return WEBRTC_VIDEO_CODEC_OK;
}

int32_t
WebrtcMediaDataDecoder::Decode(const webrtc::EncodedImage& aImage,
                               bool aMissingFrames,
                               const webrtc::RTPFragmentationHeader* aFragmentation,
                               const webrtc::CodecSpecificInfo* aInfo,
                               int64_t aRenderTimeMs)
{
  if (!aImage._buffer || !aImage._length) {
    return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
  }
  return mCore->Picture(aImage, aRenderTimeMs);
}

int32_t
WebrtcMediaDataDecoder::RegisterDecodeCompleteCallback(
  webrtc::DecodedImageCallback* aCallback)
{
  mCore->SetCallback(aCallback);
  return WEBRTC_VIDEO_CODEC_OK;
}

int32_t
WebrtcMediaDataDecoder::Release()
{
  mCore->End();
  return WEBRTC_VIDEO_CODEC_OK;
}

int32_t
WebrtcMediaDataDecoder::Reset()
{
  mCore->End();
  return WEBRTC_VIDEO_CODEC_OK;
}

} // namespace mozilla
