#include "check/prove_equiv_sym.h"
#include "check/prove_equiv_calls_helpers.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>

#include "opt/core/cfg.h"

namespace bronze::check {

using brass::verify::BVContext;
using brass::verify::BVNodeId;
using brass::verify::BVOp;
using namespace calls_detail;


bool isBuiltinGlobalName(const std::string& g) { return isBuiltinRoot(g); }

bool SymbolicIlBuilder::setOutside(const il::Instruction& inst, const std::string& gPath, const std::string& key,
                                   const std::vector<il::ValueId>& given, SymState& state) {
    if (gPath.empty()) return false;
    // Where it sets, past `globalThis.` (or such): not a builtin, which the
    // prover takes to be as the language makes it.
    std::string where = gPath + "." + key;
    for (bool again = true; again;) {
        again = false;
        for (const char* g : {"globalThis.", "window.", "self.", "global."}) {
            if (where.rfind(g, 0) == 0) {
                where = where.substr(std::strlen(g));
                again = true;
            }
        }
    }
    const std::string first = where.substr(0, where.find_first_of(".["));
    if (first.empty() || isBuiltinRoot(first) || first == "undefined" || first == "NaN" || first == "Infinity") {
        return false;
    }
    // (Followed or not, what is read of it after is not one fixed value: where
    // not followed, init stops short and the world is its own.)
    heapTable_.noteGlobalSetOutside(first);
    if (!heapTable_.opaqueCalls()) return false;
    il::Instruction set = inst;
    set.result = il::kNoValue;
    SymState probe = state;
    const SymEvalOutcome out =
        evalOpaqueCall(set, "set " + where, key, il::kNoValue, given, probe, "a set outside the module", false, true);
    if (!out.supported) return false;
    state = std::move(probe);
    return true;
}

bool SymbolicIlBuilder::knownString(const SymState& st, il::ValueId v, std::string& out) const {
    if (!st.heap.isStringValue(v)) return false;
    auto isConst = [&](BVNodeId c) { return c < ctx_.nodes().size() && ctx_.nodes()[c].op == BVOp::Const; };
    std::vector<BVNodeId> chars;
    if (auto a = st.arrayValues.find(v); a != st.arrayValues.end()) {
        chars = a->second;
    } else {
        std::string p = st.heap.lookupObjPath(v);
        if (p.empty()) return false;
        p = st.heap.resolveObjPath(p);
        if (p.rfind("__strlit_", 0) == 0) {
            // A long literal: its value is its characters' hash, one of the
            // module's strings.
            auto h = st.values.find(v);
            if (h == st.values.end() || !isConst(h->second)) return false;
            for (const std::string& k : mod_.keyConstants) {
                if (hashStringLiteral(k) == ctx_.nodes()[h->second].imm) {
                    out = k;
                    return true;
                }
            }
            return false;
        }
        auto len = st.heap.writes.find(p + ".length");
        if (len == st.heap.writes.end() || !isConst(len->second) ||
            ctx_.nodes()[len->second].imm > kMaxBoundedSeqLen) {
            return false;
        }
        for (uint64_t i = 0; i < ctx_.nodes()[len->second].imm; ++i) {
            auto c = st.heap.writes.find(p + "." + std::to_string(i));
            if (c == st.heap.writes.end()) return false;
            chars.push_back(c->second);
        }
    }
    std::string s;
    for (BVNodeId c : chars) {
        if (!isConst(c)) return false;
        s.push_back(static_cast<char>(ctx_.nodes()[c].imm));
    }
    out = std::move(s);
    return true;
}

bool SymbolicIlBuilder::touchesInitChanged(const SymState& st, const il::Instruction& inst) const {
    using Op = il::Op;
    // `name` empty: a use of the whole object (any name, its keys).
    auto changed = [&](il::ValueId v, const std::string& name) {
        std::string p = st.heap.lookupObjPath(v);
        if (!p.empty()) p = st.heap.resolveObjPath(p);
        else if (auto g = st.globalRefs.find(v); g != st.globalRefs.end()) p = g->second;
        if (p.empty()) return false;
        for (const auto& [t, names] : initChangedNames_) {
            if (p == t) {
                if (names.count("*") || name.empty()) return true;
                if (names.count(name)) return true;
                continue;
            }
            // A value held under it: under a name changed.
            if (p.size() > t.size() && p.compare(0, t.size(), t) == 0 && (p[t.size()] == '.' || p[t.size()] == '[')) {
                if (names.count("*") || p[t.size()] == '[') return true;
                const std::string first = p.substr(t.size() + 1, p.find_first_of(".[", t.size() + 1) - t.size() - 1);
                if (names.count(first)) return true;
            }
        }
        return false;
    };
    // Frozen (sealed, not extensible): what changes it is not followed.
    auto frozen = [&](il::ValueId v) {
        if (initFrozen_.empty()) return false;
        std::string p = st.heap.lookupObjPath(v);
        if (!p.empty()) p = st.heap.resolveObjPath(p);
        else if (auto g = st.globalRefs.find(v); g != st.globalRefs.end()) p = g->second;
        return !p.empty() && initFrozen_.count(p) > 0;
    };
    const std::string key =
        inst.keyIndex < mod_.keyConstants.size() ? mod_.keyConstants[inst.keyIndex] : std::string();
    switch (inst.op) {
        case Op::PropSet: case Op::PropDelete: case Op::ElemSet: case Op::ElemDelete:
        case Op::ForInKeys: case Op::ObjectRest:   // (its keys hold the record of the freeze)
            if (!inst.operands.empty() && frozen(inst.operands[0])) return true;
            break;
        case Op::MethodCall: case Op::MethodCallSpread: {
            static const std::set<std::string> kMutators = {"push", "pop", "shift", "unshift", "splice", "sort",
                                                            "reverse", "fill", "copyWithin"};
            if (inst.operands.empty()) break;
            if (kMutators.count(key) && frozen(inst.operands[0])) return true;
            auto g = st.globalRefs.find(inst.operands[0]);
            if (g == st.globalRefs.end() || !isBuiltinRoot(g->second)) break;
            if (inModuleInit_ && g->second == "Object" &&
                (key == "freeze" || key == "seal" || key == "preventExtensions")) {
                break;
            }
            for (size_t k = 1; k < inst.operands.size(); ++k)
                if (frozen(inst.operands[k])) return true;
            break;
        }
        default:
            break;
    }
    if (initChangedNames_.empty()) return false;
    switch (inst.op) {
        case Op::In:
            return inst.operands.size() >= 2 && changed(inst.operands[1], "");
        case Op::PropGet: case Op::PropSet: case Op::PropDelete:
            return !inst.operands.empty() && changed(inst.operands[0], key);
        case Op::ElemGet: case Op::ElemSet: case Op::ElemDelete: {
            // A known string index is that name.
            std::string name;
            if (inst.operands.size() >= 2 && knownString(st, inst.operands[1], name) && !name.empty()) {
                return changed(inst.operands[0], name);
            }
            return !inst.operands.empty() && changed(inst.operands[0], "");
        }
        case Op::ForInKeys: case Op::ObjectRest:
            return !inst.operands.empty() && changed(inst.operands[0], "");
        case Op::MethodCall: case Op::MethodCallSpread: {
            if (inst.operands.empty()) return false;
            if (changed(inst.operands[0], key)) return true;
            // A builtin given it reads it (Object.keys); not one that defines
            // more of it (initModuleState follows those).
            auto g = st.globalRefs.find(inst.operands[0]);
            if (g == st.globalRefs.end() || !isBuiltinRoot(g->second)) return false;
            static const std::set<std::string> kDefines = {"defineProperty", "defineProperties", "setPrototypeOf",
                                                           "freeze", "seal", "preventExtensions"};
            if (inModuleInit_ && g->second == "Object" && kDefines.count(key)) return false;
            for (size_t k = 1; k < inst.operands.size(); ++k)
                if (changed(inst.operands[k], "")) return true;
            return false;
        }
        default:
            return false;
    }
}


bool SymbolicIlBuilder::isOpaqueResult(BVNodeId n, int depth) const {
    if (n >= ctx_.nodes().size() || depth > 8) return false;
    const brass::verify::BVNode nd = ctx_.nodes()[n];
    if (nd.op == BVOp::UF) return ctx_.uf_symbol_name(nd.imm).rfind("result:", 0) == 0;
    if (nd.op == BVOp::Ite) return isOpaqueResult(nd.b, depth + 1) || isOpaqueResult(nd.c, depth + 1);
    return false;
}

bool SymbolicIlBuilder::leftByCall(BVNodeId n, int depth) const {
    if (n >= ctx_.nodes().size() || depth > 8) return false;
    const brass::verify::BVNode nd = ctx_.nodes()[n];
    if (nd.op == BVOp::UF) return ctx_.uf_symbol_name(nd.imm).rfind("field:", 0) == 0;
    if (nd.op == BVOp::Ite) return leftByCall(nd.b, depth + 1) || leftByCall(nd.c, depth + 1);
    if (nd.op == BVOp::SExt || nd.op == BVOp::ZExt) return leftByCall(nd.a, depth + 1);
    return false;
}

bool SymbolicIlBuilder::isOnlyOpaqueResult(BVNodeId n, int depth) const {
    if (n >= ctx_.nodes().size() || depth > 8) return false;
    const brass::verify::BVNode nd = ctx_.nodes()[n];
    if (nd.op == BVOp::UF) return ctx_.uf_symbol_name(nd.imm).rfind("result:", 0) == 0;
    if (nd.op == BVOp::Ite) return isOnlyOpaqueResult(nd.b, depth + 1) && isOnlyOpaqueResult(nd.c, depth + 1);
    return false;
}

bool SymbolicIlBuilder::anyOpaqueOperand(const il::Instruction& inst, size_t from, const SymState& state) const {
    if (!heapTable_.opaqueCalls()) return false;
    for (size_t k = from; k < inst.operands.size(); ++k) {
        auto it = state.values.find(inst.operands[k]);
        if (it != state.values.end() && isOpaqueResult(it->second)) return true;
    }
    return false;
}

bool SymbolicIlBuilder::evalOnOpaque(const il::Instruction& inst, SymState& state) {
    using Op = il::Op;
    if (!heapTable_.opaqueCalls() || !anyOpaqueOperand(inst, 0, state)) return false;
    if ((inst.op == Op::PropSet || inst.op == Op::PropDelete) && !inst.operands.empty() &&
        isOnlyOpaqueResult(toBV64(getVal(state, inst.operands[0])))) {
        // A field of an object from outside set or deleted: a change outside,
        // as a call outside makes, which throws where it is undefined or null
        // (or a setter, or a frozen object, throws). What is stored is a
        // number, a string or such a result: not the module's own object or
        // function, which the change would hand outside.
        const std::string key =
            inst.keyIndex < mod_.keyConstants.size() ? mod_.keyConstants[inst.keyIndex] : std::string();
        if (key.empty()) return false;
        const BVNodeId world = state.heap.world != 0 ? state.heap.world : heapTable_.worldStart();
        const il::ValueId recv = inst.operands[0];
        std::vector<BVNodeId> args{world, toBV64(getVal(state, recv)), ctx_.make_const(hashStringLiteral(key), 64)};
        if (inst.op == Op::PropSet) {
            if (inst.operands.size() < 2) return false;
            const il::ValueId val = inst.operands[1];
            const BVNodeId v = toBV64(getVal(state, val));
            if (!isOnlyOpaqueResult(v)) {
                if (state.funcRefs.count(val) || isFunctionToken(ctx_, v) || state.arrayValues.count(val)) return false;
                if (state.heap.isStringValue(val)) {
                    BoundedSeq seq;
                    loadBoundedSeq(state, val, /*asString=*/true, seq);
                    args.push_back(seq.len);
                    for (size_t i = 0; i < kMaxBoundedSeqLen; ++i) args.push_back(seq.elems[i]);
                } else if (!state.heap.lookupObjPath(val).empty()) {
                    return false;
                } else {
                    args.push_back(v);
                    args.push_back(effKind(state, val));
                }
            } else {
                args.push_back(v);
                args.push_back(effKind(state, val));
            }
        }
        const std::string name = inst.op == Op::PropSet ? "set ." + key : "delete ." + key;
        if (!inModuleInit_) heapTable_.noteInitWorldRead();
        const BVNodeId after = ctx_.make_uf("call:" + name, args, 64);
        noteThrow(state,
                  ctx_.make_binary(BVOp::Or, nullishKind(kindOf(state, recv)),
                                   ctx_.make_uf("throws:" + name, {after}, 1), 1),
                  state.heap);
        state.heap.world = after;
        heapTable_.noteOpaqueCall(name);
        if (inst.result != il::kNoValue) {   // delete's: whether it went
            setKind(state, inst.result, kindConst(kKindBool));
            state.values[inst.result] =
                ctx_.make_ite(ctx_.make_uf("bool:" + name, {after}, 1), floatMode_ ? f64One_ : one64_, zero64_);
            state.heap.objPaths.erase(inst.result);
            state.undefValues.erase(inst.result);
        }
        return true;
    }
    if (inst.result == il::kNoValue) return false;
    auto setBool = [&](BVNodeId b1) {
        state.values[inst.result] = ctx_.make_ite(b1, floatMode_ ? f64One_ : one64_, zero64_);
        setKind(state, inst.result, kindConst(kKindBool));
        state.heap.objPaths.erase(inst.result);
        state.undefValues.erase(inst.result);
    };
    auto operandKey = [&](il::ValueId op, std::vector<BVNodeId>& key) {
        key.push_back(toBV64(getVal(state, op)));
        key.push_back(effKind(state, op));
    };
    switch (inst.op) {
        case Op::IsNullish:
            if (inst.operands.size() != 1) return false;
            setBool(nullishKind(kindOf(state, inst.operands[0])));
            return true;
        case Op::TypeOfIs: {
            // Whether its type is the one named: a function of the value
            // (its kind alone does not tell an object from a number).
            if (inst.operands.size() != 1) return false;
            std::vector<BVNodeId> key;
            operandKey(inst.operands[0], key);
            key.push_back(ctx_.make_const(static_cast<uint64_t>(inst.immI32), 64));
            setBool(ctx_.make_uf("typeof", key, 1));
            return true;
        }
        case Op::StrictEq: case Op::LooseEq: case Op::CmpEq: case Op::CmpNe:
        case Op::CmpLt: case Op::CmpGt: case Op::CmpLe: case Op::CmpGe:
        case Op::RelLt: case Op::RelGt: case Op::RelLe: case Op::RelGe: {
            if (inst.operands.size() != 2) return false;
            std::vector<BVNodeId> a, b;
            operandKey(inst.operands[0], a);
            operandKey(inst.operands[1], b);
            // Equality does not care which side is which.
            const bool symmetric =
                inst.op == Op::StrictEq || inst.op == Op::LooseEq || inst.op == Op::CmpEq || inst.op == Op::CmpNe;
            if (symmetric && b < a) std::swap(a, b);
            a.insert(a.end(), b.begin(), b.end());
            const std::string name = std::string("cmp:") + il::opName(inst.op);
            if (inst.op != Op::StrictEq) {
                // `==` and the orderings make an object a primitive first
                // (valueOf may read what the calls before it left), and an
                // ordering throws for a Symbol.
                a.insert(a.begin(), state.heap.world != 0 ? state.heap.world : heapTable_.worldStart());
                noteThrow(state, ctx_.make_uf("throws:" + name, a, 1), state.heap);
            }
            // Each operator its own function: `==` is not `===`.
            setBool(ctx_.make_uf(name, a, 1));
            return true;
        }
        case Op::IsPlainArray: {
            // Whether it is an array is fixed when it is made: Array.isArray's
            // test of the value, the same one tryEvalGlobalCall makes.
            if (inst.operands.size() != 1 || !isOnlyOpaqueResult(toBV64(getVal(state, inst.operands[0])))) return false;
            setBool(ctx_.make_uf("isArray", {toBV64(getVal(state, inst.operands[0]))}, 1));
            return true;
        }
        case Op::ElemGet: {
            // r[i] for a number i: a field read as r.x is.
            if (inst.operands.size() != 2 || !isOnlyOpaqueResult(toBV64(getVal(state, inst.operands[0])))) return false;
            const il::ValueId idx = inst.operands[1];
            const BVNodeId iv = toBV64(getVal(state, idx));
            if (isOpaqueResult(iv) || state.funcRefs.count(idx) || isFunctionToken(ctx_, iv) ||
                state.heap.isStringValue(idx) || !state.heap.lookupObjPath(idx).empty() || state.arrayValues.count(idx)) {
                return false;
            }
            std::vector<BVNodeId> args{state.heap.world != 0 ? state.heap.world : heapTable_.worldStart(),
                                       toBV64(getVal(state, inst.operands[0])), iv, effKind(state, idx)};
            const BVNodeId site = ctx_.make_uf("call:elem", args, 64);
            noteThrow(state,
                      ctx_.make_binary(BVOp::Or, nullishKind(kindOf(state, inst.operands[0])),
                                       ctx_.make_uf("throws:elem", {site}, 1), 1),
                      state.heap);
            state.values[inst.result] = ctx_.make_uf("result:elem", {site}, 64);
            state.valueKind[inst.result] = ctx_.make_uf("kind:elem", {site}, kKindWidth);
            state.heap.objPaths.erase(inst.result);
            state.undefValues.erase(inst.result);
            return true;
        }
        case Op::PropGet: {
            if (inst.operands.empty() || !isOnlyOpaqueResult(toBV64(getVal(state, inst.operands[0])))) return false;
            const std::string key =
                inst.keyIndex < mod_.keyConstants.size() ? mod_.keyConstants[inst.keyIndex] : std::string();
            if (key.empty()) return false;
            // A field of an object from outside: what the calls before it
            // left there (reading it is taken to change nothing).
            std::vector<BVNodeId> args{state.heap.world != 0 ? state.heap.world : heapTable_.worldStart(),
                                       toBV64(getVal(state, inst.operands[0])),
                                       ctx_.make_const(hashStringLiteral(key), 64)};
            const BVNodeId site = ctx_.make_uf("call:get", args, 64);
            // It throws where the value is undefined or null, and may where
            // a getter does.
            noteThrow(state,
                      ctx_.make_binary(BVOp::Or, nullishKind(kindOf(state, inst.operands[0])),
                                       ctx_.make_uf("throws:get", {site}, 1), 1),
                      state.heap);
            state.values[inst.result] = ctx_.make_uf("result:get", {site}, 64);
            state.valueKind[inst.result] = ctx_.make_uf("kind:get", {site}, kKindWidth);
            state.heap.objPaths.erase(inst.result);
            state.undefValues.erase(inst.result);
            return true;
        }
        case Op::ToInt32: {
            // An int32, a function of the value (ToInt32 of what ToNumber
            // makes of it), or a throw (a BigInt, a Symbol): a number from
            // here, so what is done with it is modelled.
            if (inst.operands.size() != 1) return false;
            const il::ValueId op = inst.operands[0];
            const BVNodeId v = toBV64(getVal(state, op));
            if (!isOpaqueResult(v)) return false;
            const BVNodeId world = state.heap.world != 0 ? state.heap.world : heapTable_.worldStart();
            noteThrow(state, ctx_.make_uf("throws:op:to.int32", {world, v, effKind(state, op)}, 1), state.heap);
            // The same 32-bit value the bitwise ops below take of it.
            state.values[inst.result] = ctx_.make_sext(ctx_.make_uf("int:to.int32", {world, v, effKind(state, op)}, 32), 32);
            setKind(state, inst.result, kindConst(kKindNumber));
            state.heap.objPaths.erase(inst.result);
            state.undefValues.erase(inst.result);
            return true;
        }
        case Op::BitAnd: case Op::BitOr: case Op::BitXor: case Op::BitNot:
        case Op::Shl: case Op::Shr: case Op::UShr: {
            // Each operand is made an int32 (ToInt32 of its ToNumber), a
            // function of its bits, or the op throws (a BigInt mixed with a
            // number, a Symbol): the op's own evaluation, with that throw.
            for (il::ValueId op : inst.operands) {
                const BVNodeId v = toBV64(getVal(state, op));
                if (isOpaqueResult(v)) continue;
                if (state.funcRefs.count(op) || isFunctionToken(ctx_, v) || state.heap.isStringValue(op) ||
                    !state.heap.lookupObjPath(op).empty() || state.arrayValues.count(op)) {
                    return false;
                }
            }
            // The bits are what ToInt32 makes of the value now (an object's
            // valueOf may read what the calls before it left).
            const BVNodeId world = state.heap.world != 0 ? state.heap.world : heapTable_.worldStart();
            std::vector<BVNodeId> i32;
            for (il::ValueId op : inst.operands) {
                const BVNodeId v = toBV64(getVal(state, op));
                if (!isOpaqueResult(v)) {
                    i32.push_back(floatMode_ ? evalFloatToInt32Node(ctx_, v) : ctx_.make_extract(v, 31, 0));
                    continue;
                }
                noteThrow(state, ctx_.make_uf("throws:op:to.int32", {world, v, effKind(state, op)}, 1), state.heap);
                i32.push_back(ctx_.make_uf("int:to.int32", {world, v, effKind(state, op)}, 32));
            }
            BVNodeId r32 = 0;
            bool unsignedResult = false;
            switch (inst.op) {
                case Op::BitNot:
                    if (i32.size() != 1) return false;
                    r32 = ctx_.make_unary(BVOp::Not, i32[0]);
                    break;
                case Op::BitAnd: case Op::BitOr: case Op::BitXor:
                    if (i32.size() != 2) return false;
                    r32 = ctx_.make_binary(inst.op == Op::BitAnd ? BVOp::And : inst.op == Op::BitOr ? BVOp::Or : BVOp::Xor,
                                           i32[0], i32[1]);
                    break;
                default: {
                    if (i32.size() != 2) return false;
                    const BVNodeId sh = ctx_.make_binary(BVOp::And, i32[1], ctx_.make_const(31, 32));
                    r32 = ctx_.make_binary(inst.op == Op::Shl ? BVOp::Shl : inst.op == Op::Shr ? BVOp::AShr : BVOp::LShr,
                                           i32[0], sh);
                    unsignedResult = inst.op == Op::UShr;
                    break;
                }
            }
            const BVNodeId r64 = unsignedResult ? ctx_.make_zext(r32, 32) : ctx_.make_sext(r32, 32);
            state.values[inst.result] = floatMode_ ? ctx_.make_unary(BVOp::SiToFp, r64, 64) : r64;
            setKind(state, inst.result, kindConst(kKindNumber));
            state.heap.objPaths.erase(inst.result);
            state.undefValues.erase(inst.result);
            return true;
        }
        case Op::Unbox:
            if (inst.type == il::Type::Bool) return false;   // its truth: kept as is
            [[fallthrough]];
        case Op::Add: case Op::Sub: case Op::Mul: case Op::Div: case Op::Mod: case Op::Pow:
        case Op::Neg:
        case Op::ToNumeric: case Op::NumericStep:
        case Op::ToStr: case Op::ConcatBegin: case Op::ConcatAppend: case Op::ConcatEnd: case Op::ConcatN: {
            // What the value is is outside's, and what it does when made a
            // number or a string (valueOf, toString) is outside's too.
            std::string name = std::string("op:") + il::opName(inst.op) + ":" + std::to_string(inst.immI32) + ":" +
                               std::to_string(static_cast<int>(inst.type));
            // ToNumber (unbox to a double) makes a number or throws (a
            // BigInt, a Symbol); the rest may make a BigInt or a string.
            const bool toNumber = inst.op == Op::Unbox && inst.type == il::Type::F64;
            return evalOpaqueRead(inst, name, inst.operands, state, toNumber ? kKindNumber : -1);
        }
        default:
            return false;
    }
}

bool SymbolicIlBuilder::evalOpaqueRead(const il::Instruction& inst, const std::string& name,
                                       const std::vector<il::ValueId>& operands, SymState& state, int resultKind) {
    std::vector<BVNodeId> key{state.heap.world != 0 ? state.heap.world : heapTable_.worldStart()};
    for (il::ValueId op : operands) {
        const BVNodeId v = toBV64(getVal(state, op));
        if (isOpaqueResult(v)) {
            key.push_back(v);
            key.push_back(effKind(state, op));
            continue;
        }
        if (state.funcRefs.count(op) || isFunctionToken(ctx_, v)) return false;
        if (state.heap.isStringValue(op)) {
            const std::string path = state.heap.lookupObjPath(op);
            if (state.heap.resolveObjPath(path).rfind("__strlit_", 0) == 0) {
                key.push_back(v);
            } else {
                BoundedSeq seq;
                loadBoundedSeq(state, op, /*asString=*/true, seq);
                key.push_back(seq.len);
                for (size_t i = 0; i < kMaxBoundedSeqLen; ++i) key.push_back(seq.elems[i]);
            }
            continue;
        }
        if (!state.heap.lookupObjPath(op).empty() || state.arrayValues.count(op)) return false;
        key.push_back(v);
        key.push_back(effKind(state, op));
    }
    const BVNodeId site = ctx_.make_uf("call:" + name, key, 64);
    noteThrow(state, ctx_.make_uf("throws:" + name, {site}, 1), state.heap);
    if (inst.result != il::kNoValue) {
        if (resultKind == kKindBool) {
            state.values[inst.result] =
                ctx_.make_ite(ctx_.make_uf("bool:" + name, {site}, 1), floatMode_ ? f64One_ : one64_, zero64_);
            setKind(state, inst.result, kindConst(kKindBool));
        } else if (resultKind == kKindNumber && floatMode_) {
            // Any double (NaN, -0 and the infinities too): what float mode
            // models a number as.
            state.values[inst.result] = ctx_.make_uf("num:" + name, {site}, 64);
            setKind(state, inst.result, kindConst(kKindNumber));
        } else {
            state.values[inst.result] = ctx_.make_uf("result:" + name, {site}, 64);
            state.valueKind[inst.result] = ctx_.make_uf("kind:" + name, {site}, kKindWidth);
        }
        state.heap.objPaths.erase(inst.result);
        state.undefValues.erase(inst.result);
        state.funcRefs.erase(inst.result);
        state.ctorOf.erase(inst.result);
        state.globalRefs.erase(inst.result);
        state.hashedStrings.erase(inst.result);
    }
    return true;
}

void SymbolicIlBuilder::evalInstanceOfUnknown(const il::Instruction& inst, SymState& state) {
    std::vector<BVNodeId> key{state.heap.world != 0 ? state.heap.world : heapTable_.worldStart(),
                              toBV64(getVal(state, inst.operands[0])),
                              effKind(state, inst.operands[0])};
    // The class by name: a global's, or the module function's (its index is
    // not the same in two versions).
    const il::ValueId rhs = inst.operands[1];
    std::string rhsName;
    if (state.globalRefs.count(rhs)) {
        rhsName = state.globalRefs[rhs];
    } else if (state.funcRefs.count(rhs) && state.funcRefs[rhs] < mod_.functions.size()) {
        const il::Function& f = mod_.functions[state.funcRefs[rhs]];
        rhsName = "module:" + (f.displayName.empty() ? f.name : f.displayName);
    }
    key.push_back(rhsName.empty() ? toBV64(getVal(state, rhs)) : ctx_.make_const(hashStringLiteral(rhsName), 64));
    state.values[inst.result] =
        ctx_.make_ite(ctx_.make_uf("instanceof", key, 1), floatMode_ ? f64One_ : one64_, zero64_);
    setKind(state, inst.result, kindConst(kKindBool));
}

std::string SymbolicIlBuilder::opaqueUseRefusal(const il::Instruction& inst, const SymState& state) const {
    using Op = il::Op;
    if (!heapTable_.opaqueCalls()) return {};
    for (size_t k = 0; k < inst.operands.size(); ++k) {
        auto it = state.values.find(inst.operands[k]);
        if (it == state.values.end() || !isOpaqueResult(it->second)) continue;
        // Passed on, stored, returned or tested for truth: the same in both
        // versions whatever its type. Anything else depends on the type.
        switch (inst.op) {
            case Op::Ret: case Op::Box: case Op::KeepAlive: case Op::Call:
            case Op::ArrayLiteral: case Op::ObjectLiteral:
            case Op::Throw:  // what is thrown is not compared, only that it is
            // The iterator protocol: each a call outside, given its operands.
            case Op::IterOpen: case Op::IterStep: case Op::IterValue: case Op::IterClose:
                continue;
            case Op::Branch: case Op::NumTruthy:
                if (k == 0) continue;
                break;
            case Op::Unbox:  // to a boolean: its truth
                if (inst.type == il::Type::Bool) continue;
                break;
            case Op::PropSet: case Op::DefineOwnAttr: case Op::ArrayAppend: case Op::EnvSet:
                if (k == 1) continue;
                break;
            case Op::ElemSet:
                if (k == 2) continue;
                break;
            case Op::MethodCall: case Op::Construct:
                if (k >= 1) continue;
                // A method of an object from outside: a call outside.
                if (inst.op == Op::MethodCall && isOnlyOpaqueResult(it->second)) continue;
                break;
            case Op::DynamicCall:
                if (k >= 2) continue;
                break;
            default:
                break;
        }
        return std::string("the result of a call outside the module (of no known type) is used as an operand (") +
               il::opName(inst.op) + ")";
    }
    return {};
}


}  // namespace bronze::check
