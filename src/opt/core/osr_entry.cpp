#include "opt/core/osr_entry.h"

#include <algorithm>
#include <unordered_map>
#include <utility>

#include "opt/core/liveness.h"
#include "opt/core/uses.h"

namespace bronze::opt {

namespace {

bool isConstant(const il::Instruction& inst) {
    switch (inst.op) {
        case il::Op::ConstF64:
        case il::Op::ConstI32:
        case il::Op::ConstBool:
        case il::Op::ConstUndefined:
        case il::Op::ConstNull:
        case il::Op::ModuleEnvGet:   // set once, before anything reads it
            return true;
        default:
            return false;
    }
}

// A value the entry can make again: a constant, the box of one, or the
// module's environment, which the backend reads where it is kept and holds in
// no value (the top level made it). The instructions, in order.
std::vector<il::Instruction> remade(const il::Function& fn, const DefUse& defs, ValueId v) {
    const il::Instruction* d = defs.defInst(fn, v);
    if (d && isConstant(*d)) return {*d};
    for (const UseSite& u : defs.uses(v)) {
        const il::Instruction& use = fn.blocks[u.block].instructions[u.inst];
        if (use.op != il::Op::ModuleEnvSet) continue;
        il::Instruction get;
        get.op = il::Op::ModuleEnvGet;
        get.type = il::Type::Dynamic;
        get.span = use.span;
        return {get};
    }
    if (d && d->op == il::Op::Box && d->operands.size() == 1) {
        const il::Instruction* of = defs.defInst(fn, d->operands[0]);
        if (of && isConstant(*of)) return {*of, *d};
    }
    return {};
}

// `v` written to `record`, in front of instruction `at`.
void keep(il::Function& f, std::vector<il::Instruction>& insts, size_t at, ValueId record, ValueId v, il::Type type) {
    il::Instruction set;
    set.op = il::Op::EnvSet;
    set.operands = {record, v};
    if (type != il::Type::Dynamic) {
        il::Instruction box;
        box.op = il::Op::Box;
        box.type = il::Type::Dynamic;
        box.boxType = type;
        box.operands = {v};
        box.result = set.operands[1] = f.valueCount++;
        insts.insert(insts.begin() + static_cast<ptrdiff_t>(at++), std::move(box));
    }
    insts.insert(insts.begin() + static_cast<ptrdiff_t>(at), std::move(set));
}

}  // namespace

std::optional<OsrFunction> enterAtLoop(const il::Function& fn, BlockId header,
                                       const std::function<std::optional<OsrHeld>(ValueId, il::Type)>& held) {
    if (fn.isExternal || fn.isCoroutineBody() || header == 0 || header >= fn.blocks.size()) return std::nullopt;
    const Cfg cfg(fn);
    if (!cfg.reachable(header)) return std::nullopt;
    const Liveness live(fn, cfg);
    const DefUse defs(fn);

    // The blocks that can still run, the header first.
    std::vector<uint8_t> kept(fn.blocks.size(), 0);
    std::vector<BlockId> order{header};
    kept[header] = 1;
    for (size_t i = 0; i < order.size(); ++i) {
        for (BlockId s : cfg.succs(order[i])) {
            if (!kept[s]) kept[s] = 1, order.push_back(s);
        }
    }

    OsrFunction out;
    il::Function& f = out.function;
    // Everything of `fn` but its blocks and what it says of its parameters.
    {
        f.name = fn.name;
        f.returnType = fn.returnType;
        f.isStrict = fn.isStrict;
        f.fnFlags = fn.fnFlags;
        f.nameKeyIndex = fn.nameKeyIndex;
        f.sourceFile = fn.sourceFile;
        f.sourceBegin = fn.sourceBegin;
        f.sourceEnd = fn.sourceEnd;
        f.displayName = fn.displayName;
        f.descFlags = fn.descFlags;
        f.entrySlowSite = fn.entrySlowSite;
        f.heat = fn.heat;
        f.harvestEntries = fn.harvestEntries;
        f.inlineScopes = fn.inlineScopes;
    }

    // Each value the header needs, and how it comes in.
    struct Incoming {
        ValueId value;
        il::Type type;
        std::vector<il::Instruction> remake;
        ValueId param = kNoValue;
        OsrHeld held = OsrHeld::AsIs;
        ValueId entry = kNoValue;   // its value in the entry block
    };
    std::vector<Incoming> incoming;
    const size_t headerParams = fn.blocks[header].params.size();
    for (const il::BlockParam& p : fn.blocks[header].params) incoming.push_back({p.id, p.type, {}});
    for (ValueId v : live.liveIn(header)) {
        const auto same = [&](const Incoming& in) { return in.value == v; };
        if (std::none_of(incoming.begin(), incoming.end(), same)) {
            incoming.push_back({v, defs.type(v), remade(fn, defs, v)});
        }
    }
    for (Incoming& in : incoming) {
        if (!in.remake.empty()) continue;
        const std::optional<OsrHeld> how = held(in.value, in.type);
        if (!how) return std::nullopt;
        in.held = *how;
        in.param = static_cast<ValueId>(f.params.size());
        const il::Type type = *how == OsrHeld::I32 ? il::Type::I32 : *how == OsrHeld::F64 ? il::Type::F64 : in.type;
        f.params.push_back({"live" + std::to_string(in.param), type});
        out.params.push_back({in.value, *how});
    }
    f.requiredArgs = static_cast<uint32_t>(f.params.size());

    // A parameter is the value of its index, so every value of `fn` moves up.
    const ValueId up = static_cast<ValueId>(f.params.size());
    f.valueCount = fn.valueCount + up;
    std::vector<BlockId> blockOf(fn.blocks.size(), il::kNoBlock);
    for (size_t i = 0; i < order.size(); ++i) blockOf[order[i]] = static_cast<BlockId>(i + 1);

    f.blocks.emplace_back();
    f.blocks[0].id = 0;
    for (BlockId old : order) {
        il::Block b = fn.blocks[old];
        b.id = blockOf[old];
        if (b.handler != il::kNoBlock) b.handler = blockOf[b.handler];
        // A block nothing throws in keeps no handler that is gone.
        for (il::BlockParam& p : b.params) p.id += up;
        for (il::Instruction& inst : b.instructions) {
            if (inst.result != kNoValue) inst.result += up;
            for (ValueId& v : inst.operands) v += up;
            for (il::BlockTarget* t : {&inst.target, &inst.elseTarget}) {
                if (t->block != il::kNoBlock) t->block = blockOf[t->block];
                for (ValueId& v : t->args) v += up;
            }
        }
        f.blocks.push_back(std::move(b));
    }

    // The entry block.
    std::vector<il::Instruction> entry;
    for (Incoming& in : incoming) {
        if (!in.remake.empty()) {
            ValueId last = kNoValue;
            for (il::Instruction& copy : in.remake) {
                copy.result = f.valueCount++;
                for (ValueId& v : copy.operands) v = last;
                last = copy.result;
                entry.push_back(std::move(copy));
            }
            in.entry = last;
        } else if (in.held == OsrHeld::AsIs) {
            in.entry = in.param;
        } else {
            il::Instruction box;
            box.op = il::Op::Box;
            box.type = il::Type::Dynamic;
            box.boxType = in.held == OsrHeld::I32 ? il::Type::I32 : il::Type::F64;
            box.operands = {in.param};
            box.result = f.valueCount++;
            in.entry = box.result;
            entry.push_back(std::move(box));
        }
    }
    il::Instruction jump;
    jump.op = il::Op::Jump;
    jump.target.block = 1;
    for (size_t i = 0; i < headerParams; ++i) jump.target.args.push_back(incoming[i].entry);
    entry.push_back(std::move(jump));
    f.blocks[0].instructions = std::move(entry);

    // A live value defined outside the kept blocks, or that is the same
    // wherever it is made, is the entry's. One the kept blocks define too (an
    // enclosing loop's, reached again through its latch) has two definitions:
    // each block where they may meet takes it as a parameter.
    std::vector<ValueId> renamed(f.valueCount, kNoValue);
    std::vector<size_t> two;
    for (size_t i = headerParams; i < incoming.size(); ++i) {
        const Incoming& in = incoming[i];
        const DefSite& d = defs.def(in.value);
        const bool inside = (d.kind == DefSite::Kind::BlockParam || d.kind == DefSite::Kind::Instruction) && kept[d.block];
        if (inside && in.remake.empty()) two.push_back(i);
        else renamed[in.value + up] = in.entry;
    }
    // Where a block's own remade constant is defined again its copy stays,
    // unused.
    const auto rename = [&](ValueId& v) {
        if (v < renamed.size() && renamed[v] != kNoValue) v = renamed[v];
    };
    for (size_t b = 1; b < f.blocks.size(); ++b) {
        for (il::Instruction& inst : f.blocks[b].instructions) {
            for (ValueId& v : inst.operands) rename(v);
            for (ValueId& v : inst.target.args) rename(v);
            for (ValueId& v : inst.elseTarget.args) rename(v);
        }
    }
    for (size_t i : two) {
        const Incoming& in = incoming[i];
        const ValueId v = in.value + up;
        const DefSite& d = defs.def(in.value);
        // Into each kept block it is live into, by a parameter of the block:
        // the ones a single edge enters fold away in the optimizer. A handler
        // takes no parameters: it reads the value from a record of its own,
        // written where the value is defined.
        std::vector<ValueId> at(f.blocks.size(), kNoValue);   // its value at a block's start
        std::vector<uint8_t> handler(f.blocks.size(), 0);
        ValueId record = kNoValue;
        for (BlockId old : order) {
            if (!live.isLiveIn(old, in.value)) continue;
            if (d.kind == DefSite::Kind::BlockParam && d.block == old) continue;
            const auto& edges = cfg.inEdges(old);
            if (std::any_of(edges.begin(), edges.end(), [](const Edge& e) { return e.kind == EdgeKind::Throw; })) {
                if (in.type != il::Type::Dynamic && in.type != il::Type::Bool && in.type != il::Type::F64 &&
                    in.type != il::Type::I32) {
                    return std::nullopt;
                }
                handler[blockOf[old]] = 1;
                if (record == kNoValue) {
                    il::Instruction none;
                    none.op = il::Op::ConstUndefined;
                    none.type = il::Type::Dynamic;
                    none.result = f.valueCount++;
                    il::Instruction make;
                    make.op = il::Op::EnvCreate;
                    make.type = il::Type::Dynamic;
                    make.immI32 = 1;
                    make.operands = {none.result};
                    record = make.result = f.valueCount++;
                    auto& insts = f.blocks[0].instructions;
                    insts.insert(insts.end() - 1, {std::move(none), std::move(make)});
                    keep(f, insts, insts.size() - 1, record, in.entry, in.type);
                }
            }
            at[blockOf[old]] = f.valueCount++;
        }
        for (BlockId old : order) {
            const BlockId b = blockOf[old];
            il::Block& block = f.blocks[b];
            // The value as the block goes on: its parameter's until the block
            // defines it.
            const bool defines = d.block == old;
            ValueId now = at[b] != kNoValue ? at[b] : v;
            if (defines && d.kind == DefSite::Kind::BlockParam) now = v;
            for (size_t k = 0; k < block.instructions.size(); ++k) {
                il::Instruction& inst = block.instructions[k];
                for (ValueId& u : inst.operands) {
                    if (u == v) u = now;
                }
                for (il::BlockTarget* t : {&inst.target, &inst.elseTarget}) {
                    if (t->block == il::kNoBlock) continue;
                    for (ValueId& u : t->args) {
                        if (u == v) u = now;
                    }
                    if (at[t->block] != kNoValue && !handler[t->block]) t->args.push_back(now);
                }
                if (inst.result == v) now = v;
            }
            if (record == kNoValue) continue;
            auto& insts = block.instructions;
            if (defines) {
                size_t after = 0;
                if (d.kind == DefSite::Kind::BlockParam) after = !insts.empty() && insts[0].op == il::Op::ExcTake;
                else while (insts[after++].result != v) {}
                keep(f, insts, after, record, v, in.type);
            }
            if (handler[b]) {
                il::Instruction get;
                get.op = il::Op::EnvGet;
                get.type = il::Type::Dynamic;
                get.operands = {record};
                get.result = in.type == il::Type::Dynamic ? at[b] : f.valueCount++;
                auto place = insts.begin() + (!insts.empty() && insts[0].op == il::Op::ExcTake ? 1 : 0);
                if (in.type != il::Type::Dynamic) {
                    il::Instruction unbox;
                    unbox.op = il::Op::Unbox;
                    unbox.type = in.type;
                    unbox.operands = {get.result};
                    unbox.result = at[b];
                    place = insts.insert(place, std::move(unbox));
                }
                insts.insert(place, std::move(get));
            }
        }
        for (BlockId b = 1; b < f.blocks.size(); ++b) {
            if (at[b] != kNoValue && !handler[b]) f.blocks[b].params.push_back({at[b], in.type});
        }
        // The header is live-in by definition, and block 1.
        f.blocks[0].instructions.back().target.args.push_back(in.entry);
    }
    return out;
}

}  // namespace bronze::opt
