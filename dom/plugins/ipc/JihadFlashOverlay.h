/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/*
 * Jihad Browser (T-748): the OVERLAY blend loop of the stock Flash Player 10.3.185.65, exact, in NEON.
 * The player blends rows of pixels of four 16-bit fields (three colours, then the alpha) in 0x36e600(src, dst, count, mode,
 * srcIsConstant, ...); five of its modes have NEON loops, OVERLAY (13) has a scalar one of about 55 instructions a pixel at
 * 0x36fc70, a tenth of learn-to-fly-3's main thread (Jihad docs/rounds/t706-2026-12-19/fable-hotspots.md, C1). Read from it, in
 * 32-bit arithmetic, s and d a colour, sA and dA the alphas, div(t) = (t + 1 + (t >> 8)) >> 8:
 *   d > dA >> 1:  d = s + d - div(d * (2 * s - sA) + dA * (sA - s) + 255)
 *   else:         d = div(s * (2 * d - dA + 255) + d * (255 - sA))
 *   dA != 255:    dA = sA + div(dA * (sA ^ 255))
 * The scalar form below is that for any 16-bit fields; the NEON one takes eight pixels whose fields are all 255 or less.
 * Included by JihadFlashTweaks.cpp and by tools/host/flash-overlay/test.cpp, which runs the player's own loop beside it.
 */

#ifndef JihadFlashOverlay_h
#define JihadFlashOverlay_h

#include <stdint.h>
#include <stdio.h>
#include <arm_neon.h>

namespace jihad_overlay {

static inline int32_t
Div(int32_t t)
{
    return (t + 1 + (t >> 8)) >> 8;
}

static inline void
Pixel(const uint16_t* s, uint16_t* d)
{
    const int32_t sA = s[3], dA = d[3];
    for (int c = 2; c >= 0; c--) {
        const int32_t S = s[c], D = d[c];
        d[c] = D > (dA >> 1) ? S + D - Div(int32_t(uint32_t(D) * uint32_t(2 * S - sA) + uint32_t(dA) * uint32_t(sA - S) + 255))
                             : Div(int32_t(uint32_t(S) * uint32_t(2 * D - dA + 255) + uint32_t(D) * uint32_t(255 - sA)));
    }
    if (dA != 255) {
        d[3] = sA + Div(int32_t(uint32_t(dA) * uint32_t(sA ^ 255)));
    }
}

static inline int16x4_t
DivQ(int32x4_t t)
{
    return vshrn_n_s32(vaddq_s32(vsraq_n_s32(t, t, 8), vdupq_n_s32(1)), 8);
}

// one colour of eight pixels
static inline uint16x8_t
Channel(int16x8_t s, int16x8_t sA, int16x8_t d, int16x8_t dA, int16x8_t sAlessS, int16x8_t notSA, uint16x8_t half)
{
    const int16x8_t a = vsubq_s16(vshlq_n_s16(s, 1), sA);                                     // 2 * s - sA
    const int16x8_t b = vaddq_s16(vsubq_s16(vshlq_n_s16(d, 1), dA), vdupq_n_s16(255));        // 2 * d - dA + 255
    const int32x4_t bias = vdupq_n_s32(255);
    int32x4_t lo = vmlal_s16(vmlal_s16(bias, vget_low_s16(d), vget_low_s16(a)), vget_low_s16(dA), vget_low_s16(sAlessS));
    int32x4_t hi = vmlal_s16(vmlal_s16(bias, vget_high_s16(d), vget_high_s16(a)), vget_high_s16(dA), vget_high_s16(sAlessS));
    const int16x8_t bright = vsubq_s16(vaddq_s16(s, d), vcombine_s16(DivQ(lo), DivQ(hi)));
    lo = vmlal_s16(vmull_s16(vget_low_s16(s), vget_low_s16(b)), vget_low_s16(d), vget_low_s16(notSA));
    hi = vmlal_s16(vmull_s16(vget_high_s16(s), vget_high_s16(b)), vget_high_s16(d), vget_high_s16(notSA));
    const int16x8_t dark = vcombine_s16(DivQ(lo), DivQ(hi));
    return vbslq_u16(vcgtq_u16(vreinterpretq_u16_s16(d), half), vreinterpretq_u16_s16(bright), vreinterpretq_u16_s16(dark));
}

static void
Row(const uint16_t* s, uint16_t* d, int32_t count, int32_t srcIsConstant)
{
    // a row laid over another one's later pixels is the stock loop's order, pixel by pixel
    const uintptr_t sp = uintptr_t(s), dp = uintptr_t(d);
    const bool apart = sp == dp || sp + (srcIsConstant ? 8u : uint32_t(count) * 8u) <= dp || dp + uint32_t(count) * 8u <= sp;
    if (count >= 8 && apart && !(srcIsConstant && sp == dp)) {
        uint16x8x4_t S;
        if (srcIsConstant) {
            for (int c = 0; c < 4; c++) {
                S.val[c] = vdupq_n_u16(s[c]);
            }
        }
        for (; count >= 8; count -= 8, d += 32) {
            if (!srcIsConstant) {
                S = vld4q_u16(s);
                s += 32;
            }
            uint16x8x4_t D = vld4q_u16(d);
            const uint16x8_t any = vorrq_u16(vorrq_u16(vorrq_u16(S.val[0], S.val[1]), vorrq_u16(S.val[2], S.val[3])),
                                             vorrq_u16(vorrq_u16(D.val[0], D.val[1]), vorrq_u16(D.val[2], D.val[3])));
            if (vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(any, 8)), 0)) {   // a field past 255
                for (int i = 0; i < 8; i++) {
                    Pixel(srcIsConstant ? s : s - 32 + i * 4, d + i * 4);
                }
                continue;
            }
            const int16x8_t sA = vreinterpretq_s16_u16(S.val[3]), dA = vreinterpretq_s16_u16(D.val[3]);
            const int16x8_t notSA = vsubq_s16(vdupq_n_s16(255), sA);
            const uint16x8_t half = vshrq_n_u16(D.val[3], 1);
            // written out: with the arrays indexed by a variable the compiler keeps them in memory
            const int16x8_t s0 = vreinterpretq_s16_u16(S.val[0]), s1 = vreinterpretq_s16_u16(S.val[1]), s2 = vreinterpretq_s16_u16(S.val[2]);
            D.val[0] = Channel(s0, sA, vreinterpretq_s16_u16(D.val[0]), dA, vsubq_s16(sA, s0), notSA, half);
            D.val[1] = Channel(s1, sA, vreinterpretq_s16_u16(D.val[1]), dA, vsubq_s16(sA, s1), notSA, half);
            D.val[2] = Channel(s2, sA, vreinterpretq_s16_u16(D.val[2]), dA, vsubq_s16(sA, s2), notSA, half);
            // 255 stays 255 by the same sum: sA + div(255 * (255 - sA))
            const int16x8_t over = vcombine_s16(DivQ(vmull_s16(vget_low_s16(dA), vget_low_s16(notSA))),
                                                DivQ(vmull_s16(vget_high_s16(dA), vget_high_s16(notSA))));
            D.val[3] = vreinterpretq_u16_s16(vaddq_s16(sA, over));
            vst4q_u16(d, D);
        }
    }
    for (; count > 0; count--, d += 4) {
        Pixel(s, d);
        if (!srcIsConstant) {
            s += 4;
        }
    }
}

}  // namespace jihad_overlay

// Where the player's branch table leads once edited: at 0x36fc70's place, the count in r2, the source at sp+56, the destination at
// sp+52, the constant source's flag at sp+48. Ours is called and the way back is the player's own epilogue (0x36e954).
extern "C" {
__attribute__((visibility("hidden"), used)) uintptr_t JihadOverlayBack = 0;
__attribute__((visibility("hidden"), used)) void
JihadOverlayRow(const uint16_t* s, uint16_t* d, int32_t count, int32_t srcIsConstant)
{
    static bool sSaid[2] = {false, false};   // once each: a round reads that a movie came through here
    if (!sSaid[srcIsConstant != 0]) {
        sSaid[srcIsConstant != 0] = true;
        fprintf(stderr, "[jihad-npapi-child] flash overlay: a row of %d pixels, %s\n", int(count), srcIsConstant ? "one source" : "a source each");
    }
    jihad_overlay::Row(s, d, count, srcIsConstant);
}
__attribute__((visibility("hidden"))) void JihadOverlayStub();
}
asm(".pushsection .text.JihadOverlayStub,\"ax\",%progbits\n"
    ".arm\n .align 2\n .hidden JihadOverlayStub\n .globl JihadOverlayStub\n .type JihadOverlayStub, %function\n"
    "JihadOverlayStub:\n"
    "    ldr r0, [sp, #56]\n"
    "    ldr r1, [sp, #52]\n"
    "    ldr r3, [sp, #48]\n"
    "    bl JihadOverlayRow\n"
    "    ldr r12, 1f\n"
    "0:  ldr pc, [pc, r12]\n"
    "1:  .word JihadOverlayBack - (0b + 8)\n"
    ".size JihadOverlayStub, . - JihadOverlayStub\n"
    ".popsection\n");

#endif
