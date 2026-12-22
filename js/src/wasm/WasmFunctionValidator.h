/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 4 -*-
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef wasm_function_validator_h
#define wasm_function_validator_h

#include "jsprf.h"

#include "wasm/WasmBinaryFormat.h"
#include "wasm/WasmBinaryIterator.h"

namespace js {
namespace wasm {

// Checks a function body by the algorithm of the WebAssembly 1.0 standard's
// appendix, also in code that can't be reached: there an operand that isn't on
// the stack has an unknown type, and one that is there is checked.
//
// The compilers read the body again with OpIter, whose rules for reachable code
// are the same and which checks nothing in unreachable code. So each body taken
// here is one OpIter can read.
class FunctionValidator
{
    // The type of an operand taken from below the start of unreachable code.
    static const ExprType Unknown = ExprType::Limit;

    struct Control
    {
        LabelKind kind;
        ExprType type;
        bool unreachable;
        size_t stackStart;

        Control(LabelKind kind, ExprType type, size_t stackStart)
          : kind(kind), type(type), unreachable(false), stackStart(stackStart)
        {}

        // What a branch to this label takes with it.
        ExprType branchType() const {
            return kind == LabelKind::Loop ? ExprType::Void : type;
        }
    };

    Decoder& d_;
    Vector<ExprType, 32, SystemAllocPolicy> stack_;
    Vector<Control, 8, SystemAllocPolicy> controls_;

    [[nodiscard]] bool typeMismatch(ExprType actual, ExprType expected) {
        UniqueChars error(JS_smprintf("type mismatch: expression has type %s but expected %s",
                                      ToCString(actual), ToCString(expected)));
        return error && fail(error.get());
    }

    [[nodiscard]] bool push(ExprType type) { return stack_.append(type); }
    [[nodiscard]] bool push(ValType type) { return push(ToExprType(type)); }

    [[nodiscard]] bool popAny(ExprType* type) {
        const Control& control = controls_.back();
        if (stack_.length() == control.stackStart) {
            if (control.unreachable) {
                *type = Unknown;
                return true;
            }
            return fail(stack_.empty() ? "popping value from empty stack"
                                       : "popping value from outside block");
        }
        *type = stack_.popCopy();
        return true;
    }

    [[nodiscard]] bool pop(ExprType expected) {
        ExprType actual;
        if (!popAny(&actual))
            return false;
        return actual == expected || actual == Unknown || typeMismatch(actual, expected);
    }
    [[nodiscard]] bool pop(ValType expected) { return pop(ToExprType(expected)); }

    void enterUnreachableCode() {
        stack_.shrinkTo(controls_.back().stackStart);
        controls_.back().unreachable = true;
    }

    [[nodiscard]] bool branchTypeAt(uint32_t depth, ExprType* type) {
        if (depth >= controls_.length())
            return fail("branch depth exceeds current nesting level");
        *type = controls_[controls_.length() - 1 - depth].branchType();
        return true;
    }

    [[nodiscard]] bool readBlockType(ExprType* type) {
        uint8_t unchecked;
        if (!d_.readBlockType(&unchecked))
            return fail("unable to read block signature");
        switch (unchecked) {
          case uint8_t(ExprType::Void):
          case uint8_t(ExprType::I32):
          case uint8_t(ExprType::I64):
          case uint8_t(ExprType::F32):
          case uint8_t(ExprType::F64):
            *type = ExprType(unchecked);
            return true;
          default:
            d_.lacks(unchecked < 0x40 || Decoder::laterType(unchecked));   // Jihad (T-755); below 0x40: a signature by its index
            return fail("invalid inline block type");
        }
    }

    [[nodiscard]] bool pushControl(LabelKind kind) {
        ExprType type;
        if (!readBlockType(&type))
            return false;
        if (kind == LabelKind::Then && !pop(ValType::I32))
            return false;
        return controls_.emplaceBack(kind, type, stack_.length());
    }

    // The innermost block's operands are its result and nothing else; they are
    // popped.
    [[nodiscard]] bool finishBlock() {
        const Control& control = controls_.back();
        size_t numValues = stack_.length() - control.stackStart;
        if (numValues > (IsVoid(control.type) ? 0u : 1u))
            return fail("unused values not explicitly dropped by end of block");
        if (IsVoid(control.type))
            return true;
        if (!numValues && !control.unreachable)
            return typeMismatch(ExprType::Void, control.type);
        return pop(control.type);
    }

    [[nodiscard]] bool readReservedByte() {
        uint8_t flags;
        if (!d_.readFixedU8(&flags))
            return fail("unable to read the reserved byte");
        return flags == uint8_t(MemoryTableFlags::Default) || fail("unexpected flags");
    }

    [[nodiscard]] bool readLinearMemoryAddress(uint32_t byteSize) {
        uint32_t alignLog2;   // a LEB128, which may be padded
        if (!d_.readVarU32(&alignLog2))
            return fail("unable to read load alignment");
        uint32_t offset;
        if (!d_.readVarU32(&offset))
            return fail("unable to read load offset");
        if (alignLog2 >= 32 || (uint32_t(1) << alignLog2) > byteSize)
            return fail("greater than natural alignment");
        return pop(ValType::I32);
    }

    [[nodiscard]] bool readLocalType(const ValTypeVector& locals, const char* outOfRange,
                                     ValType* type) {
        uint32_t id;
        if (!d_.readVarU32(&id))
            return fail("unable to read local index");
        if (id >= locals.length())
            return fail(outOfRange);
        *type = locals[id];
        return true;
    }

  public:
    explicit FunctionValidator(Decoder& d) : d_(d) {}

    [[nodiscard]] bool fail(const char* msg) { return d_.fail("%s", msg); }

    [[nodiscard]] bool unrecognizedOpcode(uint32_t expr) {
        UniqueChars error(JS_smprintf("unrecognized opcode: %x", expr));
        d_.lacks(Decoder::laterOpcode(expr));   // Jihad (T-755)
        return error && fail(error.get());
    }

    // True once the final end of the function body has been read.
    bool controlStackEmpty() const { return controls_.empty(); }

    [[nodiscard]] bool readFunctionStart(ExprType ret) {
        MOZ_ASSERT(stack_.empty() && controls_.empty());
        return controls_.emplaceBack(LabelKind::Block, ret, 0);
    }

    [[nodiscard]] bool readOp(uint16_t* op) {
        return d_.readOp(op) || fail("unable to read opcode");
    }

    [[nodiscard]] bool readBlock() { return pushControl(LabelKind::Block); }
    [[nodiscard]] bool readLoop() { return pushControl(LabelKind::Loop); }
    [[nodiscard]] bool readIf() { return pushControl(LabelKind::Then); }

    [[nodiscard]] bool readElse() {
        if (!finishBlock())
            return false;
        Control& control = controls_.back();
        if (control.kind != LabelKind::Then)
            return fail("else can only be used within an if");
        control.kind = LabelKind::Else;
        control.unreachable = false;
        return true;
    }

    [[nodiscard]] bool readEnd() {
        if (!finishBlock())
            return false;
        Control control = controls_.popCopy();
        if (IsVoid(control.type))
            return true;
        if (control.kind == LabelKind::Then)
            return fail("if without else with a result value");
        return push(control.type);
    }

    [[nodiscard]] bool readBr() {
        uint32_t depth;
        if (!d_.readVarU32(&depth))
            return fail("unable to read br depth");
        ExprType type;
        if (!branchTypeAt(depth, &type))
            return false;
        if (!IsVoid(type) && !pop(type))
            return false;
        enterUnreachableCode();
        return true;
    }

    [[nodiscard]] bool readBrIf() {
        uint32_t depth;
        if (!d_.readVarU32(&depth))
            return fail("unable to read br_if depth");
        if (!pop(ValType::I32))
            return false;
        ExprType type;
        if (!branchTypeAt(depth, &type))
            return false;
        return IsVoid(type) || (pop(type) && push(type));
    }

    [[nodiscard]] bool readBrTable() {
        uint32_t tableLength;
        if (!d_.readVarU32(&tableLength))
            return fail("unable to read br_table table length");
        if (!pop(ValType::I32))
            return false;

        // The table's labels, then the default label: all of one type.
        ExprType type = ExprType::Void;
        for (uint64_t i = 0; i <= tableLength; i++) {
            uint32_t depth;
            if (!d_.readVarU32(&depth))
                return fail("unable to read br_table depth");
            ExprType labelType;
            if (!branchTypeAt(depth, &labelType))
                return false;
            if (i == 0) {
                type = labelType;
                if (!IsVoid(type) && !pop(type))
                    return false;
            } else if (labelType != type) {
                return typeMismatch(type, labelType);
            }
        }

        enterUnreachableCode();
        return true;
    }

    [[nodiscard]] bool readReturn() {
        ExprType type = controls_[0].type;
        if (!IsVoid(type) && !pop(type))
            return false;
        enterUnreachableCode();
        return true;
    }

    [[nodiscard]] bool readUnreachable() {
        enterUnreachableCode();
        return true;
    }

    [[nodiscard]] bool readNop() { return true; }

    [[nodiscard]] bool readDrop() {
        ExprType type;
        return popAny(&type);
    }

    [[nodiscard]] bool readSelect() {
        ExprType falseType, trueType;
        if (!pop(ValType::I32) || !popAny(&falseType) || !popAny(&trueType))
            return false;
        if (trueType == Unknown)
            return push(falseType);
        if (falseType != Unknown && falseType != trueType)
            return fail("select operand types must match");
        return push(trueType);
    }

    [[nodiscard]] bool readConversion(ValType operandType, ValType resultType) {
        return pop(operandType) && push(resultType);
    }
    [[nodiscard]] bool readUnary(ValType type) {
        return readConversion(type, type);
    }
    [[nodiscard]] bool readBinary(ValType type) {
        return pop(type) && pop(type) && push(type);
    }
    [[nodiscard]] bool readComparison(ValType operandType) {
        return pop(operandType) && pop(operandType) && push(ValType::I32);
    }

    [[nodiscard]] bool readLoad(ValType resultType, uint32_t byteSize) {
        return readLinearMemoryAddress(byteSize) && push(resultType);
    }
    [[nodiscard]] bool readStore(ValType valueType, uint32_t byteSize) {
        return pop(valueType) && readLinearMemoryAddress(byteSize);
    }
    [[nodiscard]] bool readCurrentMemory() {
        return readReservedByte() && push(ValType::I32);
    }
    [[nodiscard]] bool readGrowMemory() {
        return readReservedByte() && pop(ValType::I32) && push(ValType::I32);
    }

    [[nodiscard]] bool readGetLocal(const ValTypeVector& locals) {
        ValType type;
        return readLocalType(locals, "get_local index out of range", &type) && push(type);
    }
    [[nodiscard]] bool readSetLocal(const ValTypeVector& locals) {
        ValType type;
        return readLocalType(locals, "set_local index out of range", &type) && pop(type);
    }
    [[nodiscard]] bool readTeeLocal(const ValTypeVector& locals) {
        ValType type;
        return readLocalType(locals, "set_local index out of range", &type) &&
               pop(type) && push(type);
    }

    [[nodiscard]] bool readGetGlobal(const GlobalDescVector& globals) {
        uint32_t id;
        if (!d_.readVarU32(&id))
            return fail("unable to read global index");
        if (id >= globals.length())
            return fail("get_global index out of range");
        return push(globals[id].type());
    }
    [[nodiscard]] bool readSetGlobal(const GlobalDescVector& globals) {
        uint32_t id;
        if (!d_.readVarU32(&id))
            return fail("unable to read global index");
        if (id >= globals.length())
            return fail("set_global index out of range");
        if (!globals[id].isMutable())
            return fail("can't write an immutable global");
        return pop(globals[id].type());
    }

    [[nodiscard]] bool readI32Const() {
        int32_t unused;
        return (d_.readVarS32(&unused) || fail("unable to read i32.const")) && push(ValType::I32);
    }
    [[nodiscard]] bool readI64Const() {
        int64_t unused;
        return (d_.readVarS64(&unused) || fail("unable to read i64.const")) && push(ValType::I64);
    }
    [[nodiscard]] bool readF32Const() {
        RawF32 unused;
        return (d_.readFixedF32(&unused) || fail("unable to read f32.const")) && push(ValType::F32);
    }
    [[nodiscard]] bool readF64Const() {
        RawF64 unused;
        return (d_.readFixedF64(&unused) || fail("unable to read f64.const")) && push(ValType::F64);
    }

    [[nodiscard]] bool readCall(uint32_t* funcIndex) {
        return d_.readVarU32(funcIndex) || fail("unable to read call function index");
    }
    [[nodiscard]] bool readCallIndirect(uint32_t* sigIndex) {
        if (!d_.readVarU32(sigIndex))
            return fail("unable to read call_indirect signature index");
        return readReservedByte() && pop(ValType::I32);
    }
    [[nodiscard]] bool readCallSig(const Sig& sig) {
        for (size_t i = sig.args().length(); i > 0; i--) {
            if (!pop(sig.args()[i - 1]))
                return false;
        }
        return IsVoid(sig.ret()) || push(sig.ret());
    }
};

} // namespace wasm
} // namespace js

#endif // wasm_function_validator_h
