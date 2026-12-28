/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */
#ifndef _TRANSCEIVERIMPL_H_
#define _TRANSCEIVERIMPL_H_

#include <string>
#include "mozilla/RefPtr.h"
#include "nsCOMPtr.h"
#include "nsIEventTarget.h"
#include "nsTArray.h"
#include "DOMMediaStream.h"
#include "mozilla/OwningNonNull.h"
#include "mozilla/dom/BindingDeclarations.h"
#include "mozilla/dom/MediaStreamTrack.h"
#include "nsError.h"
#include "transportflow.h"
#include "signaling/src/jsep/JsepTransceiver.h"

class nsIPrincipal;

namespace mozilla {
class PeerIdentity;
class PeerConnectionMedia;
class JsepTransceiver;
class MediaSessionConduit;
class VideoSessionConduit;
class MediaPipelineReceive;
class MediaPipelineTransmit;
class MediaPipeline;
class MediaPipelineFilter;
class JsepTrackNegotiatedDetails;

namespace dom {
class RTCRtpTransceiver;
struct RTCRtpSynchronizationSource;
}

/**
 * This is what ties all the various pieces that make up a transceiver
 * together. This includes:
 * DOMMediaStream, MediaStreamTrack, SourceMediaStream for rendering and capture
 * TransportFlow for RTP transmission/reception
 * Audio/VideoConduit for feeding RTP/RTCP into webrtc.org for decoding, and
 * feeding audio/video frames into webrtc.org for encoding into RTP/RTCP.
 *
 * Mozilla's bug 1290948, on the media conduit of this tree: there is no
 * webrtc::Call to share, the conduit takes one local SSRC, and its streams
 * are deleted by the owner (Shutdown_m hands the conduit back for that).
*/
class TransceiverImpl : public nsISupports {
public:
  /**
   * |aReceiveStream| is always set; this holds even if the remote end has not
   * negotiated one for this transceiver. |aSendTrack| might or might not be
   * set.
   */
  TransceiverImpl(const std::string& aPCHandle,
                  JsepTransceiver* aJsepTransceiver,
                  nsIEventTarget* aMainThread,
                  nsIEventTarget* aStsThread,
                  DOMMediaStream& aReceiveStream,
                  dom::MediaStreamTrack* aSendTrack);

  // False if the conduit could not be made; nothing else may be called then
  // but Shutdown_m.
  bool IsValid() const { return !!mConduit; }

  nsresult UpdateSendTrack(dom::MediaStreamTrack* aSendTrack);

  nsresult UpdateSinkIdentity(dom::MediaStreamTrack* aTrack,
                              nsIPrincipal* aPrincipal,
                              const PeerIdentity* aSinkIdentity);

  nsresult UpdateTransport(PeerConnectionMedia& aTransportManager);

  nsresult UpdateConduit();

  // Jihad (T-788): the first of the negotiated video codecs that has an encoder
  // now is the one that is sent; nothing happens where it is already.
  void ChooseSendCodec();

  nsresult UpdatePrincipal(nsIPrincipal* aPrincipal);

  // TODO: We probably need to de-Sync when transceivers are stopped.
  nsresult SyncWithMatchingVideoConduits(
      std::vector<RefPtr<TransceiverImpl>>& transceivers);

  // Returns the conduit, whose streams the caller deletes once the
  // pipelines are off their transports.
  already_AddRefed<MediaSessionConduit> Shutdown_m();

  bool ConduitHasPluginID(uint64_t aPluginID);

  bool HasSendTrack(const dom::MediaStreamTrack* aSendTrack) const;

  // This is so PCImpl can unregister from PrincipalChanged callbacks; maybe we
  // should have TransceiverImpl handle these callbacks instead? It would need
  // to be able to get a ref to PCImpl though.
  RefPtr<dom::MediaStreamTrack> GetSendTrack()
  {
    return mSendTrack;
  }

  // for webidl
  bool WrapObject(JSContext* aCx, JS::Handle<JSObject*> aGivenProto,
                  JS::MutableHandle<JSObject*> aReflector);
  already_AddRefed<dom::MediaStreamTrack> GetReceiveTrack();
  void SyncWithJS(dom::RTCRtpTransceiver& aJsTransceiver, ErrorResult& aRv);
  void SetCodecPreferences(const dom::Sequence<nsString>& aCodecs);
  void GetRtpSources(bool aContributing,
                     nsTArray<dom::RTCRtpSynchronizationSource>& aSources);

  void InsertDTMFTone(int tone, uint32_t duration);

  bool HasReceiveTrack(const dom::MediaStreamTrack* aReceiveTrack) const;

  // TODO: These are for stats; try to find a cleaner way.
  RefPtr<MediaPipeline> GetSendPipeline();

  RefPtr<MediaPipeline> GetReceivePipeline();

  bool IsVideo() const;

  NS_DECL_THREADSAFE_ISUPPORTS

private:
  virtual ~TransceiverImpl();
  void InitAudio();
  void InitVideo();
  nsresult UpdateAudioConduit();
  nsresult UpdateVideoConduit();
  nsresult UpdateVideoSender(bool aOnlyIfAnother);
  // What a page wishes of its pictures while the call goes on
  void UpdateSendEncodings();
  nsresult ConfigureVideoCodecMode(VideoSessionConduit& aConduit);
  void StartReceiveStream();
  void Stop();

  const std::string mPCHandle;
  RefPtr<JsepTransceiver> mJsepTransceiver;
  std::string mMid;
  bool mHaveStartedReceiving;
  bool mHaveSetupTransport;
  // Not in bug 1290948: true while JS has every encoding of the sender set
  // to inactive (RTCRtpEncodingParameters.active), which sends nothing.
  bool mSendPaused;
  // The video codec that is sent, as the conduit was told last
  std::string mSendCodec;
  nsCOMPtr<nsIEventTarget> mMainThread;
  nsCOMPtr<nsIEventTarget> mStsThread;
  RefPtr<DOMMediaStream> mReceiveStream;
  RefPtr<dom::MediaStreamTrack> mSendTrack;
  RefPtr<TransportFlow> mRtpFlow;
  RefPtr<TransportFlow> mRtcpFlow;
  RefPtr<MediaSessionConduit> mConduit;
  RefPtr<MediaPipelineReceive> mReceivePipeline;
  RefPtr<MediaPipelineTransmit> mTransmitPipeline;
};

} // namespace mozilla

#endif // _TRANSCEIVERIMPL_H_

