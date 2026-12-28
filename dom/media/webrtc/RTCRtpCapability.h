/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef mozilla_dom_RTCRtpCapability_h
#define mozilla_dom_RTCRtpCapability_h

// RTCRtpSender.getCapabilities() and RTCRtpReceiver.getCapabilities(): both
// interfaces are JavaScript (dom/media/PeerConnection.js), whose static
// functions have to be C++. What they say is read out of an offer the engine
// makes for it, so nothing is claimed that a call would not have.
// (Implemented in media/webrtc/signaling/src/peerconnection.)

#include "mozilla/ErrorResult.h"
#include "nsStringFwd.h"

namespace mozilla {
namespace dom {

class GlobalObject;
struct RTCRtpCapabilities;
template <typename T> struct Nullable;

class RTCRtpCapability final
{
public:
  static void GetSendCapabilities(const GlobalObject& aGlobal,
                                  const nsAString& aKind,
                                  Nullable<RTCRtpCapabilities>& aResult,
                                  ErrorResult& aRv);
  static void GetReceiveCapabilities(const GlobalObject& aGlobal,
                                     const nsAString& aKind,
                                     Nullable<RTCRtpCapabilities>& aResult,
                                     ErrorResult& aRv);
};

} // namespace dom
} // namespace mozilla

#endif // mozilla_dom_RTCRtpCapability_h
