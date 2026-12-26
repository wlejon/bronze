#include "opt/core/outline_loops.h"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "abi/bronze_abi.h"
#include "opt/core/cfg.h"
#include "opt/core/cfg_edit.h"
#include "opt/core/liveness.h"
#include "opt/core/loops.h"
#include "opt/core/remake.h"
#include "opt/core/uses.h"

namespace bronze::opt {

namespace {

// What goes through a parameter, a result and a record's slot.
bool crosses(il::Type t) {
    return t == il::Type::Dynamic || t == il::Type::F64 || t == il::Type::I32 || t == il::Type::Bool;
}

bool suspends(const il::Block& block) {
    return std::any_of(block.instructions.begin(), block.instructions.end(), [](const il::Instruction& i) {
        return i.op == il::Op::CoroSuspend || i.op == il::Op::CoroMode;
    });
}

// An edge out of the loop.
struct Exit {
    Edge edge;
    size_t target;   // into Region::targets
};

struct Region {
    BlockId header = kNoBlock;
    std::vector<BlockId> blocks;      // the header first
    std::vector<uint8_t> in;          // by block
    std::vector<Exit> exits;
    std::vector<BlockId> targets;
};

// The loop's blocks and the ways out, or nothing when it has to stay.
std::optional<Region> regionOf(const il::Function& fn, const Cfg& cfg, const Loop& loop) {
    Region r;
    r.header = loop.header;
    if (r.header == 0) return std::nullopt;
    r.in.assign(fn.blocks.size(), 0);
    const auto add = [&](BlockId b) {
        r.blocks.push_back(b);
        r.in[b] = 1;
    };
    add(r.header);
    for (BlockId b : loop.blocks)
        if (b != r.header) add(b);
    // A block that only the loop enters goes with it when it throws, or does
    // next to nothing before it goes on: a `break` is one.
    const auto small = [&](const il::Block& b) {
        const il::Op last = b.instructions.back().op;
        return last == il::Op::Throw || (last == il::Op::Jump && b.instructions.size() <= 4);
    };
    for (size_t i = 0; i < r.blocks.size(); ++i) {
        for (BlockId s : cfg.succs(r.blocks[i])) {
            if (r.in[s] || s == fn.blocks[r.header].handler || !small(fn.blocks[s]) || suspends(fn.blocks[s])) continue;
            const auto& preds = cfg.preds(s);
            if (std::all_of(preds.begin(), preds.end(), [&](BlockId p) { return r.in[p] != 0; })) add(s);
        }
    }
    const BlockId handler = fn.blocks[r.header].handler;
    for (BlockId b : r.blocks) {
        const il::Block& block = fn.blocks[b];
        // (A `return` in a `try` is in the loop by the way its handler goes on.)
        if (suspends(block) || block.instructions.back().op == il::Op::Ret) return std::nullopt;
        // A throw goes to a handler inside, or to the one the call will have.
        if (block.handler != handler && (block.handler == kNoBlock ? blockCanThrow(block) : !r.in[block.handler])) {
            return std::nullopt;
        }
        for (const Edge& e : cfg.outEdges(b)) {
            if (e.kind == EdgeKind::Throw || r.in[e.to]) continue;
            const auto at = std::find(r.targets.begin(), r.targets.end(), e.to);
            r.exits.push_back({e, static_cast<size_t>(at - r.targets.begin())});
            if (at == r.targets.end()) r.targets.push_back(e.to);
        }
    }
    if (r.exits.empty() || (handler != kNoBlock && r.in[handler])) return std::nullopt;
    return r;
}

// A value the loop leaves behind: an argument of one of its exits, or one it
// defines that is read afterwards.
struct Left {
    il::Type type;
    size_t target = 0, arg = 0;
    ValueId value = kNoValue;
};

class Builder {
public:
    Builder(il::Function& fn, il::Block& block) : fn_(fn), block_(block) {}

    ValueId add(il::Op op, il::Type type, std::vector<ValueId> operands = {}) {
        il::Instruction inst;
        inst.op = op;
        inst.type = type;
        inst.span = span;
        inst.operands = std::move(operands);
        if (type != il::Type::Void) inst.result = fn_.valueCount++;
        block_.instructions.push_back(std::move(inst));
        return last().result;
    }
    il::Instruction& last() { return block_.instructions.back(); }
    ValueId number(int32_t v) {
        const ValueId id = add(il::Op::ConstI32, il::Type::I32);
        last().immI32 = v;
        return id;
    }
    ValueId boxed(ValueId v, il::Type type) {
        if (type == il::Type::Dynamic) return v;
        const ValueId id = add(il::Op::Box, il::Type::Dynamic, {v});
        last().boxType = type;
        return id;
    }
    // Any value of the type: read by nothing.
    ValueId any(il::Type type) {
        return add(type == il::Type::F64    ? il::Op::ConstF64
                   : type == il::Type::I32  ? il::Op::ConstI32
                   : type == il::Type::Bool ? il::Op::ConstBool
                                            : il::Op::ConstUndefined,
                   type);
    }

    Span span;

private:
    il::Function& fn_;
    il::Block& block_;
};

// What a stack trace calls the body: the function it is the body of.
std::string shownName(const il::Function& body) {
    if (!body.displayName.empty()) return body.displayName;
    if (body.name.rfind("__anon_fn", 0) == 0) return "<anonymous>";
    constexpr std::string_view kBody = ".body";
    std::string name = body.name;
    if (name.size() > kBody.size() && name.ends_with(kBody)) name.resize(name.size() - kBody.size());
    return name;
}

bool outline(il::Module& module, uint32_t index, const Region& r, const Cfg& cfg, const DomTree& dom, uint32_t number) {
    il::Function& fn = module.functions[index];
    const Liveness live(fn, cfg);
    const DefUse defs(fn);
    const auto definedInside = [&](ValueId v) {
        const DefSite& d = defs.def(v);
        return (d.kind == DefSite::Kind::BlockParam || d.kind == DefSite::Kind::Instruction) && r.in[d.block];
    };

    // What it reads: the header's parameters, then the rest.
    struct Incoming {
        ValueId value;
        il::Type type;
        std::vector<il::Instruction> remake;
        ValueId entry = kNoValue;
    };
    std::vector<Incoming> incoming;
    const std::vector<il::BlockParam> headerParams = fn.blocks[r.header].params;
    for (const il::BlockParam& p : headerParams) incoming.push_back({p.id, p.type, {}});
    for (ValueId v : live.liveIn(r.header)) {
        if (std::any_of(incoming.begin(), incoming.end(), [&](const Incoming& in) { return in.value == v; })) continue;
        // (Live over the loop only, it stays where it is.)
        const auto& uses = defs.uses(v);
        if (std::none_of(uses.begin(), uses.end(), [&](const UseSite& u) { return r.in[u.block] != 0; })) continue;
        incoming.push_back({v, defs.type(v), remadeValue(fn, defs, v)});
    }

    // What it leaves.
    std::vector<Left> left;
    for (size_t t = 0; t < r.targets.size(); ++t) {
        const auto& params = fn.blocks[r.targets[t]].params;
        for (size_t a = 0; a < params.size(); ++a) left.push_back({params[a].type, t, a, kNoValue});
    }
    for (ValueId v = 0; v < fn.valueCount; ++v) {
        if (!definedInside(v)) continue;
        const auto& uses = defs.uses(v);
        if (std::any_of(uses.begin(), uses.end(), [&](const UseSite& u) { return !r.in[u.block] && cfg.reachable(u.block); })) {
            left.push_back({defs.type(v), 0, 0, v});
        }
    }
    const auto fits = [](const auto& x) { return crosses(x.type); };
    if (!std::all_of(left.begin(), left.end(), fits)) return false;
    if (!std::all_of(incoming.begin(), incoming.end(), [&](const Incoming& in) { return !in.remake.empty() || fits(in); })) return false;

    const bool many = r.targets.size() > 1;
    const bool record = left.size() + (many ? 1 : 0) > 1;

    il::Function f;
    f.name = fn.name + ".loop" + std::to_string(number);
    f.displayName = shownName(fn);
    f.descFlags = (fn.descFlags & ~static_cast<uint32_t>(BRONZE_FN_DESC_ASYNC)) | BRONZE_FN_DESC_PART;
    f.isStrict = fn.isStrict;
    f.returnType = record ? il::Type::Dynamic : many ? il::Type::I32 : left.empty() ? il::Type::Void : left[0].type;
    f.sourceFile = fn.sourceFile;
    f.sourceBegin = UINT32_MAX;
    Span first;
    for (BlockId b : r.blocks) {
        for (const il::Instruction& inst : fn.blocks[b].instructions) {
            if (inst.span.end == 0 || inst.span.file != fn.sourceFile) continue;
            if (inst.span.begin < f.sourceBegin) f.sourceBegin = inst.span.begin, first = inst.span;
            f.sourceEnd = std::max(f.sourceEnd, inst.span.end);
        }
    }
    if (f.sourceEnd == 0) f.sourceBegin = fn.sourceBegin, f.sourceEnd = fn.sourceEnd;

    std::vector<ValueId> args;
    for (Incoming& in : incoming) {
        if (!in.remake.empty()) continue;
        in.entry = static_cast<ValueId>(f.params.size());
        f.params.push_back({"live" + std::to_string(in.entry), in.type});
        args.push_back(in.value);
    }
    f.requiredArgs = static_cast<uint32_t>(f.params.size());
    const ValueId up = f.requiredArgs;
    f.valueCount = fn.valueCount + up;

    // Its blocks: the entry, the loop's, and one for each way out.
    std::vector<BlockId> blockOf(fn.blocks.size(), kNoBlock);
    for (size_t i = 0; i < r.blocks.size(); ++i) blockOf[r.blocks[i]] = static_cast<BlockId>(i + 1);
    f.blocks.resize(1 + r.blocks.size() + r.exits.size());
    for (size_t i = 0; i < f.blocks.size(); ++i) f.blocks[i].id = static_cast<BlockId>(i);
    Builder entry(f, f.blocks[0]);
    std::vector<ValueId> now(f.valueCount);
    for (ValueId v = 0; v < fn.valueCount; ++v) now[v] = v + up;
    std::vector<ValueId> start;
    for (size_t i = 0; i < incoming.size(); ++i) {
        Incoming& in = incoming[i];
        for (il::Instruction& copy : in.remake) {
            const ValueId before = in.entry;
            in.entry = copy.result = f.valueCount++;
            for (ValueId& v : copy.operands) v = before;
            f.blocks[0].instructions.push_back(std::move(copy));
        }
        if (i < headerParams.size()) start.push_back(in.entry);
        else now[in.value] = in.entry;
    }
    entry.add(il::Op::Jump, il::Type::Void);
    entry.last().target = {1, std::move(start)};
    for (BlockId old : r.blocks) {
        il::Block& b = f.blocks[blockOf[old]];
        b = fn.blocks[old];
        b.id = blockOf[old];
        b.handler = b.handler != kNoBlock && r.in[b.handler] ? blockOf[b.handler] : kNoBlock;
        for (il::BlockParam& p : b.params) p.id += up;
        for (il::Instruction& inst : b.instructions) {
            if (inst.result != kNoValue) inst.result += up;
            for (ValueId& v : inst.operands) v = now[v];
            for (il::BlockTarget* t : {&inst.target, &inst.elseTarget}) {
                for (ValueId& v : t->args) v = now[v];
                // (Those that leave are turned below.)
                if (t->block != kNoBlock && r.in[t->block]) t->block = blockOf[t->block];
            }
        }
    }
    for (size_t i = 0; i < r.exits.size(); ++i) {
        const Exit& x = r.exits[i];
        const BlockId at = static_cast<BlockId>(1 + r.blocks.size() + i);
        il::Instruction& leaves = f.blocks[blockOf[x.edge.from]].instructions.back();
        il::BlockTarget& to = x.edge.kind == EdgeKind::BranchElse ? leaves.elseTarget : leaves.target;
        const std::vector<ValueId> passed = std::exchange(to.args, {});
        to.block = at;
        Builder b(f, f.blocks[at]);
        b.span = leaves.span;
        std::vector<ValueId> values;
        for (const Left& l : left) {
            if (l.value == kNoValue) values.push_back(l.target == x.target ? passed[l.arg] : kNoValue);
            else values.push_back(dom.dominates(defs.def(l.value).block, x.edge.from) ? l.value + up : kNoValue);
            if (values.back() == kNoValue) values.back() = b.any(l.type);
        }
        if (!record) {
            if (many) values = {b.number(static_cast<int32_t>(x.target))};
            b.add(il::Op::Ret, il::Type::Void, std::move(values));
            continue;
        }
        const ValueId none = b.add(il::Op::ConstUndefined, il::Type::Dynamic);
        const ValueId kept = b.add(il::Op::EnvCreate, il::Type::Dynamic, {none});
        b.last().immI32 = static_cast<int32_t>(left.size() + (many ? 1 : 0));
        uint32_t slot = 0;
        const auto keep = [&](ValueId v, il::Type type) {
            const ValueId box = b.boxed(v, type);
            b.add(il::Op::EnvSet, il::Type::Void, {kept, box});
            b.last().envIndex = slot++;
        };
        if (many) keep(b.number(static_cast<int32_t>(x.target)), il::Type::I32);
        for (size_t k = 0; k < left.size(); ++k) keep(values[k], left[k].type);
        b.add(il::Op::Ret, il::Type::Void, {kept});
    }

    // In its place, the call and the way on.
    const BlockId handler = fn.blocks[r.header].handler;
    std::vector<std::vector<ValueId>> passed(r.targets.size());
    ValueId way = kNoValue;
    {
        fn.blocks[r.header].instructions.clear();
        Builder b(fn, fn.blocks[r.header]);
        b.span = first;
        const ValueId answer = b.add(il::Op::Call, f.returnType);
        b.last().calleeIndex = static_cast<uint32_t>(module.functions.size());
        uint32_t slot = 0;
        const auto read = [&](il::Type type) {
            ValueId v = b.add(il::Op::EnvGet, il::Type::Dynamic, {answer});
            b.last().envIndex = slot++;
            return type == il::Type::Dynamic ? v : b.add(il::Op::Unbox, type, {v});
        };
        if (many) way = record ? read(il::Type::I32) : answer;
        for (const Left& l : left) {
            const ValueId v = record ? read(l.type) : answer;
            if (l.value == kNoValue) passed[l.target].push_back(v);
            else replaceAllUses(fn, l.value, v);
        }
        // Last: the header's own parameters go in as they came, though what
        // they became is what is read from here on.
        fn.blocks[r.header].instructions[0].operands = std::move(args);
    }
    BlockId at = r.header;
    for (size_t t = 0; t + 1 < r.targets.size(); ++t) {
        const BlockId next = t + 2 < r.targets.size() ? newBlock(fn).id : kNoBlock;
        if (next != kNoBlock) fn.blocks[next].handler = handler;
        Builder b(fn, fn.blocks[at]);
        b.span = first;
        const ValueId is = b.number(static_cast<int32_t>(t));
        b.add(il::Op::Branch, il::Type::Void, {b.add(il::Op::CmpEq, il::Type::Bool, {way, is})});
        b.last().target = {r.targets[t], passed[t]};
        if (next != kNoBlock) b.last().elseTarget = {next, {}};
        else b.last().elseTarget = {r.targets[t + 1], passed[t + 1]};
        at = next;
    }
    if (!many) {
        Builder b(fn, fn.blocks[r.header]);
        b.span = first;
        b.add(il::Op::Jump, il::Type::Void);
        b.last().target = {r.targets[0], passed[0]};
    }
    removeUnreachableBlocks(fn);
    module.functions.push_back(std::move(f));
    return true;
}

}  // namespace

size_t outlineCoroutineLoops(il::Module& module) {
    size_t moved = 0;
    const size_t count = module.functions.size();
    for (uint32_t i = 0; i < count; ++i) {
        if (!module.functions[i].isCoroutineBody() || module.functions[i].blocks.empty()) continue;
        uint32_t number = 0;
        for (bool again = true; again;) {
            again = false;
            const il::Function& fn = module.functions[i];
            const Cfg cfg(fn);
            const DomTree dom(cfg);
            const LoopForest forest(cfg, dom);
            // Each parent before its loops: the outermost that can go.
            for (const Loop& loop : forest.loops()) {
                const std::optional<Region> region = regionOf(fn, cfg, loop);
                if (!region || !outline(module, i, *region, cfg, dom, number)) continue;
                ++number;
                ++moved;
                again = true;
                break;
            }
        }
    }
    return moved;
}

}  // namespace bronze::opt
