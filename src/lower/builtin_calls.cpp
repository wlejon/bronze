// Calls of builtins whose arguments run code (13.3.6.1).
//
// `o.m(f())` reads `o.m` before it calls `f`, and lowerCall says so: a
// `prop.get`, the arguments, a `call.dynamic` of what was read. For a receiver
// whose method can only be a builtin the read has no effect and one answer, so
// it need not be made at all, and the call can take the builtin's own way in.
// Those receivers are a string, an array at the bare array shape, and a Map, a
// Set, a WeakMap, a WeakSet, a RegExp or a DataView at its class's instance shape: nothing of their
// own, and a prototype lockdown froze (runtime/lockdown.h). Each site of a
// builtin's name is split on that:
//
//     b:    c = <the receiver is one>
//           br c, after(undefined, true), read
//   read:   m = prop.get recv, <key>
//           jump after(m, false)
//   after(m, c): the arguments
//           br c, builtin, other(m)
// builtin:  r = method.call recv, args       ; or `collection.op`
//   other(m): r = call.dynamic m, recv, args
//
// The arguments may have given the array (RegExp, DataView) a method or a
// prototype of its own since. What was read is the builtin all the same, so
// `builtin` asks again, and where the answer has become no it calls the one
// `bronze_builtin_method` finds. A `collection.op` calls the builtin whatever
// the receiver has become, and a string becomes nothing else.

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "abi/bronze_abi.h"
#include "lower/lowerer.h"

namespace bronze::lower {

namespace {

// A kind of receiver, and what a name is on it.
struct Kind {
    il::Op test;
    int32_t imm;
    int32_t collectionOp = -1;  // the `collection.op`, or none: a `method.call`
};

constexpr std::string_view kArrayMethods[] = {
    "at",      "concat",      "copyWithin", "entries", "every",   "fill",      "filter",     "find",     "findIndex", "findLast",
    "findLastIndex", "flat",  "flatMap",    "forEach", "includes", "indexOf",  "join",       "keys",     "lastIndexOf", "map",
    "pop",     "push",        "reduce",     "reduceRight", "reverse", "shift", "slice",      "some",     "sort",      "splice",
    "toReversed", "toSorted", "toSpliced",  "unshift", "values",  "with"};
constexpr std::string_view kStringMethods[] = {
    "at",       "charAt",    "charCodeAt", "codePointAt", "concat",  "endsWith",   "includes", "indexOf",   "lastIndexOf",
    "localeCompare", "match", "matchAll",  "normalize",   "padEnd",  "padStart",   "repeat",   "replace",   "replaceAll",
    "search",   "slice",     "split",      "startsWith",  "substr",  "substring"};
constexpr std::string_view kDataViewMethods[] = {
    "getInt8", "getUint8", "getInt16", "getUint16", "getInt32", "getUint32", "getFloat32", "getFloat64", "getBigInt64", "getBigUint64",
    "setInt8", "setUint8", "setInt16", "setUint16", "setInt32", "setUint32", "setFloat32", "setFloat64", "setBigInt64", "setBigUint64"};

// The kinds of receiver on which `name` is a builtin, for a call of `argc`
// arguments (none: a spread).
//
// `own`: the program has a method of that name itself, which such a call is
// most likely of; the weak collections, the rarest, are then not asked about.
std::vector<Kind> kindsOf(std::string_view name, std::optional<size_t> argc, bool own) {
    std::vector<Kind> kinds;
    const auto in = [&](const auto& names) { return std::find(std::begin(names), std::end(names), name) != std::end(names); };
    if (in(kStringMethods)) kinds.push_back({il::Op::TypeOfIs, il::kTypeOfString});
    if (in(kArrayMethods)) kinds.push_back({il::Op::IsPlainArray, 0});
    if (in(kDataViewMethods)) kinds.push_back({il::Op::IsCollection, BRONZE_ABI_COLLECTION_DATAVIEW});
    if (name == "exec" || name == "test") kinds.push_back({il::Op::IsCollection, BRONZE_ABI_COLLECTION_REGEXP});
    const auto collection = [&](int32_t cls, int32_t op) { kinds.push_back({il::Op::IsCollection, cls, op}); };
    if (argc == 1u && name == "get") {
        collection(BRONZE_ABI_COLLECTION_MAP, BRONZE_ABI_COLLECTION_MAP_GET);
        if (!own) collection(BRONZE_ABI_COLLECTION_WEAKMAP, BRONZE_ABI_COLLECTION_WEAKMAP_GET);
    }
    if (argc == 1u && name == "has") {
        collection(BRONZE_ABI_COLLECTION_MAP, BRONZE_ABI_COLLECTION_MAP_HAS);
        collection(BRONZE_ABI_COLLECTION_SET, BRONZE_ABI_COLLECTION_SET_HAS);
        if (!own) collection(BRONZE_ABI_COLLECTION_WEAKMAP, BRONZE_ABI_COLLECTION_WEAK_HAS);
        if (!own) collection(BRONZE_ABI_COLLECTION_WEAKSET, BRONZE_ABI_COLLECTION_WEAK_HAS);
    }
    if (argc == 1u && name == "add") {
        collection(BRONZE_ABI_COLLECTION_SET, BRONZE_ABI_COLLECTION_SET_ADD);
        if (!own) collection(BRONZE_ABI_COLLECTION_WEAKSET, BRONZE_ABI_COLLECTION_WEAKSET_ADD);
    }
    if (argc == 2u && name == "set") {
        collection(BRONZE_ABI_COLLECTION_MAP, BRONZE_ABI_COLLECTION_MAP_SET);
        if (!own) collection(BRONZE_ABI_COLLECTION_WEAKMAP, BRONZE_ABI_COLLECTION_WEAKMAP_SET);
    }
    return kinds;
}

struct Place {
    il::BlockId block = il::kNoBlock;
    size_t index = 0;
};

// Builds the blocks of one site.
class Split {
public:
    Split(il::Function& fn, const il::Instruction& call) : fn_(fn), call_(call) {}

    il::BlockId blockLike(il::BlockId b) {
        il::Block blk;
        blk.id = static_cast<il::BlockId>(fn_.blocks.size());
        blk.handler = fn_.blocks[b].handler;
        fn_.blocks.push_back(std::move(blk));
        return fn_.blocks.back().id;
    }
    // What follows `at` in its block, moved to a block of its own; `at` goes.
    il::BlockId cutAfter(Place at) {
        const il::BlockId rest = blockLike(at.block);
        auto& from = fn_.blocks[at.block].instructions;
        auto& to = fn_.blocks[rest].instructions;
        const auto first = from.begin() + static_cast<std::ptrdiff_t>(at.index);
        to.assign(std::make_move_iterator(first + 1), std::make_move_iterator(from.end()));
        from.erase(first, from.end());
        return rest;
    }
    il::ValueId param(il::BlockId b, il::Type type) {
        const il::ValueId v = fn_.valueCount++;
        fn_.blocks[b].params.push_back({v, type});
        return v;
    }
    il::Instruction inst(il::Op op, il::Type type, std::vector<il::ValueId> operands) const {
        il::Instruction i;
        i.op = op;
        i.type = type;
        i.operands = std::move(operands);
        i.span = call_.span;
        return i;
    }
    il::ValueId put(il::BlockId b, il::Instruction i) {
        if (i.type != il::Type::Void) i.result = fn_.valueCount++;
        fn_.blocks[b].instructions.push_back(std::move(i));
        return fn_.blocks[b].instructions.back().result;
    }
    void jump(il::BlockId from, il::BlockId to, std::vector<il::ValueId> args = {}) {
        il::Instruction i = inst(il::Op::Jump, il::Type::Void, {});
        i.target = {.block = to, .args = std::move(args)};
        put(from, std::move(i));
    }
    void branch(il::BlockId from, il::ValueId c, il::BlockTarget yes, il::BlockTarget no) {
        il::Instruction i = inst(il::Op::Branch, il::Type::Void, {c});
        i.target = std::move(yes);
        i.elseTarget = std::move(no);
        put(from, std::move(i));
    }
    il::ValueId test(il::BlockId b, const Kind& kind, il::ValueId recv) {
        il::Instruction i = inst(kind.test, il::Type::Bool, {recv});
        i.immI32 = kind.imm;
        return put(b, std::move(i));
    }
    il::ValueId boolean(il::BlockId b, bool value) {
        il::Instruction i = inst(il::Op::ConstBool, il::Type::Bool, {});
        i.immI32 = value ? 1 : 0;
        return put(b, std::move(i));
    }

private:
    il::Function& fn_;
    const il::Instruction call_;
};

}  // namespace

void Lowerer::splitBuiltinCalls() {
    ownMethodNames_.clear();
    for (const il::Function& fn : ilModule_.functions) {
        const size_t dot = fn.displayName.rfind('.');
        if (dot != std::string::npos) ownMethodNames_.insert(fn.displayName.substr(dot + 1));
    }
    // The index, not a reference: registering the helper adds a function.
    for (size_t f = 0; f < ilModule_.functions.size(); ++f) {
        if (ilModule_.functions[f].isExternal) continue;
        for (il::BlockId b = 0; b < ilModule_.functions[f].blocks.size(); ++b) {
            // A site's call moves to a later block with what follows it, so a
            // block is done once its first site is split.
            for (size_t i = 0; i < ilModule_.functions[f].blocks[b].instructions.size(); ++i) {
                const il::Instruction& inst = ilModule_.functions[f].blocks[b].instructions[i];
                if ((inst.op == il::Op::DynamicCall || inst.op == il::Op::DynamicCallSpread) &&
                    splitBuiltinCall(f, b, i)) {
                    break;
                }
            }
        }
    }
}

bool Lowerer::splitBuiltinCall(size_t function, il::BlockId callBlock, size_t callIndex) {
    const il::Instruction call = ilModule_.functions[function].blocks[callBlock].instructions[callIndex];
    const bool spread = call.op == il::Op::DynamicCallSpread;
    if (call.operands.size() < 2 || call.result == il::kNoValue) return false;
    const il::ValueId method = call.operands[0], recv = call.operands[1];

    // The read, which nothing but this call uses.
    std::optional<Place> read;
    size_t uses = 0;
    {
        const il::Function& fn = ilModule_.functions[function];
        const auto count = [&](const std::vector<il::ValueId>& vs) { uses += static_cast<size_t>(std::count(vs.begin(), vs.end(), method)); };
        for (const il::Block& blk : fn.blocks) {
            for (size_t i = 0; i < blk.instructions.size(); ++i) {
                const il::Instruction& inst = blk.instructions[i];
                if (inst.result == method && inst.op == il::Op::PropGet && inst.operands[0] == recv) read = Place{blk.id, i};
                count(inst.operands);
                count(inst.target.args);
                count(inst.elseTarget.args);
            }
        }
    }
    if (!read || uses != 1) return false;
    const il::Instruction get = ilModule_.functions[function].blocks[read->block].instructions[read->index];
    const std::string& name = ilModule_.keyConstants[get.keyIndex];
    const bool own = ownMethodNames_.contains(name);
    const std::vector<Kind> kinds = kindsOf(name, spread ? std::nullopt : std::optional(call.operands.size() - 2), own);
    if (kinds.empty()) return false;
    const uint32_t finder = registerExternalFunction("bronze_builtin_method", il::Type::Dynamic, {il::Type::Dynamic, il::Type::Dynamic});
    il::Function& fn = ilModule_.functions[function];
    Split s(fn, call);

    // The call first: it is after the read, in the same block or another.
    const il::BlockId done = s.cutAfter({callBlock, callIndex});
    fn.blocks[done].params.push_back({call.result, il::Type::Dynamic});
    const il::BlockId after = s.cutAfter(*read);
    if (read->block == callBlock) callBlock = after;
    fn.blocks[after].params.push_back({method, il::Type::Dynamic});
    std::vector<il::ValueId> known;
    for (size_t k = 0; k < kinds.size(); ++k) known.push_back(s.param(after, il::Type::Bool));

    il::BlockId at = read->block;
    for (size_t k = 0; k < kinds.size(); ++k) {
        const il::BlockId yes = s.blockLike(at), no = s.blockLike(at);
        s.branch(at, s.test(at, kinds[k], recv), {.block = yes, .args = {}}, {.block = no, .args = {}});
        std::vector<il::ValueId> args{s.put(yes, s.inst(il::Op::ConstUndefined, il::Type::Dynamic, {}))};
        for (size_t j = 0; j < kinds.size(); ++j) args.push_back(s.boolean(yes, j == k));
        s.jump(yes, after, std::move(args));
        at = no;
    }
    fn.blocks[at].instructions.push_back(get);
    const il::ValueId got = fn.blocks[at].instructions.back().result = fn.valueCount++;
    std::vector<il::ValueId> args{got};
    for (size_t j = 0; j < kinds.size(); ++j) args.push_back(s.boolean(at, false));
    s.jump(at, after, std::move(args));

    const il::BlockId other = s.blockLike(callBlock);
    const il::ValueId callee = s.param(other, il::Type::Dynamic);
    il::Instruction dynamic = call;
    dynamic.operands[0] = callee;
    s.jump(other, done, {s.put(other, std::move(dynamic))});

    const std::vector<il::ValueId> operands(call.operands.begin() + 1, call.operands.end());
    at = callBlock;
    for (size_t k = 0; k < kinds.size(); ++k) {
        il::BlockId builtin = s.blockLike(at);
        const bool last = k + 1 == kinds.size();
        const il::BlockId next = last ? other : s.blockLike(at);
        s.branch(at, known[k], {.block = builtin, .args = {}},
                 {.block = next, .args = last ? std::vector<il::ValueId>{method} : std::vector<il::ValueId>{}});
        at = next;
        if (kinds[k].collectionOp >= 0) {
            il::Instruction op = s.inst(il::Op::CollectionOp, il::Type::Dynamic, operands);
            op.immI32 = kinds[k].collectionOp;
            s.jump(builtin, done, {s.put(builtin, std::move(op))});
            continue;
        }
        if (kinds[k].test != il::Op::TypeOfIs) {
            const il::BlockId still = s.blockLike(builtin), changed = s.blockLike(builtin);
            s.branch(builtin, s.test(builtin, kinds[k], recv), {.block = still, .args = {}}, {.block = changed, .args = {}});
            il::Instruction key = s.inst(il::Op::Box, il::Type::Dynamic, {});
            key.boxType = il::Type::Str;
            key.keyIndex = get.keyIndex;
            il::Instruction find = s.inst(il::Op::Call, il::Type::Dynamic, {recv, s.put(changed, std::move(key))});
            find.calleeIndex = finder;
            s.jump(changed, other, {s.put(changed, std::move(find))});
            builtin = still;
        }
        il::Instruction direct = s.inst(spread ? il::Op::MethodCallSpread : il::Op::MethodCall, il::Type::Dynamic, operands);
        direct.keyIndex = get.keyIndex;
        direct.icIndex = icSiteCounter_++;
        s.jump(builtin, done, {s.put(builtin, std::move(direct))});
    }
    ilModule_.icSiteCount = std::max(ilModule_.icSiteCount, icSiteCounter_);
    return true;
}

}  // namespace bronze::lower
