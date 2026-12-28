/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef transportccreport_h__
#define transportccreport_h__

#include <stddef.h>
#include <stdint.h>
#include <map>
#include <vector>

namespace mozilla {

// The receiver's half of transport-wide congestion control
// (draft-holmer-rmcat-transport-wide-cc-extensions-01): which of the packets
// numbered by the sender came, and when, as RTCP packets of it (205, format 15).
// The sender reckons from them what the way to us can carry; Jitsi's bridge
// takes a receiver that says nothing for one with next to no bandwidth, and
// sends it no picture.
class TransportCcReport
{
public:
  TransportCcReport() : mHighest(-1), mTold(-1), mCount(0) {}

  bool IsEmpty() const { return mArrived.empty(); }

  // Packet |aSeq| came at |aTimeUs| (microseconds of any steady clock).
  void Arrived(uint16_t aSeq, int64_t aTimeUs)
  {
    int64_t seq;
    if (mHighest < 0) {
      seq = 0x10000 + aSeq; // (room below for one that was overtaken)
      mTold = seq - 1;
      mHighest = seq;
    } else {
      seq = mHighest +
        static_cast<int16_t>(static_cast<uint16_t>(aSeq - static_cast<uint16_t>(mHighest)));
      if (seq < 0) {
        return;
      }
      if (seq > mHighest) {
        mHighest = seq;
      }
    }
    mArrived.insert(std::make_pair(seq, aTimeUs));
  }

  // The next packet of what was not told yet; false when there is nothing.
  // One that was overtaken and had already been told as missing goes alone.
  bool Next(uint32_t aSenderSsrc, uint32_t aMediaSsrc, std::vector<uint8_t>* aPacket)
  {
    if (mArrived.empty()) {
      return false;
    }

    auto it = mArrived.begin();
    const bool late = it->first <= mTold;
    const int64_t base = late ? it->first : mTold + 1;
    const int64_t reference = it->second / 64000; // 64 ms
    int64_t last = reference * 256;               // 250 us
    int64_t seq = base;
    std::vector<uint8_t> statuses; // 0 missing, 1 a delta of a byte, 2 of two
    std::vector<uint8_t> deltas;

    while (it != mArrived.end()) {
      if (late && (it->first != seq || it->first > mTold)) {
        break;
      }
      const int64_t missing = it->first - seq;
      const int64_t delta = (it->second + 125) / 250 - last;
      if (!deltas.empty() &&
          (delta < INT16_MIN || delta > INT16_MAX || deltas.size() > kMaxDeltas ||
           statuses.size() + missing >= kMaxStatuses)) {
        break;
      }
      statuses.insert(statuses.end(), static_cast<size_t>(missing), 0);
      if (delta >= 0 && delta <= 0xFF) {
        statuses.push_back(1);
        deltas.push_back(static_cast<uint8_t>(delta));
      } else {
        statuses.push_back(2);
        Put16(&deltas, static_cast<uint16_t>(delta));
      }
      last += delta;
      seq = it->first + 1;
      it = mArrived.erase(it);
    }
    if (!late) {
      mTold = seq - 1;
    }

    std::vector<uint8_t>& p = *aPacket;
    p.clear();
    p.push_back(0);
    p.push_back(205);
    Put16(&p, 0);
    Put16(&p, aSenderSsrc >> 16);
    Put16(&p, aSenderSsrc);
    Put16(&p, aMediaSsrc >> 16);
    Put16(&p, aMediaSsrc);
    Put16(&p, static_cast<uint16_t>(base));
    Put16(&p, statuses.size());
    p.push_back(reference >> 16);
    Put16(&p, reference);
    p.push_back(mCount++);

    for (size_t i = 0; i < statuses.size();) {
      size_t run = 1;
      while (run < 0x1FFF && i + run < statuses.size() &&
             statuses[i + run] == statuses[i]) {
        ++run;
      }
      if (run >= 7 || i + run == statuses.size()) {
        Put16(&p, statuses[i] << 13 | run);
        i += run;
        continue;
      }
      uint16_t seven = 0xC000;
      for (size_t k = 0; k < 7 && i + k < statuses.size(); ++k) {
        seven |= statuses[i + k] << (2 * (6 - k));
      }
      Put16(&p, seven);
      i += 7;
    }
    p.insert(p.end(), deltas.begin(), deltas.end());

    const uint8_t padding = (4 - p.size() % 4) % 4;
    p.insert(p.end(), padding, 0);
    if (padding) {
      p.back() = padding;
    }
    p[0] = 0x80 | (padding ? 0x20 : 0) | 15;
    const uint16_t words = p.size() / 4 - 1;
    p[2] = words >> 8;
    p[3] = words;
    return true;
  }

private:
  // At most some 1100 bytes, whatever came.
  static const size_t kMaxDeltas = 700;
  static const size_t kMaxStatuses = 1200;

  static void Put16(std::vector<uint8_t>* aTo, uint16_t aValue)
  {
    aTo->push_back(aValue >> 8);
    aTo->push_back(aValue);
  }

  std::map<int64_t, int64_t> mArrived; // not told yet: number (unwrapped), time
  int64_t mHighest;                    // of all that came
  int64_t mTold;                       // the last number any report went up to
  uint8_t mCount;
};

} // namespace mozilla

#endif // transportccreport_h__
