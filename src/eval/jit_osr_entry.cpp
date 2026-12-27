// The code of a frame halfway through a loop, built as tier 2 builds the
// function (jit_tier2_specializer.cpp): from its IL, with what the run so far
// has taught the IC sites.

#include "eval/jit_tier2_snapshot.h"

#include "abi/bronze_abi.h"
#include "il/feedback_site.h"
#include "opt/core/osr_entry.h"
#include "runtime/env.h"

#include <brass/mir/block.hpp>
#include <brass/mir/function.hpp>

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <optional>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace bronze::eval::detail {

namespace {

bool isNumber(uint64_t bits) { return bits <= BRONZE_ABI_NUMBER_MAX_BITS; }

bool isInt32(uint64_t bits) {
    if (!isNumber(bits)) return false;
    const double d = std::bit_cast<double>(bits);
    return d >= -2147483648.0 && d <= 2147483647.0 && d == std::trunc(d) && !(d == 0 && std::signbit(d));
}

// Whether an instruction of the blocks is known to have run: false when some
// count what they do, and none counted anything (opt/speculate/never_entered.cpp
// says which).
bool ranAny(const il::Function& fn, const std::vector<il::BlockId>& blocks, const runtime::LiveHarvestSnapshot& live) {
    std::unordered_set<uint32_t> counted;
    for (const auto& [site, count] : live.slowCounts) {
        if (count != 0) counted.insert(site);
    }
    for (const auto& [site, name] : live.slowLast) counted.insert(site);
    const std::unordered_set<uint32_t> armed(live.armedSites.begin(), live.armedSites.end());
    bool never = false;
    for (il::BlockId b : blocks) {
        for (const il::Instruction& inst : fn.blocks[b].instructions) {
            if (inst.slowSite == il::Instruction::kNoSlowSite) continue;
            for (uint32_t a = 0; a < il::kSlowSiteArms; ++a) {
                if (counted.contains(inst.slowSite + a)) return true;
                never = never || (a != 0 && armed.contains(inst.slowSite + a));
            }
        }
    }
    return !never;
}

// An IL block lowers to the MIR block of its number (il_lowering.cpp).
std::optional<il::BlockId> ilBlock(const brass::BasicBlock& block) {
    const std::string_view name = block.name();
    il::BlockId id = 0;
    if (name.size() < 2 || name[0] != 'b') return std::nullopt;
    const auto [end, error] = std::from_chars(name.data() + 1, name.data() + name.size(), id);
    if (error != std::errc() || end != name.data() + name.size()) return std::nullopt;
    return id;
}

// The ways out of the loops around `header` to code left to the frame.
std::vector<opt::OsrCut> cutsOf(const il::Function& root, il::BlockId header, const LiveSnapshot& snap) {
    if (snap.staticOnly) return {};
    return opt::cutsAfterLoops(root, header, [&](const std::vector<il::BlockId>& loop) {
        return ranAny(root, loop, snap.live);
    });
}

}  // namespace

bool SpecializerState::unseenAfter(const brass::BasicBlock& header, const std::any& snapshotAny) const {
    const auto* snap = std::any_cast<LiveSnapshot>(&snapshotAny);
    const auto id = ilBlock(header);
    if (!snap || !baseIl || !id) return false;
    const std::vector<opt::OsrCut> cuts = cutsOf(baseIl->functions[snap->rootIdx], *id, *snap);
    return std::any_of(cuts.begin(), cuts.end(), [](const opt::OsrCut& cut) { return cut.toUnseenLoop; });
}

bool osrLeft(uint64_t result, uint32_t& exit, const uint64_t*& values) {
    const Value v(result);
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != EnvHeader::kFlags) return false;
    if (!Value(v.asObject<EnvHeader>()->parent).isNull()) return false;
    auto* slots = reinterpret_cast<uint64_t*>(v.asObject<EnvHeader>()->slotsData());
    const auto told = static_cast<uint32_t>(std::bit_cast<double>(slots[0]));
    exit = told / opt::kOsrCutRawLimit;
    // The bare bits in place of the box: to a collector, a very small Number.
    for (uint32_t i = 1; i <= told % opt::kOsrCutRawLimit; ++i) {
        const Value held(slots[i]);
        slots[i] = held.isBool() ? static_cast<uint64_t>(held.asBool())
                                 : static_cast<uint32_t>(static_cast<int32_t>(std::bit_cast<double>(slots[i])));
    }
    values = slots + 1;
    return true;
}

bool osrArgument(uint8_t held, uint64_t bits, uint64_t& out) {
    switch (static_cast<opt::OsrHeld>(held)) {
        case opt::OsrHeld::AsIs:
            out = bits;
            return true;
        case opt::OsrHeld::I32:
            if (!isInt32(bits)) return false;
            out = static_cast<uint32_t>(static_cast<int32_t>(std::bit_cast<double>(bits)));
            return true;
        case opt::OsrHeld::F64:
            out = bits;
            return isNumber(bits);
    }
    return false;
}

brass::runtime::MultiTierPipeline::OsrBuiltModule SpecializerState::buildOsrOnWorker(
    const brass::runtime::MultiTierPipeline::OsrRequest& request, std::any snapshotAny) const {
    brass::runtime::MultiTierPipeline::OsrBuiltModule made;
    const auto* snap = std::any_cast<LiveSnapshot>(&snapshotAny);
    if (!snap || !baseIl) return made;
    const il::Function& root = baseIl->functions[snap->rootIdx];

    const auto at = ilBlock(*request.header);
    if (!at) return made;
    const il::BlockId header = *at;

    const auto& ids = request.fn->source_values();
    const auto valueOf = [&](il::ValueId v) -> const brass::Value* {
        const auto it = std::lower_bound(ids.begin(), ids.end(), std::pair<uint32_t, uint32_t>(v, 0));
        return it != ids.end() && it->first == v ? request.live(it->second) : nullptr;
    };
    const auto held = [&](il::ValueId v, il::Type type) -> std::optional<opt::OsrHeld> {
        const brass::Value* value = valueOf(v);
        if (!value) return std::nullopt;
        if (type != il::Type::Dynamic) return opt::OsrHeld::AsIs;
        const std::vector<uint64_t> seen = request.seen(*value);
        if (std::all_of(seen.begin(), seen.end(), isInt32)) return opt::OsrHeld::I32;
        if (std::all_of(seen.begin(), seen.end(), isNumber)) return opt::OsrHeld::F64;
        return opt::OsrHeld::AsIs;
    };
    // The ways out where the frame can go on.
    std::vector<opt::OsrCut> cuts = cutsOf(root, header, *snap);
    std::erase_if(cuts, [&](const opt::OsrCut& cut) {
        const auto& blocks = request.fn->blocks();
        const auto at = std::find_if(blocks.begin(), blocks.end(),
                                     [&](const brass::BasicBlock* b) { return b && ilBlock(*b) == cut.block; });
        if (at == blocks.end()) return true;
        std::vector<uint32_t> given;
        for (il::ValueId v : cut.values) {
            const auto it = std::lower_bound(ids.begin(), ids.end(), std::pair<uint32_t, uint32_t>(v, 0));
            given.push_back(it != ids.end() && it->first == v ? it->second : UINT32_MAX);
        }
        auto way = request.exit(**at, given);
        if (way) made.exits.push_back(std::move(*way));
        return !way;
    });
    std::optional<opt::OsrFunction> entered = opt::enterAtLoop(opt::withCuts(root, cuts), header, held);
    if (!entered || entered->function.blocks.size() > kMaxRootBlocks) return made;
    size_t insts = 0;
    for (const il::Block& b : entered->function.blocks) insts += b.instructions.size();
    if (insts > kMaxRootInsts) return made;
    for (const opt::OsrParam& p : entered->params) {
        made.arguments.push_back({valueOf(p.value), static_cast<uint8_t>(p.held)});
    }
    made.built = buildOnWorker(request.entry_name, std::move(snapshotAny), &entered->function);
    return made;
}

}  // namespace bronze::eval::detail
