// The speculated function's low-level forms (il_op.h, "speculation: the
// low-level forms S is written in"): each one machine-level step with no
// fallback. The unchecked ones read through their operand as the dominating
// branch that licensed them established it (an object, an array, an index in
// bounds); they test nothing themselves.
//
// The Value encoding they read (bronze_abi_layout.h): a NaN-boxed word, the
// tag in its top 16 bits. A Number in its double form is any word at most
// BRONZE_ABI_NUMBER_MAX_BITS; the Int32 box is BRONZE_ABI_TAG_INT32 over the
// int32's low 32 bits, and is not counted by `is.number`. An object's address
// is its word with the object tag XORed away, below 2^48 exactly when the tag
// was the object tag (il_abi.h object_address).

#include "il_abi.h"
#include "il_lowering.h"
#include "il_lowering_ops.h"
#include "il_prop_stubs.h"

namespace il2mir {

namespace {

constexpr uint64_t kPayloadMask = 0x0000FFFFFFFFFFFFULL;
constexpr uint64_t kNegativeZeroBits = 0x8000000000000000ULL;
// A function object's header word, low half: its kind over the object tag
// (runtime/heap.h HeapObjectHeader: tag, then flags).
constexpr int32_t kFunctionHeaderLow =
    static_cast<int32_t>((uint32_t{BRONZE_ABI_OBJ_FLAGS_FUNCTION} << 16) | uint32_t{BRONZE_ABI_TAG_OBJECT});
static_assert(BRONZE_ABI_OBJ_FLAGS_OFFSET == 2, "the kind flags are the header word's second half-word");
constexpr int32_t kArrayHeaderLow =
    static_cast<int32_t>((uint32_t{BRONZE_ABI_OBJ_FLAGS_ARRAY} << 16) | uint32_t{BRONZE_ABI_TAG_OBJECT});
constexpr int32_t kValueBlockHeaderLow =
    static_cast<int32_t>((uint32_t{BRONZE_ABI_OBJ_FLAGS_VALUE_BLOCK} << 16) | uint32_t{BRONZE_ABI_TAG_OBJECT});

Value* iconst64(Builder& b, uint64_t v) { return b.build_iconst_i64(static_cast<int64_t>(v)); }

Value* non_trapping_array_header(Builder& b, Type type, Value* ptr, int32_t offset) {
    Value* v = array_header_load(b, type, ptr, offset);
    if (auto* inst = v->defining_instruction()) inst->set_non_trapping_load(true);
    return v;
}

Value* spec_array_data(Builder& b, Value* ptr, Value** out_block = nullptr) {
    Value* block = b.build_and(non_trapping_array_header(b, Type::i64(), ptr, BRONZE_ABI_ARRAY_ELEMS_OFFSET),
                               iconst64(b, 0x0000FFFFFFFFFFFFLL));
    if (out_block) *out_block = block;
    Value* head = b.build_zext_i64(non_trapping_array_header(b, Type::i32(), ptr, BRONZE_ABI_ARRAY_HEAD_OFFSET));
    return b.build_add(b.build_add(block, b.build_shl(head, b.build_iconst_i64(3))),
                       iconst64(b, kBronzeHdrBytes));
}

// Whether the double `f` is an int32 other than -0: its truncation, cut to
// 32 bits and converted back, is `f` again. fptosi.i64 is INT64_MIN for a NaN
// or a value outside the i64 range (mir_reference.md), a fraction does not
// survive the truncation, and an integral value outside int32 does not
// survive the cut, so each compares unequal; -0 compares equal to 0 and is
// refused by its bits.
Value* double_is_int32_bits(Builder& b, Value* f, Value* f_bits) {
    Value* back = b.build_sitofp_f64_i32(b.build_trunc_i32(b.build_fptosi_i64(f)));
    return b.build_and(b.build_eq(back, f), b.build_ne(f_bits, iconst64(b, kNegativeZeroBits)));
}

Value* double_is_int32(Builder& b, Value* f) {
    return double_is_int32_bits(b, f, b.build_bitcast_i64_f64(f));
}

// The address `slot` of the plain object at `ptr` is at: inline below
// BRONZE_ABI_OBJ_OVERFLOW_SLOT, else in the overflow block, whose Values
// start after its header.
Value* slot_address(Builder& b, Value* ptr, int64_t slot) {
    if (slot < kBronzeObjOverflowSlot) {
        return b.build_add(ptr, b.build_iconst_i64(kBronzeObjSlotsOffset + 8 * slot));
    }
    Value* block = b.build_and(with_alias_class(b.build_load(Type::i64(), ptr, kBronzeObjOverflowOffset),
                                                kShapeWordAliasClass),
                               iconst64(b, kPayloadMask));
    return b.build_add(block, b.build_iconst_i64(kBronzeHdrBytes + 8 * (slot - kBronzeObjOverflowSlot)));
}


}  // namespace

bool is_spec_il_op(BronzeOp op) {
    switch (op) {
        case BronzeOp::LoadShape:
        case BronzeOp::ShapeCell:
        case BronzeOp::PtrEq:
        case BronzeOp::ShapeIn:
        case BronzeOp::ShapeHasOwn:
        case BronzeOp::ShapeLacks:
        case BronzeOp::ShapeProto:
        case BronzeOp::IsObject:
        case BronzeOp::SlotLoad:
        case BronzeOp::SlotStore:
        case BronzeOp::IsI32:
        case BronzeOp::UnboxI32:
        case BronzeOp::UnboxF64:
        case BronzeOp::I32ToF64:
        case BronzeOp::AddWouldOvf:
        case BronzeOp::SubWouldOvf:
        case BronzeOp::MulWouldOvf:
        case BronzeOp::FnCodeIs:
        case BronzeOp::FnEnv:
        case BronzeOp::ArrayLength:
        case BronzeOp::StringLength:
        case BronzeOp::StringCharCodeAt:
        case BronzeOp::ElemLoad:
        case BronzeOp::ElemStore:
        case BronzeOp::InBounds:
        case BronzeOp::IsHole:
        case BronzeOp::IsUninit:
        case BronzeOp::IsArray:
        case BronzeOp::TypedLength:
        case BronzeOp::TypedLoad:
        case BronzeOp::TypedStore:
        case BronzeOp::TypedAtomic:
        case BronzeOp::FnNativeIs:
        case BronzeOp::MathFn:
            return true;
        default:
            return false;
    }
}

bool IlLowering::lower_spec_instruction(const BronzeInstruction& inst, Builder& b,
                                        std::unordered_map<uint32_t, Value*>& val_map, Value*& res_val) {
    std::vector<Value*> opd;
    opd.reserve(inst.operands.size());
    for (uint32_t id : inst.operands) {
        Value* v = get_val_by_id(id, b, val_map);
        if (v == nullptr) return inst_error(inst, "an operand of a speculation form is not defined here");
        opd.push_back(v);
    }
    auto need = [&](size_t n) {
        return opd.size() >= n ? true : inst_error(inst, "a speculation form with too few operands");
    };
    auto bits = [&](size_t i) { return ensure_type(opd[i], Type::i64(), b); };
    auto i32 = [&](size_t i) { return ensure_type(opd[i], Type::i32(), b); };

    switch (inst.op) {
        // ptr = load.shape %obj: the shape word at BRONZE_ABI_OBJ_SHAPE_OFFSET.
        //   xor rax, OBJECT_TAG<<48 ; mov rax, [rax+8]
        case BronzeOp::LoadShape: {
            if (!need(1)) return false;
            res_val = with_alias_class(
                b.build_load(Type::i64(), object_address(b, bits(0)), BRONZE_ABI_OBJ_SHAPE_OFFSET),
                kShapeWordAliasClass);
            if (auto* li = res_val->defining_instruction()) {
                li->set_non_trapping_load(true);
                li->set_non_moving_load(true);
            }
            return true;
        }
        // ptr = shape.cell <n>: word n of the module's shape cells, which only
        // the runtime writes (bronze_register_shape_cells, once).
        //   mov rax, [__bronze_shape_cells + delta + 8n]
        case BronzeOp::ShapeCell: {
            Value* cells = module_data_addr(b, std::string(kShapeCellsSymbol));
            res_val = with_alias_class(b.build_load(Type::i64(), cells, static_cast<int32_t>(inst.imm_i64 * 8)),
                                       kRuntimeWordAliasClass);
            return true;
        }
        // bool = ptr.eq %a, %b:  cmp ; sete
        case BronzeOp::PtrEq: {
            if (!need(2)) return false;
            res_val = b.build_eq(bits(0), bits(1));
            return true;
        }
        // bool = shape.in %shape, %c1, ..., %cn:  a compare per cell, or'd
        //   cmp ; sete ; cmp ; sete ; or ...
        case BronzeOp::ShapeIn: {
            if (!need(3)) return false;
            Value* shape = bits(0);
            Value* any = b.build_eq(shape, bits(1));
            for (size_t i = 2; i < opd.size(); ++i) any = b.build_or(any, b.build_eq(shape, bits(i)));
            res_val = any;
            return true;
        }
        // bool = shape.has_own %shape, <slot, write>, "k": the shape's
        // slot-key table (built by the runtime on the first ask), then its
        // entry for the slot against the key's index and the attribute bits
        // the access needs; the write form also wants the shape no prototype's.
        //   t = [shape+96] ; t == 0 ? t = bronze_shape_slot_keys(shape) (cold)
        //   e = [t + 8 + 8*slot] (for slot < MIN_SLOTS; else bounds-checked)
        //   r = (e & mask) == ((key_map[k] << SHIFT) | bits)
        case BronzeOp::ShapeHasOwn:
            if (!need(1)) return false;
            return lower_shape_has_own(inst, b, bits(0), res_val);
        case BronzeOp::ShapeLacks:
            if (!need(2)) return false;
            return lower_shape_lacks(inst, b, bits(0), bits(1), res_val);
        // dynamic = shape.proto %shape: the root's prototype Value, words
        // only the runtime writes.
        //   mov rax, [shape+24] ; mov rax, [rax+32]
        case BronzeOp::ShapeProto: {
            if (!need(1)) return false;
            Value* root = with_alias_class(b.build_load(Type::i64(), bits(0), BRONZE_ABI_SHAPE_ROOT_OFFSET),
                                           kRuntimeWordAliasClass);
            res_val = with_alias_class(b.build_load(Type::i64(), root, BRONZE_ABI_SHAPE_PROTO_OFFSET),
                                       kRuntimeWordAliasClass);
            return true;
        }
        // bool = is.object %v:  xor rax, OBJECT_TAG<<48 ; cmp rax, 1<<48 ; setb
        case BronzeOp::IsObject: {
            if (!need(1)) return false;
            res_val = is_object_address(b, object_address(b, bits(0)));
            return true;
        }
        // dynamic = slot.load %obj, <slot>: inline slot: one load at
        // ptr + 24 + 8*slot; overflow slot: the block word at ptr + 16,
        // masked, then the load at block + 8 + 8*(slot - 62). A double slot's
        // (kSlotLoadNumber) is loaded as the double and boxed as its bits,
        // canonical already (runtime/slot_repr.h), so an unbox is the double.
        case BronzeOp::SlotLoad: {
            if (!need(1)) return false;
            Value* addr = slot_address(b, object_address(b, bits(0)), inst.imm_i64 & ~kSlotLoadNumber);
            if ((inst.imm_i64 & kSlotLoadNumber) != 0) {
                res_val = b.build_bitcast_i64_f64(
                    with_alias_class(b.build_load(Type::f64(), addr, 0), kObjectSlotAliasClass));
                return true;
            }
            res_val = with_alias_class(b.build_load(Type::i64(), addr, 0), kObjectSlotAliasClass);
            return true;
        }
        // slot.store %obj, <slot>, %v: the store at slot.load's address, then
        // for a value above NUMBER_MAX the write barrier on that address.
        case BronzeOp::SlotStore: {
            if (!need(2)) return false;
            const bool no_barrier = (inst.imm_i64 & kSlotStoreNoBarrier) != 0;
            Value* addr = slot_address(b, object_address(b, bits(0)), inst.imm_i64 & ~kSlotStoreNoBarrier);
            Value* v = bits(1);
            const bool primitive = is_primitive_value(inst.operands[1]) || prop_lowering_.is_known_non_ref(v);
            prop_lowering_.store_value(b, addr, v, kObjectSlotAliasClass, !no_barrier && !primitive);
            return true;
        }
        // bool = is.i32 %v: an IEEE-754 double that is integral, in int32
        // range, and not -0 (Bronze stores every JS number as a double
        // <= kBronzeNumberMaxBits; non-Number tags are NaNs that fail back == f).
        case BronzeOp::IsI32: {
            if (!need(1)) return false;
            if (opd[0] && opd[0]->type() == Type::f64()) {
                res_val = double_is_int32(b, opd[0]);
                return true;
            }
            if (Value* f = boxed_f64_source(opd[0], b.current_block())) {
                res_val = double_is_int32(b, f);
                return true;
            }
            Value* v = bits(0);
            res_val = double_is_int32_bits(b, b.build_bitcast_f64_i64(v), v);
            return true;
        }
        // i32 = unbox.i32.unchecked %v: trunc_i32(fptosi_i64(bitcast v)),
        // matching IsI32's prefix opcode-for-opcode so GVN eliminates it.
        case BronzeOp::UnboxI32: {
            if (!need(1)) return false;
            if (opd[0] && opd[0]->type() == Type::f64()) {
                res_val = b.build_trunc_i32(b.build_fptosi_i64(opd[0]));
                return true;
            }
            if (Value* f = boxed_f64_source(opd[0], b.current_block())) {
                res_val = b.build_trunc_i32(b.build_fptosi_i64(f));
                return true;
            }
            res_val = b.build_trunc_i32(b.build_fptosi_i64(b.build_bitcast_f64_i64(bits(0))));
            return true;
        }
        // f64 = unbox.f64.unchecked %v: the bits as a double (movq).
        case BronzeOp::UnboxF64: {
            if (!need(1)) return false;
            // A box made of a double in this block (box.f64, a NUMBERS element) is
            // that double; stop at the current block so resume twins never reach
            // across a resume.point.
            if (Value* f = boxed_f64_source(opd[0], b.current_block())) {
                res_val = f;
                return true;
            }
            res_val = b.build_bitcast_f64_i64(bits(0));
            return true;
        }
        // f64 = i32.to_f64 %i: cvtsi2sd.
        case BronzeOp::I32ToF64: {
            if (!need(1)) return false;
            res_val = b.build_sitofp_f64_i32(i32(0));
            return true;
        }
        // bool = add/sub.would_ovf %a, %b: brass's 32-bit overflow flag
        // (add ; seto), the add's result itself unused.
        case BronzeOp::AddWouldOvf: {
            if (!need(2)) return false;
            res_val = b.build_sadd_overflow(i32(0), i32(1));
            return true;
        }
        case BronzeOp::SubWouldOvf: {
            if (!need(2)) return false;
            res_val = b.build_ssub_overflow(i32(0), i32(1));
            return true;
        }
        // bool = mul.would_ovf %a, %b: the 32-bit overflow flag, or a zero
        // product with a negative operand (-0):
        //   imul ; seto | (a*b == 0 & (a|b) < 0)
        // A constant factor k decides the -0 half: k > 0 never makes one (a
        // zero product needs a == 0, which is not negative), k < 0 makes one
        // exactly when a == 0, k == 0 when a < 0.
        case BronzeOp::MulWouldOvf: {
            if (!need(2)) return false;
            Value* a = i32(0);
            Value* c = i32(1);
            Value* zero = b.build_iconst_i32(0);
            const Instruction* ka = a->is_instruction() ? a->defining_instruction() : nullptr;
            const Instruction* kc = c->is_instruction() ? c->defining_instruction() : nullptr;
            if (ka != nullptr && ka->opcode() == Opcode::iconst_i32) {
                std::swap(a, c);
                std::swap(ka, kc);
            }
            if (kc != nullptr && kc->opcode() == Opcode::iconst_i32) {
                const int32_t k = kc->imm_i32();
                Value* ovf = b.build_smul_overflow(a, c);
                if (k > 0) {
                    res_val = ovf;
                } else {
                    res_val = b.build_or(ovf, k < 0 ? b.build_eq(a, zero) : b.build_slt(a, zero));
                }
                return true;
            }
            Value* minus_zero =
                b.build_and(b.build_eq(b.build_mul(a, c), zero), b.build_slt(b.build_or(a, c), zero));
            res_val = b.build_or(b.build_smul_overflow(a, c), minus_zero);
            return true;
        }
        // bool = fn.code_is %callee, @f: an object, of the function kind,
        // whose code word is f's entry (`__wrapper_f`, what create.func and
        // the function singletons store there). Branch-free: the header and
        // code reads go through a mapped block for a non-object.
        //   p = v ^ OBJECT_TAG<<48 ; obj = p < 2^48 ; base = obj ? p : blank
        //   r = obj & ([base] == FUNCTION<<16|OBJECT) & ([base+24] == &__wrapper_f)
        case BronzeOp::FnCodeIs: {
            if (!need(1)) return false;
            if (inst.index >= resolved_names_.size() || resolved_names_[inst.index].empty()) {
                return inst_error(inst, "fn.code_is names no function of the module");
            }
            Value* ptr = object_address(b, bits(0));
            Value* is_obj = is_object_address(b, ptr);
            Value* base = prop_lowering_.object_or_blank(b, ptr, is_obj);
            Value* hdr = with_alias_class(b.build_load(Type::i32(), base, 0), kShapeWordAliasClass);
            if (auto* hi = hdr->defining_instruction()) hi->set_non_trapping_load(true);
            Value* is_fn = b.build_eq(hdr, b.build_iconst_i32(kFunctionHeaderLow));
            const std::string& resolvedName = resolved_names_[inst.index];
            Value* is_f = nullptr;
            if (resolvedName.rfind("__bronze_host_generic_", 0) == 0) {
                Value* code =
                    with_alias_class(b.build_load(Type::i64(), base, kBronzeFnCodeOffset), kRuntimeWordAliasClass);
                if (auto* ci = code->defining_instruction()) ci->set_non_trapping_load(true);
                Value* expectedCode = b.build_call(resolvedName, Type::i64(), {});
                is_f = b.build_eq(code, expectedCode);
            } else {
                Value* code =
                    with_alias_class(b.build_load(Type::ptr(), base, kBronzeFnCodeOffset), kRuntimeWordAliasClass);
                if (auto* ci = code->defining_instruction()) ci->set_non_trapping_load(true);
                Value* expectedCode = b.build_func_addr("__wrapper_" + resolvedName);
                is_f = b.build_eq(code, expectedCode);
            }
            res_val = b.build_and(is_obj, b.build_and(is_fn, is_f));
            return true;
        }
        // dynamic = fn.env %callee: the environment word at
        // BRONZE_ABI_FN_ENV_OFFSET.  xor ; mov rax, [rax+32]
        case BronzeOp::FnEnv: {
            if (!need(1)) return false;
            res_val = with_alias_class(b.build_load(Type::i64(), object_address(b, bits(0)), kBronzeFnEnvOffset),
                                       kRuntimeWordAliasClass);
            if (auto* li = res_val->defining_instruction()) li->set_non_trapping_load(true);
            return true;
        }
        // i32 = array.length %arr: the length word.  xor ; mov eax, [rax+24]
        case BronzeOp::ArrayLength: {
            if (!need(1)) return false;
            res_val = non_trapping_array_header(b, Type::i32(), object_address(b, bits(0)), BRONZE_ABI_ARRAY_LENGTH_OFFSET);
            return true;
        }
        // dynamic = elem.load %arr, %i: the element word as stored (a hole
        // stays the HOLE value):
        // elem.load %arr, %i:
        //   data = ([p+40] & PAYLOAD) + ([p+32] << 3) + 8 ; mov [data + 8*i]
        case BronzeOp::ElemLoad: {
            if (!need(2)) return false;
            Value* ptr = object_address(b, bits(0));
            Value* data = spec_array_data(b, ptr);
            const bool is_num = (inst.imm_i64 & kElemLoadNumber) != 0;
            Value* loaded = b.build_load_indexed(is_num ? Type::f64() : Type::i64(), data, b.build_zext_i64(i32(1)),
                                                 8, 0);
            if (auto* li = loaded->defining_instruction()) li->set_alias_class(kBoxedElementAliasClass);
            res_val = is_num ? b.build_bitcast_i64_f64(loaded) : loaded;
            return true;
        }
        // elem.store %arr, %i, %v: the store at elem.load's address; for a
        // value that is no Number in its double form, the array's NUMBERS bit
        // cleared (bronze_abi_layout.h BRONZE_ABI_ARRAY_BIT_NUMBERS: generated
        // code that stores anything else clears it) and, for one that may be a
        // reference, the write barrier on the element's address.
        case BronzeOp::ElemStore: {
            if (!need(3)) return false;
            Value* ptr = object_address(b, bits(0));
            Value* idx = i32(1);
            Value* v = bits(2);
            const bool primitive = is_primitive_value(inst.operands[2]) || prop_lowering_.is_known_non_ref(v);
            const bool always_number = opd[2]->type() == Type::f64() || boxed_f64_source(v) != nullptr ||
                                       (inst.imm_i64 & kStoreNumber) != 0;
            // When `v` is directly an unboxed f64 (or its bitcast with no
            // NaN-canonicalizing select), store through an XMM register
            // directly instead of bitcasting to GPR: avoids cross-domain vmovq
            // and exposes matching f64 load/store pairs to brass vectorization.
            Value* direct_f64 = nullptr;
            if (opd[2]->type() == Type::f64()) {
                direct_f64 = opd[2];
            } else if (v->is_instruction() && v->defining_instruction()->parent() == b.current_block() &&
                       v->defining_instruction()->opcode() == Opcode::bitcast_i64_f64 &&
                       v->defining_instruction()->operand_count() >= 1 &&
                       v->defining_instruction()->operand(0)->type() == Type::f64()) {
                direct_f64 = v->defining_instruction()->operand(0);
            }
            auto emit_store = [&](Value* block, Value* data, Value* zidx) {
                if (always_number) {
                    if (direct_f64) {
                        Instruction* st = b.build_store_indexed(Type::f64(), data, zidx, 8, 0, direct_f64);
                        st->set_alias_class(kBoxedElementAliasClass);
                    } else {
                        prop_lowering_.store_value_indexed(b, data, zidx, 0, v, kBoxedElementAliasClass,
                                                           /*need_barrier=*/false);
                    }
                    return;
                }
                const auto forget_numbers = [ptr, block](Builder& bb) {
                    Value* word = array_header_load(bb, Type::i32(), ptr, BRONZE_ABI_ARRAY_BITS_OFFSET);
                    array_header_store(bb, Type::i32(), ptr, BRONZE_ABI_ARRAY_BITS_OFFSET,
                                       bb.build_and(word, bb.build_iconst_i32(~int32_t{BRONZE_ABI_ARRAY_BIT_NUMBERS})));
                    array_header_store(bb, Type::i32(), block, 0, bb.build_iconst_i32(kValueBlockHeaderLow));
                };
                prop_lowering_.store_value_indexed(b, data, zidx, 0, v, kBoxedElementAliasClass,
                                                   !primitive, forget_numbers);
            };
            if ((inst.imm_i64 & kStoreGrow) == 0) {
                Value* block = nullptr;
                Value* data = spec_array_data(b, ptr, &block);
                emit_store(block, data, b.build_zext_i64(idx));
                return true;
            }
            BasicBlock* cur = b.current_block();
            const std::string prefix = "elemgrow_" + std::to_string(cur->parent()->next_block_id());
            BasicBlock* bb_append_test = b.append_block(prefix + "_aptest");
            BasicBlock* bb_append = b.append_block(prefix + "_ap");
            BasicBlock* bb_store = b.append_block(prefix + "_store");
            BasicBlock* bb_slow = b.append_block(prefix + "_slow");
            BasicBlock* bb_done = b.append_block(prefix + "_done");
            bb_slow->set_cold();

            b.position_at_end(cur);
            Value* len = non_trapping_array_header(b, Type::i32(), ptr, BRONZE_ABI_ARRAY_LENGTH_OFFSET);
            b.build_br_if(b.build_ult(idx, len), bb_store, bb_append_test);

            b.position_at_end(bb_append_test);
            Value* cap = array_header_load(b, Type::i32(), ptr, BRONZE_ABI_ARRAY_CAPACITY_OFFSET);
            Value* head = array_header_load(b, Type::i32(), ptr, BRONZE_ABI_ARRAY_HEAD_OFFSET);
            Value* end = b.build_add(b.build_zext_i64(head), b.build_zext_i64(idx));
            b.build_br_if(b.build_ult(end, b.build_zext_i64(cap)), bb_append, bb_slow);

            b.position_at_end(bb_append);
            array_header_store(b, Type::i32(), ptr, BRONZE_ABI_ARRAY_LENGTH_OFFSET,
                               b.build_add(idx, b.build_iconst_i32(1)));
            b.build_br(bb_store);

            b.position_at_end(bb_store);
            {
                Value* block = nullptr;
                Value* data = spec_array_data(b, ptr, &block);
                emit_store(block, data, b.build_zext_i64(idx));
            }
            b.build_br(bb_done);

            b.position_at_end(bb_slow);
            b.build_call("bronze_array_push1", Type::i64(), {bits(0), v});
            b.build_br(bb_done);

            b.position_at_end(bb_done);
            return true;
        }
        // bool = in.bounds %i, %len: unsigned (cmp ; setb). Widened by a
        // span k: i >= 0 and i + k < len, in 64 bits.
        case BronzeOp::InBounds: {
            if (!need(2)) return false;
            if (inst.imm_i64 == 0) {
                res_val = b.build_ult(i32(0), i32(1));
                return true;
            }
            Value* x = b.build_sext_i64(i32(0));
            Value* last = b.build_add(x, iconst64(b, static_cast<uint64_t>(inst.imm_i64)));
            res_val = b.build_and(b.build_sge(x, iconst64(b, 0)), b.build_slt(last, b.build_sext_i64(i32(1))));
            return true;
        }
        // bool = is.hole %v: the word is BRONZE_ABI_HOLE_BITS.
        case BronzeOp::IsHole: {
            if (!need(1)) return false;
            res_val = b.build_eq(bits(0), iconst64(b, BRONZE_ABI_HOLE_BITS));
            return true;
        }
        // bool = is.uninit %v: the word is BRONZE_ABI_UNINITIALIZED_BITS.
        case BronzeOp::IsUninit: {
            if (!need(1)) return false;
            res_val = b.build_eq(bits(0), iconst64(b, BRONZE_ABI_UNINITIALIZED_BITS));
            return true;
        }
        // bool = is.array %v: an object whose header word is the Array's.
        // Branch-free, as fn.code_is: the header read goes through a mapped
        // block for a non-object.
        case BronzeOp::IsArray: {
            if (!need(1)) return false;
            Value* ptr = object_address(b, bits(0));
            Value* is_obj = is_object_address(b, ptr);
            Value* base = prop_lowering_.object_or_blank(b, ptr, is_obj);
            Value* hdr = with_alias_class(b.build_load(Type::i32(), base, 0), kShapeWordAliasClass);
            if (auto* hi = hdr->defining_instruction()) hi->set_non_trapping_load(true);
            res_val = b.build_and(is_obj, b.build_eq(hdr, b.build_iconst_i32(kArrayHeaderLow)));
            return true;
        }
        // i32 = typed.length %ta: the view header's length.  xor ; mov eax, [rax+68]
        case BronzeOp::TypedLength: {
            if (!need(1)) return false;
            res_val = non_trapping_header(
                b.build_load(Type::i32(), object_address(b, bits(0)), BRONZE_ABI_TA_LENGTH_OFFSET));
            return true;
        }
        // i32 = string.length %s: the StringHeader's UTF-16 length.
        case BronzeOp::StringLength: {
            if (!need(1)) return false;
            Value* text = b.build_and(bits(0), b.build_iconst_i64(static_cast<int64_t>(kPayloadMask)));
            res_val = non_trapping_header(b.build_load(Type::i32(), text, BRONZE_ABI_STRING_LENGTH_OFFSET));
            return true;
        }
        // f64|i32 = string.char_code_at %s, %i: bounds-checked UTF-16 code unit
        // with inline flat-Latin-1 fast path and cold View/UTF-16/OOB blocks.
        case BronzeOp::StringCharCodeAt: {
            if (!need(2)) return false;
            const bool want_i32 = inst.result_type == BronzeType::I32;
            BasicBlock* cur = b.current_block();
            Value* text = b.build_and(bits(0), iconst64(b, kPayloadMask));
            Value* idx64 = nullptr;
            if (opd[1]->type() == Type::f64()) {
                Value* d = opd[1];
                Value* raw_i64 = b.build_fptosi_i64(d);
                Value* is_ord = b.build_eq(d, d);
                idx64 = b.build_select(is_ord, raw_i64, iconst64(b, 0));
            } else {
                idx64 = b.build_zext_i64(i32(1));
            }
            Value* len = non_trapping_header(b.build_load(Type::i32(), text, BRONZE_ABI_STRING_LENGTH_OFFSET));

            const std::string p = "strcca_" + std::to_string(cur->parent()->next_block_id());
            BasicBlock* bb_in = b.append_block(p + "_in");
            BasicBlock* bb_latin1 = b.append_block(p + "_latin1");
            BasicBlock* bb_oob = b.append_block(p + "_oob");
            BasicBlock* bb_special = b.append_block(p + "_special");
            BasicBlock* bb_view = b.append_block(p + "_view");
            BasicBlock* bb_have_base = b.append_block(p + "_base");
            BasicBlock* bb_special_utf16 = b.append_block(p + "_utf16");
            BasicBlock* bb_special_latin1 = b.append_block(p + "_sp_lat1");
            BasicBlock* bb_merge = b.append_block(p + "_merge");
            bb_oob->set_cold();
            bb_special->set_cold();
            bb_view->set_cold();
            bb_have_base->set_cold();
            bb_special_utf16->set_cold();
            bb_special_latin1->set_cold();
            Value* base_param = b.add_block_param(bb_have_base, Type::i64());
            Value* merged_res = b.add_block_param(bb_merge, want_i32 ? Type::i32() : Type::f64());

            auto finish_unit = [&](Value* unit) -> Value* {
                Value* z64 = b.build_zext_i64(unit);
                return want_i32 ? b.build_trunc_i32(z64) : b.build_sitofp_f64_i64(z64);
            };

            b.position_at_end(cur);
            b.build_br_if(b.build_ult(idx64, b.build_zext_i64(len)), bb_in, {}, bb_oob, {});

            b.position_at_end(bb_in);
            Value* hdr0 = b.build_load(Type::i32(), text, 0);
            Value* str_flags = b.build_load(Type::i32(), text, BRONZE_ABI_STRING_FLAGS_OFFSET);
            Value* view_bit =
                b.build_and(hdr0, b.build_iconst_i32(static_cast<int32_t>(BRONZE_ABI_STRING_VIEW_BIT << 16)));
            Value* utf16_bit = b.build_and(str_flags, b.build_iconst_i32(BRONZE_ABI_STRING_UTF16_BIT));
            Value* special = b.build_or(view_bit, utf16_bit);
            b.build_br_if(b.build_eq(special, b.build_iconst_i32(0)), bb_latin1, {}, bb_special, {});

            b.position_at_end(bb_latin1);
            Value* ch = b.build_load(Type::i8(), b.build_add(text, idx64), BRONZE_ABI_STRING_DATA_OFFSET);
            b.build_br(bb_merge, {finish_unit(ch)});

            b.position_at_end(bb_oob);
            b.build_br(bb_merge,
                       {want_i32 ? b.build_iconst_i32(0)
                                 : b.build_bitcast_f64_i64(iconst64(b, BRONZE_ABI_CANONICAL_NAN_BITS))});

            b.position_at_end(bb_special);
            b.build_br_if(b.build_ne(view_bit, b.build_iconst_i32(0)), bb_view, {}, bb_have_base, {text});

            b.position_at_end(bb_view);
            Value* buf = b.build_and(b.build_load(Type::i64(), text, BRONZE_ABI_STRING_DATA_OFFSET),
                                     iconst64(b, kPayloadMask));
            b.build_br(bb_have_base, {buf});

            b.position_at_end(bb_have_base);
            b.build_br_if(b.build_ne(utf16_bit, b.build_iconst_i32(0)), bb_special_utf16, {},
                          bb_special_latin1, {});

            b.position_at_end(bb_special_utf16);
            Value* u16 = b.build_load(Type::i16(), b.build_add(base_param, b.build_shl(idx64, iconst64(b, 1))),
                                      BRONZE_ABI_STRING_DATA_OFFSET);
            b.build_br(bb_merge, {finish_unit(u16)});

            b.position_at_end(bb_special_latin1);
            Value* u8 = b.build_load(Type::i8(), b.build_add(base_param, idx64), BRONZE_ABI_STRING_DATA_OFFSET);
            b.build_br(bb_merge, {finish_unit(u8)});

            b.position_at_end(bb_merge);
            res_val = merged_res;
            return true;
        }
        // f64|i32 = typed.load %ta, %i, <kind>: the element at the view's data
        // address (its buffer's bytes plus its byte offset, il_view_stubs.cpp
        // view_data), as the kind reads (view_element_load): movss + cvtss2sd,
        // movsd, mov, or a byte load widened.
        case BronzeOp::TypedLoad: {
            if (!need(2)) return false;
            const auto kind = static_cast<int>(inst.imm_i64);
            if (kind > BRONZE_ABI_TA_KIND_FLOAT64) return inst_error(inst, "typed.load of an element kind it has no form for");
            res_val = view_element_load(b, view_data(b, object_address(b, bits(0))), b.build_zext_i64(i32(1)), kind);
            return true;
        }
        // typed.store %ta, %i, %v, <kind>: the store at typed.load's address,
        // converted as the kind takes it (view_element_store).
        case BronzeOp::TypedStore: {
            if (!need(3)) return false;
            const auto kind = static_cast<int>(inst.imm_i64);
            if (kind > BRONZE_ABI_TA_KIND_FLOAT64) return inst_error(inst, "typed.store of an element kind it has no form for");
            Value* data = view_data(b, object_address(b, bits(0)));
            Value* idx64 = b.build_zext_i64(i32(1));
            if (kind == BRONZE_ABI_TA_KIND_UINT8CLAMPED) {
                Value* iv = nullptr;
                if (opd[2]->type() == Type::i32()) {
                    iv = opd[2];
                } else if (opd[2]->type() == Type::f64() && opd[2]->is_instruction()) {
                    const Instruction* d2 = opd[2]->defining_instruction();
                    if (d2 && d2->opcode() == Opcode::sitofp_f64_i32 && d2->operand_count() == 1 &&
                        d2->operand(0) && d2->operand(0)->type() == Type::i32()) {
                        iv = d2->operand(0);
                    }
                }
                if (iv) {
                    Value* zero = b.build_iconst_i32(0);
                    Value* c255 = b.build_iconst_i32(255);
                    Value* hi = b.build_select(b.build_sgt(iv, c255), c255, iv);
                    Value* clamped = b.build_select(b.build_slt(hi, zero), zero, hi);
                    with_alias_class(b.build_store_indexed(Type::i8(), data, idx64, 1, clamped),
                                     kTypedElementAliasClass);
                    return true;
                }
            }
            const bool f64 = kind == BRONZE_ABI_TA_KIND_FLOAT32 || kind == BRONZE_ABI_TA_KIND_FLOAT64 ||
                             kind == BRONZE_ABI_TA_KIND_UINT8CLAMPED;
            view_element_store(b, data, idx64, kind, f64 ? ensure_type(opd[2], Type::f64(), b) : i32(2));
            return true;
        }
        // f64|i32|void = typed.atomic %ta, %i[, %v[, %rep]], <encoded>:
        // sequentially-consistent CPU atomic on an Int32Array or Uint32Array element.
        case BronzeOp::TypedAtomic: {
            const int subop = static_cast<int>((inst.imm_i64 >> 4) & 0xF);
            if (subop == 9) {
                b.build_cpu_pause();
                return true;
            }
            const int kind = static_cast<int>(inst.imm_i64 & 0xF);
            if (kind != BRONZE_ABI_TA_KIND_INT32 && kind != BRONZE_ABI_TA_KIND_UINT32) {
                return inst_error(inst, "typed.atomic requires Int32 or Uint32 element kind");
            }
            const size_t want = subop == 0 ? 2 : (subop == 8 ? 4 : 3);
            if (!need(want)) return false;
            Value* data = view_data(b, object_address(b, bits(0)));
            Value* addr = b.build_add(data, b.build_shl(b.build_zext_i64(i32(1)), iconst64(b, 2)));
            if (subop == 1) {
                b.build_atomic_store(Type::i32(), addr, i32(2));
                return true;
            }
            Value* old = nullptr;
            switch (subop) {
                case 0: old = b.build_atomic_load(Type::i32(), addr); break;
                case 2: old = b.build_atomic_add(Type::i32(), addr, i32(2)); break;
                case 3: old = b.build_atomic_sub(Type::i32(), addr, i32(2)); break;
                case 4: old = b.build_atomic_and(Type::i32(), addr, i32(2)); break;
                case 5: old = b.build_atomic_or(Type::i32(), addr, i32(2)); break;
                case 6: old = b.build_atomic_xor(Type::i32(), addr, i32(2)); break;
                case 7: old = b.build_atomic_xchg(Type::i32(), addr, i32(2)); break;
                case 8: old = b.build_atomic_cmpxchg(Type::i32(), addr, i32(2), i32(3)); break;
                default: return inst_error(inst, "typed.atomic unknown subop");
            }
            res_val = (kind == BRONZE_ABI_TA_KIND_UINT32)
                          ? b.build_sitofp_f64_i64(b.build_zext_i64(old))
                          : old;
            return true;
        }
        // bool = fn.native_is %f, <intrinsic>: fn.code_is against the
        // runtime's exported native (`callee_name`) instead of a module
        // function's wrapper.
        case BronzeOp::FnNativeIs: {
            if (!need(1)) return false;
            if (inst.callee_name.empty()) return inst_error(inst, "fn.native_is names no intrinsic");
            Value* ptr = object_address(b, bits(0));
            Value* is_obj = is_object_address(b, ptr);
            Value* base = prop_lowering_.object_or_blank(b, ptr, is_obj);
            Value* is_fn = b.build_eq(b.build_load(Type::i32(), base, 0), b.build_iconst_i32(kFunctionHeaderLow));
            Value* code = b.build_load(Type::ptr(), base, kBronzeFnCodeOffset);
            Value* is_f = b.build_eq(code, b.build_func_addr(inst.callee_name));
            res_val = b.build_and(is_obj, b.build_and(is_fn, is_f));
            return true;
        }
        // math.<intrinsic>: one instruction where the machine has it, else
        // the runtime's f64 kernel, the same function the native calls.
        case BronzeOp::MathFn:
            return lower_math_fn(inst, b, opd, res_val);
        default:
            return inst_error(inst, "not a speculation form");
    }
}

// The kernels below are the ones the natives themselves call
// (runtime/builtin_math.cpp), so S and G compute the same bits.
bool IlLowering::lower_math_fn(const BronzeInstruction& inst, Builder& b, const std::vector<Value*>& opd,
                               Value*& res_val) {
    // il::Intrinsic, in its order.
    enum : int64_t { kAbs, kFloor, kCeil, kRound, kSqrt, kMin, kMax, kImul, kClz32, kTrunc, kSign, kFround,
                     kSin, kCos, kTan, kAsin, kAcos, kAtan, kAtan2, kExp, kLog,
                     kNumberIsFinite, kNumberIsNaN, kGlobalIsFinite, kGlobalIsNaN, kArrayIsArray };
    const size_t arity = (inst.imm_i64 == kMin || inst.imm_i64 == kMax || inst.imm_i64 == kImul ||
                          inst.imm_i64 == kAtan2) ? 2 : 1;
    if (opd.size() != arity) return inst_error(inst, "math with the wrong number of operands");
    if (inst.imm_i64 == kArrayIsArray) {
        Value* val = ensure_type(opd[0], Type::i64(), b);
        Value* ptr = object_address(b, val);
        Value* is_obj = is_object_address(b, ptr);
        constexpr int32_t kProxyHeaderLow = (BRONZE_ABI_OBJ_FLAGS_PROXY << 16) | BRONZE_ABI_TAG_OBJECT;

        BasicBlock* cur = b.current_block();
        const std::string p = "isarray_" + std::to_string(cur->parent()->next_block_id());
        BasicBlock* bb_obj = b.append_block(p + "_obj");
        BasicBlock* bb_other = b.append_block(p + "_other");
        BasicBlock* bb_proxy = b.append_block(p + "_proxy");
        BasicBlock* bb_proto = b.append_block(p + "_proto");
        BasicBlock* bb_merge = b.append_block(p + "_merge");
        bb_proxy->set_cold();
        Value* merge_ans = b.add_block_param(bb_merge, Type::i32());

        b.position_at_end(cur);
        b.build_br_if(is_obj, bb_obj, {}, bb_merge, {b.build_iconst_i32(0)});

        b.position_at_end(bb_obj);
        Value* hdr = b.build_load(Type::i32(), ptr, 0);
        Value* is_arr = b.build_eq(hdr, b.build_iconst_i32(kArrayHeaderLow));
        b.build_br_if(is_arr, bb_merge, {b.build_iconst_i32(1)}, bb_other, {});

        b.position_at_end(bb_other);
        Value* is_proxy = b.build_eq(hdr, b.build_iconst_i32(kProxyHeaderLow));
        b.build_br_if(is_proxy, bb_proxy, {}, bb_proto, {});

        b.position_at_end(bb_proxy);
        Value* prox = b.build_and(b.build_call("bronze_rt_is_array", Type::i32(), {val}), b.build_iconst_i32(1));
        b.build_br(bb_merge, {prox});

        b.position_at_end(bb_proto);
        Module* mod = cur->parent()->parent();
        Value* tls = (mod && mod->pinned_tls_register()) ? b.build_pinned_tls_read()
                                                         : b.build_call("bronze_tls_block_addr", Type::i64(), {});
        Value* arr_proto = b.build_load(Type::i64(), tls, BRONZE_TLS_ARRAY_PROTO_BITS_OFF);
        b.build_br(bb_merge, {b.build_eq(val, arr_proto)});

        b.position_at_end(bb_merge);
        res_val = merge_ans;
        return true;
    }
    if (inst.imm_i64 == kNumberIsFinite || inst.imm_i64 == kNumberIsNaN) {
        Value* raw = opd[0];
        if (raw->type() == Type::i32()) {
            res_val = b.build_iconst_i32(inst.imm_i64 == kNumberIsFinite ? 1 : 0);
            return true;
        }
        if (raw->type() == Type::f64()) {
            if (inst.imm_i64 == kNumberIsFinite) {
                Value* bits = b.build_bitcast_i64_f64(raw);
                Value* exp_mask = iconst64(b, 0x7FF0000000000000ULL);
                res_val = b.build_ne(b.build_and(bits, exp_mask), exp_mask);
            } else {
                res_val = b.build_ne(raw, raw);
            }
            return true;
        }
        Value* v = ensure_type(raw, Type::i64(), b);
        if (inst.imm_i64 == kNumberIsFinite) {
            Value* exp_mask = iconst64(b, 0x7FF0000000000000ULL);
            res_val = b.build_ne(b.build_and(v, exp_mask), exp_mask);
            return true;
        }
        Value* is_f64 = b.build_ule(v, iconst64(b, kBronzeNumberMaxBits));
        Value* safe_bits = b.build_select(is_f64, v, iconst64(b, 0));
        Value* f = b.build_bitcast_f64_i64(safe_bits);
        res_val = b.build_and(is_f64, b.build_ne(f, f));
        return true;
    }
    if (inst.imm_i64 == kImul) {
        res_val = b.build_mul(ensure_type(opd[0], Type::i32(), b), ensure_type(opd[1], Type::i32(), b));
        return true;
    }
    if (inst.imm_i64 == kClz32) {
        res_val = b.build_clz(ensure_type(opd[0], Type::i32(), b));
        return true;
    }
    if ((inst.imm_i64 == kMin || inst.imm_i64 == kMax) && inst.result_type == BronzeType::I32) {
        Value* xi = ensure_type(opd[0], Type::i32(), b);
        Value* yi = ensure_type(opd[1], Type::i32(), b);
        Value* cond = (inst.imm_i64 == kMin) ? b.build_slt(xi, yi) : b.build_sgt(xi, yi);
        res_val = b.build_select(cond, xi, yi);
        return true;
    }
    Value* x = ensure_type(opd[0], Type::f64(), b);
    Value* y = arity == 2 ? ensure_type(opd[1], Type::f64(), b) : nullptr;
    auto kernel = [&](const char* name) {
        res_val = y != nullptr ? b.build_call(name, Type::f64(), {x, y}) : b.build_call(name, Type::f64(), {x});
        return true;
    };
    auto emit_minmax = [&](bool is_min) {
        BasicBlock* cur = b.current_block();
        const std::string p = (is_min ? "min_" : "max_") + std::to_string(cur->parent()->next_block_id());
        BasicBlock* bb_check_y = b.append_block(p + "_y");
        BasicBlock* bb_eq_or_nan = b.append_block(p + "_eqnan");
        BasicBlock* bb_eq = b.append_block(p + "_eq");
        BasicBlock* bb_nan = b.append_block(p + "_nan");
        BasicBlock* bb_merge = b.append_block(p + "_merge");
        bb_eq_or_nan->set_cold();
        bb_eq->set_cold();
        bb_nan->set_cold();
        Value* res = b.add_block_param(bb_merge, Type::f64());

        b.position_at_end(cur);
        Value* take_x = is_min ? b.build_slt(x, y) : b.build_sgt(x, y);
        b.build_br_if(take_x, bb_merge, {x}, bb_check_y, {});

        b.position_at_end(bb_check_y);
        Value* take_y = is_min ? b.build_sgt(x, y) : b.build_slt(x, y);
        b.build_br_if(take_y, bb_merge, {y}, bb_eq_or_nan, {});

        b.position_at_end(bb_eq_or_nan);
        b.build_br_if(b.build_eq(x, y), bb_eq, bb_nan);

        b.position_at_end(bb_eq);
        Value* is_neg_zero_x = b.build_eq(b.build_bitcast_i64_f64(x),
                                          iconst64(b, uint64_t{1} << 63));
        Value* eq_res = is_min ? b.build_select(is_neg_zero_x, x, y) : b.build_select(is_neg_zero_x, y, x);
        b.build_br(bb_merge, {eq_res});

        b.position_at_end(bb_nan);
        b.build_br(bb_merge, {b.build_bitcast_f64_i64(iconst64(b, BRONZE_ABI_CANONICAL_NAN_BITS))});

        b.position_at_end(bb_merge);
        res_val = res;
        return true;
    };
    switch (inst.imm_i64) {
        case kAbs: res_val = b.build_fabs_f64(x); return true;
        case kFloor: res_val = b.build_floor_f64(x); return true;
        case kCeil: res_val = b.build_ceil_f64(x); return true;
        case kSqrt: res_val = b.build_sqrt_f64(x); return true;
        case kTrunc: {
            Value* bits = box_f64_bits(b, x);
            Value* is_neg = b.build_slt(bits, iconst64(b, 0));
            res_val = b.build_select(is_neg, b.build_ceil_f64(x), b.build_floor_f64(x));
            return true;
        }
        case kSign: {
            Value* zero = b.build_fconst_f64(0.0);
            Value* is_lt = b.build_slt(x, zero);
            Value* is_gt = b.build_sgt(x, zero);
            Value* s = b.build_select(is_gt, b.build_fconst_f64(1.0), x);
            res_val = b.build_select(is_lt, b.build_fconst_f64(-1.0), s);
            return true;
        }
        case kFround:
            res_val = b.build_fpext_f64_f32(b.build_fptrunc_f32_f64(x));
            return true;
        case kRound: {
            // Exact ECMA-262 §21.3.2.28 Math.round(x): ties toward +Infinity,
            // preserving -0.0, NaN, ±Inf, and avoiding 0.49999999999999994 + 0.5 == 1.0.
            Value* bits = box_f64_bits(b, x);
            Value* sign_bit = b.build_and(bits, iconst64(b, uint64_t{1} << 63));
            Value* is_neg = b.build_ne(sign_bit, iconst64(b, 0));
            Value* mag = b.build_and(bits, iconst64(b, 0x7FFFFFFFFFFFFFFFULL));
            Value* exp = b.build_lshr(mag, iconst64(b, 52));
            Value* mant = b.build_and(bits, iconst64(b, 0x000FFFFFFFFFFFFFULL));

            Value* zero64 = iconst64(b, 0);
            Value* neg_zero = iconst64(b, uint64_t{1} << 63);
            Value* pos_one = iconst64(b, 0x3FF0000000000000ULL);
            Value* neg_one = iconst64(b, 0xBFF0000000000000ULL);

            Value* is_zero_or_large = b.build_or(b.build_eq(mag, zero64),
                                                 b.build_uge(exp, iconst64(b, 1075)));
            Value* is_lt_half = b.build_ult(exp, iconst64(b, 1022));
            Value* lt_half_res = b.build_select(is_neg, neg_zero, zero64);

            Value* is_half_to_one = b.build_eq(exp, iconst64(b, 1022));
            Value* neg_half_res = b.build_select(b.build_eq(mant, zero64), neg_zero, neg_one);
            Value* half_to_one_res = b.build_select(is_neg, neg_half_res, pos_one);

            Value* is_mid = b.build_and(b.build_uge(exp, iconst64(b, 1023)),
                                        b.build_ult(exp, iconst64(b, 1075)));
            Value* k = b.build_select(is_mid, b.build_sub(iconst64(b, 1075), exp), iconst64(b, 1));
            Value* ulp = b.build_shl(iconst64(b, 1), k);
            Value* half_ulp = b.build_shl(iconst64(b, 1), b.build_sub(k, iconst64(b, 1)));
            Value* frac_mask = b.build_sub(ulp, iconst64(b, 1));
            Value* frac_bits = b.build_and(bits, frac_mask);
            Value* trunc_bits = b.build_and(bits, b.build_not(frac_mask));
            Value* round_away = b.build_select(is_neg, b.build_ugt(frac_bits, half_ulp),
                                               b.build_uge(frac_bits, half_ulp));
            Value* mid_res = b.build_select(round_away, b.build_add(trunc_bits, ulp), trunc_bits);

            Value* r_bits = b.build_select(
                is_zero_or_large, bits,
                b.build_select(is_lt_half, lt_half_res,
                               b.build_select(is_half_to_one, half_to_one_res, mid_res)));
            res_val = b.build_bitcast_f64_i64(r_bits);
            return true;
        }
        case kMin: return emit_minmax(/*is_min=*/true);
        case kMax: return emit_minmax(/*is_min=*/false);
        case kSin: return kernel("brass_sin_f64");
        case kCos: return kernel("brass_cos_f64");
        case kTan: return kernel("bronze_math_tan_f64");
        case kAsin: return kernel("bronze_math_asin_f64");
        case kAcos: return kernel("bronze_math_acos_f64");
        case kAtan: return kernel("bronze_math_atan_f64");
        case kAtan2: return kernel("bronze_math_atan2_f64");
        case kExp: return kernel("bronze_math_exp_f64");
        case kLog: return kernel("bronze_math_log_f64");
        case kGlobalIsFinite: {
            Value* bits = b.build_bitcast_i64_f64(x);
            Value* exp_mask = iconst64(b, 0x7FF0000000000000ULL);
            res_val = b.build_ne(b.build_and(bits, exp_mask), exp_mask);
            return true;
        }
        case kGlobalIsNaN:
            res_val = b.build_ne(x, x);
            return true;
        default: return inst_error(inst, "math names no intrinsic");
    }
}

}  // namespace il2mir
