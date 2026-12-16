#include "opt/redundancy/tests.h"

#include "abi/bronze_abi.h"
#include "opt/core/shape_key.h"

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <utility>

namespace bronze::opt::redundancy {

namespace {

using il::Op;
using il::Type;

// What a value's definition alone says about its tag.
enum class DefTag : uint8_t {
    Unknown,
    Object,     // a fresh object, array or closure
    Nullish,    // the undefined or null constant
    Int32,      // the box of an i32: a Number holding an int32
    Number,     // the box of an f64: a Number, in whichever box
    Primitive,  // the box of a bool or a string
};

DefTag tagByDefinition(const ValueView& values, ValueId v) {
    const il::Instruction* d = values.def(v);
    if (d == nullptr) return DefTag::Unknown;
    switch (d->op) {
        case Op::CreateObject:
        case Op::CreateArray:
        case Op::ObjectLiteral:
        case Op::ArrayLiteral:
        case Op::CreateThis:
        case Op::CreateFunction:
            return DefTag::Object;
        case Op::ConstUndefined:
        case Op::ConstNull:
            return DefTag::Nullish;
        case Op::Box:
            switch (d->boxType) {
                case Type::I32: return DefTag::Int32;
                case Type::F64: return DefTag::Number;
                case Type::Bool:
                case Type::Str: return DefTag::Primitive;
                default: return DefTag::Unknown;
            }
        // Under `is.dense_array` with kDenseNumbers: a Number in double form.
        case Op::ElemLoad:
            return (d->immI32 & il::kElemLoadNumber) != 0 ? DefTag::Number : DefTag::Unknown;
        // A double slot's read (il_op.h SlotLoad, `number`).
        case Op::SlotLoad:
            return d->boxType == Type::F64 ? DefTag::Number : DefTag::Unknown;
        default:
            return DefTag::Unknown;
    }
}

// The subject is certainly not a heap object.
bool knownNotObject(const FactEnv& facts, DefTag def, ValueId x) {
    if (def != DefTag::Unknown && def != DefTag::Object) return true;
    if (facts.known(FactKind::Object, x) == false) return true;
    const ValueTag tag = facts.tagOf(x);
    if (tag == ValueTag::I32 || tag == ValueTag::Number || tag == ValueTag::Nullish) return true;
    return facts.known(FactKind::Hole, x) == true;
}

bool knownObject(const FactEnv& facts, DefTag def, ValueId x) {
    return def == DefTag::Object || facts.isObject(x);
}

// The answer of `fact` when the facts hold one, else of `fallback`.
std::optional<bool> either(std::optional<bool> fact, std::optional<bool> fallback) {
    return fact ? fact : fallback;
}

std::optional<bool> isObjectTest(const FactEnv& facts, DefTag def, ValueId x) {
    if (knownObject(facts, def, x)) return true;
    if (knownNotObject(facts, def, x)) return false;
    return std::nullopt;
}

std::optional<bool> isI32Test(const FactEnv& facts, DefTag def, const ValueView& values, ValueId x) {
    if (const auto k = facts.known(FactKind::I32, x)) return k;
    if (values.defIs(x, Op::I32ToF64) != nullptr) return true;
    if (const il::Instruction* bx = values.defIs(x, Op::Box);
        bx != nullptr && bx->boxType == Type::F64 && bx->operands.size() == 1) {
        if (values.defIs(bx->operands[0], Op::I32ToF64) != nullptr) return true;
        if (const auto k = facts.known(FactKind::I32, bx->operands[0])) return k;
    }
    if (const il::Instruction* u = values.defIs(x, Op::UnboxF64);
        u != nullptr && u->operands.size() == 1) {
        if (const auto k = facts.known(FactKind::I32, u->operands[0])) return k;
    }
    if (def == DefTag::Int32) return true;
    if (def == DefTag::Primitive || def == DefTag::Nullish) return false;
    if (knownObject(facts, def, x) || facts.known(FactKind::Nullish, x) == true ||
        facts.known(FactKind::Hole, x) == true) {
        return false;
    }
    return std::nullopt;
}

// `is.number` matches any JS Number value: Bronze encodes both f64 and i32
// boxes as IEEE-754 doubles (encoding.cpp), so Int32 is also a Number.
std::optional<bool> isNumberTest(const FactEnv& facts, DefTag def, ValueId x) {
    if (const auto k = facts.known(FactKind::Number, x)) return k;
    if (def == DefTag::Number || def == DefTag::Int32 || facts.isI32(x)) return true;
    if (def == DefTag::Primitive || def == DefTag::Nullish) return false;
    if (knownObject(facts, def, x) || facts.known(FactKind::Nullish, x) == true ||
        facts.known(FactKind::Hole, x) == true) {
        return false;
    }
    return std::nullopt;
}

std::optional<bool> isNullishTest(const FactEnv& facts, DefTag def, ValueId x) {
    if (const auto k = facts.known(FactKind::Nullish, x)) return k;
    if (def == DefTag::Nullish) return true;
    if (def != DefTag::Unknown) return false;
    if (knownObject(facts, def, x) || facts.isI32(x) || facts.isNumber(x) ||
        facts.known(FactKind::Hole, x) == true) {
        return false;
    }
    return std::nullopt;
}

// Only `elem.load` produces the hole, so any value with a known tag or a
// defining constant, box or allocation is not it.
std::optional<bool> isHoleTest(const FactEnv& facts, DefTag def, ValueId x) {
    if (const auto k = facts.known(FactKind::Hole, x)) return k;
    if (def != DefTag::Unknown) return false;
    if (facts.tagOf(x) != ValueTag::Unknown) return false;
    return std::nullopt;
}

std::optional<bool> fnCodeTest(const FactEnv& facts, const ValueView& values, DefTag def,
                               const il::Instruction& inst) {
    const ValueId x = inst.operands[0];
    if (const auto k = facts.known(FactKind::Callee, x, inst.calleeIndex)) return k;
    // A closure or resolved function ref runs the code it points at.
    if (const il::Instruction* d = values.defIs(x, Op::CreateFunction)) return d->calleeIndex == inst.calleeIndex;
    if (const il::Instruction* d = values.defIs(x, Op::FunctionRef)) return d->calleeIndex == inst.calleeIndex;
    if (knownNotObject(facts, def, x)) return false;
    return std::nullopt;
}

// The cells shape word `loadId` (the `load.shape` `load`) may be: what the
// facts say of the word, met with what they say of the object when the load
// still reads the present shape (the table entry of the load dies at any
// write of Shapes, so finding the load itself there means the shape it read
// is the shape now).
std::optional<std::vector<uint32_t>> shapeSetOfLoad(const il::Instruction& load, ValueId loadId,
                                                   const FactEnv& facts, const ExprTable& exprs) {
    std::optional<std::vector<uint32_t>> word = facts.shapeSet(loadId);
    if (exprs.lookup(exprKeyOf(load)).value != loadId) return word;
    std::optional<std::vector<uint32_t>> object = facts.shapeSet(load.operands[0]);
    if (!word) return object;
    if (!object) return word;
    std::vector<uint32_t> both;
    std::set_intersection(word->begin(), word->end(), object->begin(), object->end(), std::back_inserter(both));
    return both;
}

// `ptr.eq (load.shape x), (shape.cell n)` either way round, answered by the
// shape fact about x when the load still reads the present shape.
std::optional<bool> ptrEqTest(const il::Instruction& inst, const FactEnv& facts, const ExprTable& exprs,
                              const ValueView& values) {
    const ValueId a = inst.operands[0];
    const ValueId b = inst.operands[1];
    for (int flip = 0; flip < 2; ++flip) {
        const ValueId loadId = flip ? b : a;
        const ValueId cellId = flip ? a : b;
        const il::Instruction* load = values.defIs(loadId, Op::LoadShape);
        const il::Instruction* cell = values.defIs(cellId, Op::ShapeCell);
        if (load == nullptr || cell == nullptr || load->operands.size() != 1) continue;
        const std::optional<std::vector<uint32_t>> set = shapeSetOfLoad(*load, loadId, facts, exprs);
        if (!set) return facts.known(FactKind::Shape, loadId, cell->immI32);
        const auto c = static_cast<uint32_t>(cell->immI32);
        if (std::find(set->begin(), set->end(), c) == set->end()) return false;
        if (set->size() == 1) return true;
        return facts.known(FactKind::Shape, loadId, cell->immI32);
    }
    return facts.known(FactKind::PtrEq, a, b);
}

// `shape.in (load.shape x), (shape.cell n1), ...`: true when every shape
// the word may be is among the cells, false when none is.
std::optional<bool> shapeInTest(const il::Instruction& inst, const FactEnv& facts, const ExprTable& exprs,
                                const ValueView& values) {
    const il::Instruction* load = values.defIs(inst.operands[0], Op::LoadShape);
    if (load == nullptr || load->operands.size() != 1) return std::nullopt;
    std::vector<uint32_t> cells;
    for (size_t i = 1; i < inst.operands.size(); ++i) {
        const il::Instruction* cell = values.defIs(inst.operands[i], Op::ShapeCell);
        if (cell == nullptr) return std::nullopt;
        cells.push_back(static_cast<uint32_t>(cell->immI32));
    }
    bool none = true;
    for (uint32_t c : cells) {
        if (facts.known(FactKind::Shape, inst.operands[0], c) != false) none = false;
    }
    if (none) return false;
    const std::optional<std::vector<uint32_t>> set = shapeSetOfLoad(*load, inst.operands[0], facts, exprs);
    if (!set) return std::nullopt;
    bool all = true;
    bool any = false;
    for (uint32_t c : *set) {
        const bool in = std::find(cells.begin(), cells.end(), c) != cells.end();
        all = all && in;
        any = any || in;
    }
    if (all) return true;
    if (!any) return false;
    return std::nullopt;
}

std::pair<ValueId, int32_t> offsetOf(const ValueView& values, ValueId v) {
    return offsetForm(v, [&](ValueId x) { return values.def(x); });
}

template <typename DefOf>
bool affineSubCheck(const FactEnv& facts, const il::Instruction& addInst, ValueId inv, ValueId len,
                    const DefOf& defOf) {
    for (int side = 0; side < 2; ++side) {
        const ValueId i = addInst.operands[side];
        const ValueId base = addInst.operands[1 - side];
        for (ValueId limit : facts.inBoundsLimits(i)) {
            if ((facts.known(FactKind::NoOvf, base, 0, i) == true ||
                 facts.affineSpanFits(base, limit, kNoValue, defOf)) &&
                facts.affineSubSpanFits(base, inv, limit, len, defOf)) {
                return true;
            }
        }
    }
    return false;
}

// `in.bounds x, n, +span`: a test of the same x and n answers a plain one; an
// InRange fact about x's base answers any whose offsets it covers; a non-negative
// bounded index is answered by a dominating ConstBound fact on n.
std::optional<bool> inBoundsTest(const il::Instruction& inst, const FactEnv& facts, const ValueView& values) {
    const ValueId x = inst.operands[0];
    const ValueId n = inst.operands[1];
    auto defOf = [&](ValueId v) { return values.def(v); };
    if (inst.immI32 == 0) {
        if (const auto k = facts.known(FactKind::InBounds, x, 0, n)) return k;
    }
    const auto [base, c] = offsetOf(values, x);
    if (static_cast<int64_t>(c) + inst.immI32 <= INT32_MAX && facts.inRange(base, n, c, c + inst.immI32)) {
        return true;
    }
    std::optional<int32_t> upper = constNonNegUpperBound(values, x);
    if (!upper) upper = facts.constUpperBound(x, defOf);
    if (upper) {
        const int64_t need = static_cast<int64_t>(*upper) + inst.immI32;
        if (need >= 0 && need <= INT32_MAX && facts.constInBounds(n, static_cast<int32_t>(need))) {
            return true;
        }
    }
    if (inst.immI32 == 0) {
        const il::Instruction* dx = values.def(x);
        if (dx != nullptr && dx->type == Type::I32 && dx->operands.size() == 2) {
            if (dx->op == Op::Add) {
                for (int side = 0; side < 2; ++side) {
                    const ValueId i = dx->operands[side];
                    const ValueId addBase = dx->operands[1 - side];
                    for (ValueId limit : facts.inBoundsLimits(i)) {
                        if (facts.affineSpanFits(addBase, limit, n, defOf)) return true;
                    }
                }
            } else if (dx->op == Op::Sub) {
                const il::Instruction* dt = values.def(dx->operands[0]);
                if (dt != nullptr && dt->op == Op::Add && dt->type == Type::I32 && dt->operands.size() == 2) {
                    if (affineSubCheck(facts, *dt, dx->operands[1], n, defOf)) return true;
                }
            }
        }
    }
    return std::nullopt;
}

struct I32Interval {
    int64_t lo = 0;
    int64_t hi = 0;
};

// Conservative static [lo, hi] interval for an i32 IL value derived from
// constants, narrow typed-array loads, char codes, lengths, and non-overflowing
// arithmetic/bitops. Used to eliminate redundant overflow and bounds checks.
std::optional<I32Interval> i32Interval(const ValueView& values, ValueId v, int depth = 0) {
    if (depth > 8) return std::nullopt;
    const il::Instruction* d = values.def(v);
    if (d == nullptr || d->type != Type::I32) return std::nullopt;
    switch (d->op) {
        case Op::ConstI32:
            return I32Interval{d->immI32, d->immI32};
        case Op::TypedLoad:
            switch (d->immI32) {
                case BRONZE_ABI_TA_KIND_UINT8:
                case BRONZE_ABI_TA_KIND_UINT8CLAMPED: return I32Interval{0, 255};
                case BRONZE_ABI_TA_KIND_INT8: return I32Interval{-128, 127};
                case BRONZE_ABI_TA_KIND_UINT16: return I32Interval{0, 65535};
                case BRONZE_ABI_TA_KIND_INT16: return I32Interval{-32768, 32767};
                default: return std::nullopt;
            }
        case Op::StringCharCodeAt:
            return I32Interval{0, 65535};
        case Op::TypedLength:
        case Op::ArrayLength:
        case Op::StringLength:
            return I32Interval{0, INT32_MAX};
        case Op::BitAnd: {
            if (d->operands.size() != 2) return std::nullopt;
            const auto a = i32Interval(values, d->operands[0], depth + 1);
            const auto b = i32Interval(values, d->operands[1], depth + 1);
            if (a && a->lo == a->hi && a->lo >= 0 && b && b->lo == b->hi && b->lo >= 0) {
                const int64_t m = a->lo & b->lo;
                return I32Interval{m, m};
            }
            if (a && a->lo >= 0 && b && b->lo >= 0) return I32Interval{0, std::min(a->hi, b->hi)};
            if (b && b->lo == b->hi && b->lo >= 0) return I32Interval{0, b->lo};
            if (a && a->lo == a->hi && a->lo >= 0) return I32Interval{0, a->lo};
            return std::nullopt;
        }
        case Op::UShr: {
            if (d->operands.size() != 2) return std::nullopt;
            const il::Instruction* s = values.defIs(d->operands[1], Op::ConstI32);
            if (s == nullptr) return std::nullopt;
            const uint32_t sh = static_cast<uint32_t>(s->immI32) & 31u;
            if (sh < 1u) return std::nullopt;
            int64_t hi = static_cast<int64_t>(0xFFFFFFFFu >> sh);
            if (const auto a = i32Interval(values, d->operands[0], depth + 1); a && a->lo >= 0) {
                return I32Interval{a->lo >> sh, std::min(hi, a->hi >> sh)};
            }
            return I32Interval{0, hi};
        }
        case Op::Shr: {
            if (d->operands.size() != 2) return std::nullopt;
            const il::Instruction* s = values.defIs(d->operands[1], Op::ConstI32);
            const auto a = s != nullptr ? i32Interval(values, d->operands[0], depth + 1) : std::nullopt;
            if (!a) return std::nullopt;
            const uint32_t sh = static_cast<uint32_t>(s->immI32) & 31u;
            return I32Interval{a->lo >> sh, a->hi >> sh};
        }
        case Op::Shl: {
            if (d->operands.size() != 2) return std::nullopt;
            const il::Instruction* s = values.defIs(d->operands[1], Op::ConstI32);
            const auto a = s != nullptr ? i32Interval(values, d->operands[0], depth + 1) : std::nullopt;
            if (!a) return std::nullopt;
            const uint32_t sh = static_cast<uint32_t>(s->immI32) & 31u;
            if (sh > 30u) return std::nullopt;
            // An interval is within int32, so these fit int64 (MSVC has no __int128).
            const int64_t lo = a->lo * (int64_t{1} << sh);
            const int64_t hi = a->hi * (int64_t{1} << sh);
            if (lo < INT32_MIN || hi > INT32_MAX) return std::nullopt;
            return I32Interval{lo, hi};
        }
        case Op::Add: {
            if (d->operands.size() != 2) return std::nullopt;
            const auto a = i32Interval(values, d->operands[0], depth + 1);
            const auto b = i32Interval(values, d->operands[1], depth + 1);
            if (!a || !b) return std::nullopt;
            const int64_t lo = a->lo + b->lo;
            const int64_t hi = a->hi + b->hi;
            if (lo < INT32_MIN || hi > INT32_MAX) return std::nullopt;
            return I32Interval{lo, hi};
        }
        case Op::Sub: {
            if (d->operands.size() != 2) return std::nullopt;
            const auto a = i32Interval(values, d->operands[0], depth + 1);
            const auto b = i32Interval(values, d->operands[1], depth + 1);
            if (!a || !b) return std::nullopt;
            const int64_t lo = a->lo - b->hi;
            const int64_t hi = a->hi - b->lo;
            if (lo < INT32_MIN || hi > INT32_MAX) return std::nullopt;
            return I32Interval{lo, hi};
        }
        case Op::Mul: {
            if (d->operands.size() != 2) return std::nullopt;
            const auto a = i32Interval(values, d->operands[0], depth + 1);
            const auto b = i32Interval(values, d->operands[1], depth + 1);
            if (!a || !b) return std::nullopt;
            // Each bound is within int32, so each product fits int64.
            const int64_t p0 = a->lo * b->lo;
            const int64_t p1 = a->lo * b->hi;
            const int64_t p2 = a->hi * b->lo;
            const int64_t p3 = a->hi * b->hi;
            const int64_t lo = std::min(std::min(p0, p1), std::min(p2, p3));
            const int64_t hi = std::max(std::max(p0, p1), std::max(p2, p3));
            if (lo < INT32_MIN || hi > INT32_MAX) return std::nullopt;
            return I32Interval{lo, hi};
        }
        case Op::Neg: {
            if (d->operands.size() != 1) return std::nullopt;
            const auto a = i32Interval(values, d->operands[0], depth + 1);
            if (!a || a->lo <= INT32_MIN) return std::nullopt;
            return I32Interval{-a->hi, -a->lo};
        }
        case Op::MathFn: {
            const auto intr = static_cast<il::Intrinsic>(d->immI32);
            if ((intr != il::Intrinsic::MathMin && intr != il::Intrinsic::MathMax) || d->operands.size() != 2) {
                return std::nullopt;
            }
            const auto a = i32Interval(values, d->operands[0], depth + 1);
            const auto b = i32Interval(values, d->operands[1], depth + 1);
            if (!a || !b) return std::nullopt;
            return intr == il::Intrinsic::MathMin
                       ? I32Interval{std::min(a->lo, b->lo), std::min(a->hi, b->hi)}
                       : I32Interval{std::max(a->lo, b->lo), std::max(a->hi, b->hi)};
        }
        default:
            return std::nullopt;
    }
}

// `add.would_ovf x, k` with k a non-negative constant: an InRange fact
// putting x + lo .. x + hi in [0, n), n an int32 length, with lo <= k <=
// hi + 1 says the sum is an int32 (FactEnv::sumFits). The hi + 1 is the
// increment of a loop index under its i < n (index_facts.h).
std::optional<bool> addOverflowTest(const il::Instruction& inst, const FactEnv& facts, const ValueView& values) {
    if (const auto k = facts.known(FactKind::NoOvf, inst.operands[0], 0, inst.operands[1])) return !*k;
    if (const auto a = i32Interval(values, inst.operands[0])) {
        if (const auto b = i32Interval(values, inst.operands[1])) {
            if (a->lo + b->lo >= INT32_MIN && a->hi + b->hi <= INT32_MAX) return false;
        }
    }
    auto defOf = [&](ValueId v) { return values.def(v); };
    for (int side = 0; side < 2; ++side) {
        const il::Instruction* k = values.defIs(inst.operands[side], Op::ConstI32);
        if (k == nullptr || k->immI32 < 0) continue;
        const ValueId other = inst.operands[1 - side];
        const auto [base, c] = offsetOf(values, other);
        const int64_t off = static_cast<int64_t>(c) + k->immI32;
        if (off <= INT32_MAX && facts.sumFits(base, static_cast<int32_t>(off))) return false;
        if (const auto upper = constNonNegUpperBound(values, other)) {
            if (static_cast<int64_t>(*upper) + k->immI32 <= INT32_MAX) return false;
        }
    }
    for (int side = 0; side < 2; ++side) {
        const ValueId i = inst.operands[side];
        const ValueId base = inst.operands[1 - side];
        for (ValueId limit : facts.inBoundsLimits(i)) {
            if (facts.affineSpanFits(base, limit, kNoValue, defOf)) return false;
        }
    }
    return std::nullopt;
}

std::optional<bool> subOverflowTest(const il::Instruction& inst, const FactEnv& facts, const ValueView& values) {
    if (const auto k = facts.known(FactKind::NoOvf, inst.operands[0], 1, inst.operands[1])) return !*k;
    if (const auto a = i32Interval(values, inst.operands[0])) {
        if (const auto b = i32Interval(values, inst.operands[1])) {
            if (a->lo - b->hi >= INT32_MIN && a->hi - b->lo <= INT32_MAX) return false;
        }
    }
    if (const il::Instruction* rk = values.defIs(inst.operands[1], Op::ConstI32); rk != nullptr && rk->immI32 >= 0) {
        const ValueId lhs = inst.operands[0];
        if (constNonNegUpperBound(values, lhs).has_value() || facts.sumFits(lhs, 0)) return false;
    }
    const il::Instruction* dt = values.def(inst.operands[0]);
    if (dt != nullptr && dt->op == Op::Add && dt->type == Type::I32 && dt->operands.size() == 2) {
        auto defOf = [&](ValueId v) { return values.def(v); };
        if (affineSubCheck(facts, *dt, inst.operands[1], kNoValue, defOf)) return false;
    }
    return std::nullopt;
}

}  // namespace

std::optional<bool> knownHasOwnResult(const il::Instruction& inst, const FactEnv& facts, const ExprTable& exprs,
                                      const ValueView& values, const il::Module& module) {
    if (inst.op != Op::ShapeHasOwn || inst.operands.size() != 1) return std::nullopt;
    if (const auto direct = facts.knownHasOwn(inst.operands[0], inst.keyIndex, inst.immI32)) {
        return direct;
    }
    const il::Instruction* load = values.defIs(inst.operands[0], Op::LoadShape);
    if (load == nullptr || load->operands.size() != 1) return std::nullopt;
    if (const auto byObj = facts.knownHasOwn(load->operands[0], inst.keyIndex, inst.immI32)) {
        return byObj;
    }
    if (const il::Instruction* litObj = values.defIs(load->operands[0], Op::ObjectLiteral);
        litObj != nullptr && litObj->immI32 >= 0 &&
        static_cast<size_t>(litObj->immI32) < module.objectLiterals.size()) {
        Location shapeLoc;
        shapeLoc.place = Place::Shape;
        shapeLoc.base = load->operands[0];
        if (exprs.lookup(loadKey(Op::ObjectLiteral, Type::Dynamic, shapeLoc)).value == load->operands[0]) {
            const il::Module::ObjectLiteral& lit = module.objectLiterals[static_cast<size_t>(litObj->immI32)];
            const uint32_t expectedSlot = static_cast<uint32_t>(inst.immI32 >> il::kHasOwnSlotShift);
            const bool write = (inst.immI32 & il::kHasOwnWrite) != 0;
            const bool number = (inst.immI32 & il::kHasOwnNumber) != 0;
            const uint32_t cap = lit.inlineSlots <= BRONZE_ABI_OBJ_INLINE_SLOTS
                                     ? BRONZE_ABI_OBJ_INLINE_SLOTS
                                     : std::min<uint32_t>(lit.inlineSlots, BRONZE_ABI_OBJ_OVERFLOW_SLOT);
            const uint32_t fieldIdx =
                expectedSlot < cap
                    ? expectedSlot
                    : (expectedSlot >= BRONZE_ABI_OBJ_OVERFLOW_SLOT
                           ? cap + (expectedSlot - BRONZE_ABI_OBJ_OVERFLOW_SLOT)
                           : UINT32_MAX);
            if (lit.keys.size() == litObj->operands.size() && fieldIdx < lit.keys.size() &&
                lit.keys[fieldIdx] == inst.keyIndex) {
                if ((!write && !number) || (write && number)) return true;
                if (!write && number) {
                    Location slotLoc;
                    slotLoc.place = Place::Slot;
                    slotLoc.base = load->operands[0];
                    slotLoc.a = static_cast<int64_t>(expectedSlot);
                    const ValueId curVal = exprs.lookup(loadKey(Op::SlotLoad, Type::Dynamic, slotLoc)).value;
                    if (curVal != kNoValue && knownNumber(facts, values, curVal)) return true;
                }
            }
        }
    }
    const std::optional<std::vector<uint32_t>> cells = shapeSetOfLoad(*load, inst.operands[0], facts, exprs);
    if (!cells || cells->empty() || inst.keyIndex >= module.keyConstants.size()) return std::nullopt;
    const std::string& key = module.keyConstants[inst.keyIndex];
    // Every shape the word may be answers alike, or the test stays.
    std::optional<bool> answer;
    for (uint32_t cell : *cells) {
        if (cell >= module.shapeCells.size()) return std::nullopt;
        const std::optional<ShapeName> shape = parseShapeName(module.shapeCells[cell].key);
        if (!shape) return std::nullopt;
        const bool write = (inst.immI32 & il::kHasOwnWrite) != 0;
        const bool number = (inst.immI32 & il::kHasOwnNumber) != 0;
        const std::optional<int32_t> slot = write ? writableSlot(*shape, key) : ownSlot(*shape, key);
        // The representation the mode asks for (il_op.h ShapeHasOwn).
        const bool repr = number == write || numberSlot(*shape, key) == number;
        const bool here = slot && *slot == (inst.immI32 >> il::kHasOwnSlotShift) && repr;
        if (answer && *answer != here) return std::nullopt;
        answer = here;
    }
    return answer;
}

ValueId knownConstructResult(const il::Instruction& inst, const FactEnv& facts, const ValueView& values) {
    if (inst.op != Op::ConstructResult || inst.operands.size() != 2) return kNoValue;
    const ValueId r = inst.operands[0];
    const std::optional<bool> object = isObjectTest(facts, tagByDefinition(values, r), r);
    if (!object) return kNoValue;
    return *object ? r : inst.operands[1];
}

ValueId knownPatternCheckResult(const il::Instruction& inst, const FactEnv& facts, const ValueView& values) {
    if (inst.op != Op::PatternCheck || inst.operands.size() != 1) return kNoValue;
    const ValueId x = inst.operands[0];
    if (isNullishTest(facts, tagByDefinition(values, x), x) == false) return x;
    return kNoValue;
}

std::optional<bool> knownTestResult(const il::Instruction& inst, const FactEnv& facts,
                                    const ExprTable& exprs, const ValueView& values) {
    if (inst.result == kNoValue || inst.type != Type::Bool || inst.operands.empty()) return std::nullopt;
    const ValueId x = inst.operands[0];
    const DefTag def = tagByDefinition(values, x);
    switch (inst.op) {
        case Op::IsObject:
            return isObjectTest(facts, def, x);
        case Op::IsI32:
            return isI32Test(facts, def, values, x);
        case Op::IsNumber:
            return isNumberTest(facts, def, x);
        case Op::IsNullish:
            return isNullishTest(facts, def, x);
        case Op::IsHole:
            return isHoleTest(facts, def, x);
        // Only an env read produces the marker: a value with a known tag or
        // a defining constant, box or allocation is not it.
        case Op::IsUninit:
            if (def != DefTag::Unknown || facts.tagOf(x) != ValueTag::Unknown) return false;
            return std::nullopt;
        case Op::IsDenseArray:
            return either(facts.known(FactKind::DenseArray, x, inst.immI32),
                          knownNotObject(facts, def, x) ? std::optional<bool>(false) : std::nullopt);
        case Op::IsPlainArray:
            return either(facts.known(FactKind::PlainArray, x),
                          knownNotObject(facts, def, x) ? std::optional<bool>(false) : std::nullopt);
        case Op::IsPlainFunction:
            return either(facts.known(FactKind::PlainFunction, x),
                          knownNotObject(facts, def, x) ? std::optional<bool>(false) : std::nullopt);
        case Op::IsTypedArray:
            return either(facts.known(FactKind::TypedArray, x, inst.immI32),
                          knownNotObject(facts, def, x) ? std::optional<bool>(false) : std::nullopt);
        case Op::IsArray:
            if (facts.isArray(x) || values.defIs(x, Op::ArrayLiteral) != nullptr ||
                values.defIs(x, Op::CreateArray) != nullptr) {
                return true;
            }
            return either(facts.known(FactKind::Array, x),
                          knownNotObject(facts, def, x) ? std::optional<bool>(false) : std::nullopt);
        case Op::FnCodeIs:
            return fnCodeTest(facts, values, def, inst);
        case Op::FnConstructs:
            return either(facts.known(FactKind::FnConstructs, x),
                          knownNotObject(facts, def, x) ? std::optional<bool>(false) : std::nullopt);
        case Op::InBounds:
            if (inst.operands.size() != 2) return std::nullopt;
            return inBoundsTest(inst, facts, values);
        case Op::AddWouldOvf:
            if (inst.operands.size() != 2) return std::nullopt;
            return addOverflowTest(inst, facts, values);
        case Op::SubWouldOvf:
            if (inst.operands.size() != 2) return std::nullopt;
            return subOverflowTest(inst, facts, values);
        case Op::MulWouldOvf:
            if (inst.operands.size() != 2) return std::nullopt;
            if (const auto k = facts.known(FactKind::NoOvf, inst.operands[0], 2, inst.operands[1])) return !*k;
            if (const auto a = i32Interval(values, inst.operands[0])) {
                if (const auto b = i32Interval(values, inst.operands[1])) {
                    const bool aNeg = a->lo < 0, aZero = (a->lo <= 0 && a->hi >= 0);
                    const bool bNeg = b->lo < 0, bZero = (b->lo <= 0 && b->hi >= 0);
                    if (!(aNeg && bZero) && !(bNeg && aZero)) {
                        // Bounds within int32: the products fit int64.
                        const int64_t p0 = a->lo * b->lo;
                        const int64_t p1 = a->lo * b->hi;
                        const int64_t p2 = a->hi * b->lo;
                        const int64_t p3 = a->hi * b->hi;
                        const int64_t lo = std::min(std::min(p0, p1), std::min(p2, p3));
                        const int64_t hi = std::max(std::max(p0, p1), std::max(p2, p3));
                        if (lo >= INT32_MIN && hi <= INT32_MAX) return false;
                    }
                }
            }
            return std::nullopt;
        case Op::PtrEq:
            if (inst.operands.size() != 2) return std::nullopt;
            return ptrEqTest(inst, facts, exprs, values);
        case Op::ShapeIn:
            return shapeInTest(inst, facts, exprs, values);
        case Op::TypeOfIs:
            if (inst.immI32 == il::kTypeOfString) {
                if (const auto k = facts.known(FactKind::String, x)) return k;
                const il::Instruction* d = values.def(x);
                if (d != nullptr && d->op == Op::Box && d->boxType == Type::Str) return true;
                if (def != DefTag::Unknown && def != DefTag::Primitive) return false;
                if (facts.tagOf(x) != ValueTag::Unknown) return false;
            } else if (inst.immI32 == il::kTypeOfBoolean) {
                const il::Instruction* d = values.def(x);
                if (d != nullptr && d->op == Op::Box && d->boxType == Type::Bool) return true;
                if (def != DefTag::Unknown && def != DefTag::Primitive) return false;
                if (facts.tagOf(x) != ValueTag::Unknown || facts.isString(x)) return false;
            }
            return std::nullopt;
        default:
            return std::nullopt;
    }
}

bool knownNumber(const FactEnv& facts, const ValueView& values, ValueId x) {
    const DefTag def = tagByDefinition(values, x);
    if (def == DefTag::Number || def == DefTag::Int32) return true;
    const ValueTag tag = facts.tagOf(x);
    return tag == ValueTag::Number || tag == ValueTag::I32;
}

std::optional<int32_t> constNonNegUpperBound(const ValueView& values, ValueId v) {
    if (const auto r = i32Interval(values, v); r && r->lo >= 0 && r->hi <= INT32_MAX) {
        return static_cast<int32_t>(r->hi);
    }
    return std::nullopt;
}

}  // namespace bronze::opt::redundancy
