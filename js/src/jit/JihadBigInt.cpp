/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 4 -*-
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

// Jihad (T-673): a Java long in the code TeaVM makes is a BigInt cut to 64 bits
// after each operation: BigInt.asIntN(64, a * b). IonBuilder makes of asIntN(64, x)
// the two low words of x and a BigInt made of them. This pass finds where the
// words of x come from: when x is itself a sum, a shift or a BigInt made of
// words, its low 64 bits need its operands' low 64 bits only, and no BigInt.
// What is left without a use goes (or is made again in a bailout, see Sink.cpp).

#include "jit/JihadBigInt.h"

#include "jit/MIR.h"
#include "jit/MIRGenerator.h"
#include "jit/MIRGraph.h"
#include "js/HashTable.h"
#include "vm/BigIntType.h"

#include "jsopcodeinlines.h"

namespace js {
namespace jit {

namespace {

// What is known of a BigInt's value: that the 64 bits hold all of it, as a signed or as an unsigned number.
enum : uint8_t { FitsNot = 0, FitsSigned = 1, FitsUnsigned = 2 };

struct Pair
{
    MDefinition* lo;
    MDefinition* hi;
    uint8_t fits;
};

class WordFolder
{
    typedef HashMap<MDefinition*, Pair, DefaultHasher<MDefinition*>, SystemAllocPolicy> PairMap;

    TempAllocator& alloc_;
    PairMap pairs_;

    // Where the next instruction goes: after at_, or first in the block (after a loop's interrupt check, which its back edge looks for there).
    MBasicBlock* block_;
    MInstruction* at_;

    static const unsigned MaxDepth = 100;

  public:
    explicit WordFolder(TempAllocator& alloc)
      : alloc_(alloc), block_(nullptr), at_(nullptr)
    { }

    [[nodiscard]] bool init() { return pairs_.init(); }

    [[nodiscard]] bool pairOf(MDefinition* def, Pair* out, unsigned depth = 0);
    [[nodiscard]] bool compare(MBigIntCompare* ins, MDefinition** out);

  private:
    void placeAfter(MDefinition* def) {
        block_ = def->block();
        at_ = def->isPhi() ? nullptr : def->toInstruction();
    }
    MInstruction* emit(MInstruction* ins) {
        if (at_)
            block_->insertAfter(at_, ins);
        else
            block_->insertBefore(block_->safeInsertTop(), ins);
        at_ = ins;
        return ins;
    }

    static bool isConst(MDefinition* def, int32_t* value) {
        if (!def->isConstant() || def->type() != MIRType::Int32)
            return false;
        *value = def->toConstant()->toInt32();
        return true;
    }
    static bool isConstOf(MDefinition* def, int32_t value) {
        int32_t v;
        return isConst(def, &v) && v == value;
    }

    MDefinition* c(int32_t value) {
        return emit(MConstant::New(alloc_, Int32Value(value)));
    }
    MDefinition* bitAnd(MDefinition* a, MDefinition* b) {
        int32_t x, y;
        if (isConst(a, &x) && isConst(b, &y))
            return c(x & y);
        if (isConstOf(a, 0) || isConstOf(b, -1) || a == b)
            return a;
        if (isConstOf(b, 0) || isConstOf(a, -1))
            return b;
        return emit(MBitAnd::New(alloc_, a, b, MIRType::Int32));
    }
    MDefinition* bitOr(MDefinition* a, MDefinition* b) {
        int32_t x, y;
        if (isConst(a, &x) && isConst(b, &y))
            return c(x | y);
        if (isConstOf(b, 0) || isConstOf(a, -1) || a == b)
            return a;
        if (isConstOf(a, 0) || isConstOf(b, -1))
            return b;
        return emit(MBitOr::New(alloc_, a, b, MIRType::Int32));
    }
    MDefinition* bitXor(MDefinition* a, MDefinition* b) {
        int32_t x, y;
        if (isConst(a, &x) && isConst(b, &y))
            return c(x ^ y);
        if (isConstOf(b, 0))
            return a;
        if (isConstOf(a, 0))
            return b;
        if (a == b)
            return c(0);
        return emit(MBitXor::New(alloc_, a, b, MIRType::Int32));
    }
    MDefinition* add(MDefinition* a, MDefinition* b) {
        int32_t x, y;
        if (isConst(a, &x) && isConst(b, &y))
            return c(int32_t(uint32_t(x) + uint32_t(y)));
        if (isConstOf(b, 0))
            return a;
        if (isConstOf(a, 0))
            return b;
        MAdd* ins = MAdd::New(alloc_, a, b, MIRType::Int32);
        ins->setIsWord();
        return emit(ins);
    }
    MDefinition* sub(MDefinition* a, MDefinition* b) {
        int32_t x, y;
        if (isConst(a, &x) && isConst(b, &y))
            return c(int32_t(uint32_t(x) - uint32_t(y)));
        if (isConstOf(b, 0))
            return a;
        MSub* ins = MSub::New(alloc_, a, b, MIRType::Int32);
        ins->setIsWord();
        return emit(ins);
    }
    MDefinition* mul(MDefinition* a, MDefinition* b) {
        int32_t x, y;
        if (isConst(a, &x) && isConst(b, &y))
            return c(int32_t(uint32_t(x) * uint32_t(y)));
        if (isConstOf(a, 0) || isConstOf(b, 1))
            return a;
        if (isConstOf(b, 0) || isConstOf(a, 1))
            return b;
        return emit(MMul::New(alloc_, a, b, MIRType::Int32, MMul::Integer));
    }
    MDefinition* mulHigh(MDefinition* a, MDefinition* b) {
        int32_t x, y;
        if (isConst(a, &x) && isConst(b, &y))
            return c(int32_t((uint64_t(uint32_t(x)) * uint32_t(y)) >> 32));
        if (isConstOf(a, 0) || isConstOf(b, 0) || isConstOf(a, 1) || isConstOf(b, 1))
            return c(0);
        return emit(MUint32MulHigh::New(alloc_, a, b));
    }
    // The shifts take a count of 0 to 31.
    MDefinition* shl(MDefinition* a, MDefinition* n) {
        int32_t x, y;
        if (isConst(a, &x) && isConst(n, &y))
            return c(int32_t(uint32_t(x) << y));
        if (isConstOf(a, 0) || isConstOf(n, 0))
            return a;
        return emit(MLsh::New(alloc_, a, n, MIRType::Int32));
    }
    MDefinition* shr(MDefinition* a, MDefinition* n) {
        int32_t x, y;
        if (isConst(a, &x) && isConst(n, &y))
            return c(int32_t(uint32_t(x) >> y));
        if (isConstOf(a, 0) || isConstOf(n, 0))
            return a;
        MUrsh* ins = MUrsh::New(alloc_, a, n, MIRType::Int32);
        ins->setIsWord();
        return emit(ins);
    }
    MDefinition* sar(MDefinition* a, MDefinition* n) {
        int32_t x, y;
        if (isConst(a, &x) && isConst(n, &y))
            return c(x >> y);
        if (isConstOf(a, 0) || isConstOf(a, -1) || isConstOf(n, 0))
            return a;
        return emit(MRsh::New(alloc_, a, n, MIRType::Int32));
    }
    // 1 or 0
    MDefinition* less(MDefinition* a, MDefinition* b, bool isSigned) {
        int32_t x, y;
        if (isConst(a, &x) && isConst(b, &y))
            return c(isSigned ? x < y : uint32_t(x) < uint32_t(y));
        if (a == b || (!isSigned && isConstOf(b, 0)))
            return c(0);
        return emit(MCompare::New(alloc_, a, b, JSOP_LT, isSigned ? MCompare::Compare_Int32 : MCompare::Compare_UInt32));
    }
    MDefinition* equal(MDefinition* a, MDefinition* b) {
        int32_t x, y;
        if (isConst(a, &x) && isConst(b, &y))
            return c(x == y);
        if (a == b)
            return c(1);
        return emit(MCompare::New(alloc_, a, b, JSOP_EQ, MCompare::Compare_Int32));
    }
    // b where mask is -1, a where it is 0
    MDefinition* select(MDefinition* a, MDefinition* b, MDefinition* mask) {
        if (a == b || isConstOf(mask, 0))
            return a;
        if (isConstOf(mask, -1))
            return b;
        return bitXor(a, bitAnd(bitXor(a, b), mask));
    }
    // The low word of (high:low) >>> n, and the high word of (high:low) << n: n is 0 to 31, and nothing is shifted by 32.
    MDefinition* funnelRight(MDefinition* low, MDefinition* high, MDefinition* n) {
        if (isConstOf(n, 0))
            return low;
        int32_t count;
        if (isConst(n, &count))
            return bitOr(shr(low, n), shl(high, c(32 - count)));
        return bitOr(shr(low, n), shl(shl(high, c(1)), bitXor(n, c(31))));
    }
    MDefinition* funnelLeft(MDefinition* low, MDefinition* high, MDefinition* n) {
        if (isConstOf(n, 0))
            return high;
        int32_t count;
        if (isConst(n, &count))
            return bitOr(shl(high, n), shr(low, c(32 - count)));
        return bitOr(shl(high, n), shr(shr(low, c(1)), bitXor(n, c(31))));
    }

    MDefinition* word(MDefinition* def, uint32_t index) {
        return emit(MBigIntWord::New(alloc_, def, index));
    }
    void raw(MDefinition* def, Pair* out) {
        placeAfter(def);
        out->lo = word(def, 0);
        out->hi = word(def, 1);
        out->fits = FitsNot;
    }
    void shift(MBigIntBinary* ins, const Pair& a, bool aIsRaw, const Pair& n, Pair* out);
};

void
WordFolder::shift(MBigIntBinary* ins, const Pair& a, bool aIsRaw, const Pair& n, Pair* out)
{
    // The count is 0 to 63 (MBigIntBinary::isCountBelow64): `far` is -1 for 32 and more.
    MDefinition* count = bitAnd(n.lo, c(31));
    MDefinition* far = sub(c(0), shr(n.lo, c(5)));

    if (ins->jsop() == JSOP_LSH) {
        MDefinition* zero = c(0);
        MDefinition* low = select(a.lo, zero, far);
        MDefinition* high = select(a.hi, a.lo, far);
        out->lo = shl(low, count);
        out->hi = funnelLeft(low, high, count);
        out->fits = FitsNot;
        return;
    }

    // The words above the two: the sign's, none, or those of a BigInt of an unknown length.
    MDefinition* w2;
    MDefinition* w3;
    if (aIsRaw) {
        w2 = word(ins->lhs(), 2);
        w3 = word(ins->lhs(), 3);
    } else if (a.fits & FitsUnsigned) {
        w2 = w3 = c(0);
    } else {
        w2 = w3 = sar(a.hi, c(31));
    }
    MDefinition* k0 = select(a.lo, a.hi, far);
    MDefinition* k1 = select(a.hi, w2, far);
    MDefinition* k2 = select(w2, w3, far);
    out->lo = funnelRight(k0, k1, count);
    out->hi = funnelRight(k1, k2, count);
    out->fits = aIsRaw ? uint8_t(FitsNot) : a.fits;
}

static bool
IsKnown(MDefinition* def)
{
    return def->isBigIntFromWords() || def->isConstant() || (def->isBigIntBinary() && def->toBigIntBinary()->foldsToWords());
}

bool
WordFolder::pairOf(MDefinition* def, Pair* out, unsigned depth)
{
    MOZ_ASSERT(def->type() == MIRType::BigInt);

    if (PairMap::Ptr p = pairs_.lookup(def)) {
        *out = p->value();
        return true;
    }
    if (!alloc_.ensureBallast())
        return false;

    if (def->isConstant()) {
        JS::BigInt* bi = def->toConstant()->toBigInt();
        int64_t value;
        const uint64_t bits = JS::BigInt::toUint64(bi);
        out->fits = (JS::BigInt::isInt64(bi, &value) ? FitsSigned : FitsNot) |
                    (!bi->isNegative() && bi->digitLength() <= 64 / (sizeof(JS::BigInt::Digit) * 8) ? FitsUnsigned : FitsNot);
        placeAfter(def);
        out->lo = c(int32_t(uint32_t(bits)));
        out->hi = c(int32_t(uint32_t(bits >> 32)));
    } else if (def->isBigIntFromWords()) {
        MBigIntFromWords* ins = def->toBigIntFromWords();
        out->lo = ins->low();
        out->hi = ins->high();
        int32_t high;
        out->fits = ins->isSigned() ? FitsSigned : FitsUnsigned;
        if (isConst(out->hi, &high) && high >= 0)
            out->fits = FitsSigned | FitsUnsigned;
    } else if (depth < MaxDepth && def->isBigIntBinary() && def->toBigIntBinary()->foldsToWords()) {
        MBigIntBinary* ins = def->toBigIntBinary();
        Pair a, b;
        if (!pairOf(ins->lhs(), &a, depth + 1) || !pairOf(ins->rhs(), &b, depth + 1))
            return false;
        const bool aIsRaw = a.fits == FitsNot;
        placeAfter(def);
        switch (ins->jsop()) {
          case JSOP_ADD:
            out->lo = add(a.lo, b.lo);
            out->hi = add(add(a.hi, b.hi), less(out->lo, b.lo, false));
            out->fits = FitsNot;
            break;
          case JSOP_SUB:
            out->lo = sub(a.lo, b.lo);
            out->hi = sub(sub(a.hi, b.hi), less(a.lo, b.lo, false));
            out->fits = FitsNot;
            break;
          case JSOP_MUL:
            out->lo = mul(a.lo, b.lo);
            out->hi = add(mulHigh(a.lo, b.lo), add(mul(a.lo, b.hi), mul(a.hi, b.lo)));
            out->fits = FitsNot;
            break;
          case JSOP_BITAND:
            out->lo = bitAnd(a.lo, b.lo);
            out->hi = bitAnd(a.hi, b.hi);
            // What has no bits above the 64 clears the other's.
            out->fits = (a.fits & b.fits & FitsSigned) | ((a.fits | b.fits) & FitsUnsigned);
            break;
          case JSOP_BITOR:
            out->lo = bitOr(a.lo, b.lo);
            out->hi = bitOr(a.hi, b.hi);
            out->fits = a.fits & b.fits;
            break;
          case JSOP_BITXOR:
            out->lo = bitXor(a.lo, b.lo);
            out->hi = bitXor(a.hi, b.hi);
            out->fits = a.fits & b.fits;
            break;
          case JSOP_LSH:
          case JSOP_RSH:
            shift(ins, a, aIsRaw, b, out);
            break;
          default:
            MOZ_CRASH("not an operation on words");
        }
    } else {
        raw(def, out);
    }

    return pairs_.putNew(def, *out);
}

// The comparison in words, where both sides are known to be in the 64 bits: null where they are not.
bool
WordFolder::compare(MBigIntCompare* ins, MDefinition** out)
{
    *out = nullptr;
    if (!IsKnown(ins->lhs()) || !IsKnown(ins->rhs()))
        return true;

    Pair a, b;
    if (!pairOf(ins->lhs(), &a) || !pairOf(ins->rhs(), &b))
        return false;
    const uint8_t fits = a.fits & b.fits;
    if (!fits)
        return true;

    // Where the comparison stands: both operands are made by then.
    block_ = ins->block();
    at_ = ins;

    MDefinition* result;
    JSOp op;
    switch (ins->jsop()) {
      case JSOP_EQ:
      case JSOP_STRICTEQ:
      case JSOP_NE:
      case JSOP_STRICTNE:
        result = bitOr(bitXor(a.lo, b.lo), bitXor(a.hi, b.hi));
        op = ins->jsop() == JSOP_EQ || ins->jsop() == JSOP_STRICTEQ ? JSOP_EQ : JSOP_NE;
        break;
      case JSOP_GT:
      case JSOP_LE:
        mozilla::Swap(a, b);
        [[fallthrough]];
      default:
        result = bitOr(less(a.hi, b.hi, fits & FitsSigned), bitAnd(equal(a.hi, b.hi), less(a.lo, b.lo, false)));
        op = ins->jsop() == JSOP_LT || ins->jsop() == JSOP_GT ? JSOP_NE : JSOP_EQ;
        break;
    }

    // A comparison made for compiled wasm is an int32; this one is a boolean.
    MCompare* cmp = MCompare::New(alloc_, result, c(0), op);
    cmp->setCompareType(MCompare::Compare_Int32);
    cmp->markNoOperandEmulatesUndefined();
    *out = emit(cmp);
    return true;
}

} // namespace

bool
FoldBigIntWords(MIRGenerator* mir, MIRGraph& graph, bool* changed)
{
    *changed = false;
    if (!JihadBigIntPairs)
        return true;

    // Few functions have a BigInt.
    bool any = false;
    for (ReversePostorderIterator block = graph.rpoBegin(); !any && block != graph.rpoEnd(); block++) {
        for (MInstructionIterator iter = block->begin(); iter != block->end(); iter++) {
            if (iter->isBigIntWord() || iter->isBigIntCompare()) {
                any = true;
                break;
            }
        }
    }
    if (!any)
        return true;

    WordFolder folder(graph.alloc());
    if (!folder.init())
        return false;

    for (ReversePostorderIterator block = graph.rpoBegin(); block != graph.rpoEnd(); block++) {
        if (mir->shouldCancel("Fold BigInt words"))
            return false;

        for (MInstructionIterator iter = block->begin(); iter != block->end(); ) {
            MInstruction* ins = *iter;
            MDefinition* folded = nullptr;

            if (ins->isBigIntWord() && ins->toBigIntWord()->index() < 2) {
                // A BigInt that comes from memory, a call or a phi has its words read, once.
                Pair pair;
                if (!folder.pairOf(ins->toBigIntWord()->input(), &pair))
                    return false;
                folded = ins->toBigIntWord()->index() ? pair.hi : pair.lo;
            } else if (ins->isBigIntCompare()) {
                if (!folder.compare(ins->toBigIntCompare(), &folded))
                    return false;
            }

            iter++;
            if (folded && folded != ins) {
                ins->replaceAllUsesWith(folded);
                block->discard(ins);
                *changed = true;
            }
        }
    }

    return true;
}

} // namespace jit
} // namespace js
