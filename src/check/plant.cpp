#include "check/plant.h"

#include "il/effects.h"
#include "il/verifier.h"
#include "support/diagnostics.h"

#include <algorithm>
#include <charconv>
#include <functional>
#include <random>
#include <utility>
#include <vector>

namespace bronze::check {

namespace {

using il::Instruction;
using il::Op;
using il::Type;
using il::ValueId;

// Operations that take the same and give the same, so that one may stand where another was meant.
const std::vector<std::vector<Op>>& alike() {
    static const std::vector<std::vector<Op>> groups = {
        {Op::Add, Op::Sub, Op::Mul, Op::Div, Op::Mod, Op::Pow},
        {Op::BitAnd, Op::BitOr, Op::BitXor, Op::Shl, Op::Shr, Op::UShr},
        {Op::CmpLt, Op::CmpGt, Op::CmpLe, Op::CmpGe, Op::CmpEq, Op::CmpNe},
        {Op::RelLt, Op::RelGt, Op::RelLe, Op::RelGe},
        {Op::StrictEq, Op::LooseEq},
        {Op::EnvGetTdz, Op::EnvGet},
        {Op::ConstUndefined, Op::ConstNull},
    };
    return groups;
}

std::string said(const il::Module& module, const Instruction& i) {
    std::string out = il::opName(i.op);
    if (i.result != il::kNoValue) out = "%" + std::to_string(i.result) + " = " + out;
    for (const ValueId v : i.operands) out += " %" + std::to_string(v);
    if (i.op == Op::ConstF64) out += " " + std::to_string(i.immF64);
    if (i.immI32 != 0) out += " #" + std::to_string(i.immI32);
    if (i.op == Op::EnvGet || i.op == Op::EnvSet || i.op == Op::EnvGetTdz) out += " @" + std::to_string(i.envDepth) + "," + std::to_string(i.envIndex);
    if (i.op == Op::Call || i.op == Op::CreateFunction) out += " " + module.functions[i.calleeIndex].name;
    else if (i.keyIndex != 0 && i.keyIndex < module.keyConstants.size()) out += " \"" + module.keyConstants[i.keyIndex].substr(0, 24) + "\"";
    std::replace_if(out.begin(), out.end(), [](char c) { return static_cast<unsigned char>(c) < ' '; }, ' ');
    return out;
}

class Planter {
public:
    Planter(il::Module& module, const PlantedAt& at) : module_(module), fn_(module.functions[at.function]), random_(at.seed * 0x9E3779B97F4A7C15ull + at.function) {}

    Planted plant() {
        const il::Function was = fn_;
        for (int tries = 0; tries < 60 && !was.blocks.empty(); ++tries) {
            const auto& [kind, change] = kinds()[below(kinds().size())];
            block_ = below(fn_.blocks.size());
            auto& body = fn_.blocks[block_].instructions;
            if (body.empty()) continue;
            at_ = below(body.size());
            const std::string what = change(*this);
            if (!what.empty()) {
                DiagnosticSink quiet;
                if (il::verify(module_, quiet, 1)) return {kind, fn_.name + " b" + std::to_string(block_) + "." + std::to_string(at_) + ": " + what};
            }
            fn_ = was;
        }
        return {};
    }

private:
    using Change = std::function<std::string(Planter&)>;

    size_t below(size_t n) { return static_cast<size_t>(random_() % n); }
    il::Block& block() { return fn_.blocks[block_]; }
    Instruction& here() { return block().instructions[at_]; }
    bool isLast() { return at_ + 1 == block().instructions.size(); }

    // What `change` made of the instruction, if it is another.
    std::string changed(const std::function<bool(Instruction&)>& change) {
        const std::string before = said(module_, here());
        if (!change(here())) return {};
        const std::string after = said(module_, here());
        return before == after ? before + " (what is not printed)" : before + " -> " + after;
    }

    std::vector<std::pair<ValueId, Type>> values() const {
        std::vector<std::pair<ValueId, Type>> all;
        for (size_t i = 0; i < fn_.params.size(); ++i) all.push_back({static_cast<ValueId>(i), fn_.params[i].type});
        for (const il::Block& b : fn_.blocks) {
            for (const il::BlockParam& p : b.params) all.push_back({p.id, p.type});
            for (const Instruction& i : b.instructions) {
                if (i.result != il::kNoValue) all.push_back({i.result, i.type});
            }
        }
        return all;
    }
    // Another value of the same type; the verifier says whether it is there by then.
    std::optional<ValueId> anotherFor(ValueId v) {
        const auto all = values();
        const auto it = std::find_if(all.begin(), all.end(), [&](const auto& x) { return x.first == v; });
        if (it == all.end()) return std::nullopt;
        std::vector<ValueId> others;
        for (const auto& [id, type] : all) {
            if (id != v && type == it->second) others.push_back(id);
        }
        if (others.empty()) return std::nullopt;
        return others[below(others.size())];
    }

    std::string operandsSwapped() {
        return changed([&](Instruction& i) {
            if (i.operands.size() < 2) return false;
            const size_t a = below(i.operands.size()), b = below(i.operands.size());
            if (i.operands[a] == i.operands[b]) return false;
            std::swap(i.operands[a], i.operands[b]);
            return true;
        });
    }
    std::string otherOperand() {
        return changed([&](Instruction& i) {
            if (i.operands.empty()) return false;
            ValueId& v = i.operands[below(i.operands.size())];
            const auto other = anotherFor(v);
            if (other) v = *other;
            return other.has_value();
        });
    }
    std::string leftOut() {
        if (isLast()) return {};
        const std::string before = said(module_, here());
        if (here().result == il::kNoValue) {
            block().instructions.erase(block().instructions.begin() + static_cast<std::ptrdiff_t>(at_));
            return before + " left out";
        }
        Instruction none;
        none.type = here().type;
        none.result = here().result;
        none.span = here().span;
        switch (none.type) {
            case Type::Dynamic: none.op = Op::ConstUndefined; break;
            case Type::F64: none.op = Op::ConstF64; break;
            case Type::I32: none.op = Op::ConstI32; break;
            case Type::Bool: none.op = Op::ConstBool; break;
            default: return {};
        }
        if (here().op == none.op) return {};
        here() = none;
        return before + " left out";
    }
    // A conversion or a check whose operand is taken as it is.
    std::string passedThrough() {
        if (isLast() || here().result == il::kNoValue || here().operands.empty()) return {};
        const std::string before = said(module_, here());
        const ValueId result = here().result, operand = here().operands[0];
        const auto all = values();
        const auto type = [&](ValueId v) { return std::find_if(all.begin(), all.end(), [&](const auto& x) { return x.first == v; })->second; };
        if (type(result) != type(operand)) return {};
        block().instructions.erase(block().instructions.begin() + static_cast<std::ptrdiff_t>(at_));
        const auto rename = [&](std::vector<ValueId>& vs) { std::replace(vs.begin(), vs.end(), result, operand); };
        for (il::Block& b : fn_.blocks) {
            for (Instruction& i : b.instructions) {
                rename(i.operands);
                rename(i.target.args);
                rename(i.elseTarget.args);
            }
        }
        return before + " skipped, its operand taken as it is";
    }
    std::string later() {
        auto& body = block().instructions;
        if (at_ + 2 >= body.size() || il::effectsOf(body[at_]).pure || il::effectsOf(body[at_ + 1]).pure) return {};
        const std::string a = said(module_, body[at_]), b = said(module_, body[at_ + 1]);
        std::swap(body[at_], body[at_ + 1]);
        return a + " after " + b;
    }
    std::string twice() {
        if (isLast() || il::effectsOf(here()).pure) return {};
        Instruction again = here();
        const std::string before = said(module_, again);
        if (again.result != il::kNoValue) again.result = fn_.valueCount++;
        block().instructions.insert(block().instructions.begin() + static_cast<std::ptrdiff_t>(at_), std::move(again));
        return before + " twice";
    }
    std::string otherOperation() {
        return changed([&](Instruction& i) {
            for (const auto& group : alike()) {
                if (std::find(group.begin(), group.end(), i.op) == group.end()) continue;
                const Op other = group[below(group.size())];
                if (other == i.op) return false;
                i.op = other;
                return true;
            }
            return false;
        });
    }
    std::string otherConstant() {
        return changed([&](Instruction& i) {
            if (i.op == Op::ConstF64) i.immF64 = below(2) == 0 ? i.immF64 + 1 : -i.immF64;
            else if (i.op == Op::ConstI32) ++i.immI32;
            else if (i.op == Op::ConstBool) i.immI32 = i.immI32 == 0 ? 1 : 0;
            else return false;
            return true;
        });
    }
    // The number an operation carries: the mode of a write, a flag, a count.
    std::string otherMode() {
        return changed([&](Instruction& i) {
            if (i.op == Op::ConstF64 || i.op == Op::ConstI32 || i.op == Op::ConstBool) return false;
            // Of most operations it is not read, and there 0.
            if (i.immI32 == 0 && i.op != Op::PropSet && i.op != Op::ElemSet && i.op != Op::SuperSet && i.op != Op::IterClose) return false;
            i.immI32 = i.immI32 == 0 ? 1 : below(2) == 0 ? 0 : i.immI32 ^ 1;
            return true;
        });
    }
    std::string otherName() {
        return changed([&](Instruction& i) {
            if (i.keyIndex == 0 || module_.keyConstants.size() < 2) return false;
            const auto other = static_cast<uint32_t>(below(module_.keyConstants.size()));
            if (other == i.keyIndex) return false;
            i.keyIndex = other;
            return true;
        });
    }
    std::string otherBinding() {
        return changed([&](Instruction& i) {
            if (i.op != Op::EnvGet && i.op != Op::EnvSet && i.op != Op::EnvGetTdz) return false;
            uint32_t& place = below(3) == 0 ? i.envDepth : i.envIndex;
            place = place == 0 || below(2) == 0 ? place + 1 : place - 1;
            return true;
        });
    }
    std::string otherFunction() {
        return changed([&](Instruction& i) {
            if (i.op != Op::Call && i.op != Op::CreateFunction && i.op != Op::FunctionRef) return false;
            const auto other = static_cast<uint32_t>(below(module_.functions.size()));
            if (other == i.calleeIndex || module_.functions[other].isExternal) return false;
            i.calleeIndex = other;
            return true;
        });
    }
    std::string otherWay() {
        at_ = block().instructions.size() - 1;
        Instruction& i = here();
        if (i.op == Op::Branch && below(2) == 0) {
            std::swap(i.target, i.elseTarget);
            return "the ways of the branch changed about";
        }
        if (i.op != Op::Branch && i.op != Op::Jump) return {};
        il::BlockTarget& to = i.op == Op::Branch && below(2) == 0 ? i.elseTarget : i.target;
        const auto other = static_cast<il::BlockId>(below(fn_.blocks.size()));
        if (other == to.block) return {};
        const std::string before = std::to_string(to.block);
        to.block = other;
        return "goes on at b" + std::to_string(other) + " and not b" + before;
    }
    std::string otherPassedOn() {
        at_ = block().instructions.size() - 1;
        Instruction& i = here();
        auto& args = below(2) == 0 ? i.target.args : i.elseTarget.args;
        if (args.empty()) return {};
        ValueId& v = args[below(args.size())];
        const auto other = anotherFor(v);
        if (!other) return {};
        const std::string before = std::to_string(v);
        v = *other;
        return "hands on %" + std::to_string(v) + " and not %" + before;
    }
    std::string otherHandler() {
        at_ = 0;
        il::BlockId& handler = block().handler;
        std::vector<il::BlockId> all{il::kNoBlock};
        for (const il::Block& b : fn_.blocks) {
            if (b.handler != il::kNoBlock) all.push_back(b.handler);
        }
        const il::BlockId other = all[below(all.size())];
        if (other == handler) return {};
        const auto name = [](il::BlockId b) { return b == il::kNoBlock ? std::string("the caller") : "b" + std::to_string(b); };
        const std::string before = name(handler);
        handler = other;
        return "a throw goes to " + name(other) + " and not " + before;
    }

    // What a function object made of the function says of itself.
    std::string otherFact() {
        if (fn_.isEntryPoint) return {};  // the top level is no object
        block_ = at_ = 0;
        switch (below(4)) {
            case 0: {
                const uint32_t before = fn_.requiredArgs;
                fn_.requiredArgs = before == 0 || below(2) == 0 ? before + 1 : before - 1;
                return "length " + std::to_string(fn_.requiredArgs) + " and not " + std::to_string(before);
            }
            case 1: {
                if (fn_.nameKeyIndex >= module_.keyConstants.size()) return {};
                const auto other = static_cast<uint32_t>(below(module_.keyConstants.size()));
                if (other == fn_.nameKeyIndex) return {};
                fn_.nameKeyIndex = other;
                return "another name of the function";
            }
            case 2:
                fn_.isStrict = !fn_.isStrict;
                return fn_.isStrict ? "strict and not sloppy" : "sloppy and not strict";
            default:
                fn_.fnFlags ^= below(2) == 0 ? BRONZE_ABI_FN_FLAG_CONSTRUCT : BRONZE_ABI_FN_FLAG_PROTOTYPE;
                return "flags " + std::to_string(fn_.fnFlags);
        }
    }

    static const std::vector<std::pair<std::string, Change>>& kinds() {
        static const std::vector<std::pair<std::string, Change>> all = {
            {"operands swapped", &Planter::operandsSwapped},
            {"another operand", &Planter::otherOperand},
            {"left out", &Planter::leftOut},
            {"passed through", &Planter::passedThrough},
            {"order", &Planter::later},
            {"done twice", &Planter::twice},
            {"another operation", &Planter::otherOperation},
            {"another constant", &Planter::otherConstant},
            {"another mode", &Planter::otherMode},
            {"another name", &Planter::otherName},
            {"another binding", &Planter::otherBinding},
            {"another function", &Planter::otherFunction},
            {"another way", &Planter::otherWay},
            {"another value handed on", &Planter::otherPassedOn},
            {"another handler", &Planter::otherHandler},
            {"another fact of the function", &Planter::otherFact},
        };
        return all;
    }

    il::Module& module_;
    il::Function& fn_;
    std::mt19937_64 random_;
    size_t block_ = 0, at_ = 0;
};

}  // namespace

std::string PlantedAt::text() const { return std::to_string(function) + ":" + std::to_string(seed); }

std::optional<PlantedAt> PlantedAt::read(std::string_view text) {
    PlantedAt at;
    const char* const end = text.data() + text.size();
    const auto first = std::from_chars(text.data(), end, at.function);
    if (first.ec != std::errc{} || first.ptr == end || *first.ptr != ':') return std::nullopt;
    const auto second = std::from_chars(first.ptr + 1, end, at.seed);
    if (second.ec != std::errc{} || second.ptr != end) return std::nullopt;
    return at;
}

Planted plant(il::Module& module, const PlantedAt& at) {
    if (at.function >= module.functions.size()) return {};
    return Planter(module, at).plant();
}

}  // namespace bronze::check
