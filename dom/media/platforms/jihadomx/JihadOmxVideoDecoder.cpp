/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "JihadOmxVideoDecoder.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "ImageContainer.h"
#include "MediaData.h"
#include "MediaInfo.h"
#include "MediaPrefs.h"
#include "MediaResult.h"
#include "mozilla/UniquePtr.h"
#include "mozilla/layers/KnowsCompositor.h"
#include "mp4_demuxer/H264.h"
#include "nsTArray.h"
#include "prinrval.h"
#include "prthread.h"

#include "JihadOmxCore.h"
#include "JihadOmxNal.h"
#include "JihadOmxPicture.h"
#include "JihadOmxSession.h"

namespace mozilla {
namespace jihadomx {

// How long the reader's side waits for the worker's answer, in milliseconds.
// When the time is up the reader goes on and the worker is left to finish.
static const int kOpenAnswerMs = 1500;
static const int kFlushAnswerMs = 2000;
static const int kShutdownAnswerMs = 3000;
// The same for a worker the reader has given up on already: it was waited
// for once, it is not waited for again.
static const int kGaveUpAnswerMs = 100;
// The one time limit of the worker's open (JihadOmxSession's Open), under the
// reader's wait so that a failed open is usually answered, not timed out.
static const int kOpenBudgetMs = 1300;
// The worker inside one call of the component for this long has stopped: the
// reader gives the decoder up at its next input, and the watcher does when
// the reader waits for an answer and sends none. With the watcher's 250 ms
// that leaves software over a second of the three it has to show a picture
// after a hang. The longest good calls seen on the device are OMX_FreeHandle,
// 0.62 s, and OMX_GetHandle, 0.37 s (2026-12-06); every other call returns
// in a few milliseconds. This is a limit for ONE call. The open's own limit
// (kOpenBudgetMs) is for its waits on the component's state changes, all
// together: an open after a flush ends at whichever comes first.
static const int kBusyGiveUpMs = 1500;
// How often the watcher looks at the worker (Worker::WatchTick).
static const int kWatchEveryMs = 250;
// How long a drain waits for the end of the stream to come out.
static const int kDrainMs = 3000;
// How long after the component's end-of-stream event the drain still waits
// for a last buffer that carries the flag.
static const int kEosEventGraceMs = 250;
// A sample waiting this long for an input buffer means the component has
// stopped taking input. The component hands a buffer back within a picture's
// decoding time (some 20 ms at 720 rows), and the clock is looked at only
// after the worker has taken what came back, so the worker's own waits (a
// reopen, a reconfiguration: 18 ms on the device) do not count.
static const int kStallMs = 1500;
// The component takes samples and gives no picture: this many samples in
// since the last picture (or since the open or flush), and this long.
static const uint32_t kNoPictureSamples = 30;
static const int kNoPictureMs = 2000;
// After a failure in mid-stream the module takes no video for this long.
static const int kFailDeclineMs = 10000;
// The most samples whose times are remembered while they are in the decoder.
static const uint32_t kMaxTimes = 64;
// The component reads the frame rate from the times of the samples it is given, and the kernel clocks the video core by
// it: 48 MHz for 640x360 at 30 a second, 200 at the most. A sample before a seek's target, whose picture nobody sees, is
// given a time of its own, 5 ms after the one before, far past any stream's: 235 pictures a second are decoded so and not
// 80 (640x360; 854x480: 164 and 104). The kernel takes the clock up and never down until the component is closed (read
// from its debugfs, round k3 of docs/rounds/t695-2026-12-19), so a seek with little to decode first leaves it alone.
static const int64_t kHurriedBase = int64_t(1) << 52;
static const int64_t kHurriedStep = 5000;
static const int64_t kHurryFrom = 400000;

// The switches, read once when a decoder is made.
struct Settings
{
  // media.jihad-omx.swap-chroma: the chroma pairs are taken as Cr then Cb.
  // On the device they are Cb then Cr (dumps against FFmpeg, 2026-12-05).
  bool mSwapChroma = false;
  // media.jihad-omx.flush: 1 sends OMX_CommandFlush on both ports (12 ms on
  // the device, the component usable after it). 0 closes the component and
  // opens a new one, which is also what follows a flush that fails.
  uint32_t mFlushMode = 1;
  // media.jihad-omx.split-headers: the parameter sets that lead the first
  // sample go in a buffer of their own.
  bool mSplitHeaders = true;
  // media.jihad-omx.keep-ready-ms: see Session::SetKeepReadyMs.
  uint32_t mKeepReadyMs = 0;
};

// What is kept of a sample while its picture is in the decoder.
struct SampleTime
{
  int64_t mTime = 0;
  int64_t mFedTime = 0;   // what the component was told, and gives back with the picture
  int64_t mDuration = 0;
  int64_t mOffset = 0;
  bool mKeyframe = false;
};

// Where the first NAL unit that is not a parameter set (SPS, PPS) starts in
// an Annex-B sample. 0 when the sample does not begin with a parameter set.
// aSize when it holds nothing else.
static size_t
LeadingParameterSets(const uint8_t* aData, size_t aSize)
{
  size_t pos = 0;
  for (;;) {
    size_t code = 0;
    if (pos + 4 <= aSize && aData[pos] == 0 && aData[pos + 1] == 0 &&
        aData[pos + 2] == 0 && aData[pos + 3] == 1) {
      code = 4;
    } else if (pos + 3 <= aSize && aData[pos] == 0 && aData[pos + 1] == 0 &&
               aData[pos + 2] == 1) {
      code = 3;
    }
    if (!code || pos + code >= aSize) {
      return pos;
    }
    const uint8_t type = aData[pos + code] & 0x1f;
    if (type != 7 && type != 8) {
      return pos;
    }
    // The next start code, of three bytes or four.
    size_t next = pos + code + 1;
    while (next + 3 <= aSize &&
           !(aData[next] == 0 && aData[next + 1] == 0 &&
             (aData[next + 2] == 1 ||
              (next + 4 <= aSize && aData[next + 2] == 0 &&
               aData[next + 3] == 1)))) {
      next++;
    }
    if (next + 3 > aSize) {
      return aSize;
    }
    pos = next;
  }
}

// The worker: the component's session, the thread that drives it, and what
// the reader's side and that thread tell each other.
//
// Locks. The session's lock guards everything marked "under the lock" below.
// mCallbackLock guards mCallback alone and is held across each call of the
// reader's callback, so that Shutdown, which clears mCallback under it, knows
// no call is in flight or can follow when it returns.
//
// Errors. The reader is told of a failure only in answer to an input, where
// it expects InputExhausted. A failure at another moment is kept until the
// next input. And the worker tells the reader nothing at all (no picture, no
// InputExhausted, no error, no end of a drain) while a flush is asked for,
// after the reader gave it up, or after Shutdown: the reader asserts that no
// error reaches it during an internal seek, which begins with a flush.
//
// The watcher (T-696). The worker cannot notice that it is stuck inside a
// call of the component, and the reader notices only when it sends an input.
// A reader that has sent its input and waits for the answer sends nothing
// more, so a second thread looks at the worker four times a second
// (WatchTick) and answers in its place when it has been inside one call for
// too long.
//
// The token (T-696). The worker holds the module's token only while its
// component is open. A flush that closes the component gives the token back,
// and the open for the next input takes it again. When another video has
// taken it meanwhile this decoder steps aside (Yield): the reader makes a
// new one, which is software's.
class Worker final
{
public:
  NS_INLINE_DECL_THREADSAFE_REFCOUNTING(Worker)

  Worker(const VideoInfo& aInfo, MediaDataDecoderCallback* aCallback,
         layers::ImageContainer* aImageContainer,
         layers::KnowsCompositor* aImageAllocator, const Settings& aSettings,
         YUVColorSpace aColorSpace, ColorRange aColorRange);

  // The reader's side.
  bool Start();
  void Input(MediaRawData* aSample);
  void Drain();
  void Flush();
  void Shutdown();
  void SetSeekThreshold(int64_t aTime);

private:
  ~Worker();

  // The worker's thread.
  static void ThreadMain(void* aArg);
  void Run();
  void Loop();
  bool HasWorkLocked() const;
  void Step();
  bool PrepareForInput();
  bool Feed();
  void StepDrain(int64_t aNowMs);
  void FinishDrain(const char* aWhy);
  void DoFlush();
  bool ResetComponent(const char* aWhy);
  void LogPort(const char* aWhen);
  bool DeliverPicture(OMX_BUFFERHEADERTYPE* aBuffer);
  bool OpenSession();
  bool TestPrefsReadable();
  void GiveTokenBack();
  void Fail(const char* aFormat, ...) MOZ_FORMAT_PRINTF(2, 3);
  void Yield(const char* aWhy);
  void Retire();
  void AnswerDead();

  // The watcher's thread.
  static void WatchMain(void* aArg);
  bool WatchTick();

  // For the one line that tells of a fallback in mid-stream. Any thread.
  void NoteProgress();
  void NoteFailure(const char* aWhy);
  void LogFallbackOnce();

  // The worker's calls of the reader's callback. Each is dropped when
  // WorkerMayCall() says no, and takes mCallbackLock. WorkerMayAnswer() is
  // the same question for the two calls that answer an input, and counts
  // the answer when it may be given.
  bool WorkerMayCall();
  bool WorkerMayAnswer(bool aEveryInput);
  void CallOutput(MediaData* aData);
  void CallInputExhausted();
  void CallDrainComplete();
  void CallError();
  // The reader's own thread answering itself, for a worker given up.
  void ReaderGivesUp(const char* aWhy);
  void ReaderCallError();
  void ReaderCallDrainComplete();

  // Set when the worker is made, never changed.
  const VideoInfo mInfo;
  const uint32_t mWidth;
  const uint32_t mHeight;
  const Settings mSettings;
  const YUVColorSpace mColorSpace;
  const ColorRange mColorRange;
  RefPtr<layers::ImageContainer> mImageContainer;
  RefPtr<layers::KnowsCompositor> mImageAllocator;

  Session mSession;

  pthread_mutex_t mCallbackLock;
  MediaDataDecoderCallback* mCallback;

  // Under the lock (the session's): what the reader asks, what the worker
  // answers.
  nsTArray<RefPtr<MediaRawData>> mInputs;
  bool mDrainRequested = false;
  bool mFlushRequested = false;
  uint32_t mFlushesDone = 0;
  // A seek's target in microseconds, -1 when there is none: the pictures that end before it are decoded only for the ones
  // after them. The reader sets it after a flush and before the next input.
  int64_t mSeekThreshold = -1;
  bool mQuit = false;
  // 0: opening. 1: open. -1: the open failed.
  int mOpenState = 0;
  bool mExited = false;
  // The reader's side stopped waiting for this worker: it answers every
  // input with an error from then on.
  bool mGaveUp = false;
  // Inputs the reader has sent and the worker has not answered yet (with
  // InputExhausted or an error). The watcher gives the worker up only while
  // the reader waits for such an answer or for the end of a drain.
  uint32_t mUnanswered = 0;
  // When the hardware last gave a picture, or was opened or flushed when
  // none has come since. Why and when the decoder stopped being used. All
  // three for the fallback line, which is written once.
  int64_t mLastProgressAtMs = 0;
  int64_t mFailSeenAtMs = 0;
  char mFallbackWhy[256];
  bool mFallbackLogged = false;

  // The worker thread's own.
  RefPtr<MediaRawData> mCurrent;
  size_t mCurrentPos = 0;
  size_t mHeaderEnd = 0;
  // The sample is with the component and InputExhausted is not sent yet.
  bool mOwesExhausted = false;
  // The reader is owed an error in place of InputExhausted.
  bool mErrorOwed = false;
  bool mFedSinceOpen = false;
  // A flush closed the component: it is opened again for the next sample.
  bool mNeedOpen = false;
  // The end of the stream was signalled to the component: it is reset before
  // it gets more input.
  bool mAfterEos = false;
  bool mDead = false;
  bool mHoldsToken = true;
  bool mDraining = false;
  bool mEosSent = false;
  bool mEosOut = false;
  int64_t mDrainStartMs = 0;
  int64_t mStallSinceMs = 0;
  nsTArray<SampleTime> mTimes;
  // The last time given to the component for a sample before a seek's target (kHurriedBase).
  int64_t mHurriedTime = kHurriedBase;
  int64_t mLastDuration = 0;
  // The latest end (time plus duration) of the samples fed: the time the
  // end-of-stream buffer carries.
  int64_t mMaxFedEnd = 0;
  // Samples handed over since the last picture came out (or since the open
  // or flush), and when the first of them went in. 0: none waits.
  uint32_t mSamplesSincePicture = 0;
  int64_t mNoPictureSinceMs = 0;
  // Where the pixels are in the component's buffers, from the stream's
  // width and height. Set when the worker is made.
  TileLayout mLayout;
  // Holds the planes of one picture when they cannot be written straight
  // into the image (DeliverPicture). Made at the first need.
  UniquePtr<uint8_t[]> mScratch;
  uint32_t mPicturesOut = 0;
  uint32_t mPicturesLeftOut = 0;    // of those the reader sent, not given to the component
  uint32_t mSamplesIn = 0;
  bool mLogNextPicture = true;
  bool mWarnedUnknownTime = false;
  bool mWarnedLong = false;
  // 0: no picture yet. 1: the last picture was written straight into its
  // image. 2: it went through mScratch. For one log line at each change.
  int mLastWay = 0;
  // The container gave a shared texture image once: from then on no image
  // is made here to find that out again.
  bool mSharedImages = false;
  // Test only (the media.jihad-omx.test.* prefs): each done once a decoder.
  bool mTestErrorRaised = false;
  bool mTestDropLogged = false;
};

Worker::Worker(const VideoInfo& aInfo, MediaDataDecoderCallback* aCallback,
               layers::ImageContainer* aImageContainer,
               layers::KnowsCompositor* aImageAllocator,
               const Settings& aSettings, YUVColorSpace aColorSpace,
               ColorRange aColorRange)
  : mInfo(aInfo)
  , mWidth(uint32_t(aInfo.mImage.width))
  , mHeight(uint32_t(aInfo.mImage.height))
  , mSettings(aSettings)
  , mColorSpace(aColorSpace)
  , mColorRange(aColorRange)
  , mImageContainer(aImageContainer)
  , mImageAllocator(aImageAllocator)
  , mCallback(aCallback)
{
  pthread_mutex_init(&mCallbackLock, nullptr);
  mFallbackWhy[0] = 0;
  mSession.SetKeepReadyMs(mSettings.mKeepReadyMs);
  TiledNv12Layout(mWidth, mHeight, &mLayout);
}

Worker::~Worker()
{
  pthread_mutex_destroy(&mCallbackLock);
}

// ---------------------------------------------------------------------------
// The reader's side.

bool
Worker::Start()
{
  const int64_t t0 = NowMs();
  // The thread holds a reference of its own until it ends. It is not joined:
  // its end is told through mExited.
  AddRef();
  PRThread* thread =
    PR_CreateThread(PR_USER_THREAD, ThreadMain, this, PR_PRIORITY_NORMAL,
                    PR_GLOBAL_THREAD, PR_UNJOINABLE_THREAD, 0);
  if (!thread) {
    Log("open: no thread for the worker");
    Release();
    ReleaseToken();
    Log("fallback: the hardware decoder could not be opened (no thread for "
        "its worker): software plays this video, %lld ms after the hardware "
        "was asked for", (long long)(NowMs() - t0));
    return false;
  }
  const int64_t deadline = NowMs() + kOpenAnswerMs;
  mSession.Lock();
  while (mOpenState == 0) {
    if (!mSession.WaitUntilLocked(deadline) && NowMs() >= deadline) {
      break;
    }
  }
  const int state = mOpenState;
  if (state != 1) {
    // The worker closes whatever it has and gives the token back by itself.
    mQuit = true;
    mSession.NotifyLocked();
  }
  mSession.Unlock();
  if (state == 0) {
    Log("open: no answer in %d ms: not used. The worker is left to finish by "
        "itself and holds the hardware until it does.", kOpenAnswerMs);
    mSession.Lock();
    const int64_t busySince = mSession.BusySinceMsLocked();
    const char* busyWhat = mSession.BusyWhatLocked();
    mSession.Unlock();
    if (busySince) {
      Log("open: the worker has been inside %s for %lld ms", busyWhat,
          (long long)(NowMs() - busySince));
    }
  }
  if (state != 1) {
    // The one line a device script waits for: why software plays, and what
    // the try at the hardware cost this video.
    Log("fallback: the hardware decoder could not be opened (%s): software "
        "plays this video, %lld ms after the hardware was asked for",
        state == 0 ? "the open was not answered in time" : "the open failed",
        (long long)(NowMs() - t0));
    return false;
  }
  // The watcher, with a reference of its own like the worker's thread.
  AddRef();
  if (!PR_CreateThread(PR_USER_THREAD, WatchMain, this, PR_PRIORITY_NORMAL,
                       PR_GLOBAL_THREAD, PR_UNJOINABLE_THREAD, 0)) {
    Release();
    Log("open: no thread for the watcher. A worker that stops inside the "
        "component is noticed only at the reader's next input.");
  }
  return true;
}

// The reader stops waiting for this worker, for good. Called with no lock.
void
Worker::ReaderGivesUp(const char* aWhy)
{
  mSession.Lock();
  const bool already = mGaveUp;
  mGaveUp = true;
  if (!already && !mFailSeenAtMs) {
    mFailSeenAtMs = NowMs();
    snprintf(mFallbackWhy, sizeof(mFallbackWhy), "%s", aWhy);
  }
  const int64_t busySince = mSession.BusySinceMsLocked();
  const char* busyWhat = mSession.BusyWhatLocked();
  mSession.Unlock();
  if (already) {
    return;
  }
  Log("GIVEN UP: %s. Every input from here is answered with an error and "
      "software takes over.", aWhy);
  if (busySince) {
    Log("the worker has been inside %s for %lld ms", busyWhat,
        (long long)(NowMs() - busySince));
  }
  DeclineFor(kFailDeclineMs, "a decoder was given up");
  RememberFailedContainer(mImageContainer.get());
}

void
Worker::Input(MediaRawData* aSample)
{
  mSession.Lock();
  bool gaveUp = mGaveUp;
  // The worker cannot watch itself when it is stuck inside the component:
  // the reader looks at how long its present call has lasted.
  const int64_t busySince = mSession.BusySinceMsLocked();
  const bool stuck = !gaveUp && busySince &&
                     NowMs() - busySince > kBusyGiveUpMs;
  if (!gaveUp && !stuck) {
    mInputs.AppendElement(aSample);
    mUnanswered++;
    mSession.NotifyLocked();
  }
  mSession.Unlock();
  if (stuck) {
    ReaderGivesUp("the worker is stuck inside a call of the component");
    gaveUp = true;
  }
  if (gaveUp) {
    ReaderCallError();
  }
}

void
Worker::Drain()
{
  mSession.Lock();
  const bool gaveUp = mGaveUp;
  if (!gaveUp) {
    mDrainRequested = true;
    mSession.NotifyLocked();
  }
  mSession.Unlock();
  if (gaveUp) {
    ReaderCallDrainComplete();
  }
}

void
Worker::Flush()
{
  const int64_t deadline = NowMs() + kFlushAnswerMs;
  mSession.Lock();
  // What the reader queued before the flush is dropped here. The worker
  // drops what it holds itself when it sees the request.
  mInputs.Clear();
  mUnanswered = 0;
  mDrainRequested = false;
  mSeekThreshold = -1;
  if (mGaveUp || mExited) {
    mSession.Unlock();
    return;
  }
  mFlushRequested = true;
  const uint32_t want = mFlushesDone + 1;
  mSession.NotifyLocked();
  while (mFlushesDone < want && !mExited) {
    if (!mSession.WaitUntilLocked(deadline) && NowMs() >= deadline) {
      break;
    }
  }
  const bool done = mFlushesDone >= want || mExited;
  mSession.Unlock();
  if (!done) {
    ReaderGivesUp("the worker did not answer a flush in 2000 ms");
  }
}

void
Worker::SetSeekThreshold(int64_t aTime)
{
  mSession.Lock();
  mSeekThreshold = aTime;
  mSession.Unlock();
}

void
Worker::Shutdown()
{
  // No call of the reader's callback is in flight after this, and none
  // follows.
  pthread_mutex_lock(&mCallbackLock);
  mCallback = nullptr;
  pthread_mutex_unlock(&mCallbackLock);

  mSession.Lock();
  // A worker the reader has given up on was waited for already (the flush's
  // 2000 ms): it gets a moment more, not a second full wait.
  const int waitMs = mGaveUp ? kGaveUpAnswerMs : kShutdownAnswerMs;
  const int64_t deadline = NowMs() + waitMs;
  mQuit = true;
  mInputs.Clear();
  mSession.NotifyLocked();
  while (!mExited) {
    if (!mSession.WaitUntilLocked(deadline) && NowMs() >= deadline) {
      break;
    }
  }
  const bool exited = mExited;
  const int64_t busySince = mSession.BusySinceMsLocked();
  const char* busyWhat = mSession.BusyWhatLocked();
  mSession.Unlock();
  if (!exited) {
    Log("shutdown: the component did not close in %d ms: left behind. The "
        "hardware decoder stays unavailable to this process until it does.",
        waitMs);
    if (busySince) {
      Log("shutdown: the worker has been inside %s for %lld ms", busyWhat,
          (long long)(NowMs() - busySince));
    }
  }
}

// ---------------------------------------------------------------------------
// The callback, from either side.

bool
Worker::WorkerMayCall()
{
  mSession.Lock();
  const bool allowed = !mFlushRequested && !mQuit && !mGaveUp;
  mSession.Unlock();
  return allowed;
}

bool
Worker::WorkerMayAnswer(bool aEveryInput)
{
  mSession.Lock();
  const bool allowed = !mFlushRequested && !mQuit && !mGaveUp;
  if (allowed) {
    // InputExhausted answers one input. An error answers them all: the
    // reader shuts the decoder down when it gets one.
    mUnanswered = aEveryInput || !mUnanswered ? 0 : mUnanswered - 1;
  }
  mSession.Unlock();
  return allowed;
}

void
Worker::CallOutput(MediaData* aData)
{
  if (!WorkerMayCall()) {
    return;
  }
  pthread_mutex_lock(&mCallbackLock);
  if (mCallback) {
    mCallback->Output(aData);
  }
  pthread_mutex_unlock(&mCallbackLock);
}

void
Worker::CallInputExhausted()
{
  if (!WorkerMayAnswer(false)) {
    return;
  }
  pthread_mutex_lock(&mCallbackLock);
  if (mCallback) {
    mCallback->InputExhausted();
  }
  pthread_mutex_unlock(&mCallbackLock);
}

void
Worker::CallDrainComplete()
{
  if (!WorkerMayCall()) {
    return;
  }
  pthread_mutex_lock(&mCallbackLock);
  if (mCallback) {
    mCallback->DrainComplete();
  }
  pthread_mutex_unlock(&mCallbackLock);
}

void
Worker::CallError()
{
  // A flush that is asked for drops the error here. The decoder stays
  // failed, and the first input after the flush is answered with it.
  if (!WorkerMayAnswer(true)) {
    return;
  }
  ReaderCallError();
}

void
Worker::ReaderCallError()
{
  // The reader shuts this decoder down, makes a new one and goes on from
  // the last picture it showed. The module declines for a while and keeps
  // this video in its list, so the new one is software's.
  bool told = false;
  pthread_mutex_lock(&mCallbackLock);
  if (mCallback) {
    mCallback->Error(
      MediaResult(NS_ERROR_DOM_MEDIA_NEED_NEW_DECODER,
                  RESULT_DETAIL("jihad omx: the hardware decoder failed")));
    told = true;
  }
  pthread_mutex_unlock(&mCallbackLock);
  if (told) {
    LogFallbackOnce();
  }
}

// ---------------------------------------------------------------------------
// The fallback line.

void
Worker::NoteProgress()
{
  mSession.Lock();
  mLastProgressAtMs = NowMs();
  mSession.Unlock();
}

// Why this decoder stops being used, and when that was seen. The first
// reason is kept.
void
Worker::NoteFailure(const char* aWhy)
{
  mSession.Lock();
  if (!mFailSeenAtMs) {
    mFailSeenAtMs = NowMs();
    snprintf(mFallbackWhy, sizeof(mFallbackWhy), "%s", aWhy);
  }
  mSession.Unlock();
}

// One line when the reader is first told to make a new decoder: why, and
// how long the video stood still on the hardware's account. A device script
// waits for it. What the line cannot say is when software's first picture
// came: that is the new decoder's, and the page's own clock shows it.
void
Worker::LogFallbackOnce()
{
  char why[sizeof(mFallbackWhy)];
  mSession.Lock();
  const bool first = !mFallbackLogged;
  mFallbackLogged = true;
  memcpy(why, mFallbackWhy, sizeof(why));
  const int64_t seenAt = mFailSeenAtMs;
  const int64_t progressAt = mLastProgressAtMs;
  mSession.Unlock();
  if (!first) {
    return;
  }
  const int64_t now = NowMs();
  Log("fallback: the hardware decoder was given up in mid-stream (%s); the "
      "reader was told %lld ms after that, %lld ms after the hardware's last "
      "picture (or its open or flush); software goes on from the last "
      "picture returned", why, (long long)(now - seenAt),
      (long long)(now - progressAt));
}

// ---------------------------------------------------------------------------
// The watcher's thread.

/* static */ void
Worker::WatchMain(void* aArg)
{
  // Takes over the reference Start() added.
  RefPtr<Worker> self = dont_AddRef(static_cast<Worker*>(aArg));
  PR_SetCurrentThreadName("JihadOmxWatch");
  while (self->WatchTick()) {
    PR_Sleep(PR_MillisecondsToInterval(kWatchEveryMs));
  }
}

// One look at the worker. False when there is nothing left to watch.
//
// The worker is given up when it has been inside one call of the component
// for kBusyGiveUpMs AND the reader waits for it: an input not answered, or a
// drain not ended. Then the reader is answered from here, as AnswerDead
// would: an error for the input, else the end for the drain. Without the second
// condition an error could reach a reader that is not waiting for one, in
// the middle of an internal seek, where it asserts.
//
// Both locks are held across the look and the answer. The reader's Input,
// Drain and Flush take the session's lock first thing, so each of them comes
// wholly before this (and is seen here) or wholly after (and sees mGaveUp).
// In particular no answer is given from here once a Flush has begun: Flush
// empties what the reader waits for before it does anything else. This is
// the one place where the reader's callback is called under the session's
// lock. The callback only posts a task to the reader's queue.
bool
Worker::WatchTick()
{
  bool fire = false;
  bool told = false;
  int64_t busyMs = 0;
  const char* busyWhat = "";
  pthread_mutex_lock(&mCallbackLock);
  mSession.Lock();
  const bool over = mQuit || mExited || mGaveUp;
  const int64_t busySince = mSession.BusySinceMsLocked();
  const int64_t now = NowMs();
  if (!over && busySince && now - busySince > kBusyGiveUpMs &&
      (mUnanswered || mDrainRequested)) {
    fire = true;
    mGaveUp = true;
    busyMs = now - busySince;
    busyWhat = mSession.BusyWhatLocked();
    const bool input = mUnanswered > 0;
    const bool drain = mDrainRequested;
    mUnanswered = 0;
    mDrainRequested = false;
    mInputs.Clear();
    if (!mFailSeenAtMs) {
      mFailSeenAtMs = now;
      snprintf(mFallbackWhy, sizeof(mFallbackWhy),
               "the worker stopped inside %s", busyWhat);
    }
    if (mCallback) {
      // When both are owed the error goes alone (see AnswerDead).
      if (input) {
        mCallback->Error(
          MediaResult(NS_ERROR_DOM_MEDIA_NEED_NEW_DECODER,
                      RESULT_DETAIL("jihad omx: the hardware decoder "
                                    "stopped answering")));
        told = true;
      } else if (drain) {
        mCallback->DrainComplete();
      }
    }
  }
  mSession.Unlock();
  pthread_mutex_unlock(&mCallbackLock);
  if (fire) {
    Log("GIVEN UP: the worker has been inside %s for %lld ms while the "
        "reader waits for its answer. The reader is answered in its place, "
        "every input from here is answered with an error and software takes "
        "over.", busyWhat, (long long)busyMs);
    DeclineFor(kFailDeclineMs, "a decoder was given up");
    RememberFailedContainer(mImageContainer.get());
    if (told) {
      LogFallbackOnce();
    }
  }
  return !over && !fire;
}

void
Worker::ReaderCallDrainComplete()
{
  pthread_mutex_lock(&mCallbackLock);
  if (mCallback) {
    mCallback->DrainComplete();
  }
  pthread_mutex_unlock(&mCallbackLock);
}

// ---------------------------------------------------------------------------
// The worker's thread.

/* static */ void
Worker::ThreadMain(void* aArg)
{
  // Takes over the reference Start() added.
  RefPtr<Worker> self = dont_AddRef(static_cast<Worker*>(aArg));
  PR_SetCurrentThreadName("JihadOmx");
  self->Run();
}

void
Worker::Run()
{
  const bool opened = OpenSession();
  if (opened) {
    LogPort("open");
  }
  mSession.Lock();
  mOpenState = opened ? 1 : -1;
  mSession.NotifyLocked();
  mSession.Unlock();

  if (opened) {
    Loop();
  }

  const int64_t t0 = NowMs();
  mSession.Close();
  mCurrent = nullptr;
  GiveTokenBack();
  Log("shutdown: closed and the hardware given back, %lld ms; %u samples in, "
      "%u pictures out, %u left out", (long long)(NowMs() - t0), mSamplesIn, mPicturesOut, mPicturesLeftOut);
  mSession.Lock();
  mInputs.Clear();
  mExited = true;
  mSession.NotifyLocked();
  mSession.Unlock();
}

void
Worker::Loop()
{
  for (;;) {
    mSession.Lock();
    for (;;) {
      if (mQuit || mFlushRequested || HasWorkLocked()) {
        break;
      }
      // While a time limit runs (a sample waiting for a buffer, a drain) the
      // worker looks again every 50 ms. Otherwise it sleeps until it is
      // notified, a second at a time.
      const bool timed =
        !mDead && (!!mCurrent || mOwesExhausted || mDraining ||
                   mSamplesSincePicture >= kNoPictureSamples);
      mSession.WaitUntilLocked(NowMs() + (timed ? 50 : 1000));
      if (timed) {
        break;
      }
    }
    const bool quit = mQuit;
    const bool flush = mFlushRequested;
    mSession.Unlock();
    if (quit) {
      return;
    }
    if (flush) {
      DoFlush();
      continue;
    }
    Step();
  }
}

// True when Step() has something to do now. Every condition here is one that
// Step() ends, so the loop cannot spin.
bool
Worker::HasWorkLocked() const
{
  if (mDead) {
    return !mInputs.IsEmpty() || mDrainRequested;
  }
  if (mSession.ErrorsLocked() || mSession.HasDoneOutputLocked() ||
      mSession.PortChangedLocked()) {
    return true;
  }
  const bool freeInput = mSession.FreeInputsLocked() > 0;
  if (!mCurrent && !mOwesExhausted && !mInputs.IsEmpty()) {
    return true;
  }
  if (mCurrent && (freeInput || mNeedOpen || mAfterEos)) {
    return true;
  }
  if (mOwesExhausted && freeInput) {
    return true;
  }
  if (mDrainRequested && !mDraining) {
    return true;
  }
  if (mDraining && !mEosSent && !mCurrent && freeInput) {
    return true;
  }
  return false;
}

void
Worker::Step()
{
  if (mDead) {
    AnswerDead();
    return;
  }

  // Test only (media.jihad-omx.test.error-after): once this decoder has
  // given that many pictures the component's error event is raised, through
  // the session's callback as the component would. Rule 1 below finds it.
  const bool testPrefs = TestPrefsReadable();
  const uint32_t errorAfter =
    testPrefs ? uint32_t(MediaPrefs::PDMJihadOmxTestErrorAfter()) : 0;
  if (errorAfter && mPicturesOut >= errorAfter && !mTestErrorRaised &&
      mSession.IsOpen()) {
    mTestErrorRaised = true;
    Log("test: the component's error event is raised after %u pictures "
        "(media.jihad-omx.test.error-after)", mPicturesOut);
    mSession.TestRaiseError();
  }

  // 1. An error the component reported.
  mSession.Lock();
  const uint32_t errors = mSession.ErrorsLocked();
  const uint32_t lastError = mSession.LastErrorLocked();
  mSession.Unlock();
  if (errors) {
    Fail("the component reported error 0x%x", lastError);
    return;
  }

  // 2. The pictures the component filled, oldest first. Each buffer goes
  // back to the component as soon as its picture is copied out.
  // Test only (media.jihad-omx.test.no-picture-after): once this decoder
  // has given that many pictures the next ones are thrown away, as if the
  // component had stopped filling buffers. The buffer goes back to the
  // component as always, so it keeps taking samples, and the rule for
  // samples that give no picture (7) is what ends it.
  const uint32_t noPictureAfter =
    testPrefs ? uint32_t(MediaPrefs::PDMJihadOmxTestNoPictureAfter()) : 0;
  while (OMX_BUFFERHEADERTYPE* buffer = mSession.TakeDoneOutput()) {
    const bool eos = !!(buffer->nFlags & OMX_BUFFERFLAG_EOS);
    if (buffer->nFilledLen > 0 && noPictureAfter &&
        mPicturesOut >= noPictureAfter) {
      if (!mTestDropLogged) {
        mTestDropLogged = true;
        Log("test: pictures are thrown away from here, after %u "
            "(media.jihad-omx.test.no-picture-after)", mPicturesOut);
      }
    } else if (buffer->nFilledLen > 0) {
      // The last buffer of a stream can carry a picture and the end-of-stream
      // flag together (the Flash player's trace: len 196608, flags 0x11).
      if (!DeliverPicture(buffer)) {
        return;
      }
    } else if (TraceOn()) {
      Log("out: an empty buffer, flags 0x%lx", (unsigned long)buffer->nFlags);
    }
    if (eos) {
      // Nothing more is asked of the component until it is reset.
      mEosOut = true;
      mAfterEos = true;
    } else {
      mSession.GiveBack(buffer);
    }
  }

  // 3. The output port changed (the stream's real size is known).
  mSession.Lock();
  const bool portChanged = mSession.PortChangedLocked();
  mSession.Unlock();
  if (portChanged) {
    if (!mSession.Reconfigure()) {
      Fail("the output port could not be reconfigured");
      return;
    }
    LogPort("reconfigure");
  }

  // 4. The next sample, one at a time.
  if (!mCurrent && !mOwesExhausted) {
    mSession.Lock();
    if (!mInputs.IsEmpty()) {
      mCurrent = mInputs[0];
      mInputs.RemoveElementAt(0);
    }
    mSession.Unlock();
    mCurrentPos = 0;
    mHeaderEnd = 0;
  }
  if (mCurrent) {
    if (!PrepareForInput() || !Feed()) {
      return;
    }
  }

  // 5. InputExhausted, once the sample is with the component AND an input
  // buffer is free for the next one. It does not wait for a picture: the
  // component keeps two pictures inside before the first comes out.
  mSession.Lock();
  const bool freeInput = mSession.FreeInputsLocked() > 0;
  mSession.Unlock();
  if (mOwesExhausted && freeInput) {
    mOwesExhausted = false;
    mStallSinceMs = 0;
    CallInputExhausted();
  }

  // 6. The component has stopped taking input when a sample waits too long
  // for an input buffer. The clock starts again at each buffer handed over
  // (Feed) and each InputExhausted.
  const int64_t now = NowMs();
  if (mCurrent || mOwesExhausted) {
    if (!mStallSinceMs) {
      mStallSinceMs = now;
    } else if (now - mStallSinceMs > kStallMs) {
      Fail("no input buffer came back in %d ms", kStallMs);
      return;
    }
  } else {
    mStallSinceMs = 0;
  }

  // 7. The component takes samples and gives no picture. Input buffers
  // come back and the stall rule above sees nothing wrong, so this one
  // counts samples against pictures.
  if (mSamplesSincePicture >= kNoPictureSamples && mNoPictureSinceMs &&
      now - mNoPictureSinceMs > kNoPictureMs) {
    Fail("%u samples in and no picture for %lld ms", mSamplesSincePicture,
         (long long)(now - mNoPictureSinceMs));
    return;
  }

  // 8. The drain.
  StepDrain(now);
}

// The component made ready for the sample in mCurrent. False after Fail().
bool
Worker::PrepareForInput()
{
  if (mNeedOpen) {
    // The flush that closed the component gave the token back (DoFlush). A
    // video made since then may hold the hardware now: this one then steps
    // aside, and the decoder the reader makes in its place is software's.
    if (!mHoldsToken) {
      if (!TakeToken()) {
        Yield("another video took the hardware decoder while a flush had "
              "this one's component closed");
        return false;
      }
      mHoldsToken = true;
    }
    const int64_t t0 = NowMs();
    if (!OpenSession()) {
      Fail("the component could not be opened again after a flush");
      return false;
    }
    LogPort("reopen");
    mNeedOpen = false;
    mAfterEos = false;
    mFedSinceOpen = false;
    mEosOut = false;
    mSamplesSincePicture = 0;
    mNoPictureSinceMs = 0;
    Log("reopen: the component is open again for the input after a flush, "
        "%lld ms", (long long)(NowMs() - t0));
  } else if (mAfterEos) {
    if (!ResetComponent("input after the end of the stream")) {
      Fail("the component could not be reset after the end of the stream");
      return false;
    }
  }
  return true;
}

// The sample in mCurrent handed to the component, as far as free input
// buffers allow. False after Fail().
bool
Worker::Feed()
{
  while (mCurrent) {
    mSession.Lock();
    const bool freeInput = mSession.FreeInputsLocked() > 0;
    const int64_t threshold = mSeekThreshold;
    mSession.Unlock();
    // Before a seek's target a picture nothing else is decoded from is left out (a third of a usual stream): it would
    // cost its 12 ms and be thrown away. The reader is told of it as of any other before the target (NullData).
    if (threshold >= 0 && mCurrentPos == 0 && mFedSinceOpen && !mCurrent->mKeyframe &&
        mCurrent->mTime + mCurrent->mDuration < threshold && IsUnreferencedPicture(mCurrent->Data(), mCurrent->Size())) {
      RefPtr<MediaData> nothing = new NullData(mCurrent->mOffset, mCurrent->mTime, mCurrent->mDuration);
      mCurrent = nullptr;
      mOwesExhausted = true;
      mPicturesLeftOut++;
      CallOutput(nothing);
      return true;
    }
    if (!freeInput) {
      return true;
    }
    const uint8_t* data = mCurrent->Data();
    const size_t size = mCurrent->Size();
    if (!data || !size) {
      // Nothing to decode in it: answered like any sample.
      mCurrent = nullptr;
      mOwesExhausted = true;
      return true;
    }
    if (mCurrentPos == 0) {
      // The parameter sets H264Converter puts before the first key picture
      // after a decoder is made or flushed go in a buffer of their own,
      // marked as codec configuration, as the probe sends them. Later
      // samples go whole, parameter sets included.
      mHeaderEnd = 0;
      if (mSettings.mSplitHeaders && !mFedSinceOpen) {
        mHeaderEnd = LeadingParameterSets(data, size);
        if (mHeaderEnd >= size) {
          mHeaderEnd = 0;
        }
      }
      SampleTime time;
      time.mTime = mCurrent->mTime;
      time.mFedTime = mCurrent->mTime;
      if (threshold >= 0 && mCurrent->mTime + mCurrent->mDuration < threshold &&
          (mHurriedTime > kHurriedBase || threshold - mCurrent->mTime >= kHurryFrom)) {
        time.mFedTime = mHurriedTime += kHurriedStep;
      }
      time.mDuration = mCurrent->mDuration;
      time.mOffset = mCurrent->mOffset;
      time.mKeyframe = mCurrent->mKeyframe;
      if (time.mTime + time.mDuration > mMaxFedEnd) {
        mMaxFedEnd = time.mTime + time.mDuration;
      }
      if (mTimes.Length() >= kMaxTimes) {
        mTimes.RemoveElementAt(0);
      }
      mTimes.AppendElement(time);
    }
    size_t end = size;
    uint32_t flags = OMX_BUFFERFLAG_ENDOFFRAME;
    if (mCurrentPos < mHeaderEnd) {
      end = mHeaderEnd;
      flags |= OMX_BUFFERFLAG_CODECCONFIG;
    }
    const size_t length = end - mCurrentPos;
    if (length > mSession.InputBufferSize()) {
      Fail("a sample of %u bytes is larger than the input buffer (%u)",
           unsigned(length), mSession.InputBufferSize());
      return false;
    }
    const OMX_ERRORTYPE r =
      mSession.SendInput(data + mCurrentPos, uint32_t(length),
                         mTimes.LastElement().mFedTime, flags);
    if (r != OMX_ErrorNone) {
      Fail("EmptyThisBuffer failed: 0x%x", unsigned(r));
      return false;
    }
    if (TraceOn()) {
      Log("in: time %lld us, %u B, flags 0x%x, key %d",
          (long long)mCurrent->mTime, unsigned(length), flags,
          int(mCurrent->mKeyframe));
    }
    mCurrentPos = end;
    mStallSinceMs = 0;
    if (mCurrentPos >= size) {
      mCurrent = nullptr;
      mOwesExhausted = true;
      mFedSinceOpen = true;
      mSamplesIn++;
      if (mSamplesSincePicture++ == 0) {
        mNoPictureSinceMs = NowMs();
      }
    }
  }
  return true;
}

void
Worker::StepDrain(int64_t aNowMs)
{
  mSession.Lock();
  if (mDrainRequested && !mDraining) {
    mDraining = true;
    mEosSent = false;
    mEosOut = false;
    mDrainStartMs = aNowMs;
    mSession.ClearEosEventLocked();
  }
  const bool freeInput = mSession.FreeInputsLocked() > 0;
  const int64_t eosEventAt = mSession.EosEventAtMsLocked();
  mSession.Unlock();
  if (!mDraining) {
    return;
  }
  if (!mEosSent && !mCurrent) {
    if (!mFedSinceOpen || mNeedOpen || mAfterEos) {
      FinishDrain("nothing is inside the component");
      return;
    }
    if (freeInput) {
      // An empty buffer with the end-of-stream flag, as the probe sends,
      // and stamped as the probe stamps it: with a time of its own after
      // every sample's (not 0, which a component that keeps its times in
      // order could hand to a picture).
      const OMX_ERRORTYPE r =
        mSession.SendInput(nullptr, 0, mMaxFedEnd, OMX_BUFFERFLAG_EOS);
      if (r != OMX_ErrorNone) {
        // Fail() completes the drain.
        Fail("the end-of-stream buffer was refused: 0x%x", unsigned(r));
        return;
      }
      mEosSent = true;
      mAfterEos = true;
      if (TraceOn()) {
        Log("in: end of stream");
      }
    }
  }
  if (mEosOut) {
    FinishDrain("the end of the stream came out");
  } else if (mEosSent && eosEventAt &&
             aNowMs - eosEventAt > kEosEventGraceMs) {
    FinishDrain("the end-of-stream event came, with no last buffer after it");
  } else if (aNowMs - mDrainStartMs > kDrainMs) {
    FinishDrain("TIMED OUT, completed anyway");
  }
}

void
Worker::FinishDrain(const char* aWhy)
{
  mDraining = false;
  mSession.Lock();
  mDrainRequested = false;
  mSession.Unlock();
  Log("drain: %s, %lld ms; %u samples in, %u pictures out", aWhy,
      (long long)(NowMs() - mDrainStartMs), mSamplesIn, mPicturesOut);
  CallDrainComplete();
}

// The reader's Flush(). It waits for this (kFlushAnswerMs at most).
void
Worker::DoFlush()
{
  const int64_t t0 = NowMs();
  mCurrent = nullptr;
  mCurrentPos = 0;
  mOwesExhausted = false;
  mErrorOwed = false;
  mStallSinceMs = 0;
  mDraining = false;
  mEosSent = false;
  mEosOut = false;
  mTimes.Clear();
  mMaxFedEnd = 0;
  mSamplesSincePicture = 0;
  mNoPictureSinceMs = 0;

  const char* what;
  if (mDead) {
    what = "the decoder has failed, nothing to do";
  } else if (mNeedOpen) {
    what = "the component is closed already";
  } else if (!mFedSinceOpen && !mAfterEos) {
    // A flush right after the decoder is made, or two in a row.
    what = "nothing was fed since the open, the component is kept";
  } else {
    // OMX_CommandFlush on both ports: every buffer comes back, the output's
    // are handed to the component again. On the device this takes 12 ms and
    // the first picture comes 46 ms after it, fed from the next key picture
    // with the parameter sets before it (H264Converter does that). It is not
    // used once the end of the stream was signalled: whether the component
    // decodes again after that and a flush has not been seen on the device.
    const bool tryFlush = mSettings.mFlushMode == 1 && !mAfterEos;
    if (tryFlush && mSession.FlushPorts()) {
      mSession.GiveBackAll();
      mFedSinceOpen = false;
      what = "OMX flush on both ports, the output buffers given back";
    } else {
      // The other way, and what follows an OMX flush that failed: the
      // component is freed and a new one taken, as the Flash player does for
      // a seek. The close is done here. The open waits for the next input,
      // so a flush that is followed by Shutdown, or by a pause, does not take
      // the hardware again for nothing.
      if (tryFlush) {
        mSession.MarkBroken();
      }
      mSession.Close();
      mNeedOpen = true;
      // The token goes back with the component (review F-014): while this
      // video waits for its next input, which after a seek into what is not
      // loaded yet can be long, a video made meanwhile may have the hardware.
      // PrepareForInput takes the token again.
      GiveTokenBack();
      what = tryFlush
               ? "the OMX flush FAILED: closed and the hardware given back, "
                 "opened again at the next input"
               : "closed and the hardware given back, opened again at the "
                 "next input";
    }
  }
  NoteProgress();

  mSession.Lock();
  mFlushRequested = false;
  mFlushesDone++;
  mSession.NotifyLocked();
  mSession.Unlock();
  Log("flush: %s, %lld ms", what, (long long)(NowMs() - t0));
}

// The component made new without a flush from the reader: for input that
// comes after the end of the stream was signalled. Always a close and an open
// (see DoFlush for why not an OMX flush).
bool
Worker::ResetComponent(const char* aWhy)
{
  const int64_t t0 = NowMs();
  mSession.Close();
  const bool ok = OpenSession();
  if (ok) {
    LogPort("reset");
  }
  mAfterEos = false;
  mFedSinceOpen = false;
  mEosOut = false;
  mSamplesSincePicture = 0;
  mNoPictureSinceMs = 0;
  Log("reset (%s): closed and opened again, %s, %lld ms", aWhy,
      ok ? "ok" : "FAILED", (long long)(NowMs() - t0));
  return ok;
}

// Every open of the component goes through here. The test prefs are read
// at each open, so a script can set one while a video plays and have it
// meet the next open (after a flush that closed the component, or after the
// end of the stream).
bool
Worker::OpenSession()
{
  const bool testPrefs = TestPrefsReadable();
  mSession.SetTestHooks(
    testPrefs && uint32_t(MediaPrefs::PDMJihadOmxTestOpenFail()) != 0,
    testPrefs ? uint32_t(MediaPrefs::PDMJihadOmxTestOpenHangMs()) : 0);
  mHurriedTime = kHurriedBase;   // its clock is the stream's own again
  const bool opened = mSession.Open(mWidth, mHeight, kOpenBudgetMs);
  if (opened) {
    NoteProgress();
  }
  return opened;
}

// The test prefs are read only while the reader still has this decoder. A
// worker left behind inside a call of the component can come back after the
// reader, and at the process's end after the prefs themselves, are gone.
bool
Worker::TestPrefsReadable()
{
  mSession.Lock();
  const bool readable = !mQuit;
  mSession.Unlock();
  return readable;
}

void
Worker::GiveTokenBack()
{
  if (mHoldsToken) {
    mHoldsToken = false;
    ReleaseToken();
  }
}

// One line that sets what the port says beside what this module reads. The
// two are independent: the layout comes from the stream's width and height.
void
Worker::LogPort(const char* aWhen)
{
  const PortGeometry& port = mSession.Geometry();
  mLogNextPicture = true;
  Log("%s: the port says %ux%u stride %d slice %u, %u buffers of %u B, "
      "colour format 0x%x (not acted on). Read as tiles for %ux%u: %u "
      "across, %u rows of luma tiles, %u of chroma, chroma at %u, %u B a "
      "picture%s",
      aWhen, port.mFrameWidth, port.mFrameHeight, port.mStride,
      port.mSliceHeight, port.mBufferCount, port.mBufferSize,
      port.mColorFormat, mWidth, mHeight, mLayout.mTilesWide,
      mLayout.mLumaTilesHigh, mLayout.mChromaTilesHigh, mLayout.mChromaOffset,
      mLayout.mBytesNeeded,
      port.mBufferSize < mLayout.mBytesNeeded
        ? " (MORE than a buffer holds: expected before the port's change, "
          "a failure after it)" : "");
}

// One filled output buffer made into a picture for the reader. The buffer is
// only read here: the caller gives it back. False after Fail().
//
// Copies. The decoder's buffer is slow to read (118 to 184 MB/s measured on
// the device), so each of its bytes is read once, by DetileToPlanes, which
// writes the Y, Cb and Cr planes in one pass. Where the image lets its buffer
// be written directly that pass is the only copy. Where it does not (an image
// backed by a texture shared with the compositor, which must come from its
// recycler) the planes go to mScratch first and the image copies them from
// there: a second copy, from ordinary memory.
bool
Worker::DeliverPicture(OMX_BUFFERHEADERTYPE* aBuffer)
{
  int64_t time = int64_t(aBuffer->nTimeStamp);

  // What the sample of this time carried in.
  SampleTime sample;
  bool known = false;
  for (uint32_t i = 0; i < mTimes.Length(); i++) {
    if (mTimes[i].mFedTime == time) {
      sample = mTimes[i];
      time = sample.mTime;
      mTimes.RemoveElementAt(i);
      known = true;
      break;
    }
  }
  if (known) {
    mLastDuration = sample.mDuration;
  } else if (time > kHurriedBase) {
    // One before a seek's target whose sample is forgotten: nobody waits for it.
    mPicturesOut++;
    mSamplesSincePicture = 0;
    mNoPictureSinceMs = 0;
    NoteProgress();
    return true;
  } else {
    sample.mTime = time;
    sample.mDuration = mLastDuration;
    sample.mOffset = 0;
    sample.mKeyframe = false;
    if (!mWarnedUnknownTime) {
      mWarnedUnknownTime = true;
      Log("picture: time %lld us is not the time of a sample fed. Durations "
          "are guessed for such pictures (logged once)", (long long)time);
    }
  }

  const uint32_t available =
    aBuffer->nAllocLen > aBuffer->nOffset
      ? uint32_t(aBuffer->nAllocLen - aBuffer->nOffset) : 0;
  const uint32_t filled = uint32_t(aBuffer->nFilledLen);
  if (mLogNextPicture || TraceOn()) {
    mLogNextPicture = false;
    Log("out: time %lld us, %lu B filled of %lu, offset %lu, flags 0x%lx; "
        "%u B read; the sample is %s",
        (long long)time, (unsigned long)aBuffer->nFilledLen,
        (unsigned long)aBuffer->nAllocLen, (unsigned long)aBuffer->nOffset,
        (unsigned long)aBuffer->nFlags, mLayout.mBytesNeeded,
        known ? "known" : "UNKNOWN");
  }
  // Never read past the buffer or past what the component filled. On the
  // device a picture fills its buffer exactly (368640, 663552, 1433600 B).
  if (mLayout.mBytesNeeded > available || mLayout.mBytesNeeded > filled) {
    Fail("a picture of %ux%u is %u B in tiles and the buffer holds %u, %u "
         "of them filled", mWidth, mHeight, mLayout.mBytesNeeded, available,
         filled);
    return false;
  }
  if (filled > mLayout.mBytesNeeded && !mWarnedLong) {
    mWarnedLong = true;
    Log("picture: the component filled %u B and a picture of %ux%u is %u B "
        "in tiles: the layout may not be this stream's (logged once)", filled,
        mWidth, mHeight, mLayout.mBytesNeeded);
  }

  // A picture before a seek's target is never shown. The reader is told only that it was decoded (NullData), and its bytes,
  // slow to read, stay where they are.
  mSession.Lock();
  const bool unseen =
    mSeekThreshold >= 0 && time + sample.mDuration < mSeekThreshold;
  if (!unseen) {
    mSeekThreshold = -1;
  }
  mSession.Unlock();
  if (unseen) {
    mPicturesOut++;
    mSamplesSincePicture = 0;
    mNoPictureSinceMs = 0;
    NoteProgress();
    RefPtr<MediaData> nothing =
      new NullData(sample.mOffset, time, sample.mDuration);
    CallOutput(nothing);
    return true;
  }

  const uint8_t* tiles = aBuffer->pBuffer + aBuffer->nOffset;
  const gfx::IntRect pictureRect = mInfo.ScaledImageRect(mWidth, mHeight);
  const uint32_t chromaWidth = (mWidth + 1) / 2;

  RefPtr<VideoData> picture;
  RefPtr<layers::PlanarYCbCrImage> image;
  uint8_t* direct = nullptr;
  if (mImageContainer && !mSharedImages) {
    image = mImageContainer->CreatePlanarYCbCrImage();
    if (image && image->AsSharedPlanarYCbCrImage()) {
      // Found out once. From here no image is made only to be asked its
      // class and thrown away: CreateAndCopyData makes the one that is used.
      mSharedImages = true;
      image = nullptr;
    } else if (image) {
      direct = image->AllocateAndGetNewBuffer(mLayout.mPlanarBytes);
    }
  }
  if (direct) {
    // The one-copy way: the planes are written into the image's own buffer
    // and the image is told where they are.
    DetileToPlanes(tiles, mLayout, mSettings.mSwapChroma, direct);
    layers::PlanarYCbCrData data;
    data.mYChannel = direct;
    data.mYStride = int32_t(mLayout.mYStride);
    data.mYSize = gfx::IntSize(int32_t(mWidth), int32_t(mHeight));
    data.mYSkip = 0;
    data.mCbChannel = direct + mLayout.mCbOffset;
    data.mCrChannel = direct + mLayout.mCrOffset;
    data.mCbCrStride = int32_t(mLayout.mCbCrStride);
    data.mCbCrSize =
      gfx::IntSize(int32_t(chromaWidth), int32_t(mLayout.mChromaHeight));
    data.mCbSkip = 0;
    data.mCrSkip = 0;
    data.mPicX = pictureRect.x;
    data.mPicY = pictureRect.y;
    data.mPicSize = pictureRect.Size();
    data.mStereoMode = mInfo.mStereoMode;
    data.mYUVColorSpace = mColorSpace;
    data.mColorRange = mColorRange;
    // As VideoData::SetVideoDataToImage does: no conversion to RGB now.
    image->SetDelayedConversion(true);
    if (!image->AdoptData(data)) {
      Fail("the image did not take a picture of %ux%u", mWidth, mHeight);
      return false;
    }
    picture =
      VideoData::CreateFromImage(mInfo, sample.mOffset, time, sample.mDuration,
                                 image, sample.mKeyframe, -1, pictureRect);
  } else {
    // The two-copy way, through the engine's own CreateAndCopyData, which
    // also covers a reader without an image container.
    if (!mScratch) {
      mScratch.reset(new (fallible) uint8_t[mLayout.mPlanarBytes]);
      if (!mScratch) {
        Fail("no memory for a picture's planes (%u B)", mLayout.mPlanarBytes);
        return false;
      }
    }
    DetileToPlanes(tiles, mLayout, mSettings.mSwapChroma, mScratch.get());
    VideoData::YCbCrBuffer b;
    b.mPlanes[0].mData = mScratch.get();
    b.mPlanes[0].mWidth = mWidth;
    b.mPlanes[0].mHeight = mHeight;
    b.mPlanes[0].mStride = mLayout.mYStride;
    b.mPlanes[0].mOffset = 0;
    b.mPlanes[0].mSkip = 0;
    b.mPlanes[1].mData = mScratch.get() + mLayout.mCbOffset;
    b.mPlanes[1].mWidth = chromaWidth;
    b.mPlanes[1].mHeight = mLayout.mChromaHeight;
    b.mPlanes[1].mStride = mLayout.mCbCrStride;
    b.mPlanes[1].mOffset = 0;
    b.mPlanes[1].mSkip = 0;
    b.mPlanes[2] = b.mPlanes[1];
    b.mPlanes[2].mData = mScratch.get() + mLayout.mCrOffset;
    b.mYUVColorSpace = mColorSpace;
    b.mColorRange = mColorRange;
    picture =
      VideoData::CreateAndCopyData(mInfo, mImageContainer, sample.mOffset,
                                   time, sample.mDuration, b, sample.mKeyframe,
                                   -1, pictureRect, mImageAllocator);
  }
  if (!picture) {
    Fail("no image for a picture of %ux%u", mWidth, mHeight);
    return false;
  }
  const int way = direct ? 1 : 2;
  if (way != mLastWay) {
    mLastWay = way;
    Log("picture: %s", direct
          ? "written straight into the image's buffer (one copy)"
          : "through a scratch buffer and the image's CopyData (two copies: "
            "the image is a shared texture, or there is no container)");
  }
  mPicturesOut++;
  mSamplesSincePicture = 0;
  mNoPictureSinceMs = 0;
  NoteProgress();
  // The reader wants pictures in presentation order, and the device's
  // decoder gives them so, each with the time of its sample (900 of 900 with
  // B pictures, main and high profile): they go on as they come.
  CallOutput(picture);
  return true;
}

// A failure after the decoder was given to the reader. The component is
// closed at once, the hardware given back, and the module declines new
// videos for a while so that the decoder the reader makes next is software's.
void
Worker::Fail(const char* aFormat, ...)
{
  char reason[256];
  va_list args;
  va_start(args, aFormat);
  vsnprintf(reason, sizeof(reason), aFormat, args);
  va_end(args);
  Log("FAILED: %s (%u samples in, %u pictures out)", reason, mSamplesIn,
      mPicturesOut);
  NoteFailure(reason);
  DeclineFor(kFailDeclineMs, "a decoder failed in mid-stream");
  // This video is software's from now on, at every decoder made for it.
  RememberFailedContainer(mImageContainer.get());

  const int64_t t0 = NowMs();
  mSession.MarkBroken();
  mSession.Close();
  GiveTokenBack();
  Log("after the failure: the hardware given back, %lld ms",
      (long long)(NowMs() - t0));
  Retire();
}

// This decoder steps aside with nothing having failed: it does not hold the
// hardware and cannot have it back. The reader is told to make a new
// decoder, as after a failure. The module does not decline and the video is
// not put in the list of those the hardware failed on, so a later decoder
// for it may be the hardware's again.
void
Worker::Yield(const char* aWhy)
{
  Log("stepped aside: %s (%u samples in, %u pictures out)", aWhy, mSamplesIn,
      mPicturesOut);
  NoteFailure(aWhy);
  Retire();
}

// The end of this decoder's use, after Fail or Yield: nothing is fed to the
// component any more, and the reader gets an error in answer to its input.
void
Worker::Retire()
{
  mDead = true;
  mNeedOpen = false;
  mErrorOwed = mErrorOwed || !!mCurrent || mOwesExhausted;
  mCurrent = nullptr;
  mOwesExhausted = false;
  mTimes.Clear();
  mSamplesSincePicture = 0;
  mNoPictureSinceMs = 0;
  AnswerDead();
}

// The reader's requests answered by a decoder that has failed: an error for
// an input, a completion for a drain. When both are owed the error goes
// alone: a drain's end beside it would make the reader report the end of the
// stream first, and the pictures still inside the failed decoder would never
// be shown. With the error alone the reader makes a new decoder and seeks
// back to the last picture it returned, which also ends its drain.
void
Worker::AnswerDead()
{
  mSession.Lock();
  const bool inputs = !mInputs.IsEmpty();
  mInputs.Clear();
  const bool drain = mDrainRequested;
  mDrainRequested = false;
  mSession.Unlock();
  mDraining = false;
  if (inputs || mErrorOwed) {
    mErrorOwed = false;
    CallError();
  } else if (drain) {
    CallDrainComplete();
  }
}

} // namespace jihadomx

// ---------------------------------------------------------------------------
// The shell the reader holds.

/* static */ already_AddRefed<MediaDataDecoder>
JihadOmxVideoDecoder::Create(const CreateDecoderParams& aParams)
{
  using namespace jihadomx;
  const VideoInfo& config = aParams.VideoConfig();

  Settings settings;
  settings.mSwapChroma = MediaPrefs::PDMJihadOmxSwapChroma();
  settings.mFlushMode = MediaPrefs::PDMJihadOmxFlushMode();
  settings.mSplitHeaders = MediaPrefs::PDMJihadOmxSplitHeaders();
  settings.mKeepReadyMs = MediaPrefs::PDMJihadOmxKeepReadyMs();

  // The colour space and range FFmpeg's decoder would set for this stream
  // (FFmpegVideoDecoder::CreateImage), read from the stream's headers.
  YUVColorSpace colorSpace = YUVColorSpace::BT601;
  ColorRange colorRange = ColorRange::LIMITED;
  mp4_demuxer::SPSData sps;
  if (mp4_demuxer::H264::DecodeSPSFromExtraData(config.mExtraData, sps)) {
    if (sps.colour_description_present_flag) {
      if (sps.matrix_coefficients == 1) {
        colorSpace = YUVColorSpace::BT709;
      } else if (sps.matrix_coefficients == 5 ||
                 sps.matrix_coefficients == 6) {
        colorSpace = YUVColorSpace::BT601;
      }
    }
    if (sps.video_full_range_flag) {
      colorRange = ColorRange::FULL;
    }
  }

  Log("create: %dx%d (shown %dx%d), %s, %s range; swap-chroma %d, flush mode "
      "%u, split-headers %d",
      config.mImage.width, config.mImage.height, config.mDisplay.width,
      config.mDisplay.height,
      colorSpace == YUVColorSpace::BT709 ? "BT.709" : "BT.601",
      colorRange == ColorRange::FULL ? "full" : "limited",
      int(settings.mSwapChroma), settings.mFlushMode,
      int(settings.mSplitHeaders));

  RefPtr<Worker> worker =
    new Worker(config, aParams.mCallback, aParams.mImageContainer,
               aParams.mKnowsCompositor, settings, colorSpace, colorRange);
  if (!worker->Start()) {
    return nullptr;
  }
  RefPtr<MediaDataDecoder> decoder = new JihadOmxVideoDecoder(worker);
  return decoder.forget();
}

JihadOmxVideoDecoder::JihadOmxVideoDecoder(jihadomx::Worker* aWorker)
  : mWorker(aWorker)
{
}

JihadOmxVideoDecoder::~JihadOmxVideoDecoder()
{
  // A decoder let go without Shutdown would leave its thread, the token and
  // the reader's callback behind.
  Shutdown();
}

RefPtr<MediaDataDecoder::InitPromise>
JihadOmxVideoDecoder::Init()
{
  // The component is open and executing since Create(): there is nothing
  // left that could fail here, and a rejection here would be an error to the
  // page.
  return InitPromise::CreateAndResolve(TrackInfo::kVideoTrack, __func__);
}

void
JihadOmxVideoDecoder::Input(MediaRawData* aSample)
{
  mWorker->Input(aSample);
}

void
JihadOmxVideoDecoder::Flush()
{
  mWorker->Flush();
}

void
JihadOmxVideoDecoder::Drain()
{
  mWorker->Drain();
}

void
JihadOmxVideoDecoder::SetSeekThreshold(const media::TimeUnit& aTime)
{
  mWorker->SetSeekThreshold(aTime.IsValid() && !aTime.IsInfinite()
                              ? aTime.ToMicroseconds() : -1);
}

void
JihadOmxVideoDecoder::Shutdown()
{
  // Once: the destructor calls this too.
  if (mShutdown) {
    return;
  }
  mShutdown = true;
  mWorker->Shutdown();
}

} // namespace mozilla
