/* -*- Mode: IDL; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/.
 *
 * The origin of this IDL file is
 * http://lists.w3.org/Archives/Public/public-webrtc/2014May/0067.html
 */

dictionary RTCRtpContributingSource {
  DOMHighResTimeStamp timestamp;
  unsigned long source;
  double audioLevel;
  unsigned long rtpTimestamp;
};

dictionary RTCRtpSynchronizationSource : RTCRtpContributingSource {
};

[Pref="media.peerconnection.enabled",
 JSImplementation="@mozilla.org/dom/rtpreceiver;1"]
interface RTCRtpReceiver {
  [StaticClassOverride="mozilla::dom::RTCRtpCapability",
   BinaryName="getReceiveCapabilities"]
  static RTCRtpCapabilities? getCapabilities(DOMString kind);

  readonly attribute MediaStreamTrack track;
  RTCRtpParameters getParameters();
  Promise<RTCStatsReport> getStats();
  sequence<RTCRtpContributingSource> getContributingSources();
  sequence<RTCRtpSynchronizationSource> getSynchronizationSources();

  // What the description of the far side says of this receiver
  [ChromeOnly]
  void setStreamIds(sequence<DOMString> streamIds);
  [ChromeOnly]
  void setRemoteSendBit(boolean sendBit);
  [ChromeOnly]
  void processTrackAdditionsAndRemovals(RTCRtpTransceiver transceiver,
                                        object postProcessing);
};
