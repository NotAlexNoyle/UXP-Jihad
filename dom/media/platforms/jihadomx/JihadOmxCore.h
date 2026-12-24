/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#if !defined(JihadOmxCore_h_)
#define JihadOmxCore_h_

// Jihad (T-695): what the hardware H.264 decoder module shares across the
// process. The device's OpenMAX IL core, loaded once and kept. The token that
// lets one video at a time hold the hardware decoder. The time until which the
// module declines new videos after a failure. The videos the hardware failed
// on. The log line and the clock.

#include <stdint.h>

#include "mozilla/Attributes.h"

#include "OMX_Core.h"

namespace mozilla {
namespace jihadomx {

// Milliseconds on the monotonic clock.
int64_t NowMs();

// One line on stderr, "[jihad-omx] " before it and a newline after it.
void Log(const char* aFormat, ...) MOZ_FORMAT_PRINTF(1, 2);

// True when the environment has JIHAD_OMX_TRACE: one line per input buffer
// and per picture is then logged. Read once.
bool TraceOn();

// The two calls of the core the module needs after OMX_Init.
struct Core
{
  OMX_ERRORTYPE (*mGetHandle)(OMX_HANDLETYPE*, OMX_STRING, OMX_PTR,
                              OMX_CALLBACKTYPE*);
  OMX_ERRORTYPE (*mFreeHandle)(OMX_HANDLETYPE);
};

// The device's core (/usr/lib/libOmxCore.so), loaded and initialised at the
// first call and kept for the life of the process. Null when it is not there
// or OMX_Init failed. A failure is tried again at the next call. Any thread.
const Core* LoadCore();

// The video core kept ready for aMs after the last component is freed (T-696),
// by its device node held open. Each open from cold costs 180 to 450 ms in
// OMX_GetHandle; while anyone holds the node it costs 2 ms
// (docs/rounds/t695-2026-12-19/k5.txt). Called before OMX_FreeHandle, on the
// decoder's worker. Nothing is kept when DropReady was called since the
// component's open (aGeneration: ReadyGeneration as that open began).
// DropReady, from any thread, waits for nothing: after a failure (DeclineFor)
// and when the display goes off (DisplayOn), and then nothing is kept until
// it is on again. aMs 0 drops what is kept.
uint32_t ReadyGeneration();
void KeepReady(uint32_t aMs, uint32_t aGeneration);
void DropReady();
void DisplayOn(bool aOn);

// The single holder. TakeToken returns false when a decoder of this process
// has it. A decoder has it only while its component is open (or is being
// opened or closed). Any thread.
bool TakeToken();
void ReleaseToken();
bool TokenHeld();

// The module takes no video for aMs milliseconds from now (a longer time
// already set is kept). Any thread.
void DeclineFor(int64_t aMs, const char* aWhy);
bool Declining();

// The decline after an open that failed or was not answered: 2 s after the
// first, 10 s after the second in a row, 60 s from the third on, so that a
// decoder that is dead or hangs does not cost every new video its wait. An
// open that succeeds starts the count again. Any thread.
void DeclineAfterOpenFailure();
void NoteOpenSuccess();

// The videos the hardware failed on after it had been given them, known by
// their image container's address. The address is only compared, never used
// as a pointer. A video in this list is software's for the rest of the
// process's life (the newest 32 are kept). Null is never in the list.
void RememberFailedContainer(const void* aContainer);
bool IsFailedContainer(const void* aContainer);

} // namespace jihadomx
} // namespace mozilla

#endif // JihadOmxCore_h_
