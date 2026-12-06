/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

// Jihad (T-695, cavekit-youtube-acceleration.md R1): the decoder module that
// gives H.264 video to the HP TouchPad's hardware decoder through the
// device's OpenMAX IL core. PDMFactory puts it before FFmpeg's module when
// media.jihad-omx.enabled is true (default false).
//
// The rule that keeps the page free of errors: the module answers with a
// decoder only when the hardware is open and executing. Everything else is a
// null from CreateVideoDecoder, after which PDMFactory goes on to the next
// module (FFmpeg, software) as if this one were not there.

#include "JihadOmxCore.h"
#include "JihadOmxPicture.h"
#include "JihadOmxVideoDecoder.h"

#include <stdlib.h>

#include "MP4Decoder.h"
#include "MediaInfo.h"
#include "MediaPrefs.h"
#include "MediaResult.h"
#include "PlatformDecoderModule.h"
#include "mp4_demuxer/AnnexB.h"
#include "mp4_demuxer/H264.h"

namespace mozilla {

// The largest picture the module takes. Above it the video is software's.
static const uint32_t kMaxWidth = 1280;
static const uint32_t kMaxHeight = 720;
// After a stream is refused in mid-stream (see CreateVideoDecoder) the module
// takes no video for this long.
static const int64_t kMidStreamDeclineMs = 10000;

// Why the hardware does not take a stream of this kind, or null when it
// does. Everything here is read from the stream's own headers (the SPS in
// its extra data), so the answer is the same wherever it is asked: in
// Supports(), before the module is given the stream, and in
// CreateVideoDecoder(), which H264Converter also calls when a stream's
// headers change in mid-stream.
static const char*
StreamNotTaken(const VideoInfo& aConfig)
{
  if (!mp4_demuxer::AnnexB::HasSPS(aConfig.mExtraData)) {
    return "its headers are not known yet";
  }
  mp4_demuxer::SPSData sps;
  if (!mp4_demuxer::H264::DecodeSPSFromExtraData(aConfig.mExtraData, sps)) {
    return "its headers cannot be read";
  }
  // Baseline (66, constrained or not), main (77), extended (88) and high
  // (100): the 8-bit 4:2:0 profiles. High 10 (110), 4:2:2 (122) and the
  // others are software's. The track's own bit depth says nothing here: the
  // SPS parser does not carry the depth to it.
  if (sps.profile_idc != 66 && sps.profile_idc != 77 &&
      sps.profile_idc != 88 && sps.profile_idc != 100) {
    return "its profile is not baseline, main, extended or high";
  }
  if (sps.chroma_format_idc != 1) {
    return "its chroma format is not 4:2:0";
  }
  // What the component gives for these has not been looked at.
  if (sps.interlaced) {
    return "it is interlaced";
  }
  if (sps.crop_left || sps.crop_top) {
    return "it is cropped at the left or the top";
  }
  if (!sps.pic_width || !sps.pic_height || sps.pic_width > kMaxWidth ||
      sps.pic_height > kMaxHeight) {
    return "its size is outside what the module takes (up to 1280x720)";
  }
  if (aConfig.mImage.width <= 0 || aConfig.mImage.height <= 0 ||
      uint32_t(aConfig.mImage.width) > kMaxWidth ||
      uint32_t(aConfig.mImage.height) > kMaxHeight) {
    return "its size is outside what the module takes (up to 1280x720)";
  }
  return nullptr;
}

class JihadOmxDecoderModule final : public PlatformDecoderModule
{
public:
  JihadOmxDecoderModule() {}

  // H.264 only, and only while the pref is on.
  bool SupportsMimeType(const nsACString& aMimeType,
                        DecoderDoctorDiagnostics* aDiagnostics) const override
  {
    return MediaPrefs::PDMJihadOmxEnabled() && MP4Decoder::IsH264(aMimeType);
  }

  // Stricter than the MIME type: PDMFactory asks this before it gives the
  // module a stream (PDMFactory::CreateDecoder). The stream's headers must be
  // known already (without them H264Converter would be kept with no decoder
  // inside and make one at the first sample, where a refusal is not a quiet
  // step to software), the stream must be of a kind the hardware takes, and
  // the hardware must be free and not declined.
  bool Supports(const TrackInfo& aTrackInfo,
                DecoderDoctorDiagnostics* aDiagnostics) const override
  {
    if (!SupportsMimeType(aTrackInfo.mMimeType, aDiagnostics)) {
      return false;
    }
    const VideoInfo* video = aTrackInfo.GetAsVideoInfo();
    if (!video || StreamNotTaken(*video)) {
      return false;
    }
    // From here the stream is one the hardware would take, so each refusal
    // gets its line: a device script reads there why a video is software's
    // (T-696: the second of two videos, a video made after a failure).
    if (jihadomx::Declining()) {
      jihadomx::Log("not taken: the module is declining after a failure, "
                    "software plays this video");
      return false;
    }
    // The holder is another video, or a worker of this same video that is
    // still closing or was left behind: the line does not say which.
    if (jihadomx::TokenHeld()) {
      jihadomx::Log("not taken: the hardware decoder is held, software plays "
                    "this video");
      return false;
    }
    return true;
  }

  // The component takes Annex-B. Any answer but kNeedAVCC makes
  // H264Converter convert each sample to Annex-B and put the parameter sets
  // before the first key picture.
  ConversionRequired
  DecoderNeedsConversion(const TrackInfo& aConfig) const override
  {
    return ConversionRequired::kNeedAnnexB;
  }

  already_AddRefed<MediaDataDecoder>
  CreateVideoDecoder(const CreateDecoderParams& aParams) override;

  already_AddRefed<MediaDataDecoder>
  CreateAudioDecoder(const CreateDecoderParams& aParams) override
  {
    return nullptr;
  }

private:
  ~JihadOmxDecoderModule() {}
};

// Null, and the reason given to a caller that asked for it. H264Converter
// reads it when it makes a decoder in mid-stream: it then tells the reader
// that a new decoder is needed, where a plain null would end the playback.
static already_AddRefed<MediaDataDecoder>
NotTaken(const CreateDecoderParams& aParams)
{
  if (aParams.mError) {
    *aParams.mError =
      MediaResult(NS_ERROR_DOM_MEDIA_NEED_NEW_DECODER,
                  RESULT_DETAIL("jihad omx: the hardware decoder is not "
                                "taken for this stream"));
  }
  return nullptr;
}

already_AddRefed<MediaDataDecoder>
JihadOmxDecoderModule::CreateVideoDecoder(const CreateDecoderParams& aParams)
{
  using jihadomx::Log;

  if (!MediaPrefs::PDMJihadOmxEnabled()) {
    return NotTaken(aParams);
  }
  // A decoder made without a callback is made only to be asked whether video
  // is accelerated (MP4Decoder::IsVideoAccelerated). The hardware is not
  // opened for that.
  if (!aParams.mCallback) {
    return NotTaken(aParams);
  }
  if (aParams.mOptions.contains(
        CreateDecoderParams::Option::HardwareDecoderNotAllowed)) {
    Log("not taken: the reader does not allow a hardware decoder");
    return NotTaken(aParams);
  }
  // A video the hardware failed on is not given to it again, however many
  // decoders the reader makes for it.
  if (jihadomx::IsFailedContainer(aParams.mImageContainer)) {
    Log("not taken: the hardware failed on this video before (container %p)",
        static_cast<void*>(aParams.mImageContainer));
    return NotTaken(aParams);
  }

  // The stream's kind. When a decoder is first made Supports() has refused
  // these streams already, with the same headers, and this is not reached.
  // It is reached when H264Converter makes a new decoder because the
  // stream's headers changed in mid-stream, and the new headers are of a
  // kind the hardware does not take. The reader then asks PDMFactory for a
  // decoder again, with the container's old headers, which Supports() would
  // pass: so the video is put in the list of those the hardware is not given
  // again, and the module declines for a while as well.
  const VideoInfo& config = aParams.VideoConfig();
  if (const char* why = StreamNotTaken(config)) {
    Log("not taken in mid-stream: %s", why);
    jihadomx::RememberFailedContainer(aParams.mImageContainer);
    jihadomx::DeclineFor(kMidStreamDeclineMs,
                         "a stream was refused in mid-stream");
    return NotTaken(aParams);
  }

  if (jihadomx::Declining()) {
    Log("not taken: the module is declining after a failure");
    return NotTaken(aParams);
  }
  // One video at a time has the hardware. A second one plays in software.
  if (!jihadomx::TakeToken()) {
    Log("not taken: another video of this process holds the hardware "
        "decoder");
    return NotTaken(aParams);
  }
  // From here the token belongs to the decoder's worker, which gives it back
  // when the component is closed, also when the open fails.
  RefPtr<MediaDataDecoder> decoder = JihadOmxVideoDecoder::Create(aParams);
  if (!decoder) {
    // The worker has written the "fallback:" line, with the reason and the
    // time the try cost. 2 s, then 10 s, then 60 s for failures in a row.
    jihadomx::DeclineAfterOpenFailure();
    return NotTaken(aParams);
  }
  jihadomx::NoteOpenSuccess();
  return decoder.forget();
}

already_AddRefed<PlatformDecoderModule>
CreateJihadOmxDecoderModule()
{
  // JIHAD_OMX_SELFTEST in the environment: once a process, when the first
  // module is made, the un-tiling is run on a made-up picture through the
  // NEON path and the plain loop. One line says how it went. It decides
  // nothing: the module is made either way.
  static bool sSelfTestDone = false;
  if (!sSelfTestDone) {
    sSelfTestDone = true;
    if (getenv("JIHAD_OMX_SELFTEST")) {
      char result[256];
      const int64_t t0 = jihadomx::NowMs();
      jihadomx::SelfTest(result, sizeof(result));
      jihadomx::Log("selftest: %s, %lld ms", result,
                    (long long)(jihadomx::NowMs() - t0));
    }
  }
  RefPtr<PlatformDecoderModule> module = new JihadOmxDecoderModule();
  return module.forget();
}

} // namespace mozilla
