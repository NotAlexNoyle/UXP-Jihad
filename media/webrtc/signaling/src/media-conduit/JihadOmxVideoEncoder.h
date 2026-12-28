/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef JihadOmxVideoEncoder_h_
#define JihadOmxVideoEncoder_h_

// Jihad (T-788): the camera's picture of a call encoded to H.264 by the HP
// TouchPad's own encoder (OMX.qcom.video.encoder.avc), through the OpenMAX IL
// session the hardware decoder uses (dom/media/platforms/jihadomx).
//
// Threads. The conduit's threads only leave a word: the newest picture, the
// rates, open or closed. One worker of the encoder's own does all the rest:
// it opens the component, copies pictures in, takes the stream out and hands
// it on. Nobody waits for the chip. A picture that comes while the one before
// it still waits takes its place, so what is sent is never old.

#include <functional>

#include "VideoConduit.h"

#include "webrtc/video_encoder.h"

namespace mozilla {

class JihadOmxVideoEncoder final : public WebrtcVideoEncoder
{
public:
  // aRefused: called on the encoder's own thread each time the chip has failed
  // it. Supported() says no from then on for the seconds given; the encoder
  // itself opens the chip again when it is given a picture after them.
  explicit JihadOmxVideoEncoder(std::function<void(uint32_t)> aRefused);
  virtual ~JihadOmxVideoEncoder();

  // Whether calls may offer H.264: the pref is on (media.jihad-omx.calls),
  // the device has the encoder, and it has not just refused. Main thread.
  static bool Supported();

  // CodecPluginID: this is no plugin.
  uint64_t PluginID() const override { return 0; }

  // webrtc::VideoEncoder
  int32_t InitEncode(const webrtc::VideoCodec* aSettings, int32_t aCores,
                     size_t aMaxPayloadSize) override;
  int32_t Encode(const webrtc::I420VideoFrame& aFrame,
                 const webrtc::CodecSpecificInfo* aInfo,
                 const std::vector<webrtc::VideoFrameType>* aTypes) override;
  int32_t RegisterEncodeCompleteCallback(
    webrtc::EncodedImageCallback* aCallback) override;
  int32_t Release() override;
  int32_t SetChannelParameters(uint32_t aPacketLoss, int64_t aRtt) override;
  int32_t SetRates(uint32_t aKbps, uint32_t aFramerate) override;

private:
  class Worker;
  RefPtr<Worker> mWorker;
};

} // namespace mozilla

#endif // JihadOmxVideoEncoder_h_
