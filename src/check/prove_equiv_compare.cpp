#include "check/prove_equiv.h"
#include "check/prove_equiv_heap.h"
#include "check/il_interp.h"
#include "check/prove_equiv_sym.h"
#include "check/big_stack.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <verify/bv_solver.hpp>
#include <brass/verify/bv_theories.hpp>

#include "lex/lexer.h"
#include "lower/lower.h"
#include "modules/modules.h"
#include "parse/parser.h"
#include "support/diagnostics.h"
#include "support/source.h"
#include "types/infer.h"

#include "check/prove_equiv_detail.h"

namespace bronze::check {
namespace equiv_detail {

// Whether `fn`, or a module function it calls or creates, makes a string: a
// string literal, a concatenation, a conversion to a string.
bool makesStrings(const il::Module& mod, uint32_t fi, std::set<uint32_t>& seen) {
    if (fi >= mod.functions.size() || !seen.insert(fi).second) return false;
    for (const auto& blk : mod.functions[fi].blocks) {
        for (const auto& inst : blk.instructions) {
            using Op = il::Op;
            switch (inst.op) {
                case Op::ConcatBegin: case Op::ConcatAppend: case Op::ConcatEnd: case Op::ConcatN: case Op::ToStr:
                    return true;
                case Op::Box:
                    if (inst.operands.empty() && inst.keyIndex < mod.keyConstants.size()) return true;
                    break;
                case Op::Call: case Op::CreateFunction: case Op::FunctionRef:
                    if (makesStrings(mod, inst.calleeIndex, seen)) return true;
                    break;
                case Op::MethodCall: case Op::MethodCallSpread:
                    if (inst.keyIndex < mod.keyConstants.size()) {
                        for (uint32_t m : methodsNamed(mod, mod.keyConstants[inst.keyIndex])) {
                            if (makesStrings(mod, m, seen)) return true;
                        }
                    }
                    break;
                default:
                    break;
            }
            if (inst.directTarget != il::Instruction::kNoDirectTarget &&
                makesStrings(mod, inst.directTarget, seen)) {
                return true;
            }
        }
    }
    return false;
}

// Whether it (or a function it may call) has a `+` that may be given a
// string: one not typed a number, or a concatenation.
bool plusOnNonNumbers(const il::Module& mod, uint32_t fi, std::set<uint32_t>& seen) {
    if (fi >= mod.functions.size() || !seen.insert(fi).second) return false;
    for (const auto& blk : mod.functions[fi].blocks) {
        for (const auto& inst : blk.instructions) {
            using Op = il::Op;
            switch (inst.op) {
                case Op::ConcatBegin: case Op::ConcatAppend: case Op::ConcatEnd: case Op::ConcatN: case Op::ToStr:
                    return true;
                case Op::Add:
                    if (inst.type != il::Type::I32 && inst.type != il::Type::F64) return true;
                    break;
                case Op::Call: case Op::CreateFunction: case Op::FunctionRef:
                    if (plusOnNonNumbers(mod, inst.calleeIndex, seen)) return true;
                    break;
                case Op::MethodCall: case Op::MethodCallSpread:
                    if (inst.keyIndex < mod.keyConstants.size()) {
                        for (uint32_t m : methodsNamed(mod, mod.keyConstants[inst.keyIndex])) {
                            if (plusOnNonNumbers(mod, m, seen)) return true;
                        }
                    }
                    break;
                default:
                    break;
            }
            if (inst.directTarget != il::Instruction::kNoDirectTarget &&
                plusOnNonNumbers(mod, inst.directTarget, seen)) {
                return true;
            }
        }
    }
    return false;
}

// Whether a string it makes may reach a `+` (taken over doubles, its
// encoding would be added as a number).
bool stringsMayMeetPlus(const il::Module& mod, const il::Function& fn) {
    for (uint32_t i = 0; i < mod.functions.size(); ++i) {
        if (&mod.functions[i] != &fn) continue;
        std::set<uint32_t> seenM, seenP;
        return makesStrings(mod, i, seenM) && plusOnNonNumbers(mod, i, seenP);
    }
    return true;
}


bool coneUnknownsAreTypeofTests(const brass::verify::BVContext& ctx, brass::verify::BVNodeId root);
// The keys of fields a module compares with undefined or null (`o.k ===
// undefined`, `o.k == null`, `o.k ?? d`): of the whole module, since its
// functions are inlined into one another.
void nullTestedFieldKeys(const il::Module& mod, std::set<std::string>& out) {
    for (const auto& fn : mod.functions) {
        std::unordered_map<il::ValueId, const il::Instruction*> def;
        for (const auto& b : fn.blocks)
            for (const auto& i : b.instructions)
                if (i.result != il::kNoValue) def[i.result] = &i;
        auto fieldKey = [&](il::ValueId v) -> const std::string* {
            auto it = def.find(v);
            if (it == def.end() || it->second->op != il::Op::PropGet) return nullptr;
            return it->second->keyIndex < mod.keyConstants.size() ? &mod.keyConstants[it->second->keyIndex] : nullptr;
        };
        auto isNull = [&](il::ValueId v) {
            auto it = def.find(v);
            return it != def.end() && (it->second->op == il::Op::ConstUndefined || it->second->op == il::Op::ConstNull);
        };
        for (const auto& b : fn.blocks) {
            for (const auto& i : b.instructions) {
                const std::string* k = nullptr;
                if (i.op == il::Op::IsNullish && !i.operands.empty()) {
                    k = fieldKey(i.operands[0]);
                } else if ((i.op == il::Op::StrictEq || i.op == il::Op::LooseEq || i.op == il::Op::CmpEq ||
                            i.op == il::Op::CmpNe) && i.operands.size() == 2) {
                    if (isNull(i.operands[1])) k = fieldKey(i.operands[0]);
                    else if (isNull(i.operands[0])) k = fieldKey(i.operands[1]);
                }
                if (k) out.insert(*k);
            }
        }
    }
}

// The solver on a stack of its own: lowering arrays and UFs recurses as deep
// as a term (a module's objects compared after a call outside nest tens of
// thousands deep).
CertifiedSolveSummary solveDeepCertified(const brass::verify::BVContext& ctx, brass::verify::BVNodeId cond) {
    CertifiedSolveSummary sum;
    runOnStack(kSymbolicEvalStack, [&] { sum = solveNonzeroCertifiedFirst(ctx, cond); });
    return sum;
}

brass::verify::SolveOutcome solveDeep(const brass::verify::BVContext& ctx, brass::verify::BVNodeId cond) {
    return solveDeepCertified(ctx, cond).outcome;
}

// Whether, on the arguments `model` gives, the versions make different calls
// outside the module whatever those calls return: each version's calls in
// order (SymbolicHeapState::world, a chain of `call:` UFs, each keyed by the
// world before it), the way taken at each branch decided by the arguments
// alone (one decided by what a call returned: no answer). Where both make the
// same calls, given the same (the same term, or the same number), up to one
// where they call different functions, or one makes a call the other does
// not, they differ: a host whose calls return and throw nothing tells them
// apart. `out` says how.
bool callsDivergeUnder(const brass::verify::BVContext& ctx, brass::verify::BVNodeId oldW,
                       brass::verify::BVNodeId newW, brass::verify::BVNodeId start,
                       brass::verify::BVNodeId oldStart, brass::verify::BVNodeId newStart,
                       // Each version's "went past a bound" node (the calls
                       // past it are not in its world, so on those arguments
                       // neither may), then its "threw" node: each decided by
                       // the arguments alone. 0 for none.
                       const std::vector<brass::verify::BVNodeId>& notExceeded,
                       const std::vector<brass::verify::BVNodeId>& decided,
                       // Each version's results (return, kind, threw, what it
                       // left in the heap): a call they hold must be one its
                       // world has, or the world is not all its calls.
                       const std::vector<brass::verify::BVNodeId>& oldOut,
                       const std::vector<brass::verify::BVNodeId>& newOut,
                       const std::vector<uint64_t>& model, std::string& out) {
    using brass::verify::BVNodeId;
    using brass::verify::BVOp;
    const auto& nodes = ctx.nodes();
    std::vector<uint64_t> vals;
    ctx.evaluate_all(model, vals);
    // What a call returned (or an array) reaches: not decided by the arguments.
    // Whether a call threw is decided, for the host taken: one whose calls
    // throw nothing (a `throws:` UF evaluates to 0, as evaluate_all gives
    // every UF but Math's).
    std::vector<uint8_t> tainted(nodes.size(), 0);
    for (size_t i = 0; i < nodes.size(); ++i) {
        const auto& n = nodes[i];
        if (n.op == BVOp::UF && ctx.uf_symbol_name(n.imm).rfind("throws:", 0) == 0) {
            if (vals[i] != 0) return false;
        } else if (n.op == BVOp::Var) {
            // The caller's choice: an argument (its kind), or a field the
            // receiver or a parameter starts with. Any other (a module
            // variable or field init left unknown, a global's) is the host's
            // through what init's calls returned: not the model's to pick.
            const std::string& vn = n.imm < ctx.vars().size() ? ctx.vars()[n.imm].name : std::string();
            auto rooted = [&](const std::string& p) {
                return p == "this" || p.rfind("this.", 0) == 0 || p.rfind("this[", 0) == 0 || p.rfind("arg_", 0) == 0;
            };
            const bool callers = vn.rfind("arg_", 0) == 0 || vn.rfind("kind_", 0) == 0 ||
                                 (vn.rfind("heap:", 0) == 0 && rooted(vn.substr(5)));
            tainted[i] = callers ? 0 : 1;
        } else if (n.op == BVOp::UF || n.op == BVOp::ArrayVar || n.op == BVOp::Select || n.op == BVOp::Store) {
            tainted[i] = 1;
        } else if (n.op != BVOp::Var && n.op != BVOp::Const) {
            auto t = [&](BVNodeId c) { return c < i && tainted[c]; };
            tainted[i] = t(n.a) || t(n.b) || t(n.c);
        }
    }
    for (BVNodeId e : notExceeded) {
        if (e != 0 && (e >= nodes.size() || tainted[e] || (vals[e] & 1))) return false;
    }
    for (BVNodeId d : decided) {
        if (d != 0 && (d >= nodes.size() || tainted[d])) return false;
    }
    // A call's name, as one host function: `globalThis.host.f` is `host.f`.
    // Empty where the name may not say which function it is: an operation
    // taken as a call (`(PropGet)`, of a value of no known type), a computed
    // key (`o["h"]()` is `.h`'s call under another name), `f.call(o)`.
    auto callName = [&](BVNodeId c) -> std::string {
        std::string nm(ctx.uf_symbol_name(nodes[c].imm).substr(5));
        const bool isNew = nm.rfind("new ", 0) == 0;
        std::string rest = isNew ? nm.substr(4) : nm;
        for (bool again = true; again;) {
            again = false;
            for (const char* g : {"globalThis.", "window.", "self.", "global."}) {
                if (rest.rfind(g, 0) == 0) { rest = rest.substr(std::strlen(g)); again = true; }
            }
        }
        if (rest.empty() || rest[0] == '(' || rest.find_first_of("[]()") != std::string::npos) return "";
        for (const char* m : {".call", ".apply", ".bind"}) {
            const size_t l = std::strlen(m);
            if (rest.size() >= l && rest.compare(rest.size() - l, l, m) == 0) return "";
        }
        return (isNew ? "new " : "") + rest;
    };
    // (Each walks back to where its function began: module init's calls
    // before it are not the function's.)
    auto walk = [&](BVNodeId w, BVNodeId own, std::vector<BVNodeId>& calls, BVNodeId& base) {
        for (int guard = 0; guard < 100000; ++guard) {
            if (w == 0 || w == start || (own != 0 && w == own)) { base = start; break; }
            if (w >= nodes.size()) return false;
            const auto& n = nodes[w];
            if (n.op == BVOp::Ite) {
                if (n.a >= nodes.size() || tainted[n.a]) return false;
                w = (vals[n.a] & 1) ? n.b : n.c;
                continue;
            }
            if (n.op == BVOp::UF && ctx.uf_symbol_name(n.imm).rfind("call:", 0) == 0 && !ctx.uf_args(w).empty()) {
                // A builtin's own call is no host's to see, so not one of the
                // calls compared, where it calls nothing back as it runs:
                // given nothing, or a constructor that takes what it is
                // given without calling it (new FinalizationRegistry(cb)).
                // Any other (Float64Array.from(v) iterates v, which may be
                // the host's): no answer.
                std::string nm = callName(w);
                if (nm.empty()) return false;
                const bool isNew = nm.rfind("new ", 0) == 0;
                if (isNew) nm = nm.substr(4);
                const std::string root = nm.substr(0, nm.find_first_of(".[("));
                if (!isBuiltinGlobalName(root) && root != "FinalizationRegistry") {
                    calls.push_back(w);
                } else {
                    const bool inert = isNew && (root == "FinalizationRegistry" || root == "WeakRef") && nm == root;
                    if (!inert && ctx.uf_args(w).size() > 1) return false;
                }
                w = ctx.uf_args(w)[0];
                continue;
            }
            base = w;
            break;
        }
        std::reverse(calls.begin(), calls.end());
        return true;
    };
    std::vector<BVNodeId> oc, nc;
    BVNodeId ob = 0, nb = 0;
    if (!walk(oldW, oldStart, oc, ob) || !walk(newW, newStart, nc, nb) || ob != nb) return false;
    // The calls each world holds (every way, through each call's world):
    // the function's, and from where it began back, module init's.
    auto isCall = [&](BVNodeId c) {
        return nodes[c].op == BVOp::UF && ctx.uf_symbol_name(nodes[c].imm).rfind("call:", 0) == 0;
    };
    auto worldCalls = [&](std::vector<BVNodeId> stk, std::set<BVNodeId>& calls) {
        std::set<BVNodeId> seen;
        while (!stk.empty()) {
            const BVNodeId w = stk.back();
            stk.pop_back();
            if (w == 0 || w >= nodes.size() || !seen.insert(w).second) continue;
            const auto& n = nodes[w];
            if (n.op == BVOp::Ite) {
                stk.push_back(n.b);
                stk.push_back(n.c);
            } else if (isCall(w) && !ctx.uf_args(w).empty()) {
                calls.insert(w);
                stk.push_back(ctx.uf_args(w)[0]);
            }
        }
    };
    // Every call a version's results hold is one of those: otherwise its
    // world is not all the calls it made, and which it made is not known.
    auto accounted = [&](BVNodeId w, BVNodeId own, const std::vector<BVNodeId>& outs) {
        std::set<BVNodeId> calls;
        worldCalls({w, own, start}, calls);
        std::vector<BVNodeId> stk(outs.begin(), outs.end());
        std::vector<uint8_t> seen(nodes.size(), 0);
        while (!stk.empty()) {
            const BVNodeId v = stk.back();
            stk.pop_back();
            if (v == 0 || v >= nodes.size() || seen[v]) continue;
            seen[v] = 1;
            const auto& n = nodes[v];
            if (n.op == BVOp::UF) {
                // (An object init made of a builtin, `new Map()`, the n-th of
                // its kind, keyed by its number and no world: a value, no
                // call a host sees.)
                const bool builtinObject = [&] {
                    if (!isCall(v) || ctx.uf_args(v).empty() || nodes[ctx.uf_args(v)[0]].op != BVOp::Const) return false;
                    std::string nm(ctx.uf_symbol_name(nodes[v].imm).substr(5));
                    if (nm.rfind("new ", 0) == 0) nm = nm.substr(4);
                    return isBuiltinGlobalName(nm.substr(0, nm.find_first_of(".[(")));
                }();
                if (isCall(v) && !builtinObject && !calls.count(v)) return false;
                for (BVNodeId a : ctx.uf_args(v)) stk.push_back(a);
            } else if (n.op != BVOp::Var && n.op != BVOp::Const) {
                stk.push_back(n.a);
                stk.push_back(n.b);
                stk.push_back(n.c);
            }
        }
        return true;
    };
    if (!accounted(oldW, oldStart, oldOut) || !accounted(newW, newStart, newOut)) return false;
    auto name = [&](BVNodeId c) { return callName(c); };
    for (size_t i = 0;; ++i) {
        if (i == oc.size() || i == nc.size()) {
            if (oc.size() == nc.size()) return false;
            out = i == oc.size() ? "new calls " + name(nc[i]) + " where old makes no more calls outside the module"
                                 : "old calls " + name(oc[i]) + " where new makes no more calls outside the module";
            return true;
        }
        if (name(oc[i]) != name(nc[i])) {
            out = "old calls " + name(oc[i]) + " where new calls " + name(nc[i]);
            return true;
        }
        const auto& oa = ctx.uf_args(oc[i]);
        const auto& na = ctx.uf_args(nc[i]);
        if (oa.size() != na.size()) return false;
        for (size_t k = 1; k < oa.size(); ++k) {
            if (oa[k] == na[k]) continue;
            // (A key holds what the call may reach, not only what it is
            // given: keys that differ do not show it is given different
            // values, so the calls up to here must be the same.)
            if (tainted[oa[k]] || tainted[na[k]] || vals[oa[k]] != vals[na[k]]) return false;
        }
    }
}

// Where a comparison of one pair gathers the functions whose values reach
// what it compares (FunctionEquivResult::functionValues).
thread_local std::set<uint32_t>* t_functionValues = nullptr;

void collectFunctionValues(const brass::verify::BVContext& ctx, brass::verify::BVNodeId root,
                           std::set<uint32_t>& out) {
    if (root == 0 || root >= ctx.nodes().size()) return;
    std::vector<brass::verify::BVNodeId> cone;
    std::vector<uint32_t> vars;
    ctx.compute_cone(root, cone, vars);
    for (brass::verify::BVNodeId id : cone) {
        const brass::verify::BVNode& n = ctx.nodes()[id];
        if (n.op == brass::verify::BVOp::Const && (n.imm >> 48) == 0x00F0u) {
            out.insert(static_cast<uint32_t>(n.imm & 0xFFFFFFFFu));
        }
    }
}


// Heap paths: "this", "arg_<i>", and fields under them ("this.p.q").
size_t pathDepth(const std::string& p) { return static_cast<size_t>(std::count(p.begin(), p.end(), '.')); }
std::string pathParent(const std::string& p) {
    const size_t d = p.rfind('.');
    return d == std::string::npos ? std::string() : p.substr(0, d);
}
std::string pathKey(const std::string& p) {
    const size_t d = p.rfind('.');
    return d == std::string::npos ? p : p.substr(d + 1);
}
// A path whose object the caller gives: under the receiver or a parameter
// (not a local object, a module object or a computed element).
bool isInputObjectPath(const std::string& p) {
    if (p.find('[') != std::string::npos || p.find('@') != std::string::npos) return false;
    const std::string root = p.substr(0, p.find('.'));
    if (root == "this") return true;
    if (root.size() <= 4 || root.compare(0, 4, "arg_") != 0) return false;
    return std::all_of(root.begin() + 4, root.end(), [](char c) { return c >= '0' && c <= '9'; });
}

// Whether the only unknown functions under `root` are typeof tests of what a
// value given to the function is (no arrays, no calls outside the module):
// a replay, which knows what each argument is, decides those.
bool coneHasUf(const brass::verify::BVContext& ctx, brass::verify::BVNodeId root, std::string_view name) {
    if (root == 0 || root >= ctx.nodes().size()) return false;
    std::vector<brass::verify::BVNodeId> cone;
    std::vector<uint32_t> vars;
    ctx.compute_cone(root, cone, vars);
    for (brass::verify::BVNodeId id : cone) {
        const brass::verify::BVNode& n = ctx.nodes()[id];
        if (n.op == brass::verify::BVOp::UF && ctx.uf_symbol_name(n.imm) == name) return true;
    }
    return false;
}

bool coneUnknownsAreTypeofTests(const brass::verify::BVContext& ctx, brass::verify::BVNodeId root) {
    using brass::verify::BVOp;
    const auto& nodes = ctx.nodes();
    if (root >= nodes.size()) return true;
    std::vector<uint8_t> vis(nodes.size(), 0);
    std::vector<brass::verify::BVNodeId> stk = {root};
    vis[root] = 1;
    while (!stk.empty()) {
        const auto u = stk.back();
        stk.pop_back();
        const auto& n = nodes[u];
        if (n.op == BVOp::ArrayVar || n.op == BVOp::Select || n.op == BVOp::Store) return false;
        if (n.op == BVOp::UF) {
            const std::string_view sym = ctx.uf_symbol_name(n.imm);
            if (sym != "typeof" && sym != "typeof:object") return false;
            continue;   // its arguments are constants: where the value came from, the tag
        }
        for (auto ch : {n.a, n.b, n.c}) {
            if (ch < nodes.size() && !vis[ch]) { vis[ch] = 1; stk.push_back(ch); }
        }
    }
    return true;
}

// The parameters a function tests for undefined or null: `p == null`,
// `p === undefined`, `p ?? d`, `typeof p` (a default value is the first).
void markKindTestedParams(const il::Function& fn, std::vector<bool>& out) {
    const il::ValueId first = static_cast<il::ValueId>(fn.firstSourceParam());
    const size_t count = fn.callerParamCount();
    std::unordered_map<il::ValueId, il::Op> defOp;
    for (const auto& blk : fn.blocks) {
        for (const auto& inst : blk.instructions) {
            if (inst.result != il::kNoValue) defOp[inst.result] = inst.op;
        }
    }
    auto paramOf = [&](il::ValueId v) -> int64_t {
        return (v >= first && v < first + count) ? static_cast<int64_t>(v - first) : -1;
    };
    auto isNullConst = [&](il::ValueId v) {
        auto it = defOp.find(v);
        return it != defOp.end() && (it->second == il::Op::ConstUndefined || it->second == il::Op::ConstNull);
    };
    for (const auto& blk : fn.blocks) {
        for (const auto& inst : blk.instructions) {
            if (inst.operands.empty()) continue;
            int64_t p = -1;
            switch (inst.op) {
                case il::Op::IsNullish:
                case il::Op::TypeOf:
                case il::Op::TypeOfIs:
                    p = paramOf(inst.operands[0]);
                    break;
                case il::Op::CmpEq:
                case il::Op::StrictEq:
                case il::Op::LooseEq:
                case il::Op::CmpNe:
                    if (inst.operands.size() < 2) break;
                    if (isNullConst(inst.operands[1])) p = paramOf(inst.operands[0]);
                    else if (isNullConst(inst.operands[0])) p = paramOf(inst.operands[1]);
                    break;
                default:
                    break;
            }
            if (p >= 0 && static_cast<size_t>(p) < out.size()) out[static_cast<size_t>(p)] = true;
        }
    }
}


}  // namespace equiv_detail

using namespace equiv_detail;

// The objects of a comparison are the ones the unaliased run read or wrote
// through: the receiver, parameters used as objects, and fields that are
// objects (`this.p`). Each way they can be the same objects is compared, with
// the members of a group sharing one object (fields, and identity: their
// values are its token). A grouping matters only where a group holds the
// receiver (whose identity no unaliased run can equal) or an object written
// through; otherwise the unaliased run, whose fields are independent, already
// covers it (and parameters' identity is their value, so one run covers
// `a === b`). The pair is equivalent when every aliasing is; the first
// aliasing with a counterexample, or that cannot be decided, is the answer.
static FunctionEquivResult compareIlFunctionPairAliasings(const il::Module& oldMod,
                                                          const il::Function& oldFn,
                                                          const il::Module& newMod,
                                                          const il::Function& newFn,
                                                          bool strictJs32Bitwise,
                                                          int32_t domainMin,
                                                          int32_t domainMax);
static FunctionEquivResult compareIlFunctionPairKinds(const il::Module& oldMod,
                                                      const il::Function& oldFn,
                                                      const il::Module& newMod,
                                                      const il::Function& newFn,
                                                      bool strictJs32Bitwise,
                                                      int32_t domainMin,
                                                      int32_t domainMax);

// Parameters are numbers (or objects) in what is proven. A parameter either
// version tests for undefined or null may also be one of those in a search
// for a counterexample, which the replay, given undefined or null, confirms.
FunctionEquivResult compareIlFunctionPair(const il::Module& oldMod,
                                          const il::Function& oldFn,
                                          const il::Module& newMod,
                                          const il::Function& newFn,
                                          bool strictJs32Bitwise,
                                          int32_t domainMin,
                                          int32_t domainMax) {
    std::set<uint32_t> functionValues;
    std::set<uint32_t>* outerSink = t_functionValues;
    t_functionValues = &functionValues;
    struct Restore {
        std::set<uint32_t>* prev;
        ~Restore() { t_functionValues = prev; }
    } restore{outerSink};
    FunctionEquivResult res = compareIlFunctionPairKinds(oldMod, oldFn, newMod, newFn, strictJs32Bitwise,
                                                         domainMin, domainMax);
    res.functionValues.assign(functionValues.begin(), functionValues.end());
    return res;
}

static FunctionEquivResult compareIlFunctionPairKinds(const il::Module& oldMod,
                                                      const il::Function& oldFn,
                                                      const il::Module& newMod,
                                                      const il::Function& newFn,
                                                      bool strictJs32Bitwise,
                                                      int32_t domainMin,
                                                      int32_t domainMax) {
    FunctionEquivResult res = compareIlFunctionPairAliasings(oldMod, oldFn, newMod, newFn, strictJs32Bitwise,
                                                             domainMin, domainMax);
    if (res.status == EquivStatus::Counterexample) return res;
    std::vector<bool> kinded(std::max(oldFn.callerParamCount(), newFn.callerParamCount()), false);
    markKindTestedParams(oldFn, kinded);
    markKindTestedParams(newFn, kinded);
    if (std::none_of(kinded.begin(), kinded.end(), [](bool b) { return b; })) return res;
    FunctionEquivResult k = compareIlFunctionPairRoots(oldMod, oldFn, newMod, newFn, strictJs32Bitwise, domainMin,
                                                       domainMax, nullptr, nullptr, false, &kinded);
    if (k.status == EquivStatus::Counterexample) return k;
    // The pair is proven only if it is where those parameters are undefined
    // or null too: otherwise it is proven for numbers, and undecided.
    const bool provenToo = k.status == EquivStatus::Equivalent || k.status == EquivStatus::Bounded;
    if (!provenToo && (res.status == EquivStatus::Equivalent || res.status == EquivStatus::Bounded)) {
        std::string names;
        for (size_t i = 0; i < kinded.size(); ++i) {
            if (!kinded[i]) continue;
            const std::string n = i < res.paramNames.size() ? res.paramNames[i] : "arg_" + std::to_string(i);
            names += (names.empty() ? "" : " or ") + n;
        }
        res.status = EquivStatus::Unknown;
        res.bounds = {};
        res.proofCertified = false;
        res.proofCertKind.clear();
        const std::string np = "not proven: ";
        res.detail = "proven for numbers; where " + names + " is undefined or null, " +
                     (k.detail.rfind(np, 0) == 0 ? k.detail.substr(np.size()) : k.detail);
    } else if (provenToo && res.status == EquivStatus::Equivalent) {
        if (k.status != EquivStatus::Equivalent || !k.proofCertified) {
            res.proofCertified = false;
            res.proofCertKind = "heuristic_unchecked";
        }
    }
    return res;
}

static FunctionEquivResult compareIlFunctionPairAliasings(const il::Module& oldMod,
                                                          const il::Function& oldFn,
                                                          const il::Module& newMod,
                                                          const il::Function& newFn,
                                                          bool strictJs32Bitwise,
                                                          int32_t domainMin,
                                                          int32_t domainMax) {
    RunObjects objs;
    FunctionEquivResult base = compareIlFunctionPairRoots(oldMod, oldFn, newMod, newFn, strictJs32Bitwise,
                                                          domainMin, domainMax, nullptr, &objs);
    const size_t numParams = std::max(oldFn.callerParamCount(), newFn.callerParamCount());
    auto paramIndex = [](const std::string& p) -> int64_t {
        return (p.size() > 4 && p.compare(0, 4, "arg_") == 0 && p.find('.') == std::string::npos)
                   ? static_cast<int64_t>(std::stoul(p.substr(4)))
                   : -1;
    };
    auto display = [&](const std::string& p) {
        const size_t dot = p.find('.');
        std::string root = p.substr(0, dot);
        const int64_t i = paramIndex(root);
        if (i >= 0 && static_cast<size_t>(i) < numParams && static_cast<size_t>(i) < base.paramNames.size()) {
            root = base.paramNames[static_cast<size_t>(i)];
        }
        return dot == std::string::npos ? root : root + p.substr(dot);
    };

    std::vector<std::string> nodes;
    bool elementObject = false;
    for (const std::string& r : objs.receivers) {
        if (objs.strings.count(r)) continue;
        if (r.find('[') != std::string::npos || r.find('@') != std::string::npos) {
            elementObject = true;
            continue;
        }
        if (isInputObjectPath(r)) nodes.push_back(r);
    }
    // A value compared with === to the receiver or to an object may be it:
    // it is one of the objects too (`v === this`).
    for (bool grew = true; grew;) {
        grew = false;
        for (const auto& [a, b] : objs.compared) {
            for (const auto& [x, y] : {std::pair{a, b}, std::pair{b, a}}) {
                const bool xObj = x == "this" || std::find(nodes.begin(), nodes.end(), x) != nodes.end();
                if (!xObj || !isInputObjectPath(y) || objs.strings.count(y)) continue;
                for (const std::string& p : {x, y}) {
                    if (std::find(nodes.begin(), nodes.end(), p) == nodes.end()) {
                        nodes.push_back(p);
                        grew = true;
                    }
                }
            }
        }
    }
    // Shallowest first, the receiver before parameters: a group's first is its representative.
    std::sort(nodes.begin(), nodes.end(), [](const std::string& a, const std::string& b) {
        const size_t da = pathDepth(a), db = pathDepth(b);
        if (da != db) return da < db;
        const bool ta = a.compare(0, 4, "this") == 0, tb = b.compare(0, 4, "this") == 0;
        if (ta != tb) return ta;
        return a < b;
    });

    // Where identities are compared, the unaliased run is run again with each
    // object its own token: distinct objects are never ===, and objects that
    // are one are the groupings' (where their fields are one from the start;
    // the unaliased run's own `a === b`, an equality of two values, kept their
    // fields apart up to it).
    auto isCompared = [&](const std::string& p) {
        for (const auto& [a, b] : objs.compared) {
            if (a == p || b == p) return true;
        }
        return false;
    };
    bool identity = false;
    for (const std::string& n : nodes) identity = identity || isCompared(n);
    if (identity) {
        Aliasing apart;
        apart.argRoot.assign(numParams, std::string());
        apart.argToken.assign(numParams, std::string());
        for (const std::string& n : nodes) {
            const int64_t i = paramIndex(n);
            if (i >= 0 && static_cast<size_t>(i) < numParams) {
                apart.argRoot[static_cast<size_t>(i)] = n;
                apart.argToken[static_cast<size_t>(i)] = n;
            } else if (pathDepth(n) > 0) {
                apart.seeds[n] = n;
            }
        }
        RunObjects again;
        base = compareIlFunctionPairRoots(oldMod, oldFn, newMod, newFn, strictJs32Bitwise, domainMin, domainMax,
                                          &apart, &again);
        objs.written.insert(again.written.begin(), again.written.end());
    }
    if (base.status != EquivStatus::Equivalent && base.status != EquivStatus::Bounded) return base;
    // An object at a computed index is not one path: `a[i]` may be `a[0]` or
    // any other object of the function, and writes through one are not seen
    // through the others.
    if (elementObject && !objs.written.empty()) {
        base.status = EquivStatus::Unknown;
        base.proofCertified = false;
        base.proofCertKind.clear();
        base.detail = "an object read at a computed index (a[i].x) may be any of the function's objects, "
                      "and that aliasing is not checked";
        return base;
    }
    if (nodes.size() < 2) return base;
    constexpr size_t kMaxObjects = 8;   // 4140 groupings, of which kMaxRuns are compared
    constexpr size_t kMaxRuns = 128;
    if (nodes.size() > kMaxObjects) {
        base.status = EquivStatus::Unknown;
        base.proofCertified = false;
        base.proofCertKind.clear();
        base.detail = "equivalent with no two of its " + std::to_string(nodes.size()) +
                      " objects the same; their aliasing (more than " + std::to_string(kMaxObjects) +
                      " objects) is not checked";
        return base;
    }

    const size_t k = nodes.size();
    std::unordered_map<std::string, size_t> nodeIndex;
    for (size_t i = 0; i < k; ++i) nodeIndex[nodes[i]] = i;
    // Restricted growth strings, all together (all 0) to all apart (0, 1, 2,
    // ...): block[i] is node i's group, at most one past block[0..i-1]'s largest.
    std::vector<size_t> block(k, 0);
    auto advance = [&]() {
        for (size_t i = k; i-- > 1;) {
            size_t mx = 0;
            for (size_t j = 0; j < i; ++j) mx = std::max(mx, block[j]);
            if (block[i] <= mx) {
                ++block[i];
                for (size_t j = i + 1; j < k; ++j) block[j] = 0;
                return true;
            }
        }
        return false;
    };
    // The fewest objects made one first: a counterexample names the least aliasing.
    std::vector<std::vector<size_t>> groupings;
    for (bool more = true; more; more = advance()) groupings.push_back(block);
    std::stable_sort(groupings.begin(), groupings.end(), [](const auto& a, const auto& b) {
        return *std::max_element(a.begin(), a.end()) > *std::max_element(b.begin(), b.end());
    });
    bool anyBounded = base.status == EquivStatus::Bounded;
    size_t runs = 0;
    for (const auto& grouping : groupings) {
        block = grouping;
        std::map<size_t, std::vector<size_t>> groups;
        for (size_t i = 0; i < k; ++i) groups[block[i]].push_back(i);
        if (groups.size() == k) continue;   // all apart: `base`
        bool matters = false;
        for (const auto& [g, members] : groups) {
            if (members.size() < 2) continue;
            for (size_t m : members) {
                matters = matters || nodes[m] == "this" || objs.written.count(nodes[m]) > 0 || isCompared(nodes[m]);
            }
        }
        if (!matters) continue;

        // Where each object is under this grouping: a group is its
        // representative's object, and a field path runs through the objects
        // its prefixes are.
        std::function<std::string(const std::string&)> canonPath;
        auto repOf = [&](size_t n) { return groups[block[n]].front(); };
        auto structPath = [&](size_t n) {
            const std::string& p = nodes[n];
            return pathDepth(p) == 0 ? p : canonPath(pathParent(p)) + "." + pathKey(p);
        };
        canonPath = [&](const std::string& p) -> std::string {
            auto it = nodeIndex.find(p);
            if (it != nodeIndex.end()) return structPath(repOf(it->second));
            if (pathDepth(p) == 0) return p;
            return canonPath(pathParent(p)) + "." + pathKey(p);
        };
        // Two nodes of different groups at one place are one object: not a grouping.
        std::map<std::string, size_t> at;
        bool valid = true;
        for (size_t i = 0; i < k && valid; ++i) {
            auto [it, fresh] = at.emplace(structPath(i), block[i]);
            valid = fresh || it->second == block[i];
        }
        if (!valid) continue;
        if (++runs > kMaxRuns) {
            base.status = EquivStatus::Unknown;
            base.proofCertified = false;
            base.proofCertKind.clear();
            base.detail = "equivalent with no two of its " + std::to_string(k) +
                          " objects the same; their aliasing (more than " + std::to_string(kMaxRuns) +
                          " groupings) is not checked";
            return base;
        }

        Aliasing al;
        al.grouped = true;
        al.argRoot.assign(numParams, std::string());
        al.argToken.assign(numParams, std::string());
        std::vector<std::vector<std::string>> together;
        for (const auto& [g, members] : groups) {
            if (members.size() < 2) {
                // Alone, but its identity is compared: its own object, as in the unaliased run.
                const std::string& p = nodes[members.front()];
                if (!identity) continue;
                if (const int64_t i = paramIndex(p); i >= 0 && static_cast<size_t>(i) < numParams) {
                    al.argToken[static_cast<size_t>(i)] = p;
                    al.argRoot[static_cast<size_t>(i)] = p;   // the replay's object for it
                } else if (pathDepth(p) > 0) {
                    al.seeds[structPath(members.front())] = structPath(members.front());
                }
                continue;
            }
            const std::string rep = structPath(members.front());
            std::vector<std::string> names;
            for (size_t m : members) {
                names.push_back(display(nodes[m]));
                const std::string& p = nodes[m];
                if (pathDepth(p) > 0) {
                    al.seeds[structPath(m)] = rep;
                } else if (const int64_t i = paramIndex(p); i >= 0 && static_cast<size_t>(i) < numParams) {
                    al.argToken[static_cast<size_t>(i)] = rep;
                    if (p != rep) al.argRoot[static_cast<size_t>(i)] = rep;
                }
            }
            together.push_back(std::move(names));
        }
        RunObjects runObjs;
        FunctionEquivResult r = compareIlFunctionPairRoots(oldMod, oldFn, newMod, newFn, strictJs32Bitwise,
                                                           domainMin, domainMax, &al, &runObjs);
        // An aliasing that reaches an object the unaliased run did not use
        // has groupings of its own, not enumerated here.
        std::set<std::string> known;
        for (size_t i = 0; i < k; ++i) known.insert(canonPath(nodes[i]));
        for (const std::string& rcv : runObjs.receivers) {
            if (runObjs.strings.count(rcv) || !isInputObjectPath(rcv) || known.count(rcv)) continue;
            r.status = EquivStatus::Unknown;
            r.proofCertified = false;
            r.proofCertKind.clear();
            r.detail = "an aliasing reaches " + display(rcv) + ", an object the unaliased run does not use; "
                       "its aliasing is not checked";
            break;
        }
        std::string together1;
        for (const auto& names : together) {
            if (!together1.empty()) together1 += "; ";
            for (size_t m = 0; m < names.size(); ++m) together1 += (m ? " and " : "") + names[m];
        }
        if (r.status == EquivStatus::Bounded) {
            anyBounded = true;
            base.proofCertified = false;
            base.proofCertKind.clear();
            continue;
        }
        if (r.status == EquivStatus::Equivalent) {
            if (!r.proofCertified) {
                base.proofCertified = false;
                base.proofCertKind = "heuristic_unchecked";
            }
            continue;
        }
        r.proofCertified = false;
        r.proofCertKind.clear();
        r.detail = "with " + together1 + " the same object: " + r.detail;
        if (r.status == EquivStatus::Counterexample) {
            r.sameObjectAs.assign(numParams, std::string());
            for (size_t i = 0; i < numParams; ++i) {
                const std::string own = "arg_" + std::to_string(i);
                if (!al.argRoot[i].empty() && al.argRoot[i] != own) r.sameObjectAs[i] = display(al.argRoot[i]);
            }
            // A parameter that is its group's representative is the group's
            // receiver or field (`v` is `this.p`).
            for (const auto& [g, members] : groups) {
                const int64_t i = paramIndex(nodes[members.front()]);
                if (members.size() < 2 || i < 0 || static_cast<size_t>(i) >= numParams) continue;
                for (size_t m : members) {
                    if (paramIndex(nodes[m]) < 0) {
                        r.sameObjectAs[static_cast<size_t>(i)] = display(nodes[m]);
                        break;
                    }
                }
            }
            r.sameObjects = std::move(together);
        }
        return r;
    }
    if (anyBounded) {
        base.status = EquivStatus::Bounded;
        base.proofCertified = false;
        base.proofCertKind.clear();
    }
    base.detail += " (each aliasing of its " + std::to_string(k) + " objects checked)";
    return base;
}

}  // namespace bronze::check
