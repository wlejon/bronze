#pragma once

#include "wasm/opcodes.h"
#include "wasm/types.h"

#include <array>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// A WebAssembly module decoded from its binary form and validated: the 2.0
// core (multi-value, reference types, bulk memory, sign extension, saturating
// conversions, 128-bit SIMD) with threads and atomics, tail calls, exception
// handling (tags, try_table, exnref, and the older try and catch), typed references and garbage collection
// (structs, arrays, i31, casts, recursion groups), memory64 with 64-bit tables,
// several memories, relaxed SIMD, and constant expressions with integer
// arithmetic and any earlier immutable global.
//
// decodeModule() answers a Module every byte of which is valid. A function's
// body is not kept decoded: decodeFunction() makes its FunctionBody when the
// body is compiled, so the memory held is one function's at a time.
//
// The module's text (names, segments, custom sections) is given by ByteRange
// into Module::bytes, which the Module owns.

namespace bronze::wasm {

// The message has no API prefix or position; format() adds both, as
//   WebAssembly.Module(): expected magic word 00 61 73 6d, found ... @+0
struct CompileError {
    std::string message;
    uint32_t offset = 0;           // of the faulty byte, from the module's start
    uint32_t function = kNoIndex;  // the function index, for an error in a body

    std::string format(std::string_view api = "WebAssembly.Module()") const;
};

using V128 = std::array<uint8_t, 16>;

// One instruction, its immediates decoded and every index checked.
//
//   op                         aux          lane  index           value
//   block loop if try_table                       control
//   else end                   falls through      control
//   br br_if                                      control
//   br_table                                      first target    target count, default last
//   call return_call                              function        type
//   call_indirect return_...                      type            table
//   throw                                         tag
//   drop select                operand type
//   local.*                    local's type       local
//   global.*                   global's type      global
//   table.get set grow size fill  element type    table
//   table.init                                    element segment  table
//   table.copy                                    destination table  source table
//   elem.drop                                     element segment
//   memory.size grow fill                         memory
//   memory.copy                                   destination memory  source memory
//   memory.init                                   data segment    memory
//   data.drop                                     data segment
//   ref.null                   its type
//   ref.is_null                operand type
//   ref.func                                      function
//   i32.const i64.const                                           value, sign-extended
//   f32.const f64.const                                           bits
//   v128.const i8x16.shuffle                      FunctionBody::v128s
//   loads, stores, atomics     log2 align   lane  memory          offset
//   extract_lane replace_lane               lane
//   call_ref return_call_ref                      type
//   br_on_null br_on_non_null  operand type       control
//   br_on_cast br_on_cast_fail target type        control
//   ref.as_non_null            operand type
//   ref.test ref.cast          target type
//   struct.new new_default                        type
//   struct.get set             field's type       type            field
//   array.new new_default get set fill  element type  type
//   array.new_fixed            element type       type            length
//   array.copy                 element type       destination type  source type
//   array.new_data new_elem init_data init_elem   type            segment
struct Instr {
    Op op = Op::Nop;
    uint8_t lane = 0;
    uint32_t aux = 0;
    uint32_t offset = 0;  // of the opcode, from the module's start
    // Values on the operand stack before the instruction takes its operands.
    uint32_t height = 0;
    uint32_t index = 0;
    uint64_t value = 0;

    ValType type() const { return static_cast<ValType>(aux); }
    void setType(ValType t) { aux = static_cast<uint32_t>(t); }
    // Of Else and End: whether the code just before reaches here, leaving the
    // arm's results on the stack. When not, `height` is the control's.
    bool fallsThrough() const { return aux != 0; }
};

enum class ControlKind : uint8_t { Function, Block, Loop, If, TryTable };

// One structured control construct of the reachable code.
struct Control {
    ControlKind kind = ControlKind::Block;
    // Whether anything follows End: a fallthrough, a branch, or an `if`
    // without `else` whose condition can be false.
    bool endReachable = false;
    uint32_t parent = kNoIndex;
    // The nearest TryTable whose handlers cover the construct's body (the
    // construct itself for a TryTable; one further out for a `try` that
    // delegates to it). The next one out is
    // controls[controls[t].parent].tryScope.
    uint32_t tryScope = kNoIndex;
    // Indices into FunctionBody::code. `begin` is 0 for the Function, which has
    // no instruction of its own; elseAt is kNoIndex without an `else`, where a
    // false condition goes to the end with the parameters as the results.
    uint32_t begin = 0;
    uint32_t elseAt = kNoIndex;
    uint32_t end = 0;
    // Stack height below the construct's parameters. A branch to it, and its
    // end, leave the label's or the results' values from this height up.
    uint32_t height = 0;
    std::span<const ValType> params;
    std::span<const ValType> results;
    // How many edges in reachable code go to the label: each br, br_if,
    // br_table entry and catch clause. A loop with none needs no header.
    uint32_t branches = 0;
    // FunctionBody::localWrites made inside the construct.
    uint32_t firstLocalWrite = 0;
    uint32_t endLocalWrite = 0;
    // FunctionBody::catches of a TryTable, tried in order.
    uint32_t firstCatch = 0;
    uint32_t catchCount = 0;

    // What a branch to the construct carries.
    std::span<const ValType> labelTypes() const {
        return kind == ControlKind::Loop ? params : results;
    }
};

enum class CatchKind : uint8_t { Catch = 0, CatchRef = 1, CatchAll = 2, CatchAllRef = 3 };

// A caught exception goes to `target`'s label with the stack cut to the
// target's height and the tag's parameters pushed (none for the CatchAll
// kinds), then the exnref for the Ref kinds.
struct CatchClause {
    CatchKind kind = CatchKind::CatchAll;
    uint32_t tag = kNoIndex;     // kNoIndex for the CatchAll kinds
    uint32_t target = kNoIndex;  // control
};

struct LocalWrite {
    uint32_t instr = 0;
    uint32_t local = 0;
};

// A validated function body as a flat instruction stream.
//
// Only reachable instructions are here: `nop` and all code after an
// unconditional transfer are validated and left out, so the operand stack of
// each instruction is exact, no operand has an unknown type, and the walker
// needs no notion of polymorphic stacks. The Else and End of a control in the
// stream are always present, with fallsThrough() saying whether to join the
// path before them. After an End whose control is not endReachable (and after
// any br, br_table, return, throw or tail call), the next instruction is the
// Else or End of an enclosing control, or nothing.
//
// The body ends with the End of controls[0], the Function, which returns the
// results; a branch to controls[0] returns too.
//
// The older exception instructions (try, catch, catch_all, rethrow, delegate)
// are never here: function_legacy.cpp gives them as blocks and a try_table.
struct FunctionBody {
    uint32_t function = kNoIndex;
    uint32_t type = kNoIndex;
    uint32_t paramCount = 0;
    // The parameters, then the declared locals, then those that keep what a
    // `rethrow` throws again.
    std::vector<ValType> locals;
    std::vector<Instr> code;
    std::vector<Control> controls;  // in order of `begin`
    std::vector<uint32_t> branchTargets;  // br_table's, as control indices
    std::vector<CatchClause> catches;
    std::vector<LocalWrite> localWrites;  // each local.set and local.tee, in code order
    std::vector<V128> v128s;
    std::deque<ValType> blockTypes;  // results of controls that no type index gives
    std::deque<std::vector<ValType>> blockLists;  // the same, of more than one
    uint32_t maxHeight = 0;          // of the operand stack
    bool hasCalls = false;   // of any kind, tail calls included
    bool usesMemory = false;
    bool hasTry = false;

    void clear();
};

// A declared type. A struct or array has no parameters or results here; its
// fields are in typeInfo(id).
struct FuncType {
    uint32_t first = 0;  // in Module::typePool: the parameters, then the results
    uint32_t paramCount = 0;
    uint32_t resultCount = 0;
    // Of a function, the lowest index of one with the same parameters and
    // results: two have the same signature exactly when these are equal. Whether
    // they are the same type is for `id` to say.
    uint32_t canonical = 0;
    uint32_t id = 0;  // type_registry.h
    TypeKind kind = TypeKind::Func;
};

// Instructions of Module::constCode, evaluated in order on a stack that ends
// with one value: constants, global.get, ref.null, ref.func, i32/i64 add, sub,
// mul, struct.new(_default), array.new(_default, _fixed), ref.i31 and the
// extern conversions. v128.const indexes Module::constV128s.
struct ConstExpr {
    uint32_t first = 0;
    uint32_t count = 0;
};

enum class ExternKind : uint8_t { Function = 0, Table = 1, Memory = 2, Global = 3, Tag = 4 };

// The JS API's name for the kind: "function", "table", "memory", "global", "tag".
const char* externKindName(ExternKind kind);

struct Import {
    ByteRange module;
    ByteRange name;
    ExternKind kind = ExternKind::Function;
    uint32_t index = 0;  // in the kind's index space
};

struct Export {
    ByteRange name;
    ExternKind kind = ExternKind::Function;
    uint32_t index = 0;
};

// Each index space holds the imports first.
struct Function {
    uint32_t type = 0;
    bool imported = false;
    // Whether a reference to the function can exist: it is exported, or named
    // by an element segment or a constant expression.
    bool referenced = false;
    ByteRange body;  // local declarations and code; empty for an import
};

struct Table {
    ValType element = ValType::FuncRef;
    Limits limits;
    bool imported = false;
    // Whether `init` gives every element's first value; null without one.
    bool hasInit = false;
    ConstExpr init;
};

struct Memory {
    Limits limits;
    bool imported = false;
};

struct Global {
    ValType type = ValType::I32;
    bool isMutable = false;
    bool imported = false;
    ConstExpr init;
};

struct Tag {
    uint32_t type = 0;  // no results
    bool imported = false;
};

enum class SegmentMode : uint8_t { Active, Passive, Declarative };

struct ElementSegment {
    SegmentMode mode = SegmentMode::Active;
    ValType type = ValType::FuncRef;
    // Whether the entries are Module::elementExprs rather than function
    // indices in Module::elementFunctions.
    bool usesExprs = false;
    uint32_t table = 0;  // Active
    ConstExpr offset;    // Active; of the table's address type
    uint32_t first = 0;
    uint32_t count = 0;
};

struct DataSegment {
    SegmentMode mode = SegmentMode::Active;
    uint32_t memory = 0;  // Active
    ConstExpr offset;     // Active; of the memory's address type
    ByteRange bytes;
};

struct CustomSection {
    ByteRange name;
    ByteRange payload;
};

// The "name" section's subsections that name one index space.
enum class NameKind : uint8_t {
    Function = 1,
    Type = 4,
    Table = 5,
    Memory = 6,
    Global = 7,
    Element = 8,
    Data = 9,
    Tag = 11,
};
inline constexpr uint32_t kNameKindCount = 12;

struct NameEntry {
    uint32_t index = 0;
    ByteRange text;
};

struct FunctionNameEntry {
    uint32_t function = 0;
    uint32_t index = 0;
    ByteRange text;
};

// Sorted by index. A malformed name section is not an error: what follows the
// fault is left out.
struct NameSection {
    ByteRange module;
    std::array<std::vector<NameEntry>, kNameKindCount> byKind;
    std::vector<FunctionNameEntry> locals;
    std::vector<FunctionNameEntry> labels;
};

struct Module {
    std::vector<uint8_t> bytes;

    std::vector<FuncType> types;
    std::vector<ValType> typePool;
    std::vector<Import> imports;
    std::vector<Export> exports;
    std::vector<Function> functions;
    std::vector<Table> tables;
    std::vector<Memory> memories;
    std::vector<Global> globals;
    std::vector<Tag> tags;
    std::vector<ElementSegment> elements;
    std::vector<uint32_t> elementFunctions;
    std::vector<ConstExpr> elementExprs;
    std::vector<DataSegment> data;
    std::vector<CustomSection> customSections;
    std::vector<Instr> constCode;
    std::vector<V128> constV128s;
    std::optional<uint32_t> dataCount;
    uint32_t startFunction = kNoIndex;
    uint32_t importedFunctions = 0;
    uint32_t importedTables = 0;
    uint32_t importedMemories = 0;
    uint32_t importedGlobals = 0;
    uint32_t importedTags = 0;
    NameSection names;

    std::span<const ValType> params(uint32_t type) const {
        const FuncType& t = types[type];
        return {typePool.data() + t.first, t.paramCount};
    }
    std::span<const ValType> results(uint32_t type) const {
        const FuncType& t = types[type];
        return {typePool.data() + t.first + t.paramCount, t.resultCount};
    }
    std::span<const Instr> code(const ConstExpr& e) const {
        return {constCode.data() + e.first, e.count};
    }
    std::span<const uint8_t> range(ByteRange r) const { return {bytes.data() + r.offset, r.size}; }
    std::string_view text(ByteRange r) const {
        return {reinterpret_cast<const char*>(bytes.data()) + r.offset, r.size};
    }

    // From the name section; empty for a thing it does not name.
    std::string_view name(NameKind kind, uint32_t index) const;
    std::string_view localName(uint32_t function, uint32_t local) const;
};

// Decodes and validates `bytes`, bodies included. Null with `error` set for an
// invalid module. The time is linear in the size of the module (with a
// logarithm for finding duplicate types and export names).
std::unique_ptr<Module> decodeModule(std::vector<uint8_t> bytes, CompileError& error);

// decodeModule in two halves, for validating bodies on several threads:
// everything but the function bodies, then the bodies of the functions
// [first, last), which reads the module only. Imports in the range are skipped.
std::unique_ptr<Module> decodeModuleSections(std::vector<uint8_t> bytes, CompileError& error);
bool validateFunctions(const Module& module, uint32_t first, uint32_t last, CompileError& error);

// WebAssembly.validate.
bool validateModule(std::span<const uint8_t> bytes);

// The body of a defined function into `out`, whose storage is reused. It fails
// only for a module whose bodies were not validated. `out` refers to the
// module's type pool, so the module outlives it.
bool decodeFunction(const Module& module, uint32_t function, FunctionBody& out,
                    CompileError& error);

}  // namespace bronze::wasm
