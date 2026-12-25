#pragma once

#include "wasm/compile/compile.h"
#include "wasm/module.h"
#include "wasm/rt/abi.h"
#include "wasm/rt/helpers.h"
#include "wasm/type_registry.h"

#include <brass/mir/builder.hpp>
#include <brass/mir/module.hpp>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

// Lowering a validated function to brass IR.
//
// Operands and locals are SSA values. A local becomes a block parameter only
// where it can differ: at a loop's header if the loop writes it, and at the end
// of a construct if the edges that meet there bring different values.
//
// Memory is addressed from a base read once per function. A bounds check is
// made for each address value the first time it is used and again only for a
// higher end; what is known holds in all the code it dominates, because a
// memory never shrinks. A value of any vector type may stand for a v128 on the
// stack: `as` turns it to the type an operation wants, and `canonical` to the
// one values cross blocks and calls in.

namespace bronze::wasm {

using Ir = brass::Value;
using IrType = brass::Type;
using IrBlock = brass::BasicBlock;

// The brass alias classes of what compiled code reads and writes. Accesses of
// two different classes never overlap; the results area and tail-call buffer
// have none.
enum AliasClass : uint8_t {
    kAliasAny = 0,
    kAliasInstance = 1,  // fixed once the instance is made
    kAliasMemory = 2,
    kAliasMemorySize = 3,
    kAliasGlobals = 4,
    kAliasTables = 5,
    kAliasCells = 6,
};

IrType irType(ValType type);
// The parameters of a function's code: the instance, then the values, a v128
// as two i64.
std::vector<IrType> irParams(const Signature& signature);
// Its return type: the first result's, or void for none and for a v128.
IrType irReturn(const Signature& signature);
bool returnsInRegister(const Signature& signature);

// Declares the runtime's helpers in `ir` and sets what every module of
// WebAssembly code is compiled with.
void prepareIrModule(brass::Module& ir);

// The functions [first, last) of a module, lowered into one brass module.
class Batch {
public:
    Batch(const CompiledModule& compiled, uint32_t first, uint32_t last, brass::Module& ir,
          const void* const* codeTable, const void* const* tailCodeTable)
        : compiled(compiled), first(first), last(last), ir(ir), codeTable(codeTable),
          tailCodeTable(tailCodeTable), stubs_(compiled.module().types.size()) {}

    bool holds(uint32_t function) const { return function >= first && function < last; }
    // A function (code, instance, parameters...) that calls `code`: what a call
    // through a pointer is inside a try_table, since an `invoke` names a symbol.
    const std::string& indirectStub(uint32_t type);

    const CompiledModule& compiled;
    const uint32_t first;
    const uint32_t last;
    brass::Module& ir;
    // Where the finished module has each function's code and tail code.
    const void* const* const codeTable;
    const void* const* const tailCodeTable;

private:
    std::vector<std::string> stubs_;
};

// "f12": a function's code. "t12": the same for a caller that serves pending
// tail calls, for a function that makes them.
std::string codeSymbol(uint32_t function);
std::string tailCodeSymbol(uint32_t function);
// Whether the body makes a tail call to another function than itself.
bool makesTailCalls(const FunctionBody& body);

class FunctionLowering {
public:
    explicit FunctionLowering(Batch& batch)
        : batch_(batch), module_(batch.compiled.module()), layout_(batch.compiled.layout()) {}

    void lower(const FunctionBody& body);

private:
    // An edge to a construct's end, whose arguments wait for the end to say
    // which values are block parameters.
    struct Edge {
        brass::Instruction* branch = nullptr;
        enum class Side : uint8_t { Only, True, False } side = Side::Only;
        size_t values = 0;  // the first of its values in Frame::values
    };

    struct Frame {
        IrBlock* block = nullptr;      // a Loop's header; otherwise the end, once an edge goes there
        IrBlock* elseBlock = nullptr;  // an If's
        // The locals written in the construct: what an edge brings values of,
        // after the label's.
        std::vector<uint32_t> carried;
        bool carriedKnown = false;
        std::vector<Ir*> entryLocals;  // an If's: carried's values at the start
        std::vector<Ir*> entryParams;  // and its parameters
        std::vector<Edge> edges;
        std::vector<Ir*> values;
        size_t facts = 0;     // facts_'s size at the start
        Ir* bound = nullptr;  // bound_ at the start
        bool inLoop = false;  // whether the code in it may run again
        // A TryTable's, once something in it can throw. A call unwinds to the
        // pad, which hands the exception and the values of `carried` on to the
        // dispatch, the catch clauses.
        IrBlock* pad = nullptr;
        IrBlock* dispatch = nullptr;
    };

    // What is known of an address: where it is, and the end of the widest
    // access checked to be in bounds.
    struct Fact {
        Ir* address = nullptr;
        Ir* pointer = nullptr;
        uint64_t end = 0;
        bool inLoop = false;  // the check
    };

    // lower.cpp
    void lowerCode();
    void lowerInstr(const Instr& in);
    void scan();
    void prologue();
    void wrapper();
    void stackCheck();
    void finishTraps();

    // lower_control.cpp
    void lowerBlock(const Instr& in);
    void lowerLoop(const Instr& in);
    void lowerIf(const Instr& in);
    void lowerElse(const Instr& in);
    void lowerEnd(const Instr& in);
    void lowerBrIf(const Instr& in);
    void lowerBrTable(const Instr& in);
    void branchTo(uint32_t control);
    // Branches where the comparison `cond` is true and goes on where it is not.
    void branchIf(Ir* cond, uint32_t control);
    void emitReturn();
    Frame& enter(uint32_t control);
    // Fills in frames_[control].carried.
    Frame& withCarried(uint32_t control);
    void dropWrittenFirst(const Control& loop, std::vector<uint32_t>& carried);
    // The label's values from the top of the stack, then the carried locals.
    std::vector<Ir*> edgeValues(uint32_t control);
    void addEdge(uint32_t control, brass::Instruction* branch, Edge::Side side, const std::vector<Ir*>& values);
    IrBlock* endBlock(uint32_t control);
    void join(const Control& control, Frame& frame);
    IrBlock* padFor(uint32_t tryTable);
    IrBlock* dispatchFor(uint32_t tryTable);
    std::vector<Ir*> padArguments(uint32_t tryTable);
    void lowerPad(Frame& frame);
    void lowerDispatch(uint32_t tryTable);

    // lower_calls.cpp
    void lowerCall(const Instr& in);
    void lowerCallIndirect(const Instr& in);
    void lowerReturnCall(const Instr& in);
    void lowerReturnCallIndirect(const Instr& in);
    void lowerThrow(const Instr& in);
    void lowerThrowRef();
    void lowerTable(const Instr& in);
    void lowerGlobal(const Instr& in);
    // The arguments off the stack, after `instance`.
    std::vector<Ir*> popArguments(const Signature& signature, Ir* instance);
    void pushResults(const Signature& signature, Ir* first);
    // A call that may throw: inside a try_table it unwinds to the pad.
    Ir* callSymbol(std::string_view symbol, IrType result, const std::vector<Ir*>& args);
    Ir* callPointer(Ir* code, uint32_t type, std::vector<Ir*> args);
    void leaveTailCall(const Signature& signature, Ir* instance, Ir* code);
    // The `const Func*` of a function by index.
    Ir* funcOf(uint32_t function);
    // The one a call_indirect calls, checked.
    Ir* checkedFunc(const Instr& in);
    Ir* tableData(uint32_t table);
    // `index` as an i64, checked, with the table's elements in `elements`.
    Ir* checkedElement(uint32_t table, Ir* index, Ir*& elements);

    // lower_scalar.cpp
    void lowerScalar(const Instr& in);
    void lowerSelect(const Instr& in);
    // `kind`: 0 div_s, 1 div_u, 2 rem_s, 3 rem_u.
    Ir* divide(uint32_t kind, Ir* a, Ir* b);
    // By an amount taken modulo the width.
    Ir* rotate(Ir* v, Ir* amount, bool left);
    Ir* signExtend(Ir* v, uint32_t bits);
    // A float to i32 or i64: out of range or NaN traps, or saturates.
    Ir* truncateFloat(Ir* v, bool toI64, bool isSigned, bool saturating);
    Ir* toUnsigned64(Ir* v);
    Ir* fromUnsigned64(Ir* v, bool toF32);
    Ir* roundToZero(Ir* v);
    Ir* floatMinMax(Ir* a, Ir* b, bool isMax);
    Ir* copySign(Ir* magnitude, Ir* sign);
    Ir* floatConst(IrType type, double v) {
        return type == IrType::f32() ? b_.build_fconst_f32(static_cast<float>(v)) : b_.build_fconst_f64(v);
    }
    // eq ne lt_s lt_u gt_s gt_u le_s le_u ge_s ge_u, and eq ne lt gt le ge.
    Ir* compareInts(uint32_t relation, Ir* a, Ir* b);
    Ir* compareFloats(uint32_t relation, Ir* a, Ir* b);

    // lower_memory.cpp
    struct Address {
        Ir* pointer = nullptr;
        int32_t offset = 0;
        // Whether the check before it is in a loop: a load must then stay
        // behind it, and not be moved out of the loop.
        bool checkedInLoop = false;
    };
    // What is known of an address, and of a memory's length, is kept for memory
    // 0 alone. The others' are read again at each access.
    Address addressOf(Ir* address, uint64_t offset, uint32_t bytes, uint32_t memory);
    Address operandAddress(const Instr& in) {
        return addressOf(pop(), in.value, opInfo(in.op).accessBytes(), in.index);
    }
    Ir* memoryData(uint32_t memory);
    Ir* memoryBase(uint32_t memory);
    // The memory's length in bytes.
    Ir* bound(uint32_t memory);
    void forgetBound() { bound_ = nullptr; }
    bool clobbersBound(const Instr& in) const;
    Ir* loadMemory(IrType type, const Address& at);
    void storeMemory(IrType type, const Address& at, Ir* value);
    Ir* loadNarrow(const Address& at, uint32_t bytes, bool isSigned, bool toI64);
    void lowerMemoryAccess(const Instr& in);
    void lowerMemoryOp(const Instr& in);
    void lowerAtomic(const Instr& in);
    Ir* atomicPointer(const Instr& in, Ir* address);

    // lower_gc.cpp
    // Where a field or an element is: at `at` + `offset`. For an element, that
    // is `along` + `offset` from the cell's start.
    struct Place {
        Ir* cell = nullptr;  // the reference's bits
        Ir* at = nullptr;
        int32_t offset = 0;
        Ir* along = nullptr;
    };
    void lowerGc(const Instr& in);
    void lowerStruct(const Instr& in);
    void lowerArray(const Instr& in);
    void lowerBrOnNull(const Instr& in);
    void lowerBrOnNonNull(const Instr& in);
    void lowerRefAsNonNull(const Instr& in);
    void lowerCallRef(const Instr& in);
    // A reference as an i64: its value's bits, or its `const Func*`.
    Ir* bitsOf(Ir* v);
    Ir* isNull(Ir* reference, ValType type);
    // The bits of a reference that must not be null.
    Ir* cellBits(Ir* reference, bool neverNull);
    Place fieldPlace(Ir* cell, const TypeInfo& info, uint32_t field);
    Ir* elementOffset(const TypeInfo& info, Ir* index);
    // `checked` when the index is known to be in bounds.
    Place elementPlace(Ir* cell, const TypeInfo& info, Ir* index, bool checked);
    Ir* loadCell(IrType type, Ir* base, int32_t offset);
    void storeCell(IrType type, Ir* base, int32_t offset, Ir* value);
    Ir* loadField(const Place& place, const FieldType& field, bool traced, bool isSigned);
    void storeField(const Place& place, const FieldType& field, bool traced, Ir* value);
    // A value as a Slot's halves.
    void slotBits(ValType type, Ir* value, Ir*& low, Ir*& high);
    // Whether the reference is of the type, as an i32.
    Ir* matchesType(Ir* reference, ValType target);

    // lower_simd.cpp: each lowers its own instructions and answers whether `in`
    // is one.
    void lowerSimd(const Instr& in);
    bool lowerSimdMemory(const Instr& in);
    bool lowerSimdLanes(const Instr& in);
    bool lowerSimdCompare(const Instr& in);
    bool lowerSimdFloat(const Instr& in);
    void lowerShuffle(const V128& lanes);
    bool shuffleWords(const V128& lanes, Ir* a, Ir* b);
    bool shuffleBytes(const V128& lanes, Ir* a, Ir* b);
    Ir* extractInt(Ir* v, uint32_t laneBytes, uint32_t lane, bool isSigned);
    Ir* insertInt(Ir* v, uint32_t laneBytes, uint32_t lane, Ir* value);
    Ir* floatLaneMinMax(IrType shape, Ir* a, Ir* b, bool isMax);
    Ir* truncateLanes(Ir* v, bool isSigned);

    // lower_simd_int.cpp
    // The relaxed operations with no equal among the others; the decoder has
    // turned the rest into those.
    void lowerRelaxed(const Instr& in);
    enum class Shift : uint8_t { Left, Logical, Arithmetic };
    bool lowerSimdInteger(const Instr& in);
    bool lowerSimdShape(IrType shape, uint32_t offset);
    bool lowerSimdWiden(const Instr& in);
    // The 64 bits in both halves.
    Ir* splatBits(uint64_t bits);
    Ir* splatInt(IrType shape, Ir* value);
    // Each lane's sign bit.
    Ir* signBias(IrType shape);
    // `amount` is an i32, taken modulo the lane width.
    Ir* shiftVector(IrType shape, Ir* v, Ir* amount, Shift kind);
    // The low or high half's lanes at twice the width.
    Ir* extendHalf(IrType from, Ir* v, bool high, bool isSigned);
    // The even or odd lanes at twice the width.
    Ir* extendAlternate(IrType from, Ir* v, bool odd, bool isSigned);
    // Both vectors' lanes at half the width, saturated from signed values.
    Ir* narrowPair(IrType from, Ir* a, Ir* b, bool toSigned);
    Ir* laneMinMax(IrType shape, Ir* a, Ir* b, bool isMax, bool isSigned);
    Ir* saturate(IrType shape, Ir* a, Ir* b, bool subtract, bool isSigned);
    Ir* bitmask(uint32_t laneBytes, Ir* v);
    Ir* popcountBytes(Ir* v);

    // Shared pieces.
    void push(Ir* value) { stack_.push_back(value); }
    Ir* pop() {
        Ir* value = stack_.back();
        stack_.pop_back();
        return value;
    }
    Ir* i32(int32_t v) { return b_.build_iconst_i32(v); }
    Ir* i64(int64_t v) { return b_.build_iconst_i64(v); }
    Ir* u64(uint64_t v) { return b_.build_iconst_i64(static_cast<int64_t>(v)); }
    Ir* pointer(const void* p) { return u64(reinterpret_cast<uintptr_t>(p)); }
    Ir* zeroOf(ValType type);
    Ir* f32Bits(uint32_t bits) { return b_.build_bitcast_f32_i32(i32(static_cast<int32_t>(bits))); }
    Ir* f64Bits(uint64_t bits) { return b_.build_bitcast_f64_i64(u64(bits)); }
    Ir* tagged(Ir* bits) { return b_.build_bitcast_tagged_i64(bits); }
    // `v` as the vector type `shape`.
    Ir* as(IrType shape, Ir* v);
    // `v` as irType of its type.
    Ir* canonical(Ir* v) { return v->type().is_vector() ? as(IrType::i32x4(), v) : v; }
    void split(Ir* vector, Ir*& low, Ir*& high);
    Ir* joinHalves(Ir* low, Ir* high);
    // Whether `v` is an integer constant, and which.
    static bool isConstant(const Ir* v, int64_t& value);
    // An i32 a br_if or select may test: a comparison's result.
    Ir* condition(Ir* v);
    Ir* loadAlias(IrType type, Ir* base, size_t offset, uint8_t alias);
    Ir* loadFixed(IrType type, Ir* base, size_t offset);
    // The word at `offset` of the instance, which never changes.
    Ir* instanceWord(IrType type, size_t offset) { return loadFixed(type, instance_, offset); }
    Ir* context() { return instanceWord(IrType::i64(), offsetof(InstanceData, ctx)); }
    // A value of the type in a Slot in memory.
    Ir* loadSlot(ValType type, Ir* base, size_t offset);
    brass::Instruction& storeSlot(ValType type, Ir* base, size_t offset, Ir* value);
    Ir* helper(std::string_view name, IrType result, std::initializer_list<Ir*> args) {
        const CallSite site(*this, here());
        return b_.build_call(name, result, args);
    }
    // The offset in the module of the instruction being lowered.
    uint32_t here() const { return body_->code[at_].offset; }
    // While one lives, what is built is at an offset: a stack trace asks where
    // a call is. The other instructions have no position, to keep tables short.
    class CallSite {
    public:
        CallSite(FunctionLowering& lowering, uint32_t offset) : b_(lowering.b_) { b_.set_current_loc(0, offset); }
        ~CallSite() { b_.clear_current_loc(); }
        CallSite(const CallSite&) = delete;
        CallSite& operator=(const CallSite&) = delete;

    private:
        brass::Builder& b_;
    };
    // Goes on where `cond` is false; the trap is raised where it is true.
    void trapIf(Ir* cond, Trap trap);
    void trapNow(Trap trap) { b_.build_br(trapBlock(trap)); }
    IrBlock* trapBlock(Trap trap);
    IrBlock* newBlock() { return b_.create_block(); }
    void startBlock(IrBlock* block) {
        fn_->append_block(block);
        b_.position_at_end(block);
    }

    Batch& batch_;
    const Module& module_;
    const InstanceLayout& layout_;
    const FunctionBody* body_ = nullptr;
    const Signature* signature_ = nullptr;
    brass::Function* fn_ = nullptr;
    brass::Builder b_;

    size_t at_ = 0;  // the instruction being lowered
    uint32_t control_ = 0;
    std::vector<Ir*> stack_;
    std::vector<Ir*> locals_;
    std::vector<Frame> frames_;  // by control
    std::vector<Fact> facts_;
    // Before each instruction, how many earlier ones may change the memory's
    // size, and how many access memory.
    std::vector<uint32_t> clobbers_;
    std::vector<uint32_t> accesses_;
    std::vector<uint32_t> seen_;  // per local, for writtenLocals
    uint32_t seenMark_ = 0;

    Ir* instance_ = nullptr;
    // Memory 0's.
    Ir* memoryBase_ = nullptr;
    Ir* memoryData_ = nullptr;
    Ir* bound_ = nullptr;     // its length in bytes, where known current
    IrBlock* restart_ = nullptr;  // where a tail call to the function itself goes
    // One for each trap an instruction may raise, so that its call is at the
    // instruction's offset.
    struct TrapSite {
        IrBlock* block = nullptr;
        Trap trap{};
        uint32_t offset = 0;
    };
    std::vector<TrapSite> trapSites_;
    Ir* scratch_ = nullptr;   // 32 bytes for the byte shuffles
    IrBlock* entry_ = nullptr;
};

}  // namespace bronze::wasm
