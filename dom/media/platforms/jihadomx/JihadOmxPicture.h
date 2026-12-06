/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#if !defined(JihadOmxPicture_h_)
#define JihadOmxPicture_h_

// Jihad (T-695): where the pixels are in a buffer the TouchPad's decoder
// fills, and their way out of it. The decoder writes NV12 (a luma plane, then
// one plane of interleaved Cb Cr pairs) cut into tiles of 64 x 32 bytes that
// are stored in Z order. It has no other output: linear NV12 (0x15) is
// refused with 0x80001019 (docs/rounds/t695-2026-12-05/probe.log). No engine
// type is used here so that the arithmetic can be checked on its own.

#include <stddef.h>
#include <stdint.h>

namespace mozilla {
namespace jihadomx {

// The output port as the component last described it. For the log only: the
// layout below is computed from the stream's width and height. The port's
// colour format is not to be trusted (it reads 0x15 after 0x15 was refused,
// with the pictures still tiled).
struct PortGeometry
{
  uint32_t mFrameWidth = 0;
  uint32_t mFrameHeight = 0;
  int32_t mStride = 0;
  uint32_t mSliceHeight = 0;
  uint32_t mBufferSize = 0;
  uint32_t mBufferCount = 0;
  uint32_t mColorFormat = 0;
};

// The tiled layout of a picture of a given width and height, and the planar
// picture DetileToPlanes makes of it.
struct TileLayout
{
  uint32_t mTilesWide = 0;
  uint32_t mLumaTilesHigh = 0;
  uint32_t mChromaTilesHigh = 0;
  // Where the chroma plane starts in the component's buffer.
  uint32_t mChromaOffset = 0;
  // The component's buffer must hold at least this many bytes.
  uint32_t mBytesNeeded = 0;

  // The planar picture: a Y plane of mHeight rows, then a Cb plane and a Cr
  // plane of mChromaHeight rows each. Rows are whole tiles long, so a row of
  // a tile is copied without a cut: mYStride is mTilesWide * 64 and
  // mCbCrStride half of that.
  uint32_t mHeight = 0;
  uint32_t mChromaHeight = 0;
  uint32_t mYStride = 0;
  uint32_t mCbCrStride = 0;
  uint32_t mCbOffset = 0;
  uint32_t mCrOffset = 0;
  uint32_t mPlanarBytes = 0;
};

void TiledNv12Layout(uint32_t aWidth, uint32_t aHeight, TileLayout* aOut);

// The place, in the stored order, of the tile in column aX of row aY, for a
// plane of aTilesWide columns (even) and aTilesHigh rows.
uint32_t TileIndex(uint32_t aX, uint32_t aY, uint32_t aTilesWide,
                   uint32_t aTilesHigh);

// aSrc: a tiled picture, mBytesNeeded bytes. aDst: mPlanarBytes bytes, filled
// as TileLayout describes. Every byte of aSrc that belongs to a row of the
// picture is read once. aSwapChroma: the pairs in aSrc are Cr then Cb.
// aScalarOnly: the chroma pairs are pulled apart by the plain loop even where
// NEON is compiled in (for SelfTest).
void DetileToPlanes(const uint8_t* aSrc, const TileLayout& aLayout,
                    bool aSwapChroma, uint8_t* aDst,
                    bool aScalarOnly = false);

// True when the chroma split has a NEON path in this build.
bool NeonCompiled();

// A picture with a known value at every place is put into tiles and taken
// out again, by the NEON path and by the plain loop, at 256x144, 426x240,
// 854x480 and 1280x720, both chroma orders. True when every byte of every
// plane is right. aResult gets one line either way: "ok ..." or which size,
// plane and path first differs.
bool SelfTest(char* aResult, size_t aResultSize);

} // namespace jihadomx
} // namespace mozilla

#endif // JihadOmxPicture_h_
