/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "JihadOmxVideoEncoder.h"

#include <string.h>
#include <unistd.h>

#include "JihadOmxCore.h"
#include "JihadOmxSession.h"
#include "libyuv/convert_from.h"
#include "mozilla/Atomics.h"
#include "mozilla/Preferences.h"
#include "webrtc/common_video/h264/sps_vui_rewriter.h"
#include "webrtc/modules/interface/module_common_types.h"
#include "webrtc/modules/video_coding/codecs/interface/video_codec_interface.h"
#include "webrtc/modules/video_coding/codecs/interface/video_error_codes.h"

namespace mozilla {

using jihadomx::Log;
using jihadomx::NowMs;
using jihadomx::Session;

// One open, from OMX_GetHandle to Executing: 35 ms on the device, 230 ms the
// first time.
static const int kOpenBudgetMs = 2000;
// A picture comes out 14 to 30 ms after it went in. One that has not come out
// after this long never will.
static const int kStallMs = 1000;
// The chip holds this many pictures at most. One more would only be older when
// it is sent.
static const uint32_t kMaxInFlight = 2;

// Failures in a row, over all encoders, and until when none is offered.
static Atomic<uint32_t> sFailures(0);
static Atomic<uint32_t> sDeclineUntilS(0);

static uint32_t
NoteFailure()
{
  const uint32_t n = ++sFailures;
  // Each attempt with a chip that is dead costs a call a second without a new
  // picture: fewer and fewer of them.
  const uint32_t seconds = n < 2 ? 5 : n < 3 ? 60 : 600;
  sDeclineUntilS = uint32_t(NowMs() / 1000) + seconds;
  return seconds;
}

class JihadOmxVideoEncoder::Worker final
{
public:
  NS_INLINE_DECL_THREADSAFE_REFCOUNTING(Worker)

  explicit Worker(std::function<void(uint32_t)> aRefused)
    : mRefused(aRefused)
  {
    pthread_mutex_init(&mCallbackLock, nullptr);
    memset(&mInfo, 0, sizeof(mInfo));
    mInfo.codecType = webrtc::kVideoCodecH264;
  }

  bool Start()
  {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 256 * 1024);
    pthread_t thread;
    NS_ADDREF_THIS(); // the thread's own, given back at its end
    const int r = pthread_create(&thread, &attr, &Worker::Main, this);
    pthread_attr_destroy(&attr);
    if (r != 0) {
      Log("encoder: no thread (%d)", r);
      Release();
      return false;
    }
    return true;
  }

  // The conduit's side: each leaves its word and goes.
  void Want(const webrtc::VideoCodec& aSettings)
  {
    mSession.Lock();
    mWanted = true;
    mAnew = true;
    mKbps = aSettings.startBitrate ? aSettings.startBitrate : 300;
    mFramerate = aSettings.maxFramerate ? aSettings.maxFramerate : 30;
    mMode = aSettings.codecSpecific.H264.packetizationMode;
    mSession.NotifyLocked();
    mSession.Unlock();
  }

  void WantNothing()
  {
    mSession.Lock();
    mWanted = false;
    mHavePending = false;
    mPending.Reset();
    mSession.NotifyLocked();
    mSession.Unlock();
  }

  void Quit()
  {
    mSession.Lock();
    mQuit = true;
    mWanted = false;
    mHavePending = false;
    mPending.Reset();
    mSession.NotifyLocked();
    mSession.Unlock();
  }

  bool Picture(const webrtc::I420VideoFrame& aFrame, bool aKey)
  {
    mSession.Lock();
    const bool wanted = mWanted;
    if (wanted) {
      if (mHavePending) {
        mReplaced++;
      }
      // The picture's memory is counted: no copy is made here.
      mPending.ShallowCopy(aFrame);
      mHavePending = true;
      // A key picture asked for with a picture that was then replaced is still
      // owed.
      mKeyOwed = mKeyOwed || aKey;
      mSession.NotifyLocked();
    }
    mSession.Unlock();
    return wanted;
  }

  void Rates(uint32_t aKbps, uint32_t aFramerate)
  {
    mSession.Lock();
    mKbps = aKbps;
    if (aFramerate) {
      mFramerate = aFramerate;
    }
    mSession.NotifyLocked();
    mSession.Unlock();
  }

  void SetCallback(webrtc::EncodedImageCallback* aCallback)
  {
    pthread_mutex_lock(&mCallbackLock);
    mCallback = aCallback;
    pthread_mutex_unlock(&mCallbackLock);
  }

private:
  ~Worker() { pthread_mutex_destroy(&mCallbackLock); }

  struct InFlight
  {
    int64_t mTimeUs;
    uint32_t mTimestamp;
    int64_t mCaptureMs;
    int64_t mSentMs;
  };

  static void* Main(void* aSelf)
  {
    Worker* self = static_cast<Worker*>(aSelf);
    self->Run();
    self->Release();
    return nullptr;
  }

  void Run()
  {
    Session& s = mSession;
    s.Lock();
    while (!mQuit) {
      if (s.IsOpen() && (!mWanted || mAnew)) {
        s.Unlock();
        CloseSession("no longer wanted");
        s.Lock();
        continue;
      }
      mAnew = false;
      if (s.IsOpen() && s.ErrorsLocked()) {
        const uint32_t error = s.LastErrorLocked();
        s.Unlock();
        Fail("the component reported an error", error);
        s.Lock();
        continue;
      }
      if (s.IsOpen() && s.HasDoneOutputLocked()) {
        const uint32_t mode = mMode;
        s.Unlock();
        if (OMX_BUFFERHEADERTYPE* out = s.TakeDoneOutput()) {
          Deliver(out, mode);
          s.GiveBack(out);
        }
        s.Lock();
        continue;
      }
      const int64_t now = NowMs();
      if (s.IsOpen() && mNumInFlight &&
          now - mInFlight[0].mSentMs > kStallMs) {
        s.Unlock();
        Fail("no answer to a picture", 0);
        s.Lock();
        continue;
      }
      if (mHavePending && now >= mRetryAtMs) {
        const uint32_t width = uint32_t(mPending.width()) & ~15u;
        const uint32_t height = uint32_t(mPending.height()) & ~1u;
        if (!width || !height) {
          mHavePending = false;
          mPending.Reset();
          continue;
        }
        if (!s.IsOpen() || width != mWidth || height != mHeight) {
          const uint32_t kbps = mKbps;
          const uint32_t framerate = mFramerate;
          s.Unlock();
          if (s.IsOpen()) {
            CloseSession("another size");
          }
          OpenSession(width, height, kbps, framerate);
          s.Lock();
          continue;
        }
        if (mNumInFlight < kMaxInFlight && s.FreeInputsLocked()) {
          webrtc::I420VideoFrame picture;
          picture.ShallowCopy(mPending);
          mPending.Reset();
          mHavePending = false;
          const bool key = mKeyOwed;
          mKeyOwed = false;
          const uint32_t kbps = mKbps;
          const uint32_t framerate = mFramerate;
          s.Unlock();
          Send(picture, key, kbps, framerate);
          s.Lock();
          continue;
        }
      }
      s.WaitUntilLocked(now + (mHavePending || mNumInFlight ? 100 : 60000));
    }
    s.Unlock();
    if (s.IsOpen()) {
      CloseSession("the call's end");
    }
  }

  bool OpenSession(uint32_t aWidth, uint32_t aHeight, uint32_t aKbps,
                   uint32_t aFramerate)
  {
    Session::EncoderSettings settings;
    settings.mWidth = aWidth;
    settings.mHeight = aHeight;
    settings.mBitrate = aKbps * 1000;
    settings.mFramerate = aFramerate;
    mNumInFlight = 0;
    mHeaders.Clear();
    if (!mSession.OpenEncoder(settings, kOpenBudgetMs)) {
      Refused();
      return false;
    }
    mWidth = aWidth;
    mHeight = aHeight;
    mSetKbps = aKbps;
    mSetFramerate = aFramerate;
    mOut = 0;
    mBytes = 0;
    mOpenedMs = NowMs();
    return true;
  }

  void CloseSession(const char* aWhy)
  {
    const int64_t ms = NowMs() - mOpenedMs;
    Log("encoder: closed (%s): %ux%u, %u pictures out in %lld ms, %u kbit/s, "
        "%u taken over by a newer one", aWhy, mWidth, mHeight, mOut,
        (long long)ms, ms > 0 ? uint32_t(mBytes * 8 / uint64_t(ms)) : 0,
        mReplaced);
    mReplaced = 0;
    mNumInFlight = 0;
    mSession.Close();
  }

  void Refused()
  {
    const uint32_t seconds = NoteFailure();
    mRetryAtMs = NowMs() + int64_t(seconds) * 1000;
    if (mRefused) {
      mRefused(seconds);
    }
  }

  // The component is given up as it is.
  void Fail(const char* aWhy, uint32_t aError)
  {
    Log("encoder: %s (0x%x), %u pictures in the chip", aWhy, aError,
        mNumInFlight);
    mSession.MarkBroken();
    CloseSession("a failure");
    Refused();
    mSession.Lock();
    mKeyOwed = true;
    mSession.Unlock();
  }

  void Send(const webrtc::I420VideoFrame& aPicture, bool aKey, uint32_t aKbps,
            uint32_t aFramerate)
  {
    if (aKbps != mSetKbps && aKbps) {
      const OMX_ERRORTYPE r = mSession.SetBitrate(aKbps * 1000);
      if (r != OMX_ErrorNone) {
        Log("encoder: %u kbit/s refused: 0x%x", aKbps, unsigned(r));
      }
      mSetKbps = aKbps;
    }
    if (aFramerate != mSetFramerate && aFramerate) {
      const OMX_ERRORTYPE r = mSession.SetFramerate(aFramerate);
      if (r != OMX_ErrorNone) {
        Log("encoder: %u pictures a second refused: 0x%x", aFramerate,
            unsigned(r));
      }
      mSetFramerate = aFramerate;
    }
    if (aKey && mOut) {
      const OMX_ERRORTYPE r = mSession.AskKeyPicture();
      if (r != OMX_ErrorNone) {
        Log("encoder: a key picture refused: 0x%x", unsigned(r));
      }
    }
    OMX_BUFFERHEADERTYPE* in = mSession.TakeFreeInput();
    if (!in) {
      return;
    }
    const uint32_t colours = Session::EncoderColoursAt(mWidth, mHeight);
    const uint32_t length = colours + mWidth * mHeight / 2;
    if (length > in->nAllocLen) {
      mSession.PutBackInput(in);
      Fail("a picture is larger than the component's buffer", in->nAllocLen);
      return;
    }
    // A width that is no whole number of 16 loses its outermost columns, the
    // same on both sides.
    const int left = ((aPicture.width() - int(mWidth)) / 2) & ~1;
    const int sy = aPicture.stride(webrtc::kYPlane);
    const int su = aPicture.stride(webrtc::kUPlane);
    const int sv = aPicture.stride(webrtc::kVPlane);
    libyuv::I420ToNV12(aPicture.buffer(webrtc::kYPlane) + left, sy,
                       aPicture.buffer(webrtc::kUPlane) + left / 2, su,
                       aPicture.buffer(webrtc::kVPlane) + left / 2, sv,
                       in->pBuffer, mWidth, in->pBuffer + colours, mWidth,
                       mWidth, mHeight);
    InFlight& entry = mInFlight[mNumInFlight];
    // The component gives a picture's time back with its stream: that is how
    // the two are matched, so no two are the same.
    mLastTimeUs = std::max(mLastTimeUs + 1, NowMs() * 1000);
    entry.mTimeUs = mLastTimeUs;
    entry.mTimestamp = aPicture.timestamp();
    entry.mCaptureMs = aPicture.render_time_ms();
    entry.mSentMs = NowMs();
    mNumInFlight++;
    const OMX_ERRORTYPE r =
      mSession.SendInputBuffer(in, length, entry.mTimeUs,
                               OMX_BUFFERFLAG_ENDOFFRAME);
    if (r != OMX_ErrorNone) {
      Fail("OMX_EmptyThisBuffer refused a picture", uint32_t(r));
    }
  }

  // Where the next start code (00 00 01) begins at or after aFrom.
  static size_t NextStart(const uint8_t* aData, size_t aLength, size_t aFrom)
  {
    for (size_t i = aFrom; i + 3 <= aLength; i++) {
      if (!aData[i] && !aData[i + 1] && aData[i + 2] == 1) {
        return i;
      }
    }
    return aLength;
  }

  void Deliver(OMX_BUFFERHEADERTYPE* aOut, uint32_t aMode)
  {
    const uint8_t* data = aOut->pBuffer + aOut->nOffset;
    const uint32_t length = aOut->nFilledLen;
    if (!length || aOut->nOffset > aOut->nAllocLen ||
        length > aOut->nAllocLen - aOut->nOffset) {
      return;
    }
    if (aOut->nFlags & OMX_BUFFERFLAG_CODECCONFIG) {
      // The chip does not say that it puts no picture out of order; told so,
      // the far side's decoder need not hold any back.
      std::vector<uint8_t> headers;
      mHeaders.Clear();
      if (webrtc::RewriteSpsVuiInAnnexB(data, length, &headers)) {
        mHeaders.AppendElements(headers.data(), headers.size());
      } else {
        mHeaders.AppendElements(data, length);
      }
      return;
    }
    // Its place among those sent; older ones the chip has left out.
    uint32_t at = 0;
    while (at < mNumInFlight && mInFlight[at].mTimeUs != aOut->nTimeStamp) {
      at++;
    }
    if (at == mNumInFlight) {
      return;
    }
    const InFlight entry = mInFlight[at];
    mNumInFlight -= at + 1;
    memmove(&mInFlight[0], &mInFlight[at + 1], mNumInFlight * sizeof(InFlight));

    const bool key = aOut->nFlags & OMX_BUFFERFLAG_SYNCFRAME;
    mStream.ClearAndRetainStorage();
    if (key) {
      // Whoever comes later begins with this picture: the headers go with it.
      mStream.AppendElements(mHeaders);
    }
    mStream.AppendElements(data, length);

    AutoTArray<size_t, 16> starts;
    const uint8_t* stream = mStream.Elements();
    const size_t total = mStream.Length();
    for (size_t i = NextStart(stream, total, 0); i < total;
         i = NextStart(stream, total, i + 3)) {
      starts.AppendElement(i);
    }
    if (starts.IsEmpty()) {
      Log("encoder: a picture of %u bytes without a start code: left out",
          length);
      return;
    }
    webrtc::RTPFragmentationHeader pieces;
    pieces.VerifyAndAllocateFragmentationHeader(starts.Length());
    for (size_t i = 0; i < starts.Length(); i++) {
      const size_t begin = starts[i] + 3;
      size_t end = i + 1 < starts.Length() ? starts[i + 1] : total;
      // A four-byte start code's first zero, and zeros that fill a piece up.
      while (end > begin && !stream[end - 1]) {
        end--;
      }
      pieces.fragmentationOffset[i] = begin;
      pieces.fragmentationLength[i] = end - begin;
    }
    webrtc::EncodedImage image(mStream.Elements(), total, total);
    image._encodedWidth = mWidth;
    image._encodedHeight = mHeight;
    image._timeStamp = entry.mTimestamp;
    image.capture_time_ms_ = entry.mCaptureMs;
    image._frameType = key ? webrtc::kKeyFrame : webrtc::kDeltaFrame;
    image._completeFrame = true;
    mInfo.codecSpecific.H264.packetizationMode = uint8_t(aMode);
    if (!mOut++) {
      sFailures = 0;
      sDeclineUntilS = 0;
      Log("encoder: the first picture after %lld ms",
          (long long)(NowMs() - entry.mSentMs));
    }
    mBytes += length;
    pthread_mutex_lock(&mCallbackLock);
    if (mCallback) {
      mCallback->Encoded(image, &mInfo, &pieces);
    }
    pthread_mutex_unlock(&mCallbackLock);
  }

  // Its lock covers the words left by the conduit, too, so that one wait sees
  // both them and the component's.
  Session mSession;
  bool mQuit = false;
  bool mWanted = false;
  // Opened again whatever it is: the settings are others.
  bool mAnew = false;
  uint32_t mKbps = 300;
  uint32_t mFramerate = 30;
  uint32_t mMode = 1;
  webrtc::I420VideoFrame mPending;
  bool mHavePending = false;
  bool mKeyOwed = false;
  uint32_t mReplaced = 0;

  // The worker's own.
  uint32_t mWidth = 0;
  uint32_t mHeight = 0;
  uint32_t mSetKbps = 0;
  uint32_t mSetFramerate = 0;
  int64_t mRetryAtMs = 0;
  int64_t mLastTimeUs = 0;
  int64_t mOpenedMs = 0;
  uint32_t mOut = 0;
  uint64_t mBytes = 0;
  InFlight mInFlight[kMaxInFlight + 1];
  uint32_t mNumInFlight = 0;
  std::function<void(uint32_t)> mRefused;
  nsTArray<uint8_t> mHeaders;
  nsTArray<uint8_t> mStream;
  webrtc::CodecSpecificInfo mInfo;

  // Held while the stream is handed on, so that a callback taken back is not
  // called any more.
  pthread_mutex_t mCallbackLock;
  webrtc::EncodedImageCallback* mCallback = nullptr;
};

/* static */ bool
JihadOmxVideoEncoder::Supported()
{
  static const char kDevice[] = "/dev/msm_vidc_enc";
  if (!Preferences::GetBool("media.jihad-omx.calls", false) ||
      (access(kDevice, R_OK | W_OK) != 0 &&
       !Preferences::GetBool("media.jihad-omx.test.any-device", false))) {
    return false;
  }
  return uint32_t(NowMs() / 1000) >= sDeclineUntilS;
}

JihadOmxVideoEncoder::JihadOmxVideoEncoder(
  std::function<void(uint32_t)> aRefused)
  : mWorker(new Worker(aRefused))
{
  if (!mWorker->Start()) {
    mWorker = nullptr;
  }
}

JihadOmxVideoEncoder::~JihadOmxVideoEncoder()
{
  if (mWorker) {
    mWorker->SetCallback(nullptr);
    mWorker->Quit();
  }
}

int32_t
JihadOmxVideoEncoder::InitEncode(const webrtc::VideoCodec* aSettings,
                                 int32_t aCores, size_t aMaxPayloadSize)
{
  if (!mWorker) {
    return WEBRTC_VIDEO_CODEC_ERROR;
  }
  if (!aSettings || !aSettings->width || !aSettings->height) {
    return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
  }
  mWorker->Want(*aSettings);
  return WEBRTC_VIDEO_CODEC_OK;
}

int32_t
JihadOmxVideoEncoder::Encode(const webrtc::I420VideoFrame& aFrame,
                             const webrtc::CodecSpecificInfo* aInfo,
                             const std::vector<webrtc::VideoFrameType>* aTypes)
{
  if (!mWorker || aFrame.IsZeroSize() || aFrame.native_handle()) {
    return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
  }
  bool key = false;
  if (aTypes) {
    for (webrtc::VideoFrameType type : *aTypes) {
      key = key || type == webrtc::kKeyFrame;
    }
  }
  return mWorker->Picture(aFrame, key) ? WEBRTC_VIDEO_CODEC_OK
                                       : WEBRTC_VIDEO_CODEC_UNINITIALIZED;
}

int32_t
JihadOmxVideoEncoder::RegisterEncodeCompleteCallback(
  webrtc::EncodedImageCallback* aCallback)
{
  if (!mWorker) {
    return WEBRTC_VIDEO_CODEC_ERROR;
  }
  mWorker->SetCallback(aCallback);
  return WEBRTC_VIDEO_CODEC_OK;
}

int32_t
JihadOmxVideoEncoder::Release()
{
  if (mWorker) {
    mWorker->WantNothing();
  }
  return WEBRTC_VIDEO_CODEC_OK;
}

int32_t
JihadOmxVideoEncoder::SetChannelParameters(uint32_t aPacketLoss, int64_t aRtt)
{
  return WEBRTC_VIDEO_CODEC_OK;
}

int32_t
JihadOmxVideoEncoder::SetRates(uint32_t aKbps, uint32_t aFramerate)
{
  if (!mWorker) {
    return WEBRTC_VIDEO_CODEC_ERROR;
  }
  mWorker->Rates(aKbps, aFramerate);
  return WEBRTC_VIDEO_CODEC_OK;
}

} // namespace mozilla
