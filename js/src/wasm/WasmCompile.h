/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 4 -*-
 *
 * Copyright 2015 Mozilla Foundation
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

#ifndef wasm_compile_h
#define wasm_compile_h

#include "mozilla/Atomics.h"
#include "mozilla/TimeStamp.h"

#include "jsfriendapi.h"

#include "wasm/WasmModule.h"

namespace js {
namespace wasm {

// Describes the JS scripted caller of a request to compile a wasm module.

struct ScriptedCaller
{
    UniqueChars filename;
    unsigned line;
    unsigned column;
};

// Describes all the parameters that control wasm compilation.

struct CompileArgs
{
    Assumptions assumptions;
    ScriptedCaller scriptedCaller;
    bool alwaysBaseline;
    uint64_t jihadOwner = 0;    // Jihad (T-761): whose compilation this is (JihadProgress, below)
    bool jihadWaits = false;    // the script that began it waits for it

    CompileArgs(Assumptions&& assumptions, ScriptedCaller&& scriptedCaller)
      : assumptions(Move(assumptions)),
        scriptedCaller(Move(scriptedCaller)),
        alwaysBaseline(false)
    {}

    // If CompileArgs is constructed without arguments, initFromContext() must
    // be called to complete initialization.
    CompileArgs() = default;
    bool initFromContext(ExclusiveContext* cx, ScriptedCaller&& scriptedCaller);
};

// Jihad (T-761): whom a compilation this context begins is for, by the embedder's callback.

uint64_t
JihadCompileOwner(JSContext* cx);

// Jihad (T-761): one compilation that runs, on the list GetJihadWasmProgress reads while the object lives.

class MOZ_STACK_CLASS JihadProgress
{
    const uint64_t owner_;
    const bool waits_;
    const mozilla::TimeStamp start_;
    mozilla::TimeStamp said_;
    mozilla::Atomic<uint32_t, mozilla::Relaxed> done_;
    mozilla::Atomic<uint32_t, mozilla::Relaxed> total_;
    JihadProgress* next_;

    friend size_t js::GetJihadWasmProgress(js::JihadWasmProgress*, size_t);

    JihadProgress(const JihadProgress&) = delete;
    void operator=(const JihadProgress&) = delete;

  public:
    explicit JihadProgress(const CompileArgs& args);
    ~JihadProgress();

    bool waits() const { return waits_; }
    void setTotal(uint32_t bytes) { total_ = bytes; }
    void add(uint32_t bytes) { done_ += bytes; say(); }
    void say();     // the waiting thread's embedder is told, four times a second at most
};

// Compile the given WebAssembly bytecode with the given arguments into a
// wasm::Module. On success, the Module is returned. On failure, the returned
// SharedModule pointer is null and either:
//  - *error points to a string description of the error
//  - *error is null and the caller should report out-of-memory.

SharedModule
Compile(const ShareableBytes& bytecode, const CompileArgs& args, UniqueChars* error, bool* lacks = nullptr);   // lacks (Jihad, T-755): refused for a later WebAssembly feature

}  // namespace wasm
}  // namespace js

#endif // namespace wasm_compile_h
