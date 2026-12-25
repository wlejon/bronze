#include "wasm/function_decoder.h"

// The exception instructions from before try_table, which compilers still write
// unless told otherwise: try, catch, catch_all, rethrow and delegate. They come
// out as the ones of today:
//
//   try t                     block t
//     body                      block (-> what #1 takes)
//   catch #0                      block (-> what #0 takes)
//     first                         try_table t (catch #0 0) (catch #1 1)
//   catch #1                          body
//     second                        end
//   end                             br 2
//                                 end
//                                 first
//                                 br 1
//                               end
//                               second
//                             end
//
// The blocks are there before the body is, so a scan of the function's bytes at
// its first try says which clauses each has. What a rethrow throws again is kept
// in a local. A try that delegates is a block whose calls unwind to the handlers
// of the label it names.

namespace bronze::wasm {

namespace {

constexpr ValType kException[] = {asNonNull(ValType::ExnRef)};

void skipType(Reader& r) {
    const int first = r.peek();
    if (first == kRefNullPrefix || first == kRefPrefix) r.u8("type");
    r.s33("type");
}

void skipIndices(Reader& r, uint32_t count) {
    for (uint32_t i = 0; i < count && r.ok(); ++i) r.u32("index");
}

void skipSpecial(Reader& r, Op op) {
    switch (op) {
        case Op::Block:
        case Op::Loop:
        case Op::If:
        case Op::Try:
        case Op::RefNull:
        case Op::RefTest:
        case Op::RefTestNull:
        case Op::RefCast:
        case Op::RefCastNull: return skipType(r);
        case Op::TryTable: {
            skipType(r);
            const uint32_t count = r.u32("count");
            for (uint32_t i = 0; i < count && r.ok(); ++i) skipIndices(r, r.u8("kind") < 2 ? 2 : 1);
            return;
        }
        case Op::BrTable: {
            const uint32_t count = r.u32("count");
            skipIndices(r, count);
            return skipIndices(r, 1);
        }
        case Op::SelectTyped: {
            const uint32_t count = r.u32("count");
            for (uint32_t i = 0; i < count && r.ok(); ++i) skipType(r);
            return;
        }
        case Op::BrOnCast:
        case Op::BrOnCastFail:
            r.u8("flags");
            skipIndices(r, 1);
            skipType(r);
            return skipType(r);
        case Op::I32Const: r.s32("constant"); return;
        case Op::I64Const: r.s64("constant"); return;
        case Op::F32Const: r.bytes(4, "constant"); return;
        case Op::F64Const: r.bytes(8, "constant"); return;
        case Op::AtomicFence: r.u8("ordering"); return;

        case Op::Catch:
        case Op::Rethrow:
        case Op::Delegate:
        case Op::Throw:
        case Op::Br:
        case Op::BrIf:
        case Op::BrOnNull:
        case Op::BrOnNonNull:
        case Op::Call:
        case Op::ReturnCall:
        case Op::CallRef:
        case Op::ReturnCallRef:
        case Op::LocalGet:
        case Op::LocalSet:
        case Op::LocalTee:
        case Op::GlobalGet:
        case Op::GlobalSet:
        case Op::TableGet:
        case Op::TableSet:
        case Op::TableGrow:
        case Op::TableSize:
        case Op::TableFill:
        case Op::ElemDrop:
        case Op::DataDrop:
        case Op::MemorySize:
        case Op::MemoryGrow:
        case Op::MemoryFill:
        case Op::RefFunc:
        case Op::StructNew:
        case Op::StructNewDefault:
        case Op::ArrayNew:
        case Op::ArrayNewDefault:
        case Op::ArrayGet:
        case Op::ArrayGetS:
        case Op::ArrayGetU:
        case Op::ArraySet:
        case Op::ArrayFill: return skipIndices(r, 1);

        case Op::CallIndirect:
        case Op::ReturnCallIndirect:
        case Op::TableInit:
        case Op::TableCopy:
        case Op::MemoryInit:
        case Op::MemoryCopy:
        case Op::StructGet:
        case Op::StructGetS:
        case Op::StructGetU:
        case Op::StructSet:
        case Op::ArrayNewFixed:
        case Op::ArrayNewData:
        case Op::ArrayNewElem:
        case Op::ArrayCopy:
        case Op::ArrayInitData:
        case Op::ArrayInitElem: return skipIndices(r, 2);

        default: return;  // no immediates
    }
}

void skipImmediates(Reader& r, Op op) {
    const OpInfo& info = opInfo(op);
    switch (info.imm) {
        case Imm::None: return;
        case Imm::Special: return skipSpecial(r, op);
        case Imm::Lane: r.u8("lane"); return;
        case Imm::Bytes16: r.bytes(16, "bytes"); return;
        case Imm::Memory:
        case Imm::AtomicMemory:
        case Imm::MemoryLane:
            if ((r.u32("alignment") & 0x40) != 0) r.u32("memory index");
            r.u64("offset");
            if (info.imm == Imm::MemoryLane) r.u8("lane");
            return;
    }
}

// False at a byte that begins no instruction.
bool readOp(Reader& r, Op& op) {
    const uint32_t byte = r.u8("opcode");
    uint32_t number = byte;
    if (byte >= 0xFB && byte <= 0xFE) {
        const uint32_t sub = r.u32("opcode");
        number = sub < 0x100                    ? (byte == 0xFB ? 0x400 : 0x100 * (byte - 0xFB)) + sub
                 : byte == 0xFD && sub < 0x200 ? 0x400 + sub
                                               : kOpTableSize;
    }
    if (!r.ok() || number >= kOpTableSize || kOpTable[number].name == nullptr) return false;
    op = static_cast<Op>(number);
    return true;
}

}  // namespace

const char* FunctionDecoder::nameAt(uint32_t offset) const {
    CompileError unused;
    Reader r(m_.bytes.data(), offset, r_->end(), unused);
    Op op = Op::Nop;
    return readOp(r, op) ? opName(op) : "<unknown>";
}

// What is malformed ends the scan and is reported when the decoder comes to it,
// before any instruction the scan did not see.
void FunctionDecoder::planTries() {
    CompileError unused;
    Reader r(m_.bytes.data(), cur_.offset, r_->end(), unused);
    std::vector<uint32_t> open;  // the constructs begun: a try's plan, or kNoIndex
    const auto planAt = [&](uint32_t depth) -> TryPlan* {
        if (depth >= open.size()) return nullptr;
        const uint32_t plan = open[open.size() - 1 - depth];
        return plan == kNoIndex ? nullptr : &plans_[plan];
    };
    while (r.ok() && !r.atEnd()) {
        const uint32_t at = r.pos();
        Op op = Op::Nop;
        if (!readOp(r, op)) return;
        const uint32_t operand = r.pos();
        skipImmediates(r, op);
        if (!r.ok()) return;
        // The index the instruction has, read again.
        const auto index = [&] { return Reader(m_.bytes.data(), operand, r_->end(), unused).u32("index"); };
        switch (op) {
            case Op::Block:
            case Op::Loop:
            case Op::If:
            case Op::TryTable: open.push_back(kNoIndex); break;
            case Op::Try:
                open.push_back(static_cast<uint32_t>(plans_.size()));
                plans_.emplace_back();
                break;
            case Op::Catch:
                if (TryPlan* plan = planAt(0)) plan->clauses.push_back({index(), at});
                break;
            case Op::CatchAll:
                if (TryPlan* plan = planAt(0)) plan->clauses.push_back({kNoIndex, at});
                break;
            case Op::Rethrow:
                if (TryPlan* plan = planAt(index())) plan->rethrown = true;
                break;
            case Op::Delegate:
                if (TryPlan* plan = planAt(0)) plan->delegate = index();
                if (!open.empty()) open.pop_back();
                break;
            case Op::End:
                if (!open.empty()) open.pop_back();
                break;
            default: break;
        }
    }
}

void FunctionDecoder::become(Op op) {
    const uint32_t offset = cur_.offset;
    cur_ = Instr{};
    cur_.op = op;
    cur_.offset = offset;
    cur_.height = static_cast<uint32_t>(stack_.size());
}

void FunctionDecoder::hideFrame(uint32_t legacy) {
    frames_.back().legacy = legacy;
    frames_.back().hidden = true;
    labels_.pop_back();
}

bool FunctionDecoder::legacyTry() {
    BlockType type;
    if (!blockType(type)) return false;
    if (plans_.empty()) planTries();
    const auto planned = static_cast<uint32_t>(nextPlan_++);
    if (planned >= plans_.size()) plans_.resize(planned + 1);
    const TryPlan& plan = plans_[planned];

    // What a delegated exception meets is what one thrown right inside the
    // label's construct would.
    uint32_t scope = kNoIndex;
    bool delegates = false;
    if (plan.delegate < labels_.size() && plan.clauses.empty()) {
        const size_t target = labels_.size() - 1 - plan.delegate;
        const size_t after = target + 1 < labels_.size() ? labels_[target + 1] : frames_.size();
        const uint32_t inside = frames_[after - 1].control;
        delegates = inside != kNoIndex;
        if (delegates) scope = out_.controls[inside].tryScope;
    }

    const auto first = static_cast<uint32_t>(frames_.size());
    const auto legacy = static_cast<uint32_t>(tries_.size());
    cur_.op = Op::Block;
    if (!enter(ControlKind::Block, type)) return false;
    frames_.back().legacy = legacy;
    tries_.push_back({first, planned, 0, false, kNoIndex});
    if (delegates && live_) out_.controls[frames_.back().control].tryScope = scope;
    if (plan.clauses.empty()) return true;
    if (plan.rethrown) {
        tries_.back().exception = static_cast<uint32_t>(out_.locals.size());
        out_.locals.push_back(ValType::ExnRef);
    }

    const auto count = static_cast<uint32_t>(plan.clauses.size());
    for (uint32_t i = count; i-- > 0;) {
        const TryPlan::Clause& clause = plan.clauses[i];
        BlockType handler;
        handler.params = type.params;
        if (clause.tag != kNoIndex) {
            if (clause.tag >= m_.tags.size()) {
                return r_->fail(clause.at + 1, formatMessage("Invalid tag index: %u", clause.tag));
            }
            handler.results = m_.params(m_.tags[clause.tag].type);
        }
        if (plan.rethrown && handler.results.empty()) {
            handler.results = kException;
        } else if (plan.rethrown) {
            std::vector<ValType>& list =
                out_.blockLists.emplace_back(handler.results.begin(), handler.results.end());
            list.push_back(kException[0]);
            handler.results = list;
        }
        become(Op::Block);
        if (!enter(ControlKind::Block, handler)) return false;
        hideFrame(legacy);
    }

    const auto firstCatch = static_cast<uint32_t>(out_.catches.size());
    for (uint32_t i = 0; i < count && live_; ++i) {
        const uint32_t frame = first + count - i;
        CatchClause clause;
        clause.tag = plan.clauses[i].tag;
        const bool all = clause.tag == kNoIndex;
        clause.kind = plan.rethrown ? (all ? CatchKind::CatchAllRef : CatchKind::CatchRef)
                                    : (all ? CatchKind::CatchAll : CatchKind::Catch);
        clause.target = frames_[frame].control;
        noteBranch(frame);
        out_.catches.push_back(clause);
    }
    become(Op::TryTable);
    if (!enter(ControlKind::TryTable, type)) return false;
    hideFrame(legacy);
    if (live_) {
        Control& c = out_.controls[frames_.back().control];
        c.firstCatch = firstCatch;
        c.catchCount = count;
        out_.hasTry = true;
    }
    return true;
}

bool FunctionDecoder::leaveArm(const OpenTry& open) {
    become(Op::End);
    // The body has a construct of its own to end.
    if (open.next == 0 && !end()) return false;
    Frame arm = frames_.back();
    arm.results = frames_[open.first].results;
    if (!fallthrough(arm)) return false;
    become(Op::Br);
    cur_.index = frames_[open.first].control;
    emit();
    noteBranch(open.first);
    transfer();
    become(Op::End);
    return end();
}

bool FunctionDecoder::legacyCatch(bool all) {
    if (!all) {
        const uint32_t at = r_->pos();
        const uint32_t tag = r_->u32("tag index");
        if (!r_->ok()) return false;
        if (tag >= m_.tags.size()) return r_->fail(at, formatMessage("Invalid tag index: %u", tag));
    }
    if (frames_.back().legacy == kNoIndex) {
        return fail(all ? "catch-all does not match a try" : "catch does not match a try");
    }
    OpenTry& open = tries_[frames_.back().legacy];
    if (open.caughtAll) return fail(all ? "catch-all already present for try" : "catch after catch-all for try");
    if (open.next >= plans_[open.plan].clauses.size()) return fail("catch does not match a try");
    if (!leaveArm(open)) return false;
    ++open.next;
    open.caughtAll = all;
    if (open.exception == kNoIndex) return true;

    become(Op::LocalSet);
    cur_.index = open.exception;
    cur_.setType(ValType::ExnRef);
    if (!pop(ValType::ExnRef, 0, 1)) return false;
    if (live_) out_.localWrites.push_back({static_cast<uint32_t>(out_.code.size()), open.exception});
    emit();
    return true;
}

bool FunctionDecoder::legacyRethrow() {
    uint32_t frame = 0;
    if (!label(frame)) return false;
    const uint32_t legacy = frames_[frame].legacy;
    if (legacy == kNoIndex || tries_[legacy].next == 0) return fail("rethrow not targeting catch or catch-all");
    become(Op::LocalGet);
    cur_.index = tries_[legacy].exception;
    cur_.setType(ValType::ExnRef);
    emit();
    become(Op::ThrowRef);
    ++cur_.height;
    emit();
    transfer();
    return true;
}

bool FunctionDecoder::legacyDelegate() {
    const uint32_t at = r_->pos();
    const uint32_t depth = r_->u32("branch depth");
    if (!r_->ok()) return false;
    const Frame& frame = frames_.back();
    if (frame.legacy == kNoIndex || !plans_[tries_[frame.legacy].plan].clauses.empty()) {
        return fail("delegate does not match a try");
    }
    // Counted from outside the try.
    if (depth + 1 >= labels_.size()) return r_->fail(at, formatMessage("invalid branch depth: %u", depth));
    become(Op::End);
    return end();
}

}  // namespace bronze::wasm
