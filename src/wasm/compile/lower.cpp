#include "wasm/compile/lower.h"

#include "abi/bronze_abi.h"

#include <algorithm>

namespace bronze::wasm {

IrType irType(ValType type) {
    if (isRefType(type)) return isFuncFamily(type) ? IrType::i64() : IrType::tagged();
    switch (type) {
        case ValType::I32: return IrType::i32();
        case ValType::I64: return IrType::i64();
        case ValType::F32: return IrType::f32();
        case ValType::F64: return IrType::f64();
        case ValType::V128: return IrType::i32x4();
        default: return IrType::void_type();
    }
}

std::vector<IrType> irParams(const Signature& signature) {
    std::vector<IrType> out{IrType::i64()};
    out.reserve(signature.params.size() + 1);
    for (ValType t : signature.params) {
        if (t == ValType::V128) {
            out.push_back(IrType::i64());
            out.push_back(IrType::i64());
        } else {
            out.push_back(irType(t));
        }
    }
    return out;
}

bool returnsInRegister(const Signature& signature) {
    return !signature.results.empty() && signature.results[0] != ValType::V128;
}

IrType irReturn(const Signature& signature) {
    return returnsInRegister(signature) ? irType(signature.results[0]) : IrType::void_type();
}

void prepareIrModule(brass::Module& ir) {
    ir.set_pinned_tls_register(true);
    ir.set_precise_stack_roots(true);
    for (const Helper& helper : runtimeHelpers()) {
        if (helper.kind == HelperKind::NoCollect) {
            ir.add_symbol_role(helper.name, brass::SymbolRole::NoCollect);
        } else {
            ir.add_external_symbol(helper.name);
        }
    }
}

std::string codeSymbol(uint32_t function) { return "f" + std::to_string(function); }
std::string tailCodeSymbol(uint32_t function) { return "t" + std::to_string(function); }

bool makesTailCalls(const FunctionBody& body) {
    if (!body.hasCalls) return false;
    return std::any_of(body.code.begin(), body.code.end(), [&](const Instr& in) {
        return in.op == Op::ReturnCallIndirect || in.op == Op::ReturnCallRef ||
               (in.op == Op::ReturnCall && in.index != body.function);
    });
}

const std::string& Batch::indirectStub(uint32_t type) {
    const uint32_t canonical = compiled.module().types[type].canonical;
    std::string& name = stubs_[canonical];
    if (!name.empty()) return name;
    name = "icall" + std::to_string(canonical);
    const Signature& signature = *compiled.signature(canonical);
    std::vector<IrType> params = irParams(signature);
    params.insert(params.begin(), IrType::ptr());
    const IrType result = irReturn(signature);
    brass::Function* fn =
        ir.create_function(name, result, brass::Span<const IrType>(params.data(), params.size()));
    brass::Builder b(*fn);
    IrBlock* entry = b.append_block();
    std::vector<Ir*> args;
    args.reserve(params.size());
    for (IrType t : params) args.push_back(b.add_block_param(entry, t));
    Ir* value = b.build_call_indirect(args[0], result,
                                      brass::Span<Ir* const>(args.data() + 1, args.size() - 1));
    if (result.is_void()) {
        b.build_ret_void();
    } else {
        b.build_ret(value);
    }
    return name;
}

// ---------------------------------------------------------------- Shared pieces

Ir* FunctionLowering::zeroOf(ValType type) {
    if (isFuncFamily(type)) return i64(0);
    switch (type) {
        case ValType::I32: return i32(0);
        case ValType::I64: return i64(0);
        case ValType::F32: return b_.build_fconst_f32(0.0f);
        case ValType::F64: return b_.build_fconst_f64(0.0);
        case ValType::V128: return b_.build_vzero(IrType::i32x4());
        default: return tagged(u64(nullRefBits(type)));
    }
}

Ir* FunctionLowering::as(IrType shape, Ir* v) {
    if (v->type() == shape) return v;
    const brass::Instruction* def = v->defining_instruction();
    if (v->is_instruction() && def && def->opcode() == brass::Opcode::vbitcast) {
        Ir* source = def->operand(0);
        if (source->type() == shape) return source;
        v = source;
    }
    return b_.build_vbitcast(shape, v);
}

void FunctionLowering::split(Ir* vector, Ir*& low, Ir*& high) {
    Ir* wide = as(IrType::i64x2(), vector);
    low = b_.build_vextract_lane(wide, 0);
    high = b_.build_vextract_lane(wide, 1);
}

Ir* FunctionLowering::joinHalves(Ir* low, Ir* high) {
    return b_.build_vinsert_lane(b_.build_vbroadcast(IrType::i64x2(), low), high, 1);
}

bool FunctionLowering::isConstant(const Ir* v, int64_t& value) {
    const brass::Instruction* def = v->is_instruction() ? v->defining_instruction() : nullptr;
    if (!def || (def->opcode() != brass::Opcode::iconst_i32 && def->opcode() != brass::Opcode::iconst_i64)) {
        return false;
    }
    value = def->opcode() == brass::Opcode::iconst_i32 ? def->imm_i32() : def->imm_i64();
    return true;
}

Ir* FunctionLowering::condition(Ir* v) {
    const brass::Instruction* def = v->is_instruction() ? v->defining_instruction() : nullptr;
    if (def) {
        switch (def->opcode()) {
            case brass::Opcode::eq:
            case brass::Opcode::ne:
            case brass::Opcode::slt:
            case brass::Opcode::ult:
            case brass::Opcode::sle:
            case brass::Opcode::ule:
            case brass::Opcode::sgt:
            case brass::Opcode::ugt:
            case brass::Opcode::sge:
            case brass::Opcode::uge: return v;
            default: break;
        }
    }
    return b_.build_ne(v, i32(0));
}

Ir* FunctionLowering::loadAlias(IrType type, Ir* base, size_t offset, uint8_t alias) {
    Ir* value = b_.build_load(type, base, static_cast<int32_t>(offset));
    value->defining_instruction()->set_alias_class(alias);
    return value;
}

Ir* FunctionLowering::loadFixed(IrType type, Ir* base, size_t offset) {
    Ir* value = loadAlias(type, base, offset, kAliasInstance);
    value->defining_instruction()->set_non_moving_load();
    return value;
}

Ir* FunctionLowering::loadSlot(ValType type, Ir* base, size_t offset) {
    const auto at = static_cast<int32_t>(offset);
    if (type == ValType::V128) return b_.build_vload(IrType::i32x4(), base, at);
    return b_.build_load(irType(type), base, at);
}

brass::Instruction& FunctionLowering::storeSlot(ValType type, Ir* base, size_t offset, Ir* value) {
    const auto at = static_cast<int32_t>(offset);
    if (type == ValType::V128) return *b_.build_vstore(value->type(), base, at, value);
    return *b_.build_store(irType(type), base, at, value);
}

IrBlock* FunctionLowering::trapBlock(Trap trap) {
    const uint32_t offset = here();
    for (auto site = trapSites_.rbegin(); site != trapSites_.rend() && site->offset == offset; ++site) {
        if (site->trap == trap) return site->block;
    }
    trapSites_.push_back({newBlock(), trap, offset});
    return trapSites_.back().block;
}

void FunctionLowering::trapIf(Ir* cond, Trap trap) {
    IrBlock* next = newBlock();
    b_.build_br_if(cond, trapBlock(trap), next);
    startBlock(next);
}

void FunctionLowering::finishTraps() {
    for (const TrapSite& trap : trapSites_) {
        startBlock(trap.block);
        const CallSite site(*this, trap.offset);
        b_.build_call("trap", IrType::void_type(), {i32(static_cast<int32_t>(trap.trap))});
        b_.build_unreachable();
    }
}

// ---------------------------------------------------------------- A function

void FunctionLowering::lower(const FunctionBody& body) {
    body_ = &body;
    signature_ = batch_.compiled.functionSignature(body.function);
    const bool tails = makesTailCalls(body);
    const std::vector<IrType> params = irParams(*signature_);
    fn_ = batch_.ir.create_function(tails ? tailCodeSymbol(body.function) : codeSymbol(body.function),
                                    irReturn(*signature_),
                                    brass::Span<const IrType>(params.data(), params.size()));
    b_ = brass::Builder(*fn_);
    b_.set_const_reuse(true);

    at_ = 0;
    control_ = 0;
    stack_.clear();
    stack_.reserve(body.maxHeight + 1);
    locals_.assign(body.locals.size(), nullptr);
    frames_.clear();
    frames_.resize(body.controls.size());
    facts_.clear();
    seen_.assign(body.locals.size(), 0);
    seenMark_ = 0;
    bound_ = nullptr;
    restart_ = nullptr;
    scratch_ = nullptr;
    trapSites_.clear();

    scan();
    prologue();
    lowerCode();
    finishTraps();
    fn_->rebuild_cfg_predecessors();
    if (tails) wrapper();
}

bool FunctionLowering::clobbersBound(const Instr& in) const {
    if (in.op == Op::Call || in.op == Op::CallIndirect || in.op == Op::CallRef || in.op == Op::MemoryGrow) return true;
    const auto code = static_cast<uint16_t>(in.op);
    return code >= 0x300 && code < 0x400 && !module_.memories.empty() &&
           module_.memories[0].limits.shared;
}

void FunctionLowering::scan() {
    const std::vector<Instr>& code = body_->code;
    clobbers_.resize(code.size() + 1);
    accesses_.resize(code.size() + 1);
    uint32_t clobbers = 0;
    uint32_t accesses = 0;
    for (size_t i = 0; i < code.size(); ++i) {
        clobbers_[i] = clobbers;
        accesses_[i] = accesses;
        clobbers += clobbersBound(code[i]) ? 1 : 0;
        accesses += opInfo(code[i].op).accessesMemory() ? 1 : 0;
    }
    clobbers_[code.size()] = clobbers;
    accesses_[code.size()] = accesses;
}

void FunctionLowering::stackCheck() {
    // A function that calls nothing uses the reserve below the limit, unless
    // its own frame could be large.
    if (!body_->hasCalls && body_->locals.size() + body_->maxHeight < 256) return;
    Ir* limit = b_.build_load(IrType::i64(), b_.build_pinned_tls_read(), BRONZE_TLS_STACK_LIMIT_OFF);
    Ir* below = b_.build_ult(b_.build_read_sp(), limit);
    IrBlock* overflow = newBlock();
    IrBlock* go = newBlock();
    b_.build_br_if(below, overflow, go);
    startBlock(overflow);
    helper("stackCheck", IrType::void_type(), {});
    b_.build_br(go);
    startBlock(go);
}

void FunctionLowering::prologue() {
    entry_ = b_.append_block();
    instance_ = b_.add_block_param(entry_, IrType::i64());
    const std::vector<ValType>& params = signature_->params;
    std::vector<Ir*> halves;
    for (uint32_t i = 0; i < params.size(); ++i) {
        if (params[i] == ValType::V128) {
            halves.push_back(b_.add_block_param(entry_, IrType::i64()));
            halves.push_back(b_.add_block_param(entry_, IrType::i64()));
        } else {
            locals_[i] = b_.add_block_param(entry_, irType(params[i]));
        }
    }

    const auto uses = [this](Op op) {
        return std::any_of(body_->code.begin(), body_->code.end(), [op](const Instr& in) { return in.op == op; });
    };
    if (!body_->v128s.empty() || uses(Op::I8x16Swizzle)) scratch_ = b_.build_alloca(32, 16);

    for (uint32_t i = 0, half = 0; i < params.size(); ++i) {
        if (params[i] != ValType::V128) continue;
        locals_[i] = joinHalves(halves[half], halves[half + 1]);
        half += 2;
    }
    stackCheck();
    if (body_->usesMemory) {
        memoryBase_ = instanceWord(IrType::ptr(), offsetof(InstanceData, memoryBase));
        memoryData_ = instanceWord(IrType::i64(), offsetof(InstanceData, memory));
    }

    const bool restarts = body_->hasCalls && std::any_of(body_->code.begin(), body_->code.end(), [&](const Instr& in) {
        return in.op == Op::ReturnCall && in.index == body_->function;
    });
    if (restarts) {
        restart_ = newBlock();
        frames_[0].inLoop = true;
        std::vector<Ir*> args;
        for (uint32_t i = 0; i < params.size(); ++i) args.push_back(canonical(locals_[i]));
        for (uint32_t i = 0; i < params.size(); ++i) {
            locals_[i] = b_.add_block_param(restart_, irType(params[i]));
        }
        b_.build_br(restart_, brass::Span<Ir* const>(args.data(), args.size()));
        startBlock(restart_);
    }

    Ir* zeros[8] = {};
    for (size_t i = params.size(); i < body_->locals.size(); ++i) {
        const ValType type = body_->locals[i];
        // I32 to V128 are 0x7F down to 0x7B. The two families that share a null
        // share a key.
        const RefFamily family = familyOf(type);
        const uint32_t key = family == RefFamily::None   ? 0x7Fu - typeBits(type)
                             : family == RefFamily::Func ? 5u
                             : family == RefFamily::Exn  ? 7u
                                                         : 6u;
        if (!zeros[key]) zeros[key] = zeroOf(type);
        locals_[i] = zeros[key];
    }
}

// The entry other code calls: the body, then the tail call it left, if any.
void FunctionLowering::wrapper() {
    const std::vector<IrType> params = irParams(*signature_);
    const IrType result = irReturn(*signature_);
    fn_ = batch_.ir.create_function(codeSymbol(body_->function), result,
                                    brass::Span<const IrType>(params.data(), params.size()));
    b_ = brass::Builder(*fn_);
    IrBlock* entry = b_.append_block();
    std::vector<Ir*> args;
    for (IrType t : params) args.push_back(b_.add_block_param(entry, t));
    Ir* value = b_.build_call(tailCodeSymbol(body_->function), result,
                              brass::Span<Ir* const>(args.data(), args.size()));
    instance_ = args[0];
    Ir* ctx = context();
    Ir* pending = b_.build_load(IrType::i64(), ctx, static_cast<int32_t>(offsetof(ThreadContext, tailThunk)));
    IrBlock* drain = newBlock();
    IrBlock* done = newBlock();
    b_.build_br_if(b_.build_ne(pending, i64(0)), drain, done);
    startBlock(done);
    if (result.is_void()) {
        b_.build_ret_void();
    } else {
        b_.build_ret(value);
    }
    startBlock(drain);
    value = b_.build_call_indirect(loadFixed(IrType::ptr(), pointer(&signature_->drain), 0), result, {ctx});
    if (result.is_void()) {
        b_.build_ret_void();
    } else {
        b_.build_ret(value);
    }
    fn_->rebuild_cfg_predecessors();
}

void FunctionLowering::lowerCode() {
    const std::vector<Instr>& code = body_->code;
    for (at_ = 0; at_ < code.size(); ++at_) lowerInstr(code[at_]);
}

void FunctionLowering::lowerInstr(const Instr& in) {
    const auto code = static_cast<uint16_t>(in.op);
    if (code >= 0x500) return lowerRelaxed(in);
    if (code >= 0x400) return lowerGc(in);
    if (code >= 0x300) return lowerAtomic(in);
    if (code >= 0x200) return lowerSimd(in);
    switch (in.op) {
        case Op::Unreachable: return trapNow(Trap::Unreachable);
        case Op::Nop: return;
        case Op::Block:
        case Op::TryTable: return lowerBlock(in);
        case Op::Loop: return lowerLoop(in);
        case Op::If: return lowerIf(in);
        case Op::Else: return lowerElse(in);
        case Op::End: return lowerEnd(in);
        case Op::Br: return branchTo(in.index);
        case Op::BrIf: return lowerBrIf(in);
        case Op::BrTable: return lowerBrTable(in);
        case Op::Return: return emitReturn();
        case Op::Call: return lowerCall(in);
        case Op::CallIndirect: return lowerCallIndirect(in);
        case Op::ReturnCall: return lowerReturnCall(in);
        case Op::ReturnCallIndirect: return lowerReturnCallIndirect(in);
        case Op::CallRef:
        case Op::ReturnCallRef: return lowerCallRef(in);
        case Op::BrOnNull: return lowerBrOnNull(in);
        case Op::BrOnNonNull: return lowerBrOnNonNull(in);
        case Op::Throw: return lowerThrow(in);
        case Op::ThrowRef: return lowerThrowRef();

        case Op::Drop: pop(); return;
        case Op::Select: return lowerSelect(in);
        case Op::LocalGet: return push(locals_[in.index]);
        case Op::LocalSet: locals_[in.index] = pop(); return;
        case Op::LocalTee: locals_[in.index] = stack_.back(); return;
        case Op::GlobalGet:
        case Op::GlobalSet: return lowerGlobal(in);

        case Op::TableGet:
        case Op::TableSet:
        case Op::TableInit:
        case Op::TableCopy:
        case Op::TableGrow:
        case Op::TableSize:
        case Op::TableFill:
        case Op::ElemDrop: return lowerTable(in);

        case Op::RefNull: return push(zeroOf(in.type()));
        case Op::RefIsNull: {
            Ir* v = pop();
            Ir* bits = isTaggedType(in.type()) ? b_.build_bitcast_i64_tagged(v) : v;
            return push(b_.build_eq(bits, u64(nullRefBits(in.type()))));
        }
        case Op::RefFunc: return push(funcOf(in.index));
        case Op::RefAsNonNull: return lowerRefAsNonNull(in);
        case Op::RefEq: {
            Ir* second = bitsOf(pop());
            return push(b_.build_eq(bitsOf(pop()), second));
        }

        case Op::MemorySize:
        case Op::MemoryGrow:
        case Op::MemoryInit:
        case Op::MemoryCopy:
        case Op::MemoryFill:
        case Op::DataDrop: return lowerMemoryOp(in);

        case Op::I32Const: return push(i32(static_cast<int32_t>(in.value)));
        case Op::I64Const: return push(u64(in.value));
        case Op::F32Const: return push(f32Bits(static_cast<uint32_t>(in.value)));
        case Op::F64Const: return push(f64Bits(in.value));

        default: break;
    }
    if (opInfo(in.op).accessesMemory()) return lowerMemoryAccess(in);
    lowerScalar(in);
}

}  // namespace bronze::wasm
