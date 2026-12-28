/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef transportcc_h__
#define transportcc_h__

#include <utility>
#include <vector>

#include "mozilla/RefPtr.h"
#include "mozilla/TimeStamp.h"
#include "nsCOMPtr.h"
#include "nsIEventTarget.h"
#include "nsISupportsImpl.h"
#include "nsITimer.h"

#include "TransportCcReport.h"

namespace mozilla {

class MediaPipeline;
class TransportFlow;

// Reports of the packets that came over one transport, whatever pipeline they
// were for: the sender numbers all it sends over it in one row. The pipelines
// that receive over the transport share it; the first of them hands it the
// packets and sends the reports. Used on the STS thread alone.
class TransportCc
{
public:
  NS_INLINE_DECL_THREADSAFE_REFCOUNTING(TransportCc)

  // The one of |aFlow|, made when nobody holds one.
  static already_AddRefed<TransportCc> Of(TransportFlow* aFlow,
                                          nsIEventTarget* aSts);

  // |aId|: the header extension the numbers come in.
  void Join(MediaPipeline* aPipeline, uint8_t aId);
  void Leave(MediaPipeline* aPipeline);

  // A packet as it came (its header is not encrypted).
  void Arrived(MediaPipeline* aPipeline, const unsigned char* aData, size_t aLen);

private:
  TransportCc(TransportFlow* aFlow, nsIEventTarget* aSts);
  ~TransportCc();
  static void Tell(nsITimer* aTimer, void* aSelf);

  struct Member {
    MediaPipeline* mPipeline; // (leaves before it goes)
    uint8_t mId;
    uint32_t mSsrc;           // its own: each has an SRTCP index of its own
  };

  TransportFlow* mFlow; // the key only
  nsCOMPtr<nsIEventTarget> mSts;
  std::vector<Member> mMembers;
  TransportCcReport mReport;
  uint32_t mMediaSsrc;
  TimeStamp mStart;
  nsCOMPtr<nsITimer> mTimer;
  bool mTimerSet;
};

} // namespace mozilla

#endif // transportcc_h__
