#pragma once

// The module's property stubs (il_prop_stubs.cpp): a named read's or write's
// path once its inline way-0 test has missed, built once per module and
// called with the helper's own operands, which they call in turn for
// anything they do not answer.

#include "il_ast.h"
#include <brass/mir/builder.hpp>
#include <brass/mir/function.hpp>

#include <functional>
#include <string>

namespace il2mir {

// (i64 obj, i32 key, ptr site) -> i64, behind bronze_prop_get.
constexpr const char* kPropGetStub = "__bronze_prop_get_stub";
void build_prop_get_stub(Function* fn);

// (i64 obj, i32 key, i64 val, ptr site, i32 mode) -> void, behind
// bronze_prop_set / bronze_prop_define.
// A setter it calls is entered through the stub named `setter_call_sym`.
constexpr const char* kPropSetStub = "__bronze_prop_set_stub";
void build_prop_set_stub(Function* fn, const std::string& setter_call_sym);
// (i64 obj, i32 key, i64 val, ptr site, i32 mode) -> void: assignment to
// `"length"` when way 0 missed. Truncates bare arrays itself, making holes
// through `hole_fill_sym`, and delegates everything else to `prop_set_sym`
// (`__bronze_prop_set_stub`).
constexpr const char* kPropSetLengthStub = "__bronze_prop_set_length_stub";
void build_prop_set_length_stub(Function* fn, const std::string& prop_set_sym, const std::string& hole_fill_sym);
// (i64 address, i64 count) -> void: `count` (at least 1) holes from `address`
// on. NoCollect, so its loop is not polled and the addresses its caller holds
// stay good across it.
constexpr const char* kHoleFillStub = "__bronze_hole_fill_stub";
void build_hole_fill_stub(Function* fn);
// (i64 setter payload, i64 this, i64 val) -> void: the setter entered with
// its one argument rooted.
constexpr const char* kSetterCallStub = "__bronze_setter_call_stub";
void build_setter_call_stub(Function* fn);

// (i64 recv, i32 key, i32 argc, ptr argv, ptr site) -> i64, behind
// bronze_call_method: a method site's way 1 and the megamorphic table.
constexpr const char* kMethodCallStub = "__bronze_method_call_stub";
void build_method_call_stub(Function* fn, bool cache_evidence = false);

// (i64 obj, i64 key, i64 cell) -> i64: a computed read whose site cell
// (elem_cells.h) did not answer it inline: the cell's prototype and
// dictionary forms, then bronze_elem_get_cell.
constexpr const char* kElemCellStub = "__bronze_elem_cell_stub";
void build_elem_cell_stub(Function* fn);

// (i64 key, i64 obj, i64 cell) -> i32: `key in obj` whose inline way-0 site
// cell missed: tests way-1 of the cell, then delegates to bronze_has_property_cell.
constexpr const char* kHasPropCellStub = "__bronze_has_prop_stub";
void build_has_prop_stub(Function* fn);

// (i64 obj, i64 ctor, i64 cell) -> i32: an `instanceof` with a site cell
// (elem_cells.h): the cell's answer or mega_instanceof hit, else walk_sym.
constexpr const char* kInstanceofStub = "__bronze_instanceof_stub";
void build_instanceof_stub(Function* fn, const std::string& walk_sym);
// (i64 obj, i64 ctor, i64 cell) -> i32:
// cold prototype-chain walk and cache fill behind __bronze_instanceof_stub.
constexpr const char* kInstanceofWalkStub = "__bronze_instanceof_walk_stub";
void build_instanceof_walk_stub(Function* fn);

// Probes TLS mega_prop for `(shape, key)` without checking an inline site.
// Branches to `hit` with `{slot_word, epoch}`, else `miss`.
void emit_mega_prop_probe(Builder& b, Value* shape, Value* key, BasicBlock* hit, BasicBlock* miss);
// Walks `links` (1..8) prototype links above `shape` and branches to `found`
// with the holder's object pointer (caller has verified proto epoch).
void emit_walk_to_holder(Builder& b, Value* shape, Value* links, BasicBlock* found);

// (i64 proto, i32 key, i64 thisVal) -> i64: fast `super.k` lookup via TLS
// mega_prop, falling back to bronze_super_get.
constexpr const char* kSuperGetStub = "__bronze_super_get_stub";
void build_super_get_stub(Function* fn);

// (i64 obj, i64 key) -> i64: a computed read no cell answers (no cell, or one
// that has stopped taking fills): the thread's computed-read table
// (runtime/elem_ic.h), then bronze_elem_get.
constexpr const char* kElemGetStub = "__bronze_elem_get_stub";
void build_elem_get_stub(Function* fn);

// A typed array's element (il_view_stubs.cpp), behind the helpers:
// (i64 obj, i32 index, i64 key) -> i64 and
// (i64 obj, i32 index, i64 key, i64 val, i32 strict) -> void.
constexpr const char* kViewGetStub = "__bronze_view_get_stub";
void build_view_get_stub(Function* fn);
// Tags `v`'s defining header load with kTypedArrayHeaderAliasClass and
// marks it non_trapping_load so LICM can prove view/buffer bases above loops.
Value* non_trapping_header(Value* v);
// The first byte of typed-array view `ptr`'s window (its buffer's store plus
// its byteOffset): what an element access indexes.
Value* view_data(Builder& b, Value* ptr);
// Element `idx` (i64) of a view of element kind `kind` at `data`, as
// `typed.load` gives it (il_op.h): f64 for Float32, Float64 and Uint32, i32
// for the other integer kinds. Not for Float16 or the BigInt kinds.
Value* view_element_load(Builder& b, Value* data, Value* idx, int kind);
// Stores `v` as element `idx`, as `typed.store` takes it: an f64 for the
// float kinds and for Uint8Clamped (rounded half to even into [0, 255], NaN
// to 0), an i32 whose low bits the integer kinds keep.
void view_element_store(Builder& b, Value* data, Value* idx, int kind, Value* v);
constexpr const char* kViewSetStub = "__bronze_view_set_stub";
void build_view_set_stub(Function* fn);

// Emits an inline TLAB allocation of an initial 8-slot SlotBlock for `ptr`
// when `raw_overflow == undefined` and `new_slot < kBronzeObjOverflowSlot + 8`.
// Branches to `ok` with the block installed (and write-barriered), else `fallback`.
void emit_tlab_init_overflow_block(Builder& b, Value* ptr, Value* raw_overflow, Value* new_slot,
                                    BasicBlock* ok, BasicBlock* fallback);

// Emits an inline MIR fast path for DataView 32-bit accessors
// (`bronze_fast_dv_get_u32`, `bronze_fast_dv_get_i32`, `bronze_fast_dv_set_u32`)
// on little-endian hosts, falling back to `slow_call` (emitted inside a cold
// slow block). Returns nullptr if the callee/target isn't handled inline.
Value* lower_inline_dataview_fast(Builder& b, const std::string& callee_name, Value* self_bits, Value* pos_val,
                                  Value* le_val, Value* set_val_opt,
                                  const std::function<Value*(Builder&)>& emit_slow_call);

// (i64 val) -> i64: `typeof val` using TLS typeof_strings table; proxies call bronze_typeof.
constexpr const char* kTypeOfStub = "__bronze_typeof_stub";
void build_typeof_stub(Function* fn);

// (ptr code, i32 arity, i32 length, i32 nameKey, i32 fnFlags, i64 envBits) -> i64:
// TLAB fast-path closure allocation, falling back to bronze_create_function.
constexpr const char* kCreateFunctionStub = "__bronze_create_function_stub";
void build_create_function_stub(Function* fn);

// (i64 a_ptr, i64 b_ptr) -> i32: three-way comparison (-1, 0, 1) of untagged BigIntHeader*.
constexpr const char* kBigIntCmpStub = "__bronze_bigint_cmp_stub";
void build_bigint_cmp_stub(Function* fn);

// (i64 lhs, i64 rhs) -> i32 (0/1): non-Number slow-path stubs for dynamic
// `< <= > >=` and `==` (outlined from inline numeric lowering so hot callers
// stay compact while keeping BigInt and flat Latin-1 string fast paths in JIT).
constexpr const char* kRelLtStub = "__bronze_rel_lt_stub";
constexpr const char* kRelLeStub = "__bronze_rel_le_stub";
constexpr const char* kRelGtStub = "__bronze_rel_gt_stub";
constexpr const char* kRelGeStub = "__bronze_rel_ge_stub";
void build_rel_cmp_stub(Function* fn, BronzeOp op, const char* helper, const std::string& bigint_cmp_sym);

constexpr const char* kLooseEqStub = "__bronze_loose_eq_stub";
void build_loose_eq_stub(Function* fn);

// (i64 recv, i64 thisArg, i64 argArr) -> i64: fast Function.prototype.apply
// dispatch for bare dense array argument lists (<= 16 elems) and null/undefined.
constexpr const char* kFnApplyStub = "__bronze_fn_apply_stub";
void build_fn_apply_stub(Function* fn);

// (i64 recv, i64 key, i32 op) -> i64: fast inline open-addressed collection
// probe (Map/Set get/has), falling back to bronze_collection_op.
constexpr const char* kCollectionOpStub = "__bronze_collection_op_stub";
void build_collection_op_stub(Function* fn);

// (i64 recv, i64 key, i32 op) -> i64: fast inline identity-keyed weak
// collection probe (WeakMap.get / Weak.has), falling back to bronze_collection_op.
constexpr const char* kWeakCollectionOpStub = "__bronze_weak_collection_op_stub";
void build_weak_collection_op_stub(Function* fn);

// (i64 recv, i64 key, i64 val, i32 op) -> i64: fast inline open-addressed
// collection update/insert (Map.set/Set.add/WeakMap.set/WeakSet.add), falling
// back to bronze_collection_set.
constexpr const char* kCollectionSetStub = "__bronze_collection_set_stub";
void build_collection_set_stub(Function* fn);

// (i64 table, i64 obj, i32 keyId) -> i64: fast inline private-field read
// (identity-keyed MapHeader lookup), falling back to bronze_private_get.
constexpr const char* kPrivateGetStub = "__bronze_private_get_stub";
void build_private_get_stub(Function* fn);

// (i64 table, i64 obj, i64 val, i32 keyId) -> void: fast inline private-field
// overwrite + write barrier, falling back to bronze_private_set.
constexpr const char* kPrivateSetStub = "__bronze_private_set_stub";
void build_private_set_stub(Function* fn);

// (i64 obj, i64 val) -> void: cold-path write-barrier value-range filter,
// tail-calling brass_gc_write_barrier only when (val & mask) lies in
// [barrier_val_base, barrier_val_base + barrier_val_span).
constexpr const char* kWriteBarrierStub = "__bronze_wb_stub";
void build_write_barrier_stub(Function* fn);

}  // namespace il2mir
