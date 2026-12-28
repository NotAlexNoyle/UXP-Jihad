/*
 *  Copyright (c) 2016 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 *
 */

// Jihad (T-788): WebRTC's own code of 2016 and later (common_video/h264 of
// Firefox 60's copy: h264_common, sps_parser and sps_vui_rewriter), put into one
// file for this older tree, which has no rtc::Optional and another rtc::Buffer.

#ifndef WEBRTC_COMMON_VIDEO_H264_SPS_VUI_REWRITER_H_
#define WEBRTC_COMMON_VIDEO_H264_SPS_VUI_REWRITER_H_

#include <stddef.h>
#include <stdint.h>

#include <vector>

namespace webrtc {

namespace H264 {

enum NaluType : uint8_t { // 0-23 from H.264, 24-31 from RFC 6184
  kSlice = 1, // I/P/B slice
  kIdr = 5, // IDR slice
  kSei = 6, // Supplementary Enhancement Info
  kSps = 7, // Sequence Parameter Set
  kPps = 8, // Picture Parameter Set
  kAud = 9,
  kEndOfSequence = 10,
  kEndOfStream = 11,
  kFiller = 12,
  kPrefix = 14, // Prefix
  kStapA = 24, // Single-Time Aggregation Packet Type A
  kFuA = 28 // Fragmentation Unit Type A
};

struct NaluIndex {
  // Start index of NALU, including start sequence.
  size_t start_offset;
  // Start index of NALU payload, typically type header.
  size_t payload_start_offset;
  // Length of NALU payload, in bytes, counting from payload_start_offset.
  size_t payload_size;
};

// Returns a vector of the NALU indices in the given buffer.
std::vector<NaluIndex> FindNaluIndices(const uint8_t* buffer,
                                       size_t buffer_size);

// Get the NAL type from the header byte immediately following start sequence.
NaluType ParseNaluType(uint8_t data);

}  // namespace H264

// A class that can parse an SPS block of a NAL unit and if necessary
// creates a copy with updated settings to allow for faster decoding for streams
// that use picture order count type 0. Streams in that format incur additional
// delay because it allows decode order to differ from render order.
// The mechanism used is to rewrite (edit or add) the SPS's VUI to contain
// restrictions on the maximum number of reordered pictures. This reduces
// latency significantly, though it still adds about a frame of latency to
// decoding.
class SpsVuiRewriter {
 public:
  enum class ParseResult { kFailure, kPocOk, kVuiOk, kVuiRewritten };

  // Parses an SPS block (without its NAL unit header byte, emulation bytes in
  // it) and, if necessary, appends a copy with another VUI to |destination|.
  // Unless that is the answer, |destination| stays what it was.
  static ParseResult ParseAndRewriteSps(const uint8_t* buffer,
                                        size_t length,
                                        std::vector<uint8_t>* destination);
};

// Jihad: an Annex B stream's piece with every SPS in it rewritten, appended to
// |destination|. False: nothing in it needs that, and |destination| stays what
// it was.
bool RewriteSpsVuiInAnnexB(const uint8_t* data,
                           size_t size,
                           std::vector<uint8_t>* destination);

}  // namespace webrtc

#endif  // WEBRTC_COMMON_VIDEO_H264_SPS_VUI_REWRITER_H_
