// Job 4a: A SCOPE'S SLOT CARRIED ROUND A LOOP.
//
// A closure with state of its own (a random number's, a filter's), called in a
// loop and inlined there, reads its slot at the top of every round and writes
// it at the bottom:
//
//     head: ...            v = env.get E, s      env.set E, s, w     jump head
//
// The read waits for the write of the round before, and what the round knew of
// `w` (a number, an i32) is lost on the way through memory. When every write
// in the loop that could touch the slot is a store to exactly that slot, what
// the slot holds is known everywhere in the loop but on entry: it is read once
// in the preheader and passed round in a header parameter, and at each join
// where two different values meet, in a parameter there.
//
// THE STORES STAY where they are, so memory is at every point what it was, for
// the ways out of the loop, for G and for the collector: only reads go. The
// preheader's read runs before anything the loop does, and reads a record that
// is there (its value dominates the loop); an `env.get` cannot throw.
//
// A test of the read value (`is.number`) then asks about a header parameter,
// which loop hoisting (licm.cpp, ParamGuard) asks once in the preheader.

#include <algorithm>
#include <cstdint>
#include <vector>

#include "il/effects.h"
#include "opt/core/cfg.h"
#include "opt/core/cfg_edit.h"
#include "opt/core/loops.h"
#include "opt/core/uses.h"
#include "opt/redundancy/jobs.h"
#include "opt/redundancy/location.h"

namespace bronze::opt::redundancy {

namespace {

using il::Op;

// Each parameter wants a register for the whole loop: past this many the loop
// would keep them in its frame, where the slots were as good.
constexpr size_t kMaxCarried = 12;

// What the slot holds at a point: a value of the function, or the parameter
// still to be made for a block (`param` its block).
struct Held {
    ValueId value = kNoValue;
    BlockId param = kNoBlock;
    bool known() const { return value != kNoValue || param != kNoBlock; }
    bool operator==(const Held&) const = default;
};

class Carrier {
public:
    Carrier(JobContext& ctx, const Cfg& cfg, const LoopForest& loops, const DefUse& defs, const AliasInfo& alias)
        : ctx_(ctx), fn_(ctx.fn), cfg_(cfg), loops_(loops), defs_(defs), alias_(alias) {}

    // Carries every slot of the loop it can. The analyses stay good for the
    // next slot, but not for another loop once this answers true.
    bool run(uint32_t loopIndex, std::vector<ValueId>& replaced) {
        const Loop& loop = loops_.loop(loopIndex);
        const BlockId preheader = loops_.preheader(cfg_, loopIndex);
        if (preheader == kNoBlock || loop.latches.empty()) return false;
        // A handler in the loop is entered from the middle of a block, with no
        // arguments: what the slot held there cannot be passed. Nor can it be
        // to a resume point, where G is entered from outside.
        for (BlockId b : loop.blocks) {
            if (cfg_.throwSucc(b) != kNoBlock && loop.contains(cfg_.throwSucc(b))) return false;
            for (const il::Instruction& inst : fn_.blocks[b].instructions) {
                if (il::effectsOf(inst).barrier) return false;
            }
        }
        std::vector<il::Instruction> slots;  // a read of each
        for (BlockId b : loop.blocks) {
            if (fn_.blocks[b].cold) continue;
            for (const il::Instruction& inst : fn_.blocks[b].instructions) {
                if (inst.op != Op::EnvGet || inst.type != il::Type::Dynamic || inst.operands.size() != 1) continue;
                const DefSite& base = defs_.def(inst.operands[0]);
                if (base.kind != DefSite::Kind::Param && (base.kind == DefSite::Kind::None || loop.contains(base.block))) {
                    continue;
                }
                const Access read = readOf(inst, il::effectsOf(inst));
                if (read.immutable) continue;
                const bool seen = std::any_of(slots.begin(), slots.end(),
                                              [&](const il::Instruction& s) { return isRead(s, read); });
                if (!seen) slots.push_back(inst);
            }
        }
        bool any = false;
        size_t carried = 0;
        for (const il::Instruction& read : slots) {
            if (carried == kMaxCarried) break;
            if (!carry(loop, preheader, read, replaced)) continue;
            ++carried;
            any = true;
        }
        return any;
    }

private:
    // Whether `inst` puts a value into the slot; `clobbers`, when it may touch
    // it in another way.
    bool stores(const il::Instruction& inst, const Access& slot, bool& clobbers) const {
        const Access write = writeOf(inst, il::effectsOf(inst));
        if (write.empty() || !writeKillsRead(write, slot, alias_)) return false;
        const ValueId v = storedValue(inst);
        if (v != kNoValue && defs_.type(v) == il::Type::Dynamic && sameLocation(write.where, slot.where, alias_)) return true;
        clobbers = true;
        return false;
    }

    bool isRead(const il::Instruction& inst, const Access& slot) const {
        return inst.op == Op::EnvGet && inst.type == il::Type::Dynamic &&
               sameLocation(readOf(inst, il::effectsOf(inst)).where, slot.where, alias_);
    }

    bool carry(const Loop& loop, BlockId preheader, const il::Instruction& read, std::vector<ValueId>& replaced) {
        const Access slot = readOf(read, il::effectsOf(read));
        const size_t n = fn_.blocks.size();
        std::vector<ValueId> last(n, kNoValue);  // the block's last store
        bool stored = false;
        for (BlockId b : loop.blocks) {
            for (const il::Instruction& inst : fn_.blocks[b].instructions) {
                bool clobbers = false;
                if (stores(inst, slot, clobbers)) {
                    last[b] = storedValue(inst);
                    stored = true;
                }
                if (clobbers) return false;
            }
        }
        if (!stored) return false;  // loop hoisting moves the read out

        // What each block starts with: one value where every way in brings the
        // same, else a parameter. Once a parameter, always one, so it settles.
        std::vector<Held> in(n);
        in[loop.header].param = loop.header;
        const auto out = [&](BlockId b) { return last[b] != kNoValue ? Held{last[b], kNoBlock} : in[b]; };
        bool settled = false;
        for (size_t round = 0; !settled && round <= loop.blocks.size() + 1; ++round) {
            settled = true;
            for (BlockId b : cfg_.rpo()) {
                if (b == loop.header || !loop.contains(b) || in[b].param == b) continue;
                Held now;
                for (const Edge& e : cfg_.inEdges(b)) {
                    const Held from = out(e.from);
                    if (!from.known()) continue;
                    if (!now.known()) now = from;
                    else if (now != from) now = Held{kNoValue, b};
                }
                if (now == in[b]) continue;
                in[b] = now;
                settled = false;
            }
        }
        if (!settled) return false;

        // The read before the loop, then the parameters, then what is passed.
        il::Instruction first = read;
        first.result = newValue(fn_);
        std::vector<ValueId> param(n, kNoValue);
        const auto valueOf = [&](const Held& h) { return h.param != kNoBlock ? param[h.param] : h.value; };
        for (BlockId b : loop.blocks) {
            if (in[b].param != b) continue;
            param[b] = newValue(fn_);
            fn_.blocks[b].params.push_back(il::BlockParam{param[b], il::Type::Dynamic});
            fn_.carriedParams.push_back(param[b]);
        }
        for (BlockId b : loop.blocks) {
            if (param[b] == kNoValue) continue;
            for (const Edge& e : cfg_.inEdges(b)) {
                edgeTarget(fn_, e)->args.push_back(loop.contains(e.from) ? valueOf(out(e.from)) : first.result);
            }
        }
        auto& before = fn_.blocks[preheader].instructions;
        before.insert(before.end() - 1, std::move(first));

        for (BlockId b : loop.blocks) {
            ValueId held = valueOf(in[b]);
            auto& insts = fn_.blocks[b].instructions;
            std::vector<il::Instruction> kept;
            kept.reserve(insts.size());
            for (il::Instruction& inst : insts) {
                if (isRead(inst, slot)) {
                    replaced.resize(std::max<size_t>(replaced.size(), fn_.valueCount), kNoValue);
                    replaced[inst.result] = held;
                    ctx_.noteReplaced(inst.result, held);
                    ++ctx_.stats.loadsForwarded;
                    continue;
                }
                bool clobbers = false;
                if (stores(inst, slot, clobbers)) held = storedValue(inst);
                kept.push_back(std::move(inst));
            }
            insts = std::move(kept);
        }
        return true;
    }

    JobContext& ctx_;
    il::Function& fn_;
    const Cfg& cfg_;
    const LoopForest& loops_;
    const DefUse& defs_;
    const AliasInfo& alias_;
};

// Whether a loop reads and writes slots of scopes at all.
bool worthALook(const il::Function& fn) {
    bool reads = false, writes = false;
    for (const il::Block& block : fn.blocks) {
        for (const il::Instruction& inst : block.instructions) {
            reads |= inst.op == Op::EnvGet && !inst.envImmutable;
            writes |= inst.op == Op::EnvSet;
        }
    }
    return reads && writes;
}

}  // namespace

bool runSlotCarrying(JobContext& ctx) {
    il::Function& fn = ctx.fn;
    if (!ctx.options.hoistLoops || !worthALook(fn)) return false;
    bool any = false;
    // Outer loops first: one carried round the outer loop goes through the
    // inner ones on its way. After a change everything is built anew.
    for (uint32_t next = 0;;) {
        const Cfg cfg(fn);
        const DomTree dom(cfg);
        const LoopForest loops(cfg, dom);
        if (next >= loops.loops().size()) return any;
        const DefUse defs(fn);
        const AliasInfo alias(fn, &dom, ctx.moduleAlias);
        Carrier carrier(ctx, cfg, loops, defs, alias);
        std::vector<ValueId> replaced;
        bool changed = false;
        while (next < loops.loops().size() && !changed) changed = carrier.run(next++, replaced);
        if (!changed) return any;
        replaceAllUses(fn, replaced);
        any = true;
    }
}

}  // namespace bronze::opt::redundancy
