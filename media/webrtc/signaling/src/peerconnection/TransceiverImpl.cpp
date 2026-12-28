/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "TransceiverImpl.h"
#include "runnable_utils.h"
#include "mozilla/UniquePtr.h"
#include <algorithm>
#include <sstream>
#include <string>
#include <vector>
#include <queue>
#include "AudioConduit.h"
#include "VideoConduit.h"
#include "MediaStreamGraph.h"
#include "MediaPipeline.h"
#include "MediaPipelineFilter.h"
#include "signaling/src/jsep/JsepTrack.h"
#include "MediaStreamGraphImpl.h"
#include "logging.h"
#include "MediaEngine.h"
#include "nsIPrincipal.h"
#include "MediaSegment.h"
#include "RemoteTrackSource.h"
#include "MediaConduitInterface.h"
#include "GmpVideoCodec.h"
#include "JihadOmxVideoEncoder.h"
#include "WebrtcMediaDataDecoderCodec.h"
#include "VideoStreamTrack.h"
#include "PeerConnectionCtx.h"
#include "PeerConnectionImpl.h"
#include "PeerConnectionMedia.h"
#include "mozilla/dom/RTCRtpReceiverBinding.h"
#include "mozilla/dom/RTCRtpSenderBinding.h"
#include "mozilla/dom/RTCRtpTransceiverBinding.h"
#include "mozilla/dom/TransceiverImplBinding.h"

namespace mozilla {

MOZ_MTLOG_MODULE("transceiverimpl")

TransceiverImpl::TransceiverImpl(
    const std::string& aPCHandle,
    JsepTransceiver* aJsepTransceiver,
    nsIEventTarget* aMainThread,
    nsIEventTarget* aStsThread,
    DOMMediaStream& aReceiveStream,
    dom::MediaStreamTrack* aSendTrack) :
  mPCHandle(aPCHandle),
  mJsepTransceiver(aJsepTransceiver),
  mHaveStartedReceiving(false),
  mHaveSetupTransport(false),
  mSendPaused(false),
  mMainThread(aMainThread),
  mStsThread(aStsThread),
  mReceiveStream(&aReceiveStream),
  mSendTrack(aSendTrack)
{
  if (IsVideo()) {
    InitVideo();
  } else {
    InitAudio();
  }

  if (!mConduit) {
    MOZ_MTLOG(ML_ERROR, mPCHandle << ": " << __FUNCTION__ <<
                        " Could not create the " <<
                        (IsVideo() ? "video" : "audio") << " conduit");
    mSendTrack = nullptr;
    return;
  }

  StartReceiveStream();

  mTransmitPipeline = new MediaPipelineTransmit(
      mPCHandle,
      mMainThread.get(),
      mStsThread.get(),
      IsVideo(),
      mSendTrack,
      mConduit);
}

TransceiverImpl::~TransceiverImpl() = default;

NS_IMPL_ISUPPORTS0(TransceiverImpl)

void
TransceiverImpl::InitAudio()
{
  mConduit = AudioSessionConduit::Create();
  if (!mConduit) {
    return;
  }

  RefPtr<dom::MediaStreamTrack> track = GetReceiveTrack();
  mReceivePipeline = new MediaPipelineReceiveAudio(
      mPCHandle,
      mMainThread.get(),
      mStsThread.get(),
      static_cast<AudioSessionConduit*>(mConduit.get()),
      mReceiveStream->GetInputStream()->AsSourceStream(),
      track);
}

void
TransceiverImpl::InitVideo()
{
  mConduit = VideoSessionConduit::Create();
  if (!mConduit) {
    return;
  }

  RefPtr<dom::MediaStreamTrack> track = GetReceiveTrack();
  mReceivePipeline = new MediaPipelineReceiveVideo(
      mPCHandle,
      mMainThread.get(),
      mStsThread.get(),
      static_cast<VideoSessionConduit*>(mConduit.get()),
      mReceiveStream->GetInputStream()->AsSourceStream(),
      track);
}

nsresult
TransceiverImpl::UpdateSinkIdentity(dom::MediaStreamTrack* aTrack,
                                    nsIPrincipal* aPrincipal,
                                    const PeerIdentity* aSinkIdentity)
{
  if (mJsepTransceiver->IsStopped() || !mTransmitPipeline) {
    return NS_OK;
  }

  mTransmitPipeline->UpdateSinkIdentity_m(aTrack, aPrincipal, aSinkIdentity);
  return NS_OK;
}

already_AddRefed<MediaSessionConduit>
TransceiverImpl::Shutdown_m()
{
  if (mReceivePipeline) {
    mReceivePipeline->Shutdown_m();
  }
  if (mTransmitPipeline) {
    mTransmitPipeline->Shutdown_m();
  }
  mReceivePipeline = nullptr;
  mTransmitPipeline = nullptr;
  mSendTrack = nullptr;
  // The page's script holds this object, which the cycle collector cannot look
  // into, and the stream holds the page: kept, it would keep page, stream and
  // the media clock for good.
  mReceiveStream = nullptr;
  if (mRtpFlow) {
    RUN_ON_THREAD(mStsThread, WrapRelease(mRtpFlow.forget()), NS_DISPATCH_NORMAL);
  }
  if (mRtcpFlow) {
    RUN_ON_THREAD(mStsThread, WrapRelease(mRtcpFlow.forget()), NS_DISPATCH_NORMAL);
  }
  return mConduit.forget();
}

nsresult
TransceiverImpl::UpdateSendTrack(dom::MediaStreamTrack* aSendTrack)
{
  if (mJsepTransceiver->IsStopped() || !mTransmitPipeline) {
    return NS_ERROR_UNEXPECTED;
  }

  MOZ_MTLOG(ML_DEBUG, mPCHandle << "[" << mMid << "]: " << __FUNCTION__ <<
                      "(" << aSendTrack << ")");
  mSendTrack = aSendTrack;
  return mTransmitPipeline->ReplaceTrack(mSendTrack);
}

nsresult
TransceiverImpl::UpdateTransport(PeerConnectionMedia& aTransportManager)
{
  if (!mJsepTransceiver->HasLevel() || !mReceivePipeline) {
    return NS_OK;
  }

  if (!mHaveSetupTransport) {
    mReceivePipeline->SetLevel(mJsepTransceiver->GetLevel());
    mTransmitPipeline->SetLevel(mJsepTransceiver->GetLevel());
    mHaveSetupTransport = true;
  }

  ASSERT_ON_THREAD(mMainThread);
  nsAutoPtr<MediaPipelineFilter> filter;

  mRtpFlow = aTransportManager.GetTransportFlow(
      mJsepTransceiver->GetTransportLevel(), false);
  mRtcpFlow = aTransportManager.GetTransportFlow(
      mJsepTransceiver->GetTransportLevel(), true);

  if (mJsepTransceiver->HasBundleLevel() &&
      mJsepTransceiver->mRecvTrack.GetNegotiatedDetails()) {
    filter = new MediaPipelineFilter;

    // Add remote SSRCs so we can distinguish which RTP packets actually
    // belong to this pipeline (also RTCP sender reports).
    for (unsigned int ssrc : mJsepTransceiver->mRecvTrack.GetSsrcs()) {
      filter->AddRemoteSSRC(ssrc);
    }

    // TODO(bug 1105005): Tell the filter about the mid for this track

    // Add unique payload types as a last-ditch fallback
    auto uniquePts =
      mJsepTransceiver->mRecvTrack.GetNegotiatedDetails()->GetUniquePayloadTypes();
    for (unsigned char& uniquePt : uniquePts) {
      filter->AddUniquePT(uniquePt);
    }
  }

  mReceivePipeline->UpdateTransport_m(mRtpFlow, mRtcpFlow, filter);
  mTransmitPipeline->UpdateTransport_m(mRtpFlow, mRtcpFlow, nsAutoPtr<MediaPipelineFilter>());
  return NS_OK;
}

nsresult
TransceiverImpl::UpdateConduit()
{
  if (mJsepTransceiver->IsStopped() || !mReceivePipeline) {
    return NS_OK;
  }

  if (mJsepTransceiver->IsAssociated()) {
    mMid = mJsepTransceiver->GetMid();
  } else {
    mMid.clear();
  }

  mReceivePipeline->Stop();
  mTransmitPipeline->Stop();

  if (mJsepTransceiver->mSendTrack.GetSsrcs().empty() &&
      !mJsepTransceiver->mSendTrack.GetActive() &&
      !mJsepTransceiver->mRecvTrack.GetActive()) {
    // In no description so far (after a rollback, say): nothing runs yet, and
    // that is no reason to leave the other transceivers as they were.
    return NS_OK;
  }

  // NOTE(pkerr) - the Call API requires the both local_ssrc and remote_ssrc be
  // set to a non-zero value or the CreateVideo...Stream call will fail.
  if (mJsepTransceiver->mSendTrack.GetSsrcs().empty()) {
    MOZ_MTLOG(ML_ERROR, mPCHandle << "[" << mMid << "]: " << __FUNCTION__ <<
                        " No local SSRC set! (Should be set regardless of "
                        "whether we're sending RTP; we need a local SSRC in "
                        "all cases)");
    return NS_ERROR_FAILURE;
  }

  // Set whether or not we send: receiver reports need one too. A picture sent in
  // several sizes has one for each.
  const std::vector<uint32_t>& ssrcs = mJsepTransceiver->mSendTrack.GetSsrcs();
  if (IsVideo() ? !static_cast<VideoSessionConduit*>(mConduit.get())
                       ->SetLocalSSRCs(ssrcs)
                : !mConduit->SetLocalSSRC(ssrcs.front())) {
    MOZ_MTLOG(ML_ERROR, mPCHandle << "[" << mMid << "]: " << __FUNCTION__ <<
                        " SetLocalSSRC failed");
    return NS_ERROR_FAILURE;
  }

  mConduit->SetLocalCNAME(mJsepTransceiver->mSendTrack.GetCNAME().c_str());

  nsresult rv;

  if (IsVideo()) {
    rv = UpdateVideoConduit();
  } else {
    rv = UpdateAudioConduit();
  }

  if (NS_FAILED(rv)) {
    return rv;
  }

  if (mJsepTransceiver->mRecvTrack.GetActive()) {
    MOZ_ASSERT(mReceiveStream);
    mReceivePipeline->Start();
    mHaveStartedReceiving = true;
  }

  if (mJsepTransceiver->mSendTrack.GetActive() && !mSendPaused) {
    if (!mSendTrack) {
      MOZ_MTLOG(ML_WARNING, mPCHandle << "[" << mMid << "]: " << __FUNCTION__ <<
                            " Starting transmit conduit without send track!");
    }
    mTransmitPipeline->Start();
  }

  return NS_OK;
}

nsresult
TransceiverImpl::UpdatePrincipal(nsIPrincipal* aPrincipal)
{
  if (mJsepTransceiver->IsStopped() || !mReceivePipeline) {
    return NS_OK;
  }

  nsTArray<RefPtr<dom::MediaStreamTrack>> receiveTracks;
  mReceiveStream->GetTracks(receiveTracks);
  if (receiveTracks.Length() != 1) {
    MOZ_MTLOG(ML_ERROR, mPCHandle << "[" << mMid << "]: " << __FUNCTION__ <<
                        " mReceiveStream doesn't have exactly one track "
                        "(it has " << receiveTracks.Length() << ")");
    return NS_ERROR_FAILURE;
  }

  // This blasts away the existing principal.
  // We only do this when we become certain that the all tracks are safe to make
  // accessible to the script principal.
  RemoteTrackSource& source =
    static_cast<RemoteTrackSource&>(receiveTracks[0]->GetSource());
  source.SetPrincipal(aPrincipal);

  mReceivePipeline->SetPrincipalHandle_m(MakePrincipalHandle(aPrincipal));
  return NS_OK;
}

nsresult
TransceiverImpl::SyncWithMatchingVideoConduits(
    std::vector<RefPtr<TransceiverImpl>>& transceivers)
{
  if (mJsepTransceiver->IsStopped() || !mConduit) {
    return NS_OK;
  }

  if (IsVideo()) {
    MOZ_MTLOG(ML_ERROR, mPCHandle << "[" << mMid << "]: " << __FUNCTION__ <<
                        " called when transceiver is not "
                        "audio! This should never happen.");
    return NS_ERROR_UNEXPECTED;
  }

  std::set<std::string> myReceiveStreamIds;
  myReceiveStreamIds.insert(mJsepTransceiver->mRecvTrack.GetStreamIds().begin(),
                            mJsepTransceiver->mRecvTrack.GetStreamIds().end());

  for (RefPtr<TransceiverImpl>& transceiver : transceivers) {
    if (!transceiver->IsVideo() || !transceiver->mConduit) {
      // |this| is an audio transceiver, so we skip other audio transceivers
      continue;
    }

    // Maybe could make this more efficient by cacheing this set, but probably
    // not worth it.
    for (const std::string& streamId :
         transceiver->mJsepTransceiver->mRecvTrack.GetStreamIds()) {
      if (myReceiveStreamIds.count(streamId)) {
        // Ok, we have one video, one non-video - cross the streams!
        WebrtcAudioConduit *audio_conduit =
          static_cast<WebrtcAudioConduit*>(mConduit.get());
        WebrtcVideoConduit *video_conduit =
          static_cast<WebrtcVideoConduit*>(transceiver->mConduit.get());

        video_conduit->SyncTo(audio_conduit);
        MOZ_MTLOG(ML_DEBUG, mPCHandle << "[" << mMid << "]: " << __FUNCTION__ <<
                            " Syncing " << video_conduit << " to "
                            << audio_conduit);
      }
    }
  }

  return NS_OK;
}

bool
TransceiverImpl::ConduitHasPluginID(uint64_t aPluginID)
{
  return mConduit && mConduit->CodecPluginID() == aPluginID;
}

bool
TransceiverImpl::HasSendTrack(const dom::MediaStreamTrack* aSendTrack) const
{
  if (!mSendTrack) {
    return false;
  }

  if (!aSendTrack) {
    return true;
  }

  return mSendTrack.get() == aSendTrack;
}

void
TransceiverImpl::SyncWithJS(dom::RTCRtpTransceiver& aJsTransceiver,
                            ErrorResult& aRv)
{
  MOZ_MTLOG(ML_DEBUG, mPCHandle << "[" << mMid << "]: " << __FUNCTION__
                      << " Syncing with JS transceiver");

  // Update stopped, both ways, since either JSEP or JS can stop these
  if (mJsepTransceiver->IsStopped()) {
    // We don't call RTCRtpTransceiver::Stop(), because that causes another sync
    // Gone for good once a description has closed its section (which is told by
    // the mid; the level stays until the section is used again).
    aJsTransceiver.SetStopped(mJsepTransceiver->HasLevel() &&
                              !mJsepTransceiver->IsAssociated(), aRv);
    Stop();
  } else if (aJsTransceiver.GetStopped(aRv)) {
    mJsepTransceiver->Stop();
    Stop();
  }

  // Lots of this in here for simple getters that should never fail. Lame.
  // Just propagate the exception and let JS log it.
  if (aRv.Failed()) {
    return;
  }

  // Update direction from JS only
  dom::RTCRtpTransceiverDirection direction = aJsTransceiver.GetDirection(aRv);

  if (aRv.Failed()) {
    return;
  }

  switch (direction) {
    case dom::RTCRtpTransceiverDirection::Sendrecv:
      mJsepTransceiver->mJsDirection =
        SdpDirectionAttribute::Direction::kSendrecv;
      break;
    case dom::RTCRtpTransceiverDirection::Sendonly:
      mJsepTransceiver->mJsDirection =
        SdpDirectionAttribute::Direction::kSendonly;
      break;
    case dom::RTCRtpTransceiverDirection::Recvonly:
      mJsepTransceiver->mJsDirection =
        SdpDirectionAttribute::Direction::kRecvonly;
      break;
    case dom::RTCRtpTransceiverDirection::Inactive:
      mJsepTransceiver->mJsDirection =
        SdpDirectionAttribute::Direction::kInactive;
      break;
    case dom::RTCRtpTransceiverDirection::Stopped:
      break;
    default:
      MOZ_ASSERT(false);
      aRv = NS_ERROR_INVALID_ARG;
      return;
  }

  // Update send track ids in JSEP
  RefPtr<dom::RTCRtpSender> sender = aJsTransceiver.GetSender(aRv);
  if (aRv.Failed()) {
    return;
  }

  RefPtr<dom::MediaStreamTrack> sendTrack = sender->GetTrack(aRv);
  if (aRv.Failed()) {
    return;
  }

  // (the streams with no track too: the far side is to know them)
  {
    nsTArray<RefPtr<DOMMediaStream>> streams;
    sender->GetStreams(streams, aRv);
    if (aRv.Failed()) {
      return;
    }

    std::vector<std::string> streamIds;
    for (const auto& stream : streams) {
      nsString wideStreamId;
      stream->GetId(wideStreamId);
      std::string streamId = NS_ConvertUTF16toUTF8(wideStreamId).get();
      MOZ_ASSERT(!streamId.empty());
      if (!std::count(streamIds.begin(), streamIds.end(), streamId)) {
        streamIds.push_back(streamId);
      }
    }

    std::string trackId = mJsepTransceiver->mSendTrack.GetTrackId();
    if (sendTrack) {
      nsString wideTrackId;
      sendTrack->GetId(wideTrackId);
      trackId = NS_ConvertUTF16toUTF8(wideTrackId).get();
      MOZ_ASSERT(!trackId.empty());
    }

    mJsepTransceiver->mSendTrack.UpdateTrackIds(streamIds, trackId);
  }

  // Update RTCRtpParameters
  // TODO: Both ways for things like ssrc, codecs, header extensions, etc

  dom::RTCRtpParameters parameters;
  sender->GetCurrentParameters(parameters, aRv);

  if (aRv.Failed()) {
    return;
  }

  std::vector<JsepTrack::JsConstraints> constraints;

  if (parameters.mEncodings.WasPassed()) {
    for (auto& encoding : parameters.mEncodings.Value()) {
      JsepTrack::JsConstraints constraint;
      if (encoding.mRid.WasPassed()) {
        // TODO: Either turn on the RID RTP header extension in JsepSession, or
        // just leave that extension on all the time?
        constraint.rid = NS_ConvertUTF16toUTF8(encoding.mRid.Value()).get();
      }
      if (encoding.mMaxBitrate.WasPassed()) {
        constraint.constraints.maxBr = encoding.mMaxBitrate.Value();
      }
      if (encoding.mScaleResolutionDownBy.WasPassed()) {
        constraint.constraints.scaleDownBy =
            encoding.mScaleResolutionDownBy.Value();
      }
      if (encoding.mMaxFramerate.WasPassed()) {
        // (whole pictures a second: less than one is one)
        constraint.constraints.maxFps = std::max(
            1u, uint32_t(std::min(encoding.mMaxFramerate.Value(), 1000.0)));
      }
      constraint.constraints.active =
          !encoding.mActive.WasPassed() || encoding.mActive.Value();
      constraints.push_back(constraint);
    }
  }

  if (mJsepTransceiver->mSendTrack.SetJsConstraints(constraints)) {
    UpdateSendEncodings();
  }

  // Not in bug 1290948 (Firefox took "active" much later): a sender whose
  // encodings are all inactive sends nothing, and sends again when one is
  // active. Jitsi Meet mutes a picture this way.
  bool paused = parameters.mEncodings.WasPassed() &&
                !parameters.mEncodings.Value().IsEmpty();
  if (paused) {
    for (auto& encoding : parameters.mEncodings.Value()) {
      if (!encoding.mActive.WasPassed() || encoding.mActive.Value()) {
        paused = false;
      }
    }
  }
  if (paused != mSendPaused) {
    mSendPaused = paused;
    if (mTransmitPipeline) {
      if (mSendPaused) {
        mTransmitPipeline->Stop();
      } else if (mJsepTransceiver->mSendTrack.GetActive() &&
                 !mJsepTransceiver->IsStopped()) {
        mTransmitPipeline->Start();
      }
    }
  }

  // Update webrtc track id in JS; the ids in SDP are not surfaced to content,
  // because they don't follow the rules that track/stream ids must. Our JS
  // code must be able to map the SDP ids to the actual tracks/streams, and
  // this is how the mapping for track ids is updated.
  nsString webrtcTrackId =
    NS_ConvertUTF8toUTF16(mJsepTransceiver->mRecvTrack.GetTrackId().c_str());
  MOZ_MTLOG(ML_DEBUG, mPCHandle << "[" << mMid << "]: " << __FUNCTION__
                      << " Setting webrtc track id: "
                      << mJsepTransceiver->mRecvTrack.GetTrackId().c_str());
  aJsTransceiver.SetRemoteTrackId(webrtcTrackId, aRv);

  if (aRv.Failed()) {
    return;
  }

  // mid from JSEP
  if (mJsepTransceiver->IsAssociated()) {
    aJsTransceiver.SetMid(
        NS_ConvertUTF8toUTF16(mJsepTransceiver->GetMid().c_str()),
        aRv);
  } else {
    aJsTransceiver.UnsetMid(aRv);
  }

  if (aRv.Failed()) {
    return;
  }

  // currentDirection from JSEP, but not if "this transceiver has never been
  // represented in an offer/answer exchange"
  if (mJsepTransceiver->HasLevel()) {
    dom::RTCRtpTransceiverDirection currentDirection;
    if (mJsepTransceiver->mSendTrack.GetActive()) {
      if (mJsepTransceiver->mRecvTrack.GetActive()) {
        currentDirection = dom::RTCRtpTransceiverDirection::Sendrecv;
      } else {
        currentDirection = dom::RTCRtpTransceiverDirection::Sendonly;
      }
    } else {
      if (mJsepTransceiver->mRecvTrack.GetActive()) {
        currentDirection = dom::RTCRtpTransceiverDirection::Recvonly;
      } else {
        currentDirection = dom::RTCRtpTransceiverDirection::Inactive;
      }
    }

    if (mJsepTransceiver->IsNegotiated()) {
      aJsTransceiver.SetCurrentDirection(currentDirection, aRv);
    }

    if (aRv.Failed()) {
      return;
    }
  }

  // What the far side says of the track it sends, for the events
  RefPtr<dom::RTCRtpReceiver> receiver = aJsTransceiver.GetReceiver(aRv);
  if (aRv.Failed()) {
    return;
  }

  // receive stream ids from JSEP
  dom::Sequence<nsString> receiveStreamIds;
  for (const auto& id : mJsepTransceiver->mRecvTrack.GetStreamIds()) {
    if (!receiveStreamIds.AppendElement(NS_ConvertUTF8toUTF16(id.c_str()),
                                        fallible)) {
      aRv = NS_ERROR_OUT_OF_MEMORY;
      return;
    }
  }
  receiver->SetStreamIds(receiveStreamIds, aRv);
  if (aRv.Failed()) {
    return;
  }

  receiver->SetRemoteSendBit(mJsepTransceiver->mRecvTrack.GetRemoteSetSendBit(),
                             aRv);
  if (aRv.Failed()) {
    return;
  }

  // AddTrack magic from JS
  if (aJsTransceiver.GetAddTrackMagic(aRv)) {
    mJsepTransceiver->SetAddTrackMagic();
  }

  if (aRv.Failed()) {
    return;
  }

  if (mJsepTransceiver->IsRemoved()) {
    aJsTransceiver.SetShouldRemove(true, aRv);
  }
}

void
TransceiverImpl::InsertDTMFTone(int tone, uint32_t duration)
{
  if (mJsepTransceiver->IsStopped() || !mConduit || IsVideo()) {
    return;
  }

  RefPtr<AudioSessionConduit> conduit(static_cast<AudioSessionConduit*>(
        mConduit.get()));
  mStsThread->Dispatch(WrapRunnableNM([conduit, tone, duration] () {
        //Note: We default to channel 0, not inband, and 6dB attenuation.
        //      here. We might want to revisit these choices in the future.
        conduit->InsertDTMFTone(0, tone, true, duration, 6);
        }), NS_DISPATCH_NORMAL);
}

bool
TransceiverImpl::HasReceiveTrack(const dom::MediaStreamTrack* aRecvTrack) const
{
  if (!mHaveStartedReceiving) {
    return false;
  }

  if (!aRecvTrack) {
    return true;
  }

  return mReceiveStream && mReceiveStream->HasTrack(*aRecvTrack);
}

bool
TransceiverImpl::WrapObject(JSContext* aCx, JS::Handle<JSObject*> aGivenProto,
                            JS::MutableHandle<JSObject*> aReflector)
{
  return dom::TransceiverImplBinding::Wrap(aCx, this, aGivenProto, aReflector);
}

already_AddRefed<dom::MediaStreamTrack>
TransceiverImpl::GetReceiveTrack()
{
  if (!mReceiveStream) {
    return nullptr;
  }
  nsTArray<RefPtr<dom::MediaStreamTrack>> receiveTracks;
  mReceiveStream->GetTracks(receiveTracks);
  if (receiveTracks.Length() != 1) {
    return nullptr;
  }

  return receiveTracks[0].forget();
}

RefPtr<MediaPipeline>
TransceiverImpl::GetSendPipeline()
{
  return mTransmitPipeline;
}

RefPtr<MediaPipeline>
TransceiverImpl::GetReceivePipeline()
{
  return mReceivePipeline;
}

static std::vector<JsepCodecDescription*>
GetCodecs(const JsepTrackNegotiatedDetails& aDetails)
{
  // We do not try to handle cases where a codec is not used on the primary
  // encoding.
  if (aDetails.GetEncodingCount()) {
    return aDetails.GetEncoding(0).GetCodecs();
  }
  return std::vector<JsepCodecDescription*>();
}

static nsresult
JsepCodecDescToAudioCodecConfig(const JsepCodecDescription& aCodec,
                                AudioCodecConfig** aConfig)
{
  MOZ_ASSERT(aCodec.mType == SdpMediaSection::kAudio);
  if (aCodec.mType != SdpMediaSection::kAudio)
    return NS_ERROR_INVALID_ARG;

  const JsepAudioCodecDescription& desc =
      static_cast<const JsepAudioCodecDescription&>(aCodec);

  uint16_t pt;

  if (!desc.GetPtAsInt(&pt)) {
    MOZ_MTLOG(ML_ERROR, "Invalid payload type: " << desc.mDefaultPt);
    return NS_ERROR_INVALID_ARG;
  }

  *aConfig = new AudioCodecConfig(pt,
                                  desc.mName,
                                  desc.mClock,
                                  desc.mPacketSize,
                                  desc.mForceMono ? 1 : desc.mChannels,
                                  desc.mBitrate,
                                  desc.mFECEnabled);
  (*aConfig)->mMaxPlaybackRate = desc.mMaxPlaybackRate;
  (*aConfig)->mDtmfEnabled = desc.mDtmfEnabled;

  return NS_OK;
}

static nsresult
NegotiatedDetailsToAudioCodecConfigs(const JsepTrackNegotiatedDetails& aDetails,
                                     PtrVector<AudioCodecConfig>* aConfigs)
{
  std::vector<JsepCodecDescription*> codecs(GetCodecs(aDetails));
  for (const JsepCodecDescription* codec : codecs) {
    AudioCodecConfig* config;
    if (NS_FAILED(JsepCodecDescToAudioCodecConfig(*codec, &config))) {
      return NS_ERROR_INVALID_ARG;
    }
    aConfigs->values.push_back(config);
  }

  if (aConfigs->values.empty()) {
    MOZ_MTLOG(ML_ERROR, "Can't set up a conduit with 0 codecs");
    return NS_ERROR_FAILURE;
  }

  return NS_OK;
}

nsresult
TransceiverImpl::UpdateAudioConduit()
{
  RefPtr<AudioSessionConduit> conduit = static_cast<AudioSessionConduit*>(
      mConduit.get());

  if (mJsepTransceiver->mRecvTrack.GetNegotiatedDetails() &&
      mJsepTransceiver->mRecvTrack.GetActive()) {
    const auto& details(*mJsepTransceiver->mRecvTrack.GetNegotiatedDetails());
    PtrVector<AudioCodecConfig> configs;
    nsresult rv = NegotiatedDetailsToAudioCodecConfigs(details, &configs);

    if (NS_FAILED(rv)) {
      MOZ_MTLOG(ML_ERROR, mPCHandle << "[" << mMid << "]: " << __FUNCTION__ <<
                          " Failed to convert JsepCodecDescriptions to "
                          "AudioCodecConfigs (recv).");
      return rv;
    }

    auto error = conduit->ConfigureRecvMediaCodecs(configs.values);

    if (error) {
      MOZ_MTLOG(ML_ERROR, mPCHandle << "[" << mMid << "]: " << __FUNCTION__ <<
                          " ConfigureRecvMediaCodecs failed: " << error);
      return NS_ERROR_FAILURE;
    }

    const SdpExtmapAttributeList::Extmap* loudness =
        details.GetExt("urn:ietf:params:rtp-hdrext:ssrc-audio-level");
    mReceivePipeline->SetAudioLevelId_m(
      loudness && loudness->entry < 15 ? loudness->entry : 0);
  }

  if (mJsepTransceiver->mSendTrack.GetNegotiatedDetails() &&
      mJsepTransceiver->mSendTrack.GetActive()) {
    const auto& details(*mJsepTransceiver->mSendTrack.GetNegotiatedDetails());
    PtrVector<AudioCodecConfig> configs;
    nsresult rv = NegotiatedDetailsToAudioCodecConfigs(details, &configs);

    if (NS_FAILED(rv)) {
      MOZ_MTLOG(ML_ERROR, mPCHandle << "[" << mMid << "]: " << __FUNCTION__ <<
                          " Failed to convert JsepCodecDescriptions to "
                          "AudioCodecConfigs (send).");
      return rv;
    }

    for (auto value: configs.values) {
      if (value->mName == "telephone-event") {
        // we have a telephone event codec, so we need to make sure
        // the dynamic pt is set properly
        conduit->SetDtmfPayloadType(value->mType);
        break;
      }
    }

    auto error = conduit->ConfigureSendMediaCodec(configs.values[0]);
    if (error) {
      MOZ_MTLOG(ML_ERROR, mPCHandle << "[" << mMid << "]: " << __FUNCTION__ <<
                          " ConfigureSendMediaCodec failed: " << error);
      return NS_ERROR_FAILURE;
    }

    const SdpExtmapAttributeList::Extmap* audioLevelExt =
        details.GetExt("urn:ietf:params:rtp-hdrext:ssrc-audio-level");

    if (audioLevelExt) {
      MOZ_MTLOG(ML_DEBUG, "Calling EnableAudioLevelExtension");
      error = conduit->EnableAudioLevelExtension(true, audioLevelExt->entry);

      if (error) {
        MOZ_MTLOG(ML_ERROR, mPCHandle << "[" << mMid << "]: " << __FUNCTION__ <<
                            " EnableAudioLevelExtension failed: " << error);
        return NS_ERROR_FAILURE;
      }
    }
  }

  return NS_OK;
}

static nsresult
JsepCodecDescToVideoCodecConfig(const JsepCodecDescription& aCodec,
                                VideoCodecConfig** aConfig)
{
  MOZ_ASSERT(aCodec.mType == SdpMediaSection::kVideo);
  if (aCodec.mType != SdpMediaSection::kVideo) {
    MOZ_ASSERT(false, "JsepCodecDescription has wrong type");
    return NS_ERROR_INVALID_ARG;
  }

  const JsepVideoCodecDescription& desc =
      static_cast<const JsepVideoCodecDescription&>(aCodec);

  uint16_t pt;

  if (!desc.GetPtAsInt(&pt)) {
    MOZ_MTLOG(ML_ERROR, "Invalid payload type: " << desc.mDefaultPt);
    return NS_ERROR_INVALID_ARG;
  }

  UniquePtr<VideoCodecConfigH264> h264Config;

  if (desc.mName == "H264") {
    h264Config = MakeUnique<VideoCodecConfigH264>();
    size_t spropSize = sizeof(h264Config->sprop_parameter_sets);
    strncpy(h264Config->sprop_parameter_sets,
            desc.mSpropParameterSets.c_str(),
            spropSize);
    h264Config->sprop_parameter_sets[spropSize - 1] = '\0';
    h264Config->packetization_mode = desc.mPacketizationMode;
    h264Config->profile_level_id = desc.mProfileLevelId;
    h264Config->tias_bw = 0; // TODO. Issue 165.
  }

  VideoCodecConfig* configRaw;
  configRaw = new VideoCodecConfig(
      pt, desc.mName, desc.mConstraints, h264Config.get());

  configRaw->mAckFbTypes = desc.mAckFbTypes;
  configRaw->mNackFbTypes = desc.mNackFbTypes;
  configRaw->mCcmFbTypes = desc.mCcmFbTypes;
  configRaw->mRembFbSet = desc.RtcpFbRembIsSet();
  configRaw->mTransportCcFbSet = desc.RtcpFbTransportCcIsSet();
  configRaw->mFECFbSet = desc.mFECEnabled;

  *aConfig = configRaw;
  return NS_OK;
}

static nsresult
NegotiatedDetailsToVideoCodecConfigs(const JsepTrackNegotiatedDetails& aDetails,
                                     PtrVector<VideoCodecConfig>* aConfigs)
{
  std::vector<JsepCodecDescription*> codecs(GetCodecs(aDetails));
  for (const JsepCodecDescription* codec : codecs) {
    VideoCodecConfig* config;
    if (NS_FAILED(JsepCodecDescToVideoCodecConfig(*codec, &config))) {
      return NS_ERROR_INVALID_ARG;
    }

    for (size_t i = 0; i < aDetails.GetEncodingCount(); ++i) {
      const JsepTrackEncoding& jsepEncoding(aDetails.GetEncoding(i));
      if (jsepEncoding.HasFormat(codec->mDefaultPt)) {
        VideoCodecConfig::SimulcastEncoding encoding;
        encoding.rid = jsepEncoding.mRid;
        encoding.constraints = jsepEncoding.mConstraints;
        config->mSimulcastEncodings.push_back(encoding);
      }
    }

    aConfigs->values.push_back(config);
  }

  if (aConfigs->values.empty()) {
    MOZ_MTLOG(ML_ERROR, "Can't set up a conduit with 0 codecs");
    return NS_ERROR_FAILURE;
  }

  return NS_OK;
}

// The senders of a connection look again which codec has an encoder now.
static void
ChooseSendCodecs(const std::string& aPCHandle)
{
  PeerConnectionWrapper wrapper(aPCHandle);
  if (wrapper.impl() && wrapper.impl()->media()) {
    for (const auto& transceiver :
         wrapper.impl()->media()->GetTransceivers()) {
      transceiver->ChooseSendCodec();
    }
  }
}

static void
ChooseSendCodecsSoon(const std::string& aPCHandle, uint32_t aMs)
{
  // (from any thread; a timer needs the main one)
  NS_DispatchToMainThread(NS_NewRunnableFunction([aPCHandle, aMs]() {
    if (!aMs) {
      ChooseSendCodecs(aPCHandle);
      return;
    }
    MessageLoop::current()->PostDelayedTask(
      NS_NewRunnableFunction([aPCHandle]() { ChooseSendCodecs(aPCHandle); }),
      aMs);
  }));
}

/*
 * Add external H.264 video codec.
 */
static MediaConduitErrorCode
EnsureExternalCodec(const std::string& aPCHandle,
                    VideoSessionConduit& aConduit,
                    VideoCodecConfig* aConfig,
                    bool aIsSend)
{
  if (aConfig->mName == "VP8") {
    return kMediaConduitNoError;
  }
  if (aConfig->mName == "VP9") {
    return kMediaConduitNoError;
  }
  if (aConfig->mName == "H264") {
    if (aConduit.CodecPluginID() != 0) {
      return kMediaConduitNoError;
    }
    // Register H.264 codec.
    if (aIsSend) {
      // Jihad (T-788): the device's own encoder, where there is one.
      VideoEncoder* encoder = nullptr;
      if (JihadOmxVideoEncoder::Supported()) {
        if (aConduit.HasExternalCodec(aConfig->mType, true)) {
          return kMediaConduitNoError;
        }
        encoder = new JihadOmxVideoEncoder([aPCHandle](uint32_t aSeconds) {
          ChooseSendCodecsSoon(aPCHandle, 0);
          ChooseSendCodecsSoon(aPCHandle, aSeconds * 1000 + 500);
        });
      } else if (PeerConnectionCtx::GetInstance()->gmpHasH264()) {
        encoder = GmpVideoCodec::CreateEncoder();
      }
      if (encoder) {
        return aConduit.SetExternalSendCodec(aConfig, encoder);
      }
      return kMediaConduitInvalidSendCodec;
    }
    // Jihad (T-788): the media elements' decoders, the hardware's first.
    VideoDecoder* decoder = nullptr;
    if (WebrtcMediaDataDecoder::Supported()) {
      if (aConduit.HasExternalCodec(aConfig->mType, false)) {
        return kMediaConduitNoError;
      }
      decoder = new WebrtcMediaDataDecoder();
    } else {
      decoder = GmpVideoCodec::CreateDecoder();
    }
    if (decoder) {
      return aConduit.SetExternalRecvCodec(aConfig, decoder);
    }
    return kMediaConduitInvalidReceiveCodec;
  }
  MOZ_MTLOG(ML_ERROR,
            "Invalid video codec configured: " << aConfig->mName.c_str());
  return aIsSend ? kMediaConduitInvalidSendCodec
                 : kMediaConduitInvalidReceiveCodec;
}

nsresult
TransceiverImpl::UpdateVideoConduit()
{
  RefPtr<VideoSessionConduit> conduit = static_cast<VideoSessionConduit*>(
      mConduit.get());

  if (mJsepTransceiver->mRecvTrack.GetNegotiatedDetails() &&
      mJsepTransceiver->mRecvTrack.GetActive()) {
    const auto& details(*mJsepTransceiver->mRecvTrack.GetNegotiatedDetails());

    PtrVector<VideoCodecConfig> configs;
    nsresult rv = NegotiatedDetailsToVideoCodecConfigs(details, &configs);

    if (NS_FAILED(rv)) {
      MOZ_MTLOG(ML_ERROR, mPCHandle << "[" << mMid << "]: " << __FUNCTION__ <<
                          " Failed to convert JsepCodecDescriptions to "
                          "VideoCodecConfigs (recv).");
      return rv;
    }

    const SdpExtmapAttributeList::Extmap* transportCcExt =
        details.GetExt(JSEP_TRANSPORT_CC_URI);
    uint8_t transportCcId = 0;
    if (transportCcExt && transportCcExt->entry < 15) {
      for (const VideoCodecConfig* config : configs.values) {
        if (config->RtcpFbTransportCcIsSet()) {
          transportCcId = transportCcExt->entry;
        }
      }
    }
    mReceivePipeline->SetTransportCc_m(transportCcId);

    // Prune out stuff we cannot actually do. We should work to eliminate the
    // need for this.
    bool configuredH264 = false;
    for (size_t i = 0; i < configs.values.size();) {
      // TODO(bug 1200768): We can only handle configuring one recv H264 codec
      if (configuredH264 && (configs.values[i]->mName == "H264")) {
        delete configs.values[i];
        configs.values.erase(configs.values.begin() + i);
        continue;
      }

      // TODO(bug 1018791): This really should be checked sooner
      if (EnsureExternalCodec(mPCHandle, *conduit, configs.values[i], false)) {
        delete configs.values[i];
        configs.values.erase(configs.values.begin() + i);
        continue;
      }

      if (configs.values[i]->mName == "H264") {
        configuredH264 = true;
      }
      ++i;
    }

    auto error = conduit->ConfigureRecvMediaCodecs(configs.values);

    if (error) {
      MOZ_MTLOG(ML_ERROR, mPCHandle << "[" << mMid << "]: " << __FUNCTION__ <<
                          " ConfigureRecvMediaCodecs failed: " << error);
      return NS_ERROR_FAILURE;
    }
  }

  return UpdateVideoSender(false);
}

void
TransceiverImpl::UpdateSendEncodings()
{
  const JsepTrackNegotiatedDetails* details =
      mJsepTransceiver->mSendTrack.GetNegotiatedDetails();
  if (!IsVideo() || !mConduit || !details || mSendCodec.empty()) {
    return;   // (what is wished is part of the first configuration then)
  }

  PtrVector<VideoCodecConfig> configs;
  if (NS_FAILED(NegotiatedDetailsToVideoCodecConfigs(*details, &configs))) {
    return;
  }
  for (const VideoCodecConfig* config : configs.values) {
    if (config->mName == mSendCodec) {
      static_cast<VideoSessionConduit*>(mConduit.get())
          ->SetSendEncodings(config->mSimulcastEncodings);
      break;
    }
  }
}

nsresult
TransceiverImpl::UpdateVideoSender(bool aOnlyIfAnother)
{
  RefPtr<VideoSessionConduit> conduit = static_cast<VideoSessionConduit*>(
      mConduit.get());

  // It is possible for SDP to signal that there is a send track, but there not
  // actually be a send track, according to the specification; all that needs to
  // happen is for the transceiver to be configured to send...
  if (mJsepTransceiver->mSendTrack.GetNegotiatedDetails() &&
      mJsepTransceiver->mSendTrack.GetActive() &&
      mSendTrack) {
    const auto& details(*mJsepTransceiver->mSendTrack.GetNegotiatedDetails());

    nsresult rv = ConfigureVideoCodecMode(*conduit);
    if (NS_FAILED(rv)) {
      return rv;
    }

    PtrVector<VideoCodecConfig> configs;
    rv = NegotiatedDetailsToVideoCodecConfigs(details, &configs);

    if (NS_FAILED(rv)) {
      MOZ_MTLOG(ML_ERROR, mPCHandle << "[" << mMid << "]: " << __FUNCTION__ <<
                          " Failed to convert JsepCodecDescriptions to "
                          "VideoCodecConfigs (send).");
      return rv;
    }

    // TODO(bug 1018791): This really should be checked sooner
    const VideoCodecConfig* config = nullptr;
    for (VideoCodecConfig* candidate : configs.values) {
      if (candidate->mName != "red" && candidate->mName != "ulpfec" &&
          !EnsureExternalCodec(mPCHandle, *conduit, candidate, true)) {
        config = candidate;
        break;
      }
    }
    if (config && aOnlyIfAnother && config->mName == mSendCodec) {
      return NS_OK;
    }
    if (!config) {
      MOZ_MTLOG(ML_ERROR, mPCHandle << "[" << mMid << "]: " << __FUNCTION__ <<
                          " External codec not available");
      return NS_ERROR_FAILURE;
    }

    if (aOnlyIfAnother) {
      printf_stderr("[jihad-webrtc] the call's picture goes on in %s (it was "
                    "%s)\n", config->mName.c_str(), mSendCodec.c_str());
      mTransmitPipeline->Stop();
    }
    mSendCodec = config->mName;
    auto error = conduit->ConfigureSendMediaCodec(config);
    if (error) {
      MOZ_MTLOG(ML_ERROR, mPCHandle << "[" << mMid << "]: " << __FUNCTION__ <<
                          " ConfigureSendMediaCodec failed: " << error);
      return NS_ERROR_FAILURE;
    }

    const SdpExtmapAttributeList::Extmap* rtpStreamIdExt =
        details.GetExt("urn:ietf:params:rtp-hdrext:sdes:rtp-stream-id");

    if (rtpStreamIdExt) {
      MOZ_MTLOG(ML_DEBUG, "Calling EnableRTPSenderIdExtension");
      error = conduit->EnableRTPStreamIdExtension(true, rtpStreamIdExt->entry);

      if (error) {
        MOZ_MTLOG(ML_ERROR, mPCHandle << "[" << mMid << "]: " << __FUNCTION__ <<
                            " EnableRTPSenderIdExtension failed: " << error);
        return NS_ERROR_FAILURE;
      }
    }

    if (aOnlyIfAnother && !mSendPaused) {
      mTransmitPipeline->Start();
    }
  }

  return NS_OK;
}

void
TransceiverImpl::ChooseSendCodec()
{
  if (!IsVideo() || !mConduit || !mTransmitPipeline ||
      mJsepTransceiver->IsStopped() || mSendCodec.empty()) {
    return;
  }
  UpdateVideoSender(true);
}

void
TransceiverImpl::SetCodecPreferences(const dom::Sequence<nsString>& aCodecs)
{
  std::vector<std::string> preferences;
  for (const nsString& codec : aCodecs) {
    preferences.push_back(NS_ConvertUTF16toUTF8(codec).get());
  }
  mJsepTransceiver->mSendTrack.SetCodecPreferences(preferences);
  mJsepTransceiver->mRecvTrack.SetCodecPreferences(preferences);
}

void
TransceiverImpl::GetRtpSources(
  bool aContributing, nsTArray<dom::RTCRtpSynchronizationSource>& aSources)
{
  if (!mReceivePipeline) {
    return;
  }
  std::vector<MediaPipeline::RtpSource> sources =
    mReceivePipeline->GetRtpSources();
  std::sort(sources.begin(), sources.end(),
            [](const MediaPipeline::RtpSource& a,
               const MediaPipeline::RtpSource& b) { return a.when > b.when; });
  for (const MediaPipeline::RtpSource& source : sources) {
    if (source.contributing != aContributing) {
      continue;
    }
    dom::RTCRtpSynchronizationSource* entry = aSources.AppendElement();
    entry->mTimestamp.Construct(source.when);
    entry->mSource.Construct(source.id);
    entry->mRtpTimestamp.Construct(source.rtp_timestamp);
    if (source.level >= 0) {
      entry->mAudioLevel.Construct(
        source.level >= 127 ? 0.0 : pow(10.0, source.level / -20.0));
    }
  }
}

nsresult
TransceiverImpl::ConfigureVideoCodecMode(VideoSessionConduit& aConduit)
{
  RefPtr<mozilla::dom::VideoStreamTrack> videotrack =
    mSendTrack->AsVideoStreamTrack();

  if (!videotrack) {
    MOZ_MTLOG(ML_ERROR, mPCHandle << "[" << mMid << "]: " << __FUNCTION__ <<
                        " mSendTrack is not video! This should never happen!");
    return NS_ERROR_FAILURE;
  }

  dom::MediaSourceEnum source = videotrack->GetSource().GetMediaSource();
  webrtc::VideoCodecMode mode = webrtc::kRealtimeVideo;
  switch (source) {
    case dom::MediaSourceEnum::Browser:
    case dom::MediaSourceEnum::Screen:
    case dom::MediaSourceEnum::Application:
    case dom::MediaSourceEnum::Window:
      mode = webrtc::kScreensharing;
      break;

    case dom::MediaSourceEnum::Camera:
    default:
      mode = webrtc::kRealtimeVideo;
      break;
  }

  auto error = aConduit.ConfigureCodecMode(mode);
  if (error) {
    MOZ_MTLOG(ML_ERROR, mPCHandle << "[" << mMid << "]: " << __FUNCTION__ <<
                        " ConfigureCodecMode failed: " << error);
    return NS_ERROR_FAILURE;
  }

  return NS_OK;
}

static void StartTrack(MediaStream* aSource,
                       nsAutoPtr<MediaSegment>&& aSegment)
{
  class Message : public ControlMessage {
   public:
    Message(MediaStream* aStream, nsAutoPtr<MediaSegment>&& aSegment)
      : ControlMessage(aStream),
        segment_(aSegment) {}

    void Run() override {
      TrackRate track_rate = segment_->GetType() == MediaSegment::AUDIO ?
        WEBRTC_DEFAULT_SAMPLE_RATE : mStream->GraphRate();
      StreamTime current_end = mStream->GetTracksEnd();
      MOZ_MTLOG(ML_DEBUG, "current_end = " << current_end);
      TrackTicks current_ticks =
        mStream->TimeToTicksRoundUp(track_rate, current_end);

      // Add a track 'now' to avoid possible underrun, especially if we add
      // a track "later".

      if (current_end != 0L) {
        MOZ_MTLOG(ML_DEBUG, "added track @ " << current_end << " -> "
                  << mStream->StreamTimeToSeconds(current_end));
      }

      // To avoid assertions, we need to insert a dummy segment that covers up
      // to the "start" time for the track
      segment_->AppendNullData(current_ticks);
      MOZ_MTLOG(ML_DEBUG, "segment_->GetDuration() = " << segment_->GetDuration());
      if (segment_->GetType() == MediaSegment::AUDIO) {
        MOZ_MTLOG(ML_DEBUG, "Calling AddAudioTrack");
        mStream->AsSourceStream()->AddAudioTrack(
            kAudioTrack,
            WEBRTC_DEFAULT_SAMPLE_RATE,
            0,
            static_cast<AudioSegment*>(segment_.forget()));
      } else {
        mStream->AsSourceStream()->AddTrack(kVideoTrack, 0, segment_.forget());
      }

      mStream->AsSourceStream()->SetPullEnabled(true);
      mStream->AsSourceStream()->AdvanceKnownTracksTime(STREAM_TIME_MAX);
    }
   private:
    nsAutoPtr<MediaSegment> segment_;
  };

  aSource->GraphImpl()->AppendMessage(
      MakeUnique<Message>(aSource, Move(aSegment)));
  MOZ_MTLOG(ML_INFO, "Dispatched track-add on stream " << aSource);
}

void
TransceiverImpl::StartReceiveStream()
{
  MOZ_MTLOG(ML_DEBUG, mPCHandle << "[" << mMid << "]: " << __FUNCTION__);
  // TODO: Can this be simplified? There's an awful lot of moving pieces here.
  SourceMediaStream* source(mReceiveStream->GetInputStream()->AsSourceStream());
  mReceiveStream->SetLogicalStreamStartTime(
      mReceiveStream->GetPlaybackStream()->GetCurrentTime());

  nsAutoPtr<MediaSegment> segment;
  if (IsVideo()) {
    segment = new VideoSegment;
  } else {
    segment = new AudioSegment;
  }

  StartTrack(source, Move(segment));
}

void
TransceiverImpl::Stop()
{
  if (!mReceivePipeline) {
    // Shut down already
    return;
  }

  mTransmitPipeline->Stop();
  mTransmitPipeline->DetachMedia();
  mReceivePipeline->Stop();
  mReceivePipeline->DetachMedia();
  // Make sure that stats queries stop working on this transceiver.
  UpdateSendTrack(nullptr);
  mHaveStartedReceiving = false;
}

bool
TransceiverImpl::IsVideo() const
{
  return mJsepTransceiver->GetMediaType() == SdpMediaSection::MediaType::kVideo;
}

} // namespace mozilla
