/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "JihadOmxPicture.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__ARM_NEON__) || defined(__ARM_NEON)
#include <arm_neon.h>
#define JIHAD_OMX_NEON 1
#endif

namespace mozilla {
namespace jihadomx {

static const uint32_t kTileWidth = 64;
static const uint32_t kTileHeight = 32;
static const uint32_t kTileBytes = kTileWidth * kTileHeight;
// Each tiled plane starts on a multiple of this.
static const uint32_t kPlaneAlign = 8192;

static uint32_t
RoundUp(uint32_t aValue, uint32_t aTo)
{
  return (aValue + aTo - 1) / aTo * aTo;
}

// The layout is the one tools/host/omx-picture-compare.py holds (tile_index,
// detile_plane), written from the kernel's description of V4L2_PIX_FMT_NV12MT
// and found exact against FFmpeg on dumps from the device at 640x360,
// 854x480 and 1280x720 (docs/rounds/t695-2026-12-05/probe2.txt): tiles of
// 64 x 32 bytes, the plane's width in tiles rounded up to even, the luma
// plane first and rounded up to 8192 bytes, then the chroma plane, whose rows
// are interleaved Cb Cr pairs and so as many bytes wide as the luma's. It is
// computed from the stream's width and height, never from the port's stride.
// It gives the buffer sizes the device reports: 368640, 663552 and 1433600.
void
TiledNv12Layout(uint32_t aWidth, uint32_t aHeight, TileLayout* aOut)
{
  uint32_t wide = (aWidth + kTileWidth - 1) / kTileWidth;
  wide += wide & 1;
  const uint32_t chromaRows = (aHeight + 1) / 2;
  aOut->mTilesWide = wide;
  aOut->mLumaTilesHigh = (aHeight + kTileHeight - 1) / kTileHeight;
  aOut->mChromaTilesHigh = (chromaRows + kTileHeight - 1) / kTileHeight;
  aOut->mChromaOffset =
    RoundUp(wide * aOut->mLumaTilesHigh * kTileBytes, kPlaneAlign);
  aOut->mBytesNeeded =
    aOut->mChromaOffset + wide * aOut->mChromaTilesHigh * kTileBytes;

  aOut->mHeight = aHeight;
  aOut->mChromaHeight = chromaRows;
  aOut->mYStride = wide * kTileWidth;
  aOut->mCbCrStride = wide * (kTileWidth / 2);
  aOut->mCbOffset = aOut->mYStride * aHeight;
  aOut->mCrOffset = aOut->mCbOffset + aOut->mCbCrStride * chromaRows;
  aOut->mPlanarBytes = aOut->mCrOffset + aOut->mCbCrStride * chromaRows;
}

// Z order, two rows of tiles at a time. In a pair of rows the upper row holds
// places 0 1, 6 7 8 9, 14 15 16 17, ... and the lower row 2 3 4 5, 10 11 12 13,
// ... A last row without a partner is stored straight.
uint32_t
TileIndex(uint32_t aX, uint32_t aY, uint32_t aTilesWide, uint32_t aTilesHigh)
{
  if ((aTilesHigh & 1) && aY == aTilesHigh - 1) {
    return aY * aTilesWide + aX;
  }
  const uint32_t base = (aY & ~1u) * aTilesWide;
  if (aY & 1) {
    return base + aX + (aX & ~3u) + 2;
  }
  return base + aX + ((aX + 2) & ~3u);
}

// One row of a chroma tile, 32 pairs, pulled apart: the first byte of each
// pair to aFirst, the second to aSecond. The plain loop.
static inline void
SplitPairsScalar(const uint8_t* aSrc, uint8_t* aFirst, uint8_t* aSecond)
{
  for (uint32_t i = 0; i < kTileWidth / 2; i++) {
    aFirst[i] = aSrc[2 * i];
    aSecond[i] = aSrc[2 * i + 1];
  }
}

// The same with NEON where the build has it: 16 pairs a load.
static inline void
SplitPairsBest(const uint8_t* aSrc, uint8_t* aFirst, uint8_t* aSecond)
{
#ifdef JIHAD_OMX_NEON
  for (uint32_t i = 0; i < kTileWidth / 2; i += 16) {
    const uint8x16x2_t pairs = vld2q_u8(aSrc + 2 * i);
    vst1q_u8(aFirst + i, pairs.val[0]);
    vst1q_u8(aSecond + i, pairs.val[1]);
  }
#else
  SplitPairsScalar(aSrc, aFirst, aSecond);
#endif
}

bool
NeonCompiled()
{
#ifdef JIHAD_OMX_NEON
  return true;
#else
  return false;
#endif
}

void
DetileToPlanes(const uint8_t* aSrc, const TileLayout& aLayout,
               bool aSwapChroma, uint8_t* aDst, bool aScalarOnly)
{
  const uint32_t wide = aLayout.mTilesWide;

  // Luma: each row of each tile is one run of 64 bytes, copied to its place.
  for (uint32_t ty = 0; ty < aLayout.mLumaTilesHigh; ty++) {
    const uint32_t firstRow = ty * kTileHeight;
    if (firstRow >= aLayout.mHeight) {
      break;
    }
    const uint32_t rows = aLayout.mHeight - firstRow < kTileHeight
                            ? aLayout.mHeight - firstRow : kTileHeight;
    for (uint32_t tx = 0; tx < wide; tx++) {
      const uint8_t* tile =
        aSrc + size_t(TileIndex(tx, ty, wide, aLayout.mLumaTilesHigh)) *
                 kTileBytes;
      uint8_t* out =
        aDst + size_t(firstRow) * aLayout.mYStride + tx * kTileWidth;
      for (uint32_t r = 0; r < rows; r++) {
        memcpy(out + size_t(r) * aLayout.mYStride, tile + r * kTileWidth,
               kTileWidth);
      }
    }
  }

  // Chroma: each row of each tile is 32 pairs, pulled apart into the two
  // planes as it is read.
  const uint8_t* chroma = aSrc + aLayout.mChromaOffset;
  uint8_t* first = aDst + (aSwapChroma ? aLayout.mCrOffset : aLayout.mCbOffset);
  uint8_t* second =
    aDst + (aSwapChroma ? aLayout.mCbOffset : aLayout.mCrOffset);
  for (uint32_t ty = 0; ty < aLayout.mChromaTilesHigh; ty++) {
    const uint32_t firstRow = ty * kTileHeight;
    if (firstRow >= aLayout.mChromaHeight) {
      break;
    }
    const uint32_t rows = aLayout.mChromaHeight - firstRow < kTileHeight
                            ? aLayout.mChromaHeight - firstRow : kTileHeight;
    for (uint32_t tx = 0; tx < wide; tx++) {
      const uint8_t* tile =
        chroma + size_t(TileIndex(tx, ty, wide, aLayout.mChromaTilesHigh)) *
                   kTileBytes;
      const size_t at =
        size_t(firstRow) * aLayout.mCbCrStride + tx * (kTileWidth / 2);
      if (aScalarOnly) {
        for (uint32_t r = 0; r < rows; r++) {
          SplitPairsScalar(tile + r * kTileWidth,
                           first + at + size_t(r) * aLayout.mCbCrStride,
                           second + at + size_t(r) * aLayout.mCbCrStride);
        }
      } else {
        for (uint32_t r = 0; r < rows; r++) {
          SplitPairsBest(tile + r * kTileWidth,
                         first + at + size_t(r) * aLayout.mCbCrStride,
                         second + at + size_t(r) * aLayout.mCbCrStride);
        }
      }
    }
  }
}

// The values of the self test's picture. Each depends on the place in a way
// that differs from tile to tile, so a tile put in a wrong place shows.
static inline uint8_t
TestLuma(uint32_t aX, uint32_t aY)
{
  return uint8_t(aX * 131 + aY * 71 + (aX / kTileWidth) * 17 +
                 (aY / kTileHeight) * 29);
}

static inline uint8_t
TestChroma(uint32_t aX, uint32_t aY)
{
  return uint8_t(aX * 37 + aY * 101 + (aX / kTileWidth) * 53 +
                 (aY / kTileHeight) * 11 + 7);
}

// One plane of the un-tiled picture against what it must hold. aStep 1 and
// aFirst 0 for luma. For chroma aStep 2, aFirst 0 for the plane of the pairs'
// first bytes and 1 for the other.
static bool
TestPlane(const uint8_t* aPlane, uint32_t aStride, uint32_t aWidth,
          uint32_t aRows, bool aLuma, uint32_t aStep, uint32_t aFirst,
          uint32_t* aRow, uint32_t* aColumn)
{
  for (uint32_t y = 0; y < aRows; y++) {
    for (uint32_t x = 0; x < aWidth; x++) {
      const uint8_t want = aLuma ? TestLuma(x, y)
                                 : TestChroma(x * aStep + aFirst, y);
      if (aPlane[size_t(y) * aStride + x] != want) {
        *aRow = y;
        *aColumn = x;
        return false;
      }
    }
  }
  return true;
}

bool
SelfTest(char* aResult, size_t aResultSize)
{
  static const uint32_t kSizes[4][2] = {
    { 256, 144 }, { 426, 240 }, { 854, 480 }, { 1280, 720 }
  };
  for (uint32_t s = 0; s < 4; s++) {
    const uint32_t width = kSizes[s][0];
    const uint32_t height = kSizes[s][1];
    TileLayout layout;
    TiledNv12Layout(width, height, &layout);
    uint8_t* tiles = static_cast<uint8_t*>(malloc(layout.mBytesNeeded));
    uint8_t* planes = static_cast<uint8_t*>(malloc(layout.mPlanarBytes));
    if (!tiles || !planes) {
      free(tiles);
      free(planes);
      snprintf(aResult, aResultSize, "FAILED at %ux%u: no memory", width,
               height);
      return false;
    }
    // The picture put into tiles: each tile of each plane written at the
    // place TileIndex gives it.
    memset(tiles, 0xEE, layout.mBytesNeeded);
    for (uint32_t ty = 0; ty < layout.mLumaTilesHigh; ty++) {
      for (uint32_t tx = 0; tx < layout.mTilesWide; tx++) {
        uint8_t* tile =
          tiles + size_t(TileIndex(tx, ty, layout.mTilesWide,
                                   layout.mLumaTilesHigh)) * kTileBytes;
        for (uint32_t r = 0; r < kTileHeight; r++) {
          for (uint32_t c = 0; c < kTileWidth; c++) {
            tile[r * kTileWidth + c] =
              TestLuma(tx * kTileWidth + c, ty * kTileHeight + r);
          }
        }
      }
    }
    for (uint32_t ty = 0; ty < layout.mChromaTilesHigh; ty++) {
      for (uint32_t tx = 0; tx < layout.mTilesWide; tx++) {
        uint8_t* tile =
          tiles + layout.mChromaOffset +
          size_t(TileIndex(tx, ty, layout.mTilesWide,
                           layout.mChromaTilesHigh)) * kTileBytes;
        for (uint32_t r = 0; r < kTileHeight; r++) {
          for (uint32_t c = 0; c < kTileWidth; c++) {
            tile[r * kTileWidth + c] =
              TestChroma(tx * kTileWidth + c, ty * kTileHeight + r);
          }
        }
      }
    }
    // Taken out again, four ways: the build's best path and the plain loop,
    // each with the pairs as Cb Cr and as Cr Cb.
    const uint32_t chromaWidth = (width + 1) / 2;
    for (uint32_t way = 0; way < 4; way++) {
      const bool scalar = (way & 1) != 0;
      const bool swap = (way & 2) != 0;
      memset(planes, 0x5A, layout.mPlanarBytes);
      DetileToPlanes(tiles, layout, swap, planes, scalar);
      const char* plane = nullptr;
      uint32_t row = 0;
      uint32_t column = 0;
      if (!TestPlane(planes, layout.mYStride, width, height, true, 1, 0, &row,
                     &column)) {
        plane = "Y";
      } else if (!TestPlane(planes + layout.mCbOffset, layout.mCbCrStride,
                            chromaWidth, layout.mChromaHeight, false, 2,
                            swap ? 1 : 0, &row, &column)) {
        plane = "Cb";
      } else if (!TestPlane(planes + layout.mCrOffset, layout.mCbCrStride,
                            chromaWidth, layout.mChromaHeight, false, 2,
                            swap ? 0 : 1, &row, &column)) {
        plane = "Cr";
      }
      if (plane) {
        snprintf(aResult, aResultSize,
                 "FAILED at %ux%u: the %s plane differs at row %u column %u, "
                 "%s path, chroma %s", width, height, plane, row, column,
                 scalar ? "plain loop" : (NeonCompiled() ? "NEON" : "plain "
                 "loop (no NEON in this build)"),
                 swap ? "swapped" : "as it is");
        free(tiles);
        free(planes);
        return false;
      }
    }
    free(tiles);
    free(planes);
  }
  snprintf(aResult, aResultSize,
           "ok (256x144, 426x240, 854x480, 1280x720; %s)",
           NeonCompiled() ? "NEON path and plain loop agree"
                          : "plain loop only, no NEON in this build");
  return true;
}

} // namespace jihadomx
} // namespace mozilla
