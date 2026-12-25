#include "wasm/function_decoder.h"

#include <algorithm>
#include <string>

// The body as a whole and its control flow.

namespace bronze::wasm {

namespace {

// What the catch clauses that hand on the exception give.
constexpr ValType kCaught[] = {asNonNull(ValType::ExnRef)};

// Whether values of the types `a` serve where `b` are wanted.
bool matchTypes(std::span<const ValType> a, std::span<const ValType> b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(),
                      [](ValType x, ValType y) { return isSubtype(x, y); });
}

}  // namespace

bool FunctionDecoder::decode(uint32_t function) {
    const Function& f = m_.functions[function];
    const TypeNaming naming(m_);
    out_.clear();
    out_.function = function;
    out_.type = f.type;
    r_.emplace(m_.bytes.data(), f.body.offset, f.body.offset + f.body.size, error_);
    r_->setTypes(&m_);
    inits_.clear();
    functionResults_ = m_.results(f.type);
    stack_.clear();
    frames_.clear();
    labels_.clear();
    plans_.clear();
    tries_.clear();
    nextPlan_ = 0;
    live_ = true;
    brTables_ = 0;
    cur_ = Instr{};
    cur_.offset = f.body.offset;

    bool good = locals(m_.params(f.type));
    if (good) pushFrame(ControlKind::Function, {{}, functionResults_});
    while (good && !frames_.empty()) {
        if (!r_->atEnd()) {
            good = instruction();
        } else if (frames_.size() > 1) {
            good = r_->fail(frames_.back().at, "unterminated control structure");
        } else {
            good = r_->fail(r_->pos(), "function body must end with \"end\" opcode");
        }
    }
    if (good) return true;

    std::string where = formatMessage("Compiling function #%u", function);
    const std::string_view name = m_.name(NameKind::Function, function);
    if (!name.empty()) where.append(":\"").append(name).append("\"");
    error_.message = where + " failed: " + error_.message;
    error_.function = function;
    return false;
}

bool FunctionDecoder::locals(std::span<const ValType> params) {
    out_.paramCount = static_cast<uint32_t>(params.size());
    out_.locals.assign(params.begin(), params.end());
    readable_.assign(params.size(), true);
    const uint32_t groups = r_->u32("local decls count");
    for (uint32_t i = 0; i < groups && r_->ok(); ++i) {
        const uint32_t at = r_->pos();
        const uint32_t n = r_->u32("local count");
        const ValType type = r_->valType();
        if (!r_->ok()) return false;
        if (n > kMaxLocals - out_.locals.size()) {
            return r_->fail(at, formatMessage("local count too large (more than %u locals)",
                                              kMaxLocals));
        }
        out_.locals.insert(out_.locals.end(), n, type);
        readable_.insert(readable_.end(), n, !isNonNull(type));
    }
    return r_->ok();
}

bool FunctionDecoder::instruction() {
    cur_ = Instr{};
    cur_.offset = r_->pos();
    cur_.height = static_cast<uint32_t>(stack_.size());
    const uint32_t byte = r_->u8("opcode");
    uint32_t code = byte;
    if (byte >= 0xFB && byte <= 0xFE) {
        const uint32_t sub = r_->u32("prefixed opcode index");
        if (!r_->ok()) return false;
        // 0xFB's are at 0x400, and 0xFD's second 256 at 0x500.
        code = sub < 0x100                    ? (byte == 0xFB ? 0x400 : 0x100 * (byte - 0xFB)) + sub
               : byte == 0xFD && sub < 0x200 ? 0x400 + sub
                                             : kOpTableSize;
        if (code >= kOpTableSize || kOpTable[code].name == nullptr) {
            return fail(formatMessage("invalid opcode 0x%02x%02x", byte, sub));
        }
    } else if (kOpTable[code].name == nullptr) {
        return fail(formatMessage("invalid opcode 0x%02x", byte));
    }
    cur_.op = static_cast<Op>(code);
    const OpInfo& info = kOpTable[code];
    const bool good = info.imm == Imm::Special ? special(cur_.op) : simple(info);
    // A constant's truncated immediate is noticed here.
    return good && r_->ok();
}

bool FunctionDecoder::control(Op op) {
    switch (op) {
        case Op::Unreachable:
            emit();
            transfer();
            return true;
        case Op::Nop:
            return true;
        case Op::Block:
        case Op::Loop: {
            BlockType type;
            return blockType(type) &&
                   enter(op == Op::Loop ? ControlKind::Loop : ControlKind::Block, type);
        }
        case Op::If: {
            BlockType type;
            return blockType(type) && pop(ValType::I32, 0, 1) && enter(ControlKind::If, type);
        }
        case Op::TryTable: return tryTable();
        case Op::Try: return legacyTry();
        case Op::Catch: return legacyCatch(false);
        case Op::CatchAll: return legacyCatch(true);
        case Op::Rethrow: return legacyRethrow();
        case Op::Delegate: return legacyDelegate();
        case Op::Else: return elseArm();
        case Op::End: return end();
        case Op::Br: {
            uint32_t frame = 0;
            if (!label(frame) || !checkTop(frames_[frame].labelTypes(), "branch")) return false;
            cur_.index = frames_[frame].control;
            emit();
            noteBranch(frame);
            transfer();
            return true;
        }
        case Op::BrIf: {
            uint32_t frame = 0;
            if (!label(frame) || !pop(ValType::I32, 0, 1)) return false;
            const std::span<const ValType> types = frames_[frame].labelTypes();
            if (!checkTop(types, "branch")) return false;
            cur_.index = frames_[frame].control;
            emit();
            noteBranch(frame);
            dropTop(types.size());
            return push(types);
        }
        case Op::BrTable: return brTable();
        case Op::Return:
            if (!checkTop(functionResults_, "return")) return false;
            emit();
            transfer();
            return true;
        case Op::Call: return callFunction(false);
        case Op::ReturnCall: return callFunction(true);
        case Op::CallIndirect: return callIndirect(false);
        case Op::ReturnCallIndirect: return callIndirect(true);
        case Op::Throw: {
            const uint32_t at = r_->pos();
            cur_.index = r_->u32("tag index");
            if (!r_->ok()) return false;
            if (cur_.index >= m_.tags.size()) {
                return r_->fail(at, formatMessage("Invalid tag index: %u", cur_.index));
            }
            if (!checkArguments(m_.params(m_.tags[cur_.index].type))) return false;
            emit();
            transfer();
            return true;
        }
        case Op::ThrowRef:
            if (!pop(ValType::ExnRef, 0, 1)) return false;
            emit();
            transfer();
            return true;
        default:
            return fail(formatMessage("invalid opcode 0x%x", static_cast<unsigned>(op)));
    }
}

void FunctionDecoder::transfer() {
    Frame& frame = frames_.back();
    frame.unreachable = true;
    stack_.resize(frame.height);
    live_ = false;
}

bool FunctionDecoder::blockType(BlockType& out) {
    const uint32_t at = r_->pos();
    const int first = r_->peek();
    if (first >= 0 && (first & 0xC0) == 0x40) {
        if (first == 0x40) {
            r_->u8("block type");
            return true;
        }
        if (!isValTypeByte(static_cast<uint8_t>(first))) {
            return r_->fail(at, formatMessage("invalid block type 0x%x", static_cast<unsigned>(first)));
        }
        const ValType type = r_->valType();
        if (!r_->ok()) return false;
        out.results = {&out_.blockTypes.emplace_back(type), 1};
        return true;
    }
    const int64_t index = r_->s33("block type index");
    if (!r_->ok()) return false;
    if (index < 0 || static_cast<uint64_t>(index) >= m_.types.size() ||
        m_.types[static_cast<size_t>(index)].kind != TypeKind::Func) {
        return r_->fail(at, formatMessage("block type index %lld is not a signature definition",
                                          static_cast<long long>(index)));
    }
    out.params = m_.params(static_cast<uint32_t>(index));
    out.results = m_.results(static_cast<uint32_t>(index));
    return true;
}

bool FunctionDecoder::enter(ControlKind kind, const BlockType& type) {
    if (!checkArguments(type.params)) return false;
    if (frames_.size() >= kMaxControlDepth) {
        return fail(formatMessage("control nesting exceeds internal limit of %u",
                                  kMaxControlDepth));
    }
    dropTop(type.params.size());
    pushFrame(kind, type);
    cur_.index = frames_.back().control;
    emit();
    return push(type.params);
}

void FunctionDecoder::pushFrame(ControlKind kind, const BlockType& type) {
    Frame frame;
    frame.kind = kind;
    frame.at = cur_.offset;
    frame.height = static_cast<uint32_t>(stack_.size());
    frame.firstInit = static_cast<uint32_t>(inits_.size());
    frame.params = type.params;
    frame.results = type.results;
    if (live_) {
        frame.control = static_cast<uint32_t>(out_.controls.size());
        Control c;
        c.kind = kind;
        // Reachable code is inside reachable constructs only.
        if (!frames_.empty()) c.parent = frames_.back().control;
        if (kind == ControlKind::TryTable) {
            c.tryScope = frame.control;
        } else if (c.parent != kNoIndex) {
            c.tryScope = out_.controls[c.parent].tryScope;
        }
        c.begin = static_cast<uint32_t>(out_.code.size());
        c.height = frame.height;
        c.params = type.params;
        c.results = type.results;
        c.firstLocalWrite = static_cast<uint32_t>(out_.localWrites.size());
        out_.controls.push_back(c);
    }
    labels_.push_back(static_cast<uint32_t>(frames_.size()));
    frames_.push_back(frame);
}

bool FunctionDecoder::tryTable() {
    BlockType type;
    if (!blockType(type)) return false;
    const uint32_t firstCatch = static_cast<uint32_t>(out_.catches.size());
    const uint32_t n = r_->u32("number of catch clauses");
    for (uint32_t i = 0; i < n && r_->ok(); ++i) {
        const uint32_t at = r_->pos();
        const uint8_t kind = r_->u8("catch kind");
        if (!r_->ok()) return false;
        if (kind > static_cast<uint8_t>(CatchKind::CatchAllRef)) {
            return r_->fail(at, "invalid catch kind in try table");
        }
        CatchClause clause;
        clause.kind = static_cast<CatchKind>(kind);
        std::span<const ValType> tagTypes;
        if (clause.kind == CatchKind::Catch || clause.kind == CatchKind::CatchRef) {
            const uint32_t tagAt = r_->pos();
            clause.tag = r_->u32("tag index");
            if (!r_->ok()) return false;
            if (clause.tag >= m_.tags.size()) {
                return r_->fail(tagAt, formatMessage("Invalid tag index: %u", clause.tag));
            }
            tagTypes = m_.params(m_.tags[clause.tag].type);
        }
        const bool withRef =
            clause.kind == CatchKind::CatchRef || clause.kind == CatchKind::CatchAllRef;
        // The clauses are outside the try_table's own label.
        uint32_t frame = 0;
        if (!label(frame)) return false;
        const std::span<const ValType> want = frames_[frame].labelTypes();
        const size_t carried = tagTypes.size() + (withRef ? 1 : 0);
        if (want.size() != carried || !matchTypes(tagTypes, want.first(tagTypes.size())) ||
            (withRef && !matchTypes(kCaught, want.last(1)))) {
            return r_->fail(at, formatMessage("catch clause %u does not match the types of its "
                                              "target label",
                                              i));
        }
        noteBranch(frame);
        clause.target = frames_[frame].control;
        if (live_) out_.catches.push_back(clause);
    }
    if (!r_->ok() || !enter(ControlKind::TryTable, type)) return false;
    if (live_) {
        Control& c = out_.controls[frames_.back().control];
        c.firstCatch = firstCatch;
        c.catchCount = n;
        out_.hasTry = true;
    }
    return true;
}

void FunctionDecoder::forgetInits(const Frame& frame) {
    for (; inits_.size() > frame.firstInit; inits_.pop_back()) readable_[inits_.back()] = false;
}

bool FunctionDecoder::fallthrough(const Frame& frame) {
    const size_t have = stack_.size() - frame.height;
    if (have > frame.results.size()) {
        return fail(formatMessage("expected %u elements on the stack for fallthru, found %u",
                                  static_cast<uint32_t>(frame.results.size()),
                                  static_cast<uint32_t>(have)));
    }
    return checkTop(frame.results, "fallthru");
}

void FunctionDecoder::closeArm(const Frame& frame, uint32_t& at) {
    cur_.index = frame.control;
    cur_.aux = live_ ? 1 : 0;
    if (!live_) cur_.height = frame.height;
    out_.maxHeight = std::max(out_.maxHeight, cur_.height);
    at = static_cast<uint32_t>(out_.code.size());
    out_.code.push_back(cur_);
}

bool FunctionDecoder::elseArm() {
    Frame& frame = frames_.back();
    if (frame.kind != ControlKind::If) return fail("else does not match an if");
    if (frame.hasElse) return fail("else already present for if");
    if (!fallthrough(frame)) return false;
    if (frame.control != kNoIndex) {
        closeArm(frame, out_.controls[frame.control].elseAt);
        frame.endTargeted = frame.endTargeted || live_;
    }
    live_ = frame.control != kNoIndex;
    forgetInits(frame);
    frame.hasElse = true;
    frame.unreachable = false;
    stack_.resize(frame.height);
    return push(frame.params);
}

bool FunctionDecoder::end() {
    const Frame frame = frames_.back();
    if (!fallthrough(frame)) return false;
    const bool elseless = frame.kind == ControlKind::If && !frame.hasElse;
    if (elseless && frame.params.size() != frame.results.size()) {
        return r_->fail(frame.at, "start-arity and end-arity of one-armed if must match");
    }
    for (size_t i = 0; elseless && i < frame.params.size(); ++i) {
        if (isSubtype(frame.params[i], frame.results[i])) continue;
        return fail(formatMessage("type error in merge[%u] (expected %s, got %s)", static_cast<uint32_t>(i),
                                  valTypeName(frame.results[i]), valTypeName(frame.params[i])));
    }
    bool reachable = false;
    if (frame.control != kNoIndex) {
        reachable = live_ || frame.endTargeted || elseless;
        Control& c = out_.controls[frame.control];
        closeArm(frame, c.end);
        c.endReachable = reachable;
        c.endLocalWrite = static_cast<uint32_t>(out_.localWrites.size());
    }
    live_ = reachable;
    forgetInits(frame);
    stack_.resize(frame.height);
    frames_.pop_back();
    if (!frame.hidden) {
        labels_.pop_back();
        if (frame.legacy != kNoIndex) tries_.pop_back();
    }
    if (frames_.empty()) {
        if (r_->atEnd()) return true;
        return r_->fail(r_->pos(), "trailing code after function end");
    }
    return push(frame.results, frame.at);
}

bool FunctionDecoder::label(uint32_t& frame) {
    const uint32_t at = r_->pos();
    const uint32_t depth = r_->u32("branch depth");
    if (!r_->ok()) return false;
    if (depth >= labels_.size()) {
        return r_->fail(at, formatMessage("invalid branch depth: %u", depth));
    }
    frame = labels_[labels_.size() - 1 - depth];
    return true;
}

void FunctionDecoder::noteBranch(uint32_t frame) {
    if (!live_) return;
    Frame& target = frames_[frame];
    ++out_.controls[target.control].branches;
    if (target.kind != ControlKind::Loop) target.endTargeted = true;
}

bool FunctionDecoder::brTable() {
    const uint32_t at = r_->pos();
    const uint32_t n = r_->u32("table count");
    if (!r_->ok()) return false;
    if (n > r_->remaining()) {
        return r_->fail(at, formatMessage("br_table count of %u exceeds the %u bytes left in the "
                                          "function",
                                          n, r_->remaining()));
    }
    const size_t first = out_.branchTargets.size();
    for (uint32_t i = 0; i <= n; ++i) {
        uint32_t frame = 0;
        if (!label(frame)) return false;
        out_.branchTargets.push_back(frame);
    }
    if (!pop(ValType::I32, 0, 1)) return false;

    // A frame's types are checked once however many entries name it.
    ++brTables_;
    const size_t arity = frames_[out_.branchTargets.back()].labelTypes().size();
    for (size_t i = first; i < out_.branchTargets.size(); ++i) {
        const uint32_t target = out_.branchTargets[i];
        Frame& frame = frames_[target];
        if (frame.brTable != brTables_) {
            frame.brTable = brTables_;
            const std::span<const ValType> types = frame.labelTypes();
            if (types.size() != arity) {
                return fail(formatMessage("br_table: label arity inconsistent with the default's "
                                          "(%u, expected %u)",
                                          static_cast<uint32_t>(types.size()),
                                          static_cast<uint32_t>(arity)));
            }
            if (!checkTop(types, "br_table")) return false;
        }
        noteBranch(target);
        out_.branchTargets[i] = frame.control;
    }
    if (!live_) out_.branchTargets.resize(first);
    cur_.index = static_cast<uint32_t>(first);
    cur_.value = uint64_t{n} + 1;
    emit();
    transfer();
    return true;
}

bool FunctionDecoder::callFunction(bool tail) {
    const uint32_t at = r_->pos();
    cur_.index = r_->u32("function index");
    if (!r_->ok()) return false;
    if (cur_.index >= m_.functions.size()) {
        return r_->fail(at, formatMessage("function index #%u is out of bounds", cur_.index));
    }
    const uint32_t type = m_.functions[cur_.index].type;
    cur_.value = type;
    return finishCall(type, tail);
}

bool FunctionDecoder::typeIndex(uint32_t& out, TypeKind kind) {
    const uint32_t at = r_->pos();
    out = r_->u32("type index");
    if (!r_->ok()) return false;
    if (out < m_.types.size() && m_.types[out].kind == kind) return true;
    const char* what = kind == TypeKind::Func ? "signature" : kind == TypeKind::Struct ? "struct" : "array";
    return r_->fail(at, formatMessage("invalid %s index: %u", what, out));
}

bool FunctionDecoder::callIndirect(bool tail) {
    if (!typeIndex(cur_.index, TypeKind::Func)) return false;
    uint32_t table = 0;
    if (!tableIndex(table)) return false;
    if (!isFuncFamily(m_.tables[table].element)) {
        return fail(formatMessage("%s: immediate table #%u is not of a function type", opName(cur_.op), table));
    }
    cur_.value = table;
    const uint32_t params = m_.types[cur_.index].paramCount;
    if (!pop(m_.tables[table].limits.addressType(), params, params + 1)) return false;
    return finishCall(cur_.index, tail);
}

bool FunctionDecoder::finishCall(uint32_t type, bool tail) {
    const std::span<const ValType> params = m_.params(type);
    const std::span<const ValType> results = m_.results(type);
    if (!checkArguments(params)) return false;
    if (tail && !matchTypes(results, functionResults_)) {
        return fail(formatMessage("%s: tail call type error", opName(cur_.op)));
    }
    dropTop(params.size());
    out_.hasCalls = out_.hasCalls || live_;
    emit();
    if (tail) {
        transfer();
        return true;
    }
    return push(results);
}

}  // namespace bronze::wasm
