#pragma once

#include "wasm/module.h"
#include "wasm/reader.h"
#include "wasm/type_registry.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace bronze::wasm {

// Validates one function body at a time, by the core specification's
// algorithm, and writes its reachable instructions to a FunctionBody. Its
// stacks are kept from one body to the next.
class FunctionDecoder {
public:
    FunctionDecoder(const Module& source, FunctionBody& out, CompileError& error)
        : m_(source), out_(out), error_(error) {}

    // `function` is defined, not imported.
    bool decode(uint32_t function);

private:
    struct Frame {
        ControlKind kind = ControlKind::Block;
        bool hasElse = false;
        // The rest of the frame is after an unconditional transfer: its stack
        // is polymorphic.
        bool unreachable = false;
        // Reachable code branches to the end of the construct.
        bool endTargeted = false;
        uint32_t at = 0;  // the offset of the instruction that begins it
        // The operand stack below the frame's parameters.
        uint32_t height = 0;
        // Its entry in FunctionBody::controls, or kNoIndex for a construct
        // in dead code.
        uint32_t control = kNoIndex;
        // The last br_table that named the frame.
        uint32_t brTable = 0;
        // What inits_ held at its start.
        uint32_t firstInit = 0;
        // Of a `try` of the older kind: its place in tries_. The frames made
        // inside it that the program does not know of, and no label counts,
        // are hidden.
        uint32_t legacy = kNoIndex;
        bool hidden = false;
        std::span<const ValType> params;
        std::span<const ValType> results;

        std::span<const ValType> labelTypes() const {
            return kind == ControlKind::Loop ? params : results;
        }
    };

    struct BlockType {
        std::span<const ValType> params;
        std::span<const ValType> results;
    };

    // What the instructions of a `try` say after it begins.
    struct TryPlan {
        struct Clause {
            uint32_t tag = kNoIndex;  // kNoIndex for catch_all
            uint32_t at = 0;
        };
        std::vector<Clause> clauses;
        uint32_t delegate = kNoIndex;
        bool rethrown = false;  // whether a rethrow names it
    };
    struct OpenTry {
        uint32_t first = 0;  // its own frame
        uint32_t plan = 0;
        uint32_t next = 0;  // the clause the next catch is
        bool caughtAll = false;
        uint32_t exception = kNoIndex;  // the local that keeps what it caught
    };

    // function_decoder.cpp
    bool locals(std::span<const ValType> params);
    bool instruction();
    bool control(Op op);
    bool blockType(BlockType& out);
    bool enter(ControlKind kind, const BlockType& type);
    void pushFrame(ControlKind kind, const BlockType& type);
    bool tryTable();
    bool elseArm();
    bool end();
    bool fallthrough(const Frame& frame);
    void closeArm(const Frame& frame, uint32_t& at);
    bool label(uint32_t& frame);
    void noteBranch(uint32_t frame);
    bool brTable();
    bool callFunction(bool tail);
    bool callIndirect(bool tail);
    bool finishCall(uint32_t type, bool tail);
    // The rest of the frame is dead.
    void transfer();
    // Forgets which locals the frame's code has set.
    void forgetInits(const Frame& frame);
    // The index of a declared type of the kind.
    bool typeIndex(uint32_t& out, TypeKind kind);

    // function_legacy.cpp
    bool legacyTry();
    bool legacyCatch(bool all);
    bool legacyRethrow();
    bool legacyDelegate();
    // Reads the plans of the tries from this one on, in the order they begin.
    void planTries();
    // The arm before a catch, and the block that ends where the catch begins.
    bool leaveArm(const OpenTry& open);
    // Makes the current instruction one the program does not have.
    void become(Op op);
    void hideFrame(uint32_t legacy);

    // function_gc.cpp
    // Whether `op` is one of its instructions is for `special` to know.
    bool gc(Op op);
    bool callRef(bool tail);
    bool branchOnNull(bool branchIfNull);
    bool branchOnCast(bool branchIfFails);
    bool structOp(Op op);
    bool arrayOp(Op op);
    bool newArray(Op op);
    bool initArray(Op op);
    // Whether the segment cur_.index names gives the elements of array `type`.
    bool segmentMatches(const char* what, const FieldType& element, uint32_t type);
    bool castOp(Op op);
    // Checks the label's types but the last against the stack, takes the
    // branch and leaves those types, then `result`.
    bool branchKeeping(uint32_t frame, size_t kept, ValType result);
    // Pops a reference of any type.
    bool popRef(uint32_t position, uint32_t need, ValType& out);
    ValType declaredRef(uint32_t type, bool nullable) const {
        return refTo(m_.types[type].kind, m_.types[type].id, nullable);
    }

    // function_ops.cpp
    bool simple(const OpInfo& info);
    bool special(Op op);
    bool memoryImmediate(const OpInfo& info);
    bool laneImmediate(uint32_t lanes);
    bool checkMemory(uint32_t memory, uint32_t at);
    // Reads the index of a memory there is.
    bool memoryIndex(uint32_t& out);
    ValType addressType(uint32_t memory) const { return m_.memories[memory].limits.addressType(); }
    bool zeroByte(const char* what);
    bool dataIndex();
    bool select(bool typed);
    bool localOp(Op op);
    bool globalOp(Op op);
    bool tableOp(Op op);
    bool tableIndex(uint32_t& out);
    bool elementIndex();
    void bytes16();

    // The operand stack (function_ops.cpp).
    bool fail(std::string message) { return r_->fail(cur_.offset, std::move(message)); }
    bool push(ValType t);
    bool push(std::span<const ValType> types) { return push(types, cur_.offset); }
    // Values the instruction at `origin` gave.
    bool push(std::span<const ValType> types, uint32_t origin);
    // Fails for an operand of the current instruction that is not what it
    // `expected` ("type i32"), where the value came from.
    bool typeError(uint32_t position, const std::string& expected, ValType got, uint32_t origin);
    // The name of the instruction at `offset`.
    const char* nameAt(uint32_t offset) const;
    // Checks the top of the stack as an instruction's operands, and leaves it.
    bool checkArguments(std::span<const ValType> types);
    // Pops any type: the operand at `position` of the `need` that the
    // instruction takes.
    bool popAny(uint32_t position, uint32_t need, ValType& out);
    bool pop(ValType expected, uint32_t position, uint32_t need);
    // Checks that `types` are on top, `what` naming who wants them, and
    // leaves the stack as it is.
    bool checkTop(std::span<const ValType> types, const char* what);
    // Takes off the `count` operands that checkTop accepted.
    void dropTop(size_t count);
    // Puts the current instruction in the stream, if it is reachable.
    void emit();

    const Module& m_;
    FunctionBody& out_;
    CompileError& error_;
    std::optional<Reader> r_;
    std::span<const ValType> functionResults_;
    std::vector<ValType> stack_;
    // Where each value came from, by its place on the stack. Longer than the
    // stack: a value taken off is known until another is put there.
    std::vector<uint32_t> origins_;
    std::vector<Frame> frames_;
    std::vector<uint32_t> labels_;  // the frames that are not hidden
    std::vector<TryPlan> plans_;
    std::vector<OpenTry> tries_;
    size_t nextPlan_ = 0;
    // Per declared local, whether it may be read: a local that cannot be null has no
    // value before it is set. inits_ are those set so far, by frame.
    std::vector<bool> readable_;
    std::vector<uint32_t> inits_;
    // The instruction being decoded.
    Instr cur_;
    // Whether the current point is reachable from the function's entry. Dead
    // code need not have a polymorphic stack: past the end of a block nothing
    // branches to, whose last instruction transfers away, the types are known
    // again and the code is still dead.
    bool live_ = true;
    uint32_t brTables_ = 0;
};

}  // namespace bronze::wasm
