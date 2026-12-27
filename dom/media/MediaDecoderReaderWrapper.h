/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef MediaDecoderReaderWrapper_h_
#define MediaDecoderReaderWrapper_h_

#include "mozilla/AbstractThread.h"
#include "mozilla/RefPtr.h"
#include "mozilla/Variant.h"
#include "nsISupportsImpl.h"

#include "MediaDecoderReader.h"
#include "MediaEventSource.h"
#include "MediaPrefs.h"

namespace mozilla {

class StartTimeRendezvous;

typedef MozPromise<bool, bool, /* isExclusive = */ false> HaveStartTimePromise;

typedef Variant<MediaData*, MediaResult> AudioCallbackData;
typedef Variant<Tuple<MediaData*, TimeStamp>, MediaResult> VideoCallbackData;
typedef Variant<MediaData::Type, WaitForDataRejectValue> WaitCallbackData;

/**
 * A wrapper around MediaDecoderReader to offset the timestamps of Audio/Video
 * samples by the start time to ensure MDSM can always assume zero start time.
 * It also adjusts the seek target passed to Seek() to ensure correct seek time
 * is passed to the underlying reader.
 */
class MediaDecoderReaderWrapper {
  typedef MediaDecoderReader::MetadataPromise MetadataPromise;
  typedef MediaDecoderReader::MediaDataPromise MediaDataPromise;
  typedef MediaDecoderReader::SeekPromise SeekPromise;
  typedef MediaDecoderReader::WaitForDataPromise WaitForDataPromise;
  typedef MediaDecoderReader::BufferedUpdatePromise BufferedUpdatePromise;
  typedef MediaDecoderReader::TrackSet TrackSet;
  NS_INLINE_DECL_THREADSAFE_REFCOUNTING(MediaDecoderReaderWrapper);

private:
  MediaCallbackExc<AudioCallbackData> mAudioCallback;
  MediaCallbackExc<VideoCallbackData> mVideoCallback;
  MediaCallbackExc<WaitCallbackData> mAudioWaitCallback;
  MediaCallbackExc<WaitCallbackData> mVideoWaitCallback;

public:
  MediaDecoderReaderWrapper(AbstractThread* aOwnerThread,
                            MediaDecoderReader* aReader);

  media::TimeUnit StartTime() const;
  RefPtr<MetadataPromise> ReadMetadata();
  RefPtr<HaveStartTimePromise> AwaitStartTime();

  decltype(mAudioCallback)& AudioCallback() { return mAudioCallback; }
  decltype(mVideoCallback)& VideoCallback() { return mVideoCallback; }
  decltype(mAudioWaitCallback)& AudioWaitCallback() { return mAudioWaitCallback; }
  decltype(mVideoWaitCallback)& VideoWaitCallback() { return mVideoWaitCallback; }

  // NOTE: please set callbacks before requesting audio/video data!
  void RequestAudioData();
  void RequestVideoData(bool aSkipToNextKeyframe, media::TimeUnit aTimeThreshold);

  // NOTE: please set callbacks before invoking WaitForData()!
  void WaitForData(MediaData::Type aType);

  bool IsRequestingAudioData() const;
  bool IsRequestingVideoData() const;
  bool IsWaitingAudioData() const;
  bool IsWaitingVideoData() const;

  RefPtr<SeekPromise> Seek(SeekTarget aTarget, media::TimeUnit aEndTime);
  RefPtr<BufferedUpdatePromise> UpdateBufferedWithPromise();
  RefPtr<ShutdownPromise> Shutdown();

  void ReleaseResources();
  void SetIdle();
  void ResetDecode(TrackSet aTracks);

  nsresult Init() { return mReader->Init(); }
  bool IsWaitForDataSupported() const { return mReader->IsWaitForDataSupported(); }
  bool IsAsync() const { return mReader->IsAsync(); }
  bool UseBufferingHeuristics() const { return mReader->UseBufferingHeuristics(); }
  bool ForceZeroStartTime() const { return mReader->ForceZeroStartTime(); }

  bool VideoIsHardwareAccelerated() const {
    return mReader->VideoIsHardwareAccelerated();
  }
  TimedMetadataEventSource& TimedMetadataEvent() {
    return mReader->TimedMetadataEvent();
  }
  MediaEventSource<void>& OnMediaNotSeekable() {
    return mReader->OnMediaNotSeekable();
  }
  size_t SizeOfVideoQueueInBytes() const {
    return mReader->SizeOfVideoQueueInBytes();
  }
  size_t SizeOfAudioQueueInBytes() const {
    return mReader->SizeOfAudioQueueInBytes();
  }
  size_t SizeOfAudioQueueInFrames() const {
    return mReader->SizeOfAudioQueueInFrames();
  }
  size_t SizeOfVideoQueueInFrames() const {
    return mReader->SizeOfVideoQueueInFrames();
  }
  void ReadUpdatedMetadata(MediaInfo* aInfo) {
    mReader->ReadUpdatedMetadata(aInfo);
  }
  AbstractCanonical<media::TimeIntervals>* CanonicalBuffered() {
    return mReader->CanonicalBuffered();
  }

#ifdef MOZ_EME
  void SetCDMProxy(CDMProxy* aProxy) { mReader->SetCDMProxy(aProxy); }
#endif

  void SetVideoBlankDecode(bool aIsBlankDecode);

  // Jihad (T-696, cavekit-youtube-acceleration.md R1). The device has one
  // hardware H.264 decoder for the page's videos (platforms/jihadomx), and a
  // video keeps it only while it plays in a page that is shown. Nothing new
  // gives it back: the state machine already shuts a video's decoders down
  // and makes new ones later in three places. A paused video goes dormant
  // (media.dormant-on-pause-timeout-ms) and seeks to where it was when it
  // plays again. A video that plays in a page not shown (a card behind
  // another makes its document hidden) has its decoder replaced by a blank
  // one (media.suspend-bkgnd-video.*) and gets a real one, with a seek of
  // the video alone, when the page is shown again. A video decoded to its
  // end releases its decoders at once. The first two wait 10 s by their
  // prefs. The helpers below cut that wait to media.jihad-omx.give-back-ms
  // (4 s) for a video whose decoder is the hardware one, and to nothing
  // else: every other video keeps the times it had. They also write one
  // line on stderr that says why the decoder is given back, for the device's
  // scripts (the module's own "shutdown:" line follows it).
  //
  // They are here, and MediaDecoderStateMachine.cpp calls them from lines
  // changed in place, because the engine is built with a profile taken
  // before this change: a line added to that file would move every function
  // below it and lose each one its profile.
  bool JihadOmxHoldsHardware() const
  {
    return mReader->VideoIsHardwareAccelerated();
  }
  void JihadOmxGiveBackLog(const char* aWhy) const
  {
    if (JihadOmxHoldsHardware()) {
      printf_stderr("[jihad-omx] give back: %s\n", aWhy);
    }
  }
  // The dormant state's wait for a paused video, in milliseconds, given what
  // its pref says (negative: never). With the hardware decoder the wait is
  // the shorter of the two, also when the pref says never.
  int32_t JihadOmxDormantMs(int32_t aPrefMs) const
  {
    if (!JihadOmxHoldsHardware()) {
      return aPrefMs;
    }
    const uint32_t giveBack = MediaPrefs::PDMJihadOmxGiveBackMs();
    const int32_t ms = giveBack > uint32_t(INT32_MAX) ? INT32_MAX
                                                       : int32_t(giveBack);
    return aPrefMs < 0 || ms < aPrefMs ? ms : aPrefMs;
  }
  // The same for the wait before a video in a page not shown is suspended.
  // "Holds the hardware" is known only from a decoder's first picture on
  // (the reader writes it down when it returns one), and this is asked once,
  // when the page is hidden. A video made in a page already hidden, or
  // hidden before its first picture, would so keep the long wait. So
  // DecodingState::Enter, which is entered after a first picture (of the
  // stream, of a seek, of the way back from dormant: every way a hardware
  // decoder begins), asks again while the timer runs: VisibilityChanged()
  // there keeps the earlier of the two times.
  TimeDuration JihadOmxSuspendDelay(const TimeDuration& aPrefDelay) const
  {
    if (!JihadOmxHoldsHardware()) {
      return aPrefDelay;
    }
    const TimeDuration giveBack = TimeDuration::FromMilliseconds(
      uint32_t(MediaPrefs::PDMJihadOmxGiveBackMs()));
    return giveBack < aPrefDelay ? giveBack : aPrefDelay;
  }
  // ReleaseResources() with its reason said first.
  void ReleaseResourcesBecause(const char* aWhy)
  {
    JihadOmxGiveBackLog(aWhy);
    ReleaseResources();
  }

private:
  ~MediaDecoderReaderWrapper();

  void OnMetadataRead(MetadataHolder* aMetadata);
  void OnMetadataNotRead() {}
  MediaCallbackExc<WaitCallbackData>& WaitCallbackRef(MediaData::Type aType);
  MozPromiseRequestHolder<WaitForDataPromise>& WaitRequestRef(MediaData::Type aType);

  const bool mForceZeroStartTime;
  const RefPtr<AbstractThread> mOwnerThread;
  const RefPtr<MediaDecoderReader> mReader;

  bool mShutdown = false;
  RefPtr<StartTimeRendezvous> mStartTimeRendezvous;

  MozPromiseRequestHolder<MediaDataPromise> mAudioDataRequest;
  MozPromiseRequestHolder<MediaDataPromise> mVideoDataRequest;
  MozPromiseRequestHolder<WaitForDataPromise> mAudioWaitRequest;
  MozPromiseRequestHolder<WaitForDataPromise> mVideoWaitRequest;
};

} // namespace mozilla

#endif // MediaDecoderReaderWrapper_h_
