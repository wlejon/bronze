#include "wasm/compile/lower.h"

#include <algorithm>
#include <cstddef>
#include <unordered_map>

// Structured control as blocks with parameters, and the landing pads of
// try_table.

namespace bronze::wasm {

FunctionLowering::Frame& FunctionLowering::enter(uint32_t control) {
    Frame& frame = frames_[control];
    frame.facts = facts_.size();
    frame.bound = bound_;
    frame.inLoop = frames_[control_].inLoop || (body_->controls[control].kind == ControlKind::Loop &&
                                                body_->controls[control].branches != 0);
    control_ = control;
    return frame;
}

FunctionLowering::Frame& FunctionLowering::withCarried(uint32_t control) {
    Frame& frame = frames_[control];
    if (frame.carriedKnown) return frame;
    frame.carriedKnown = true;
    const Control& c = body_->controls[control];
    const uint32_t mark = ++seenMark_;
    for (uint32_t i = c.firstLocalWrite; i < c.endLocalWrite; ++i) {
        const uint32_t local = body_->localWrites[i].local;
        if (seen_[local] == mark) continue;
        seen_[local] = mark;
        frame.carried.push_back(local);
    }
    return frame;
}

// A local that every turn of the loop writes before it reads needs no
// parameter. Looked for in the straight-line code the loop starts with.
void FunctionLowering::dropWrittenFirst(const Control& loop, std::vector<uint32_t>& carried) {
    if (carried.empty()) return;
    const uint32_t read = ++seenMark_;
    const uint32_t written = ++seenMark_;
    bool any = false;
    for (uint32_t i = loop.begin + 1; i < loop.end; ++i) {
        const Instr& in = body_->code[i];
        if (in.op == Op::Block || in.op == Op::Drop || in.op == Op::Select) continue;
        // Control and calls are numbered below the variable instructions.
        if (static_cast<uint16_t>(in.op) < static_cast<uint16_t>(Op::LocalGet)) break;
        // Branches numbered elsewhere.
        if (in.op == Op::BrOnNull || in.op == Op::BrOnNonNull || in.op == Op::BrOnCast || in.op == Op::BrOnCastFail) {
            break;
        }
        if (in.op != Op::LocalGet && in.op != Op::LocalSet && in.op != Op::LocalTee) continue;
        uint32_t& seen = seen_[in.index];
        if (seen == read || seen == written) continue;
        seen = in.op == Op::LocalGet ? read : written;
        any = any || seen == written;
    }
    if (any) std::erase_if(carried, [&](uint32_t local) { return seen_[local] == written; });
}

std::vector<Ir*> FunctionLowering::edgeValues(uint32_t control) {
    const size_t count = body_->controls[control].labelTypes().size();
    const Frame& frame = withCarried(control);
    std::vector<Ir*> values;
    values.reserve(count + frame.carried.size());
    for (size_t i = stack_.size() - count; i < stack_.size(); ++i) values.push_back(canonical(stack_[i]));
    for (uint32_t local : frame.carried) values.push_back(canonical(locals_[local]));
    return values;
}

IrBlock* FunctionLowering::endBlock(uint32_t control) {
    Frame& frame = frames_[control];
    if (!frame.block) frame.block = newBlock();
    return frame.block;
}

void FunctionLowering::addEdge(uint32_t control, brass::Instruction* branch, Edge::Side side,
                               const std::vector<Ir*>& values) {
    Frame& frame = frames_[control];
    frame.edges.push_back({branch, side, frame.values.size()});
    frame.values.insert(frame.values.end(), values.begin(), values.end());
}

void FunctionLowering::emitReturn() {
    const std::vector<ValType>& results = signature_->results;
    if (results.empty()) {
        b_.build_ret_void();
        return;
    }
    const size_t first = stack_.size() - results.size();
    const bool inRegister = returnsInRegister(*signature_);
    if (results.size() > 1 || !inRegister) {
        Ir* ctx = context();
        for (size_t i = inRegister ? 1 : 0; i < results.size(); ++i) {
            storeSlot(results[i], ctx, offsetof(ThreadContext, results) + i * sizeof(Slot), stack_[first + i]);
        }
    }
    if (inRegister) {
        b_.build_ret(stack_[first]);
    } else {
        b_.build_ret_void();
    }
}

void FunctionLowering::branchTo(uint32_t control) {
    if (control == 0) return emitReturn();
    const std::vector<Ir*> values = edgeValues(control);
    if (body_->controls[control].kind == ControlKind::Loop) {
        b_.build_br(frames_[control].block, brass::Span<Ir* const>(values.data(), values.size()));
        return;
    }
    addEdge(control, b_.build_br(endBlock(control)), Edge::Side::Only, values);
}

void FunctionLowering::lowerBrIf(const Instr& in) { branchIf(condition(pop()), in.index); }

void FunctionLowering::branchIf(Ir* cond, uint32_t control) {
    IrBlock* next = newBlock();
    if (control == 0) {
        IrBlock* leave = newBlock();
        b_.build_br_if(cond, leave, next);
        startBlock(leave);
        emitReturn();
    } else {
        const std::vector<Ir*> values = edgeValues(control);
        if (body_->controls[control].kind == ControlKind::Loop) {
            b_.build_br_if(cond, frames_[control].block, brass::Span<Ir* const>(values.data(), values.size()), next,
                           brass::Span<Ir* const>());
        } else {
            addEdge(control, b_.build_br_if(cond, endBlock(control), next), Edge::Side::True, values);
        }
    }
    startBlock(next);
}

void FunctionLowering::lowerBrTable(const Instr& in) {
    Ir* index = pop();
    const uint32_t* targets = body_->branchTargets.data() + in.index;
    // The default is after the ones an index selects.
    const auto count = static_cast<uint32_t>(in.value) - 1;
    if (count == 0) return branchTo(targets[0]);

    // Each target gets one block that branches there.
    std::unordered_map<uint32_t, IrBlock*> blocks;
    std::vector<uint32_t> order;
    const auto blockOf = [&](uint32_t target) {
        IrBlock*& block = blocks[target];
        if (!block) {
            block = newBlock();
            order.push_back(target);
        }
        return block;
    };
    IrBlock* fallback = blockOf(targets[count]);
    std::vector<brass::SwitchCase> cases;
    for (uint32_t i = 0; i < count; ++i) {
        if (targets[i] != targets[count]) cases.emplace_back(static_cast<int64_t>(i), blockOf(targets[i]));
    }
    if (cases.empty()) {
        b_.build_br(fallback);
    } else {
        b_.build_switch(index, fallback, brass::Span<const brass::SwitchCase>(cases.data(), cases.size()));
    }
    for (uint32_t target : order) {
        startBlock(blocks[target]);
        branchTo(target);
    }
}

void FunctionLowering::lowerBlock(const Instr& in) { enter(in.index); }

void FunctionLowering::lowerLoop(const Instr& in) {
    const Control& c = body_->controls[in.index];
    enter(in.index);
    if (c.branches == 0) return;
    Frame& frame = withCarried(in.index);
    dropWrittenFirst(c, frame.carried);

    // Reads the memory's length once outside a loop that cannot change it.
    const bool changes = clobbers_[c.end] != clobbers_[c.begin];
    if (!changes && accesses_[c.end] != accesses_[c.begin]) bound(0);

    const std::vector<Ir*> values = edgeValues(in.index);
    frame.block = newBlock();
    b_.build_br(frame.block, brass::Span<Ir* const>(values.data(), values.size()));
    startBlock(frame.block);
    if (changes) forgetBound();
    size_t at = 0;
    for (size_t i = stack_.size() - c.params.size(); i < stack_.size(); ++i) {
        stack_[i] = b_.add_block_param(frame.block, values[at++]->type());
    }
    for (uint32_t local : frame.carried) {
        locals_[local] = b_.add_block_param(frame.block, values[at++]->type());
    }
}

void FunctionLowering::lowerIf(const Instr& in) {
    const Control& c = body_->controls[in.index];
    Ir* cond = condition(pop());
    enter(in.index);
    Frame& frame = withCarried(in.index);
    IrBlock* then = newBlock();
    if (c.elseAt == kNoIndex) {
        const std::vector<Ir*> values = edgeValues(in.index);
        addEdge(in.index, b_.build_br_if(cond, then, endBlock(in.index)), Edge::Side::False, values);
    } else {
        frame.entryParams.assign(stack_.end() - static_cast<std::ptrdiff_t>(c.params.size()), stack_.end());
        for (uint32_t local : frame.carried) frame.entryLocals.push_back(locals_[local]);
        frame.elseBlock = newBlock();
        b_.build_br_if(cond, then, frame.elseBlock);
    }
    startBlock(then);
}

void FunctionLowering::lowerElse(const Instr& in) {
    const Control& c = body_->controls[in.index];
    Frame& frame = frames_[in.index];
    if (in.fallsThrough()) {
        const std::vector<Ir*> values = edgeValues(in.index);
        addEdge(in.index, b_.build_br(endBlock(in.index)), Edge::Side::Only, values);
    }
    startBlock(frame.elseBlock);
    stack_.resize(c.height);
    stack_.insert(stack_.end(), frame.entryParams.begin(), frame.entryParams.end());
    for (size_t i = 0; i < frame.carried.size(); ++i) locals_[frame.carried[i]] = frame.entryLocals[i];
    facts_.resize(frame.facts);
    bound_ = frame.bound;
}

void FunctionLowering::join(const Control& c, Frame& frame) {
    const size_t resultCount = c.results.size();
    const size_t count = resultCount + frame.carried.size();
    startBlock(frame.block);
    stack_.resize(c.height);
    for (size_t slot = 0; slot < count; ++slot) {
        Ir* value = frame.values[frame.edges[0].values + slot];
        const bool same = std::all_of(frame.edges.begin(), frame.edges.end(), [&](const Edge& edge) {
            return frame.values[edge.values + slot] == value;
        });
        if (!same) {
            value = b_.add_block_param(frame.block, value->type());
            for (const Edge& edge : frame.edges) {
                brass::BranchTarget& target = edge.side == Edge::Side::Only   ? edge.branch->branch_target()
                                              : edge.side == Edge::Side::True ? edge.branch->true_target()
                                                                              : edge.branch->false_target();
                target.args.push_back(frame.values[edge.values + slot]);
            }
        }
        if (slot < resultCount) {
            stack_.push_back(value);
        } else {
            locals_[frame.carried[slot - resultCount]] = value;
        }
    }
    facts_.resize(frame.facts);
    bound_ = clobbers_[c.end] == clobbers_[c.begin] ? frame.bound : nullptr;
}

void FunctionLowering::lowerEnd(const Instr& in) {
    if (in.index == 0) {
        if (in.fallsThrough()) emitReturn();
        return;
    }
    const Control& c = body_->controls[in.index];
    Frame& frame = frames_[in.index];
    if (!frame.edges.empty()) {
        if (in.fallsThrough()) {
            const std::vector<Ir*> values = edgeValues(in.index);
            addEdge(in.index, b_.build_br(frame.block), Edge::Side::Only, values);
        }
        join(c, frame);
    } else if (!in.fallsThrough()) {
        stack_.resize(c.height);
        if (c.endReachable) {
            // Only a catch clause of a try_table in which nothing throws leads
            // here: the code after runs never, but is there.
            startBlock(newBlock());
            for (ValType type : c.results) push(zeroOf(type));
            facts_.resize(frame.facts);
            bound_ = nullptr;
        }
    }
    control_ = c.parent;
    if (frame.dispatch) lowerDispatch(in.index);
    std::vector<Ir*>().swap(frame.values);
}

// ---------------------------------------------------------------- Exceptions

IrBlock* FunctionLowering::dispatchFor(uint32_t tryTable) {
    Frame& frame = withCarried(tryTable);
    if (!frame.dispatch) frame.dispatch = newBlock();
    return frame.dispatch;
}

IrBlock* FunctionLowering::padFor(uint32_t tryTable) {
    dispatchFor(tryTable);
    Frame& frame = frames_[tryTable];
    if (!frame.pad) frame.pad = newBlock();
    return frame.pad;
}

// What a call that may unwind to the pad passes it: a v128 as its halves, for a
// value that lives across an unwind is kept in a general register or a slot.
std::vector<Ir*> FunctionLowering::padArguments(uint32_t tryTable) {
    const Frame& frame = withCarried(tryTable);
    std::vector<Ir*> args;
    args.reserve(frame.carried.size());
    for (uint32_t local : frame.carried) {
        Ir* value = locals_[local];
        if (value->type().is_vector()) {
            Ir* low = nullptr;
            Ir* high = nullptr;
            split(value, low, high);
            args.push_back(low);
            args.push_back(high);
        } else {
            args.push_back(value);
        }
    }
    return args;
}

void FunctionLowering::lowerPad(Frame& frame) {
    startBlock(frame.pad);
    std::vector<Ir*> params;
    for (uint32_t local : frame.carried) {
        const ValType type = body_->locals[local];
        if (type == ValType::V128) {
            params.push_back(b_.add_block_param(frame.pad, IrType::i64()));
            params.push_back(b_.add_block_param(frame.pad, IrType::i64()));
        } else {
            params.push_back(b_.add_block_param(frame.pad, irType(type)));
        }
    }
    std::vector<Ir*> args{tagged(b_.build_landing_pad(IrType::i64()))};
    size_t at = 0;
    for (uint32_t local : frame.carried) {
        if (body_->locals[local] == ValType::V128) {
            args.push_back(canonical(joinHalves(params[at], params[at + 1])));
            at += 2;
        } else {
            args.push_back(params[at++]);
        }
    }
    b_.build_br(frame.dispatch, brass::Span<Ir* const>(args.data(), args.size()));
}

void FunctionLowering::lowerDispatch(uint32_t tryTable) {
    const Control& c = body_->controls[tryTable];
    Frame& frame = frames_[tryTable];
    IrBlock* here = b_.current_block();
    std::vector<Ir*> savedLocals;
    savedLocals.reserve(frame.carried.size());
    for (uint32_t local : frame.carried) savedLocals.push_back(locals_[local]);
    const size_t height = stack_.size();

    if (frame.pad) lowerPad(frame);
    startBlock(frame.dispatch);
    Ir* exception = b_.add_block_param(frame.dispatch, IrType::tagged());
    for (uint32_t local : frame.carried) {
        locals_[local] = b_.add_block_param(frame.dispatch, irType(body_->locals[local]));
    }

    Ir* ctx = nullptr;
    for (uint32_t i = 0; i < c.catchCount; ++i) {
        const CatchClause& clause = body_->catches[c.firstCatch + i];
        const bool all = clause.kind == CatchKind::CatchAll || clause.kind == CatchKind::CatchAllRef;
        IrBlock* taken = newBlock();
        IrBlock* next = newBlock();
        Ir* matches = nullptr;
        if (all) {
            matches = helper("exceptionCatchable", IrType::i32(), {exception});
        } else {
            if (!ctx) ctx = context();
            Ir* tag = instanceWord(IrType::i64(), layout_.tags + size_t{8} * clause.tag);
            matches = helper("exceptionMatches", IrType::i32(), {ctx, exception, tag});
        }
        b_.build_br_if(condition(matches), taken, next);

        startBlock(taken);
        if (!all) {
            const std::vector<ValType>& types = batch_.compiled.signature(module_.tags[clause.tag].type)->params;
            for (size_t p = 0; p < types.size(); ++p) {
                push(loadSlot(types[p], ctx, offsetof(ThreadContext, results) + p * sizeof(Slot)));
            }
        }
        if (clause.kind == CatchKind::CatchRef || clause.kind == CatchKind::CatchAllRef) push(exception);
        branchTo(clause.target);
        stack_.resize(height);
        startBlock(next);
        // What catch_all does not take, no clause takes.
        if (all) break;
    }

    const uint32_t outer = body_->controls[c.parent].tryScope;
    if (outer == kNoIndex) {
        b_.build_resume(b_.build_bitcast_i64_tagged(exception));
    } else {
        IrBlock* target = dispatchFor(outer);
        std::vector<Ir*> args{exception};
        for (uint32_t local : frames_[outer].carried) args.push_back(canonical(locals_[local]));
        b_.build_br(target, brass::Span<Ir* const>(args.data(), args.size()));
    }

    for (size_t i = 0; i < frame.carried.size(); ++i) locals_[frame.carried[i]] = savedLocals[i];
    b_.position_at_end(here);
}

}  // namespace bronze::wasm
