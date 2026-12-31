/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*-*/
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "CanvasCaptureMediaStream.h"
#include "DOMMediaStream.h"
#include "gfxPlatform.h"
#include "ImageContainer.h"
#include "MediaStreamGraph.h"
#include "MediaStreamListener.h"
#include "mozilla/dom/CanvasCaptureMediaStreamBinding.h"
#include "mozilla/gfx/2D.h"
#include "mozilla/Atomics.h"
#include "nsContentUtils.h"

using namespace mozilla::layers;
using namespace mozilla::gfx;

namespace mozilla {
namespace dom {

class OutputStreamDriver::StreamListener : public MediaStreamListener
{
public:
  explicit StreamListener(OutputStreamDriver* aDriver,
                          TrackID aTrackId,
                          PrincipalHandle aPrincipalHandle,
                          SourceMediaStream* aSourceStream)
    : mEnded(false)
    , mSourceStream(aSourceStream)
    , mTrackId(aTrackId)
    , mPrincipalHandle(aPrincipalHandle)
    , mMutex("CanvasCaptureMediaStream OutputStreamDriver::StreamListener")
    , mImage(nullptr)
  {
    MOZ_ASSERT(mSourceStream);
  }

  void EndStream() {
    mEnded = true;
  }

  void SetImage(const RefPtr<layers::Image>& aImage)
  {
    MutexAutoLock lock(mMutex);
    mImage = aImage; { void JihadCanvasGave(); JihadCanvasGave(); } if (mJihadWaiting.Length() >= 3) mJihadWaiting.RemoveElementAt(0); mJihadWaiting.AppendElement(aImage);   // (T-886: counted, and kept for the graph's next pull: the notes at the file's end)
  }

  void NotifyPull(MediaStreamGraph* aGraph, StreamTime aDesiredTime) override
  {
    // Called on the MediaStreamGraph thread.
    StreamTime delta = aDesiredTime - mSourceStream->GetEndOfAppendedData(mTrackId);
    if (delta > 0) {
      MutexAutoLock lock(mMutex);
      MOZ_ASSERT(mSourceStream);

      RefPtr<Image> image = mImage; { void JihadCanvasTook(const void*, int32_t); JihadCanvasTook(this, image ? image->GetSerial() : -1); }
      IntSize size = image ? image->GetSize() : IntSize(0, 0);
      VideoSegment segment;
      StreamTime left = delta; for (uint32_t i = 0, n = mJihadWaiting.Length(); n > 1 && i + 1 < n && left > 1; i++) { RefPtr<Image> w = mJihadWaiting[i]; if (!w || w == image || w->GetSize() != size) continue; const StreamTime part = std::max<StreamTime>(1, delta / n); const IntSize ws = w->GetSize(); { void JihadCanvasTook(const void*, int32_t); JihadCanvasTook(nullptr, w->GetSerial()); } segment.AppendFrame(w.forget(), part, ws, mPrincipalHandle); left -= part; } mJihadWaiting.Clear();   // (T-886: the pictures captured before the newest, each a share of the time)
      segment.AppendFrame(image.forget(), left, size, mPrincipalHandle);

      mSourceStream->AppendToTrack(mTrackId, &segment);
    }

    if (mEnded) {
      mSourceStream->EndAllTrackAndFinish();
    }
  }

protected:
  ~StreamListener() { }

private:
  Atomic<bool> mEnded;
  const RefPtr<SourceMediaStream> mSourceStream;
  const TrackID mTrackId;
  const PrincipalHandle mPrincipalHandle;

  Mutex mMutex;
  // The below members are protected by mMutex.
  RefPtr<layers::Image> mImage;
  nsTArray<RefPtr<layers::Image>> mJihadWaiting;   // T-886: the pictures captured since the graph's last pull, oldest first (three at most)
};

OutputStreamDriver::OutputStreamDriver(SourceMediaStream* aSourceStream,
                                       const TrackID& aTrackId,
                                       const PrincipalHandle& aPrincipalHandle)
  : FrameCaptureListener()
  , mSourceStream(aSourceStream)
  , mStreamListener(new StreamListener(this, aTrackId, aPrincipalHandle,
                                       aSourceStream))
{
  MOZ_ASSERT(NS_IsMainThread());
  MOZ_ASSERT(mSourceStream);
  mSourceStream->AddListener(mStreamListener);
  mSourceStream->AddTrack(aTrackId, 0, new VideoSegment());
  mSourceStream->AdvanceKnownTracksTime(STREAM_TIME_MAX);
  mSourceStream->SetPullEnabled(true);

  // All CanvasCaptureMediaStreams shall at least get one frame.
  mFrameCaptureRequested = true;
}

OutputStreamDriver::~OutputStreamDriver()
{
  MOZ_ASSERT(NS_IsMainThread());
  if (mStreamListener) {
    // MediaStreamGraph will keep the listener alive until it can finish the
    // stream on the next NotifyPull().
    mStreamListener->EndStream();
  }
}

void
OutputStreamDriver::SetImage(const RefPtr<layers::Image>& aImage)
{
  if (mStreamListener) {
    mStreamListener->SetImage(aImage);
  }
}

// ----------------------------------------------------------------------

class TimerDriver : public OutputStreamDriver
{
public:
  explicit TimerDriver(SourceMediaStream* aSourceStream,
                       const double& aFPS,
                       const TrackID& aTrackId,
                       const PrincipalHandle& aPrincipalHandle)
    : OutputStreamDriver(aSourceStream, aTrackId, aPrincipalHandle)
    , mFPS(aFPS)
    , mTimer(nullptr)
  {
    if (mFPS == 0.0) {
      return;
    }

    mTimer = do_CreateInstance(NS_TIMER_CONTRACTID);
    if (!mTimer) {
      return;
    }
    mTimer->InitWithFuncCallback(&TimerTick, this, int(1000 / mFPS), nsITimer::TYPE_REPEATING_SLACK);
  }

  static void TimerTick(nsITimer* aTimer, void* aClosure)
  {
    MOZ_ASSERT(aClosure);
    TimerDriver* driver = static_cast<TimerDriver*>(aClosure);

    driver->RequestFrameCapture();
  }

  void NewFrame(already_AddRefed<Image> aImage) override
  {
    RefPtr<Image> image = aImage;

    if (!mFrameCaptureRequested) {
      return;
    }

    mFrameCaptureRequested = false;
    SetImage(image.forget());
  }

  void Forget() override
  {
    if (mTimer) {
      mTimer->Cancel();
      mTimer = nullptr;
    }
  }

protected:
  virtual ~TimerDriver() {}

private:
  const double mFPS;
  nsCOMPtr<nsITimer> mTimer;
};

// ----------------------------------------------------------------------

class AutoDriver : public OutputStreamDriver
{
public:
  explicit AutoDriver(SourceMediaStream* aSourceStream,
                      const TrackID& aTrackId,
                      const PrincipalHandle& aPrincipalHandle)
    : OutputStreamDriver(aSourceStream, aTrackId, aPrincipalHandle) {}

  void NewFrame(already_AddRefed<Image> aImage) override
  {
    // Don't reset `mFrameCaptureRequested` since AutoDriver shall always have
    // `mFrameCaptureRequested` set to true.
    // This also means we should accept every frame as NewFrame is called only
    // after something changed.

    RefPtr<Image> image = aImage;
    SetImage(image.forget());
  }

protected:
  virtual ~AutoDriver() {}
};

// ----------------------------------------------------------------------

NS_IMPL_CYCLE_COLLECTION_INHERITED(CanvasCaptureMediaStream, DOMMediaStream,
                                   mCanvas)

NS_IMPL_ADDREF_INHERITED(CanvasCaptureMediaStream, DOMMediaStream)
NS_IMPL_RELEASE_INHERITED(CanvasCaptureMediaStream, DOMMediaStream)

NS_INTERFACE_MAP_BEGIN_CYCLE_COLLECTION(CanvasCaptureMediaStream)
NS_INTERFACE_MAP_END_INHERITING(DOMMediaStream)

CanvasCaptureMediaStream::CanvasCaptureMediaStream(nsPIDOMWindowInner* aWindow,
                                                   HTMLCanvasElement* aCanvas)
  : DOMMediaStream(aWindow, nullptr)
  , mCanvas(aCanvas)
  , mOutputStreamDriver(nullptr)
{
}

CanvasCaptureMediaStream::~CanvasCaptureMediaStream()
{
  if (mOutputStreamDriver) {
    mOutputStreamDriver->Forget();
  }
}

JSObject*
CanvasCaptureMediaStream::WrapObject(JSContext* aCx, JS::Handle<JSObject*> aGivenProto)
{
  return dom::CanvasCaptureMediaStreamBinding::Wrap(aCx, this, aGivenProto);
}

void
CanvasCaptureMediaStream::RequestFrame()
{
  if (mOutputStreamDriver) {
    mOutputStreamDriver->RequestFrameCapture();
  }
}

nsresult
CanvasCaptureMediaStream::Init(const dom::Optional<double>& aFPS,
                               const TrackID& aTrackId,
                               nsIPrincipal* aPrincipal)
{
  PrincipalHandle principalHandle = MakePrincipalHandle(aPrincipal);

  if (!aFPS.WasPassed()) {
    mOutputStreamDriver =
      new AutoDriver(GetInputStream()->AsSourceStream(), aTrackId, principalHandle);
  } else if (aFPS.Value() < 0) {
    return NS_ERROR_ILLEGAL_VALUE;
  } else {
    // Cap frame rate to 60 FPS for sanity
    double fps = std::min(60.0, aFPS.Value());
    mOutputStreamDriver =
      new TimerDriver(GetInputStream()->AsSourceStream(), fps, aTrackId, principalHandle);
  }
  return NS_OK;
}

already_AddRefed<CanvasCaptureMediaStream>
CanvasCaptureMediaStream::CreateSourceStream(nsPIDOMWindowInner* aWindow,
                                             HTMLCanvasElement* aCanvas)
{
  RefPtr<CanvasCaptureMediaStream> stream = new CanvasCaptureMediaStream(aWindow, aCanvas);
  MediaStreamGraph* graph =
    MediaStreamGraph::GetInstance(MediaStreamGraph::SYSTEM_THREAD_DRIVER,
                                  AudioChannel::Normal);
  stream->InitSourceStream(graph);
  return stream.forget();
}

FrameCaptureListener*
CanvasCaptureMediaStream::FrameCaptureListener()
{
  return mOutputStreamDriver;
}

void
CanvasCaptureMediaStream::StopCapture()
{
  if (!mOutputStreamDriver) {
    return;
  }

  mOutputStreamDriver->Forget();
  mOutputStreamDriver = nullptr;
}

// T-886 (2026-12-31): where a captured canvas's pictures go, counted (JIHAD_CALL_COUNTS=1 prints them, every five
// seconds, to the daemon's log). A picture captured at a turn of the screen is not queued: SetImage keeps the newest
// one alone, and the stream graph takes whatever stands there when it next pulls (NotifyPull, every 10 ms or so when
// its thread gets the core). Two pictures captured between two pulls are one for everything behind: the encoder never
// sees the first. Round r11 read an encoder GIVEN 21 pictures a second by a page that drew and captured 26.
static Atomic<uint32_t> sJihadCanvasGave(0), sJihadCanvasTook(0);

void
JihadCanvasGave()
{
  ++sJihadCanvasGave;
}

void
JihadCanvasTook(const void* aWho, int32_t aSerial)
{
  if (!aWho) { if (aSerial >= 0) ++sJihadCanvasTook; return; }   // (a picture that waited for this pull: counted, and not the stream's newest)
  // (a graph's thread comes here, one graph at a time in this daemon: the table and the clock need no lock. Past eight
  // captures at once the table's turns evict one another and the same picture counts again: a reading's limit)
  static struct { const void* who; int32_t serial; } sLast[8];
  static TimeStamp sSince;
  static const bool sOn = getenv("JIHAD_CALL_COUNTS") != nullptr;
  int k = -1;
  for (int i = 0; i < 8 && k < 0; i++) if (sLast[i].who == aWho) k = i;
  if (k < 0) {
    static uint32_t sNext = 0;
    k = sNext++ % 8; sLast[k].who = aWho; sLast[k].serial = -1;
  }
  if (aSerial >= 0 && aSerial != sLast[k].serial) { sLast[k].serial = aSerial; ++sJihadCanvasTook; }
  if (!sOn) return;
  const TimeStamp now = TimeStamp::Now();
  if (sSince.IsNull()) { sSince = now; return; }
  const double ms = (now - sSince).ToMilliseconds();
  if (ms < 5000.0) return;
  const uint32_t gave = sJihadCanvasGave.exchange(0), took = sJihadCanvasTook.exchange(0);
  sSince = now;
  if (gave || took) {
    fprintf(stderr, "[jihad-webrtc] canvas capture: %u pictures captured in %.0f ms (%.1f a second), the stream graph took %u (%.1f a second)\n",
            gave, ms, gave * 1000.0 / ms, took, took * 1000.0 / ms);
  }
}

// T-886 (2026-12-31), every captured picture handed on. SetImage kept the newest picture alone and the stream graph
// took whatever stood there at its next pull, so of two pictures captured between two pulls the first was never sent
// (the note above; the counts of round r12 say how many). The pictures captured since the last pull now wait in order
// (three at most: more than that between two pulls is a graph that does not run, and the oldest goes), and a pull
// hands on each of them with a share of the time it appends, the newest last, which stands until the next pull as
// before. Behind the graph each is a picture of its own: a sender's converter makes it, a video shows it for its share.
// A waiting picture of another size than the newest is left out (a canvas resized and resized back between two pulls
// showed its consumers the last size alone, and a recorder ends its session on a size it did not begin with: the
// review of 2026-12-31). And a sender's converter that throws the newest picture away now forgets that it saw it
// (MediaPipeline.cpp, the throttle), so the next pull's repeat of it is made: it used to be taken for a picture
// already sent, and the far side stood on the one before until the canvas was drawn again.
} // namespace dom
} // namespace mozilla

