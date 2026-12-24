// The code of a frame halfway through a loop, built as tier 2 builds the
// function (jit_tier2_specializer.cpp): from its IL, with what the run so far
// has taught the IC sites.

#include "eval/jit_tier2_snapshot.h"

#include "abi/bronze_abi.h"
#include "opt/core/osr_entry.h"

#include <brass/mir/block.hpp>
#include <brass/mir/function.hpp>

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <optional>
#include <utility>

namespace bronze::eval::detail {

namespace {

bool isNumber(uint64_t bits) { return bits <= BRONZE_ABI_NUMBER_MAX_BITS; }

bool isInt32(uint64_t bits) {
    if (!isNumber(bits)) return false;
    const double d = std::bit_cast<double>(bits);
    return d >= -2147483648.0 && d <= 2147483647.0 && d == std::trunc(d) && !(d == 0 && std::signbit(d));
}

}  // namespace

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

    // An IL block lowers to the MIR block of its number (il_lowering.cpp).
    const std::string_view block = request.header->name();
    uint32_t header = 0;
    if (block.size() < 2 || block[0] != 'b') return made;
    const auto [end, error] = std::from_chars(block.data() + 1, block.data() + block.size(), header);
    if (error != std::errc() || end != block.data() + block.size()) return made;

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
    std::optional<opt::OsrFunction> entered = opt::enterAtLoop(root, header, held);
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
