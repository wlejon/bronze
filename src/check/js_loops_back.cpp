#include "check/js_loops_back.h"

#include "abi/bronze_abi.h"

#include <cstddef>
#include <iterator>
#include <utility>
#include <vector>

namespace bronze::check {

namespace {

struct Site {
    uint32_t function = 0;
    size_t block = 0, instruction = 0;
    size_t calls = 0;  // how many there are
};

bool isPart(const il::Function& f) { return (f.descFlags & BRONZE_FN_DESC_PART) != 0 && !f.isExternal && !f.blocks.empty(); }

bool canStandAt(const il::Function& in, const Site& at, const il::Function& part) {
    const il::Instruction& call = in.blocks[at.block].instructions[at.instruction];
    if (part.isCoroutineBody() || part.needsEnv || part.needsThis || part.needsArguments || part.hasRestParam || part.isStrict != in.isStrict) return false;
    if (call.operands.size() != part.params.size() || !part.blocks[0].params.empty() || part.blocks[0].id != 0) return false;
    for (size_t b = 0; b < part.blocks.size(); ++b) {
        if (part.blocks[b].id != b || part.blocks[b].instructions.empty()) return false;
        for (const il::Instruction& i : part.blocks[b].instructions) {
            if (i.op == il::Op::Ret && i.operands.size() != (call.result == il::kNoValue ? 0u : 1u)) return false;
        }
    }
    return in.blocks[at.block].instructions.size() > at.instruction + 1;
}

// The call's block ends in a jump to a copy of the function's first block, and
// each `ret` in the copy is a jump to what followed the call.
void putBack(il::Function& in, const Site& at, const il::Function& part) {
    const auto first = static_cast<il::BlockId>(in.blocks.size());
    const auto after = static_cast<il::BlockId>(first + part.blocks.size());
    const il::ValueId values = in.valueCount;
    in.valueCount += part.valueCount;
    const il::BlockId handler = in.blocks[at.block].handler;

    il::Block rest;
    rest.id = after;
    rest.handler = handler;
    std::vector<il::Instruction>& before = in.blocks[at.block].instructions;
    const auto here = before.begin() + static_cast<std::ptrdiff_t>(at.instruction);
    const il::Instruction call = *here;
    rest.instructions.assign(std::make_move_iterator(here + 1), std::make_move_iterator(before.end()));
    before.erase(here, before.end());
    if (call.result != il::kNoValue) rest.params.push_back({call.result, call.type});
    const auto jump = [&](il::BlockId to, std::vector<il::ValueId> with) {
        il::Instruction j;
        j.op = il::Op::Jump;
        j.type = il::Type::Void;
        j.result = il::kNoValue;
        j.span = call.span;
        j.target = {to, std::move(with)};
        return j;
    };
    before.push_back(jump(first, {}));

    // Its first values are its parameters, which are the operands.
    const auto now = [&](il::ValueId v) { return v < call.operands.size() ? call.operands[v] : v + values; };
    for (const il::Block& b : part.blocks) {
        il::Block copy = b;
        copy.id += first;
        // What it does not catch goes to where the call is.
        copy.handler = b.handler == il::kNoBlock ? handler : b.handler + first;
        for (il::BlockParam& p : copy.params) p.id += values;
        for (il::Instruction& i : copy.instructions) {
            if (i.result != il::kNoValue) i.result += values;
            for (il::ValueId& v : i.operands) v = now(v);
            for (il::BlockTarget* t : {&i.target, &i.elseTarget}) {
                if (t->block != il::kNoBlock) t->block += first;
                for (il::ValueId& v : t->args) v = now(v);
            }
            if (i.op == il::Op::Ret) i = jump(after, i.operands);
        }
        in.blocks.push_back(std::move(copy));
    }
    in.blocks.push_back(std::move(rest));
}

}  // namespace

std::optional<il::Module> withLoopsBack(const il::Module& module) {
    std::optional<il::Module> back;
    for (uint32_t p = 0; p < module.functions.size(); ++p) {
        if (!isPart(module.functions[p])) continue;
        if (!back) back = module;
        Site site;
        for (uint32_t f = 0; f < back->functions.size(); ++f) {
            const il::Function& fn = back->functions[f];
            for (size_t b = 0; b < fn.blocks.size(); ++b) {
                for (size_t i = 0; i < fn.blocks[b].instructions.size(); ++i) {
                    const il::Instruction& x = fn.blocks[b].instructions[i];
                    if (x.calleeIndex != p || (x.op != il::Op::Call && x.op != il::Op::CreateFunction && x.op != il::Op::FunctionRef && x.op != il::Op::CoroStart)) continue;
                    // One that is made an object of is called from anywhere.
                    site = {f, b, i, site.calls + (x.op == il::Op::Call ? 1 : 2)};
                }
            }
        }
        il::Function& part = back->functions[p];
        if (site.calls != 1 || site.function == p || !canStandAt(back->functions[site.function], site, part)) continue;
        putBack(back->functions[site.function], site, part);
        part.blocks.clear();
        part.isExternal = true;
    }
    return back;
}

}  // namespace bronze::check
