/* -*- Mode: C++; tab-width: 20; indent-tabs-mode: nil; c-basic-offset: 2 -*-
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef MEDIA_PREFS_H
#define MEDIA_PREFS_H

#include "mozilla/Atomics.h"

// First time MediaPrefs::GetSingleton() needs to be called on the main thread,
// before any of the methods accessing the values are used, but after
// the Preferences system has been initialized.

// The static methods to access the preference value are safe to call
// from any thread after that first call.

// To register a preference, you need to add a line in this file using
// the DECL_MEDIA_PREF macro.
//
// For example this line in the .h:
//   DECL_MEDIA_PREF("media.resampling.enabled",AudioSinkResampling,bool,false);
// means that you can call
//   const bool& var = MediaPrefs::AudioSinkResampling();
// from any thread, you will get the most up to date preference value of
// "media.resampling.enabled".  If the value is not set, the default would be
// false.

#define DECL_MEDIA_PREF(Pref, Name, Type, Default)                            \
public:                                                                       \
static const Type& Name() { MOZ_ASSERT(SingletonExists()); return GetSingleton().mPref##Name.mValue; } \
private:                                                                      \
static const char* Get##Name##PrefName() { return Pref; }                     \
static StripAtomic<Type> Get##Name##PrefDefault() { return Default; }         \
PrefTemplate<Type, Get##Name##PrefDefault, Get##Name##PrefName> mPref##Name

// Custom Definitions.
#ifdef MOZ_GMP
#define GMP_DEFAULT_ASYNC_SHUTDOWN_TIMEOUT 3000
#endif
#define SUSPEND_BACKGROUND_VIDEO_DELAY_MS 10000
#define TEST_PREFERENCE_FAKE_RECOGNITION_SERVICE "media.webspeech.test.fake_recognition_service"

namespace mozilla {

template<class T> class StaticAutoPtr;

class MediaPrefs final
{
  typedef Atomic<uint32_t, Relaxed> AtomicUint32;

  template <typename T>
  struct StripAtomicImpl {
    typedef T Type;
  };

  template <typename T, MemoryOrdering Order>
  struct StripAtomicImpl<Atomic<T, Order>> {
    typedef T Type;
  };

  template <typename T>
  using StripAtomic = typename StripAtomicImpl<T>::Type;

private:
  // Since we cannot use const char*, use a function that returns it.
  template <class T, StripAtomic<T> Default(), const char* Pref()>
  class PrefTemplate
  {
  public:
    PrefTemplate()
    : mValue(Default())
    {
      Register(Pref());
    }
    T mValue;
  private:
    void Register(const char* aPreference)
    {
      AssertMainThread();
      PrefAddVarCache(&mValue, aPreference, mValue);
    }
  };

  // This is where DECL_MEDIA_PREF for each of the preferences should go.

  // AudioSink
  DECL_MEDIA_PREF("accessibility.monoaudio.enable",           MonoAudio, bool, false);
  DECL_MEDIA_PREF("media.resampling.enabled",                 AudioSinkResampling, bool, false);
  DECL_MEDIA_PREF("media.resampling.rate",                    AudioSinkResampleRate, uint32_t, 48000);
  DECL_MEDIA_PREF("media.forcestereo.enabled",                AudioSinkForceStereo, bool, true);

  // VideoSink
  DECL_MEDIA_PREF("media.ruin-av-sync.enabled",               RuinAvSync, bool, false);

  // Encrypted Media Extensions
  DECL_MEDIA_PREF("media.clearkey.persistent-license.enabled", ClearKeyPersistentLicenseEnabled, bool, false);

  // PlatformDecoderModule
  DECL_MEDIA_PREF("media.apple.forcevda",                     AppleForceVDA, bool, false);
#ifdef MOZ_GMP
  DECL_MEDIA_PREF("media.gmp.insecure.allow",                 GMPAllowInsecure, bool, false);
  DECL_MEDIA_PREF("media.gmp.async-shutdown-timeout",         GMPAsyncShutdownTimeout, uint32_t, GMP_DEFAULT_ASYNC_SHUTDOWN_TIMEOUT);
#endif
  DECL_MEDIA_PREF("media.use-blank-decoder",                  PDMUseBlankDecoder, bool, false);
  DECL_MEDIA_PREF("media.gpu-process-decoder",                PDMUseGPUDecoder, bool, false);
#ifdef MOZ_FFMPEG
  DECL_MEDIA_PREF("media.ffmpeg.enabled",                     PDMFFmpegEnabled, bool, true);
#endif
#ifdef MOZ_FFVPX
  DECL_MEDIA_PREF("media.ffvpx.enabled",                      PDMFFVPXEnabled, bool, true);
  // Jihad (T-558): false hands VP8/VP9 to libvpx, ffvpx keeping FLAC (FFmpegDecoderModule.h).
  DECL_MEDIA_PREF("media.ffvpx.vpx.enabled",                  PDMFFVPXVpxEnabled, bool, true);
#endif
#ifdef MOZ_AV1
  DECL_MEDIA_PREF("media.av1.enabled",                        AV1Enabled, bool, true);
#endif
  // Jihad (T-695): H.264 on the HP TouchPad's hardware decoder (platforms/jihadomx).
  // enabled: the module is put before FFmpeg's. swap-chroma: the decoder's chroma pairs are
  // taken as Cr then Cb (they are Cb then Cr on the device). flush: 1 sends OMX_CommandFlush
  // at a flush, 0 closes the component and opens a new one. split-headers: the parameter
  // sets before the first key picture go in a buffer of their own.
  DECL_MEDIA_PREF("media.jihad-omx.enabled",                  PDMJihadOmxEnabled, bool, false);
  DECL_MEDIA_PREF("media.jihad-omx.swap-chroma",              PDMJihadOmxSwapChroma, bool, false);
  DECL_MEDIA_PREF("media.jihad-omx.flush",                    PDMJihadOmxFlushMode, uint32_t, 1);
  DECL_MEDIA_PREF("media.jihad-omx.split-headers",            PDMJihadOmxSplitHeaders, bool, true);
  // Jihad (T-696): give-back-ms: a video that holds the hardware decoder and is paused, or
  // plays in a page that is not shown (a card behind another), gives the decoder back after
  // this long (MediaDecoderStateMachine: the dormant state and the background suspend, whose
  // own times are kept for every other video and are never made longer by this one). 4 s and
  // the close's 0.6 s stay under the five seconds the decoder may be held, and a pause
  // shorter than that does not pay for a new open.
  DECL_MEDIA_PREF("media.jihad-omx.give-back-ms",             PDMJihadOmxGiveBackMs, AtomicUint32, 4000);
  // Jihad (T-696): keep-ready-ms: how long the video core stays powered up after a decoder is closed (the next one
  // opens some 250 ms sooner); 0 lets it go with the decoder.
  DECL_MEDIA_PREF("media.jihad-omx.keep-ready-ms",            PDMJihadOmxKeepReadyMs, AtomicUint32, 300000);
  // Test only, all off by default, read each time they are used so that a script can set
  // one while a video plays. All four are integers, kept in atomic variables because the
  // decoder's worker thread reads them. open-fail (0 or 1): every open of the component
  // fails where the core is asked for it. open-hang-ms: every open first stays that long inside that call.
  // no-picture-after: once a decoder has given that many pictures the next ones are thrown
  // away as if the component had stopped filling buffers. error-after: once a decoder has
  // given that many pictures the component's error event is raised, once a decoder.
  DECL_MEDIA_PREF("media.jihad-omx.test.open-fail",           PDMJihadOmxTestOpenFail, AtomicUint32, 0);
  DECL_MEDIA_PREF("media.jihad-omx.test.open-hang-ms",        PDMJihadOmxTestOpenHangMs, AtomicUint32, 0);
  DECL_MEDIA_PREF("media.jihad-omx.test.no-picture-after",    PDMJihadOmxTestNoPictureAfter, AtomicUint32, 0);
  DECL_MEDIA_PREF("media.jihad-omx.test.error-after",         PDMJihadOmxTestErrorAfter, AtomicUint32, 0);
  // Jihad (T-697): how far behind the clock a hardware-decoded video's
  // pictures may fall before the state machine skips to the next key picture
  // (upstream: 60 ms for every decoder). The TouchPad's decoder runs some three
  // times faster than real time, so a lag of a few hundred ms is caught up in a
  // fraction of a second, where a skip throws away up to a whole group of
  // pictures (at 480 rows one skip in the first seconds was some 80 of a 30 s
  // play's 147 dropped frames: docs/rounds/t695-2026-12-05, hw7). The lag is
  // against the sound's clock; the video sink shows pictures media.jihad.video-
  // lead-ms ahead of it, so a picture is late for the sink some 125 ms before it
  // is behind here. 0: upstream's 60 ms.
  DECL_MEDIA_PREF("media.jihad-omx.skip-behind-ms",           PDMJihadOmxSkipBehindMs, AtomicUint32, 400);
  // Jihad (T-695): how far ahead of the sound's clock the video sink shows its
  // pictures, in ms. A frame leaves this process some 100 ms before it is on
  // the TouchPad's screen (the compositor, the card, the system's own
  // compositor): a <video>'s sound was heard 110 ms BEFORE its picture at the
  // median, hardware and software alike (docs/rounds/t695-2026-12-05, hw3).
  // 0: as upstream. Set by the platform's prefs.
  DECL_MEDIA_PREF("media.jihad.video-lead-ms",                JihadVideoLeadMs, AtomicUint32, 0);
  // Jihad (T-695): the sound decoded before playback starts, at the first play and after a seek; upstream decodes a
  // whole second (half of what it holds at most), 0 is upstream's. 300 is LOW_AUDIO_USECS, below which sound runs low.
  DECL_MEDIA_PREF("media.jihad.audio-preroll-ms",             JihadAudioPrerollMs, AtomicUint32, 300);
#ifdef XP_WIN
  DECL_MEDIA_PREF("media.wmf.enabled",                        PDMWMFEnabled, bool, true);
  DECL_MEDIA_PREF("media.wmf.skip-blacklist",                 PDMWMFSkipBlacklist, bool, false);
  DECL_MEDIA_PREF("media.decoder-doctor.wmf-disabled-is-failure", DecoderDoctorWMFDisabledIsFailure, bool, false);
  DECL_MEDIA_PREF("media.wmf.vp9.dxva2.enabled",              PDMWMFVP9DXVA2Enabled, bool, true);
  DECL_MEDIA_PREF("media.wmf.vp9.mft.enabled",                PDMWMFVP9MFTEnabled, bool, true);
  DECL_MEDIA_PREF("media.wmf.vp9.enabled",                    PDMWMFVP9DecoderEnabled, bool, true);
  DECL_MEDIA_PREF("media.wmf.decoder.thread-count",           PDMWMFThreadCount, int32_t, -1);
#endif
  DECL_MEDIA_PREF("media.decoder.fuzzing.enabled",            PDMFuzzingEnabled, bool, false);
  DECL_MEDIA_PREF("media.decoder.fuzzing.video-output-minimum-interval-ms", PDMFuzzingInterval, uint32_t, 0);
  DECL_MEDIA_PREF("media.decoder.fuzzing.dont-delay-inputexhausted", PDMFuzzingDelayInputExhausted, bool, true);
#ifdef MOZ_GMP
  DECL_MEDIA_PREF("media.gmp.decoder.enabled",                PDMGMPEnabled, bool, true);
  DECL_MEDIA_PREF("media.gmp.decoder.aac",                    GMPAACPreferred, uint32_t, 0);
  DECL_MEDIA_PREF("media.gmp.decoder.h264",                   GMPH264Preferred, uint32_t, 0);
#endif

  // MediaDecoderStateMachine
  DECL_MEDIA_PREF("media.suspend-bkgnd-video.enabled",        MDSMSuspendBackgroundVideoEnabled, bool, false);
  DECL_MEDIA_PREF("media.suspend-bkgnd-video.delay-ms",       MDSMSuspendBackgroundVideoDelay, AtomicUint32, SUSPEND_BACKGROUND_VIDEO_DELAY_MS);
  DECL_MEDIA_PREF("media.dormant-on-pause-timeout-ms",        DormantOnPauseTimeout, int32_t, 5000);

  // WebSpeech
  DECL_MEDIA_PREF("media.webspeech.synth.force_global_queue", WebSpeechForceGlobal, bool, false);
  DECL_MEDIA_PREF("media.webspeech.test.enable",              WebSpeechTestEnabled, bool, false);
  DECL_MEDIA_PREF("media.webspeech.test.fake_fsm_events",     WebSpeechFakeFSMEvents, bool, false);
  DECL_MEDIA_PREF(TEST_PREFERENCE_FAKE_RECOGNITION_SERVICE,   WebSpeechFakeRecognitionService, bool, false);
  DECL_MEDIA_PREF("media.webspeech.recognition.enable",       WebSpeechRecognitionEnabled, bool, false);
  DECL_MEDIA_PREF("media.webspeech.recognition.force_enable", WebSpeechRecognitionForceEnabled, bool, false);

  DECL_MEDIA_PREF("media.num-decode-threads",                 MediaThreadPoolDefaultCount, uint32_t, 4);
  DECL_MEDIA_PREF("media.decoder.limit",                      MediaDecoderLimit, int32_t, MediaDecoderLimitDefault());

  // Ogg
  DECL_MEDIA_PREF("media.ogg.enabled",                        OggEnabled, bool, true);
  // Flac
  DECL_MEDIA_PREF("media.ogg.flac.enabled",                   FlacInOgg, bool, false);
  DECL_MEDIA_PREF("media.flac.enabled",                       FlacEnabled, bool, true);

public:
  // Manage the singleton:
  static MediaPrefs& GetSingleton();
  static bool SingletonExists();

private:
  template<class T> friend class StaticAutoPtr;
  static StaticAutoPtr<MediaPrefs> sInstance;

  // Default value functions
  static int32_t MediaDecoderLimitDefault()
  {
    // Setting a decoder limit was only necessary for Android; set no decoder limit.
    return -1;
  }

  // Creating these to avoid having to include Preferences.h in the .h
  static void PrefAddVarCache(bool*, const char*, bool);
  static void PrefAddVarCache(int32_t*, const char*, int32_t);
  static void PrefAddVarCache(uint32_t*, const char*, uint32_t);
  static void PrefAddVarCache(float*, const char*, float);
  static void PrefAddVarCache(AtomicUint32*, const char*, uint32_t);

  static void AssertMainThread();

  MediaPrefs();
  MediaPrefs(const MediaPrefs&) = delete;
  MediaPrefs& operator=(const MediaPrefs&) = delete;
};

#undef DECL_MEDIA_PREF /* Don't need it outside of this file */

} // namespace mozilla

#endif /* MEDIA_PREFS_H */
