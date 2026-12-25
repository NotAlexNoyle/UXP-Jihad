/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 4 -*-
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

// Jihad (T-673): BigInt sums cut to 64 bits, worked out in pairs of 32-bit words.
#ifndef jit_JihadBigInt_h
#define jit_JihadBigInt_h

#include "mozilla/Attributes.h"

namespace js {
namespace jit {

class MIRGenerator;
class MIRGraph;

// Whether this processor's code generator has what the pairs need.
#if defined(JS_CODEGEN_ARM) || defined(JS_CODEGEN_X64)
static const bool JihadBigIntPairs = true;
#else
static const bool JihadBigIntPairs = false;
#endif

[[nodiscard]] bool FoldBigIntWords(MIRGenerator* mir, MIRGraph& graph, bool* changed);

} // namespace jit
} // namespace js

#endif /* jit_JihadBigInt_h */
