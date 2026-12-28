/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef WebrtcMediaDataDecoderCodec_h__
#define WebrtcMediaDataDecoderCodec_h__

// Jihad (T-788): the far side's H.264 in a call, decoded by the decoders the
// media elements use. After Firefox's class of the same name (its versions 58
// to 68, MPL 2.0), made for this tree's decoders, which answer by callbacks:
// PDMFactory gives the TouchPad's hardware decoder while it is free and the
// software one (FFmpeg) else, and the next one when the first has failed.
//
// Threads. The conduit's decoding thread leaves a picture's stream and goes.
// All else is done on a task queue. A finished picture is handed on by the
// decoder's own thread, as a layers::Image that nobody copies again.

#include "VideoConduit.h"

#include "webrtc/video_decoder.h"

namespace mozilla {

class WebrtcMediaDataDecoder final : public WebrtcVideoDecoder
{
public:
  // Main thread.
  WebrtcMediaDataDecoder();
  virtual ~WebrtcMediaDataDecoder();

  // Whether this device decodes H.264 at all, by whichever means. Main thread.
  static bool Supported();

  // CodecPluginID: this is no plugin.
  uint64_t PluginID() const override { return 0; }

  // webrtc::VideoDecoder
  int32_t InitDecode(const webrtc::VideoCodec* aSettings,
                     int32_t aCores) override;
  int32_t Decode(const webrtc::EncodedImage& aImage, bool aMissingFrames,
                 const webrtc::RTPFragmentationHeader* aFragmentation,
                 const webrtc::CodecSpecificInfo* aInfo = nullptr,
                 int64_t aRenderTimeMs = -1) override;
  int32_t RegisterDecodeCompleteCallback(
    webrtc::DecodedImageCallback* aCallback) override;
  int32_t Release() override;
  int32_t Reset() override;

private:
  class Core;
  RefPtr<Core> mCore;
};

} // namespace mozilla

#endif // WebrtcMediaDataDecoderCodec_h__
