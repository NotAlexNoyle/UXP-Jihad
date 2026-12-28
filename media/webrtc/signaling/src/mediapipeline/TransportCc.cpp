/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "TransportCc.h"

#include <map>

#include "MediaPipeline.h"
#include "nsComponentManagerUtils.h"
#include "pk11pub.h"

namespace mozilla {

// Every so often a report goes out while packets come: what libwebrtc does at
// a middling rate, and what the senders' reckoning is made for.
static const uint32_t kReportEveryMs = 100;

static std::map<TransportFlow*, TransportCc*>&
All()
{
  static std::map<TransportFlow*, TransportCc*>* all =
    new std::map<TransportFlow*, TransportCc*>;
  return *all;
}

/* static */ already_AddRefed<TransportCc>
TransportCc::Of(TransportFlow* aFlow, nsIEventTarget* aSts)
{
  ASSERT_ON_THREAD(aSts);
  auto it = All().find(aFlow);
  RefPtr<TransportCc> one =
    it != All().end() ? it->second : new TransportCc(aFlow, aSts);
  return one.forget();
}

TransportCc::TransportCc(TransportFlow* aFlow, nsIEventTarget* aSts)
  : mFlow(aFlow)
  , mSts(aSts)
  , mMediaSsrc(0)
  , mStart(TimeStamp::Now())
  , mTimerSet(false)
{
  All()[aFlow] = this;
}

TransportCc::~TransportCc()
{
  if (mTimer) {
    mTimer->Cancel();
  }
  All().erase(mFlow);
}

void
TransportCc::Join(MediaPipeline* aPipeline, uint8_t aId)
{
  ASSERT_ON_THREAD(mSts);
  for (Member& member : mMembers) {
    if (member.mPipeline == aPipeline) {
      member.mId = aId;
      return;
    }
  }
  uint32_t ssrc = 0;
  if (PK11_GenerateRandom(reinterpret_cast<unsigned char*>(&ssrc),
                          sizeof(ssrc)) != SECSuccess || !ssrc) {
    ssrc = mMembers.size() + 1;
  }
  Member member = { aPipeline, aId, ssrc };
  mMembers.push_back(member);
}

void
TransportCc::Leave(MediaPipeline* aPipeline)
{
  ASSERT_ON_THREAD(mSts);
  for (size_t i = 0; i < mMembers.size(); ++i) {
    if (mMembers[i].mPipeline == aPipeline) {
      mMembers.erase(mMembers.begin() + i);
      return;
    }
  }
}

void
TransportCc::Arrived(MediaPipeline* aPipeline, const unsigned char* aData, size_t aLen)
{
  if (mMembers.empty() || mMembers[0].mPipeline != aPipeline) {
    return;
  }

  // RFC 3550 5.1 and 5.3.1; RFC 5285 4.2 (elements with a header of one byte)
  if (aLen < 12 || !(aData[0] & 0x10)) {
    return;
  }
  size_t at = 12 + 4 * (aData[0] & 0x0F);
  if (aLen < at + 4 || aData[at] != 0xBE || aData[at + 1] != 0xDE) {
    return;
  }
  const size_t end = at + 4 + 4 * (aData[at + 2] << 8 | aData[at + 3]);
  if (aLen < end) {
    return;
  }
  for (at += 4; at < end;) {
    const uint8_t id = aData[at] >> 4;
    const size_t length = (aData[at] & 0x0F) + 1;
    if (!aData[at]) { // padding
      ++at;
      continue;
    }
    if (id == 15 || at + 1 + length > end) {
      return;
    }
    if (id == mMembers[0].mId && length == 2) {
      mReport.Arrived(aData[at + 1] << 8 | aData[at + 2],
                      static_cast<int64_t>(
                        (TimeStamp::Now() - mStart).ToMicroseconds()));
      mMediaSsrc = static_cast<uint32_t>(aData[8]) << 24 | aData[9] << 16 |
                   aData[10] << 8 | aData[11];
      break;
    }
    at += 1 + length;
  }

  if (mReport.IsEmpty() || mTimerSet) {
    return;
  }
  if (!mTimer) {
    mTimer = do_CreateInstance(NS_TIMER_CONTRACTID);
    if (!mTimer) {
      return;
    }
    mTimer->SetTarget(mSts);
  }
  mTimerSet = NS_SUCCEEDED(mTimer->InitWithFuncCallback(
    Tell, this, kReportEveryMs, nsITimer::TYPE_ONE_SHOT));
}

/* static */ void
TransportCc::Tell(nsITimer* aTimer, void* aSelf)
{
  RefPtr<TransportCc> self = static_cast<TransportCc*>(aSelf);
  self->mTimerSet = false;
  if (self->mMembers.empty()) {
    return;
  }
  const Member first = self->mMembers[0];
  std::vector<uint8_t> packet;
  while (self->mReport.Next(first.mSsrc, self->mMediaSsrc, &packet)) {
    first.mPipeline->SendRtcp_s(packet.data(), packet.size());
  }
}

} // namespace mozilla
