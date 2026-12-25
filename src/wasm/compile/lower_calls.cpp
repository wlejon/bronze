#include "wasm/compile/lower.h"

// Calls, tail calls and throws, and what they find their targets in: tables
// and globals.

namespace bronze::wasm {

Ir* FunctionLowering::callSymbol(std::string_view symbol, IrType result, const std::vector<Ir*>& args) {
    const uint32_t scope = body_->controls[control_].tryScope;
    const brass::Span<Ir* const> span(args.data(), args.size());
    const CallSite site(*this, here());
    if (scope == kNoIndex) return b_.build_call(symbol, result, span);
    IrBlock* pad = padFor(scope);
    const std::vector<Ir*> kept = padArguments(scope);
    IrBlock* next = newBlock();
    brass::Instruction* call = b_.build_invoke(symbol, result, span, next, brass::Span<Ir* const>(), pad,
                                               brass::Span<Ir* const>(kept.data(), kept.size()));
    startBlock(next);
    return call->result();
}

Ir* FunctionLowering::callPointer(Ir* code, uint32_t type, std::vector<Ir*> args) {
    const IrType result = irReturn(*batch_.compiled.signature(type));
    if (body_->controls[control_].tryScope == kNoIndex) {
        const CallSite site(*this, here());
        return b_.build_call_indirect(code, result, brass::Span<Ir* const>(args.data(), args.size()));
    }
    args.insert(args.begin(), code);
    return callSymbol(batch_.indirectStub(type), result, args);
}

std::vector<Ir*> FunctionLowering::popArguments(const Signature& signature, Ir* instance) {
    const std::vector<ValType>& params = signature.params;
    const size_t first = stack_.size() - params.size();
    std::vector<Ir*> args{instance};
    args.reserve(params.size() + 1);
    for (size_t i = 0; i < params.size(); ++i) {
        Ir* value = stack_[first + i];
        if (params[i] == ValType::V128) {
            Ir* low = nullptr;
            Ir* high = nullptr;
            split(value, low, high);
            args.push_back(low);
            args.push_back(high);
        } else {
            args.push_back(value);
        }
    }
    stack_.resize(first);
    return args;
}

void FunctionLowering::pushResults(const Signature& signature, Ir* first) {
    const std::vector<ValType>& results = signature.results;
    const bool inRegister = returnsInRegister(signature);
    if (inRegister) push(first);
    if (results.size() == (inRegister ? 1u : 0u)) return;
    Ir* ctx = context();
    for (size_t i = inRegister ? 1 : 0; i < results.size(); ++i) {
        push(loadSlot(results[i], ctx, offsetof(ThreadContext, results) + i * sizeof(Slot)));
    }
}

Ir* FunctionLowering::funcOf(uint32_t function) {
    return instanceWord(IrType::i64(), layout_.functions + size_t{8} * function);
}

void FunctionLowering::lowerCall(const Instr& in) {
    const uint32_t type = module_.functions[in.index].type;
    const Signature& signature = *batch_.compiled.signature(type);
    Ir* first = nullptr;
    if (module_.functions[in.index].imported) {
        Ir* func = funcOf(in.index);
        Ir* code = loadFixed(IrType::ptr(), func, offsetof(Func, code));
        Ir* instance = loadFixed(IrType::i64(), func, offsetof(Func, instance));
        first = callPointer(code, type, popArguments(signature, instance));
    } else if (batch_.holds(in.index)) {
        first = callSymbol(codeSymbol(in.index), irReturn(signature), popArguments(signature, instance_));
    } else {
        Ir* code = loadFixed(IrType::ptr(), pointer(batch_.codeTable + in.index), 0);
        first = callPointer(code, type, popArguments(signature, instance_));
    }
    forgetBound();
    pushResults(signature, first);
}

Ir* FunctionLowering::tableData(uint32_t table) {
    return instanceWord(IrType::i64(), layout_.tables + size_t{8} * table);
}

Ir* FunctionLowering::checkedElement(uint32_t table, Ir* index, Ir*& elements) {
    Ir* data = tableData(table);
    index = b_.build_zext_i64(index);
    Ir* size = loadAlias(IrType::i64(), data, offsetof(TableData, size), kAliasTables);
    trapIf(b_.build_uge(index, size), Trap::TableOutOfBounds);
    elements = loadAlias(IrType::i64(), data, offsetof(TableData, elements), kAliasTables);
    return index;
}

Ir* FunctionLowering::checkedFunc(const Instr& in) {
    Ir* elements = nullptr;
    Ir* index = checkedElement(static_cast<uint32_t>(in.value), pop(), elements);
    Ir* func = b_.build_load_indexed(IrType::i64(), elements, index, 8);
    func->defining_instruction()->set_alias_class(kAliasTables);
    trapIf(b_.build_eq(func, i64(0)), Trap::SignatureMismatch);
    const TypeInfo& expected = typeInfo(module_.types[in.index].id);
    // The table's own type may say it all.
    const ValType element = module_.tables[in.value].element;
    if (isDeclaredRef(element) && isSubtypeId(typeIdOf(element), expected.id)) return func;
    Ir* typeId = loadFixed(IrType::i32(), func, offsetof(Func, typeId));
    Ir* wanted = i32(static_cast<int32_t>(expected.id));
    Ir* differs = b_.build_ne(typeId, wanted);
    if (expected.isFinal) {
        trapIf(differs, Trap::SignatureMismatch);
        return func;
    }
    IrBlock* search = newBlock();
    IrBlock* found = newBlock();
    b_.build_br_if(differs, search, found);
    startBlock(search);
    Ir* matches = helper("typeTest", IrType::i32(), {typeId, wanted});
    b_.build_br_if(condition(matches), found, trapBlock(Trap::SignatureMismatch));
    startBlock(found);
    return func;
}

void FunctionLowering::lowerCallIndirect(const Instr& in) {
    const Signature& signature = *batch_.compiled.signature(in.index);
    Ir* func = checkedFunc(in);
    Ir* code = loadFixed(IrType::ptr(), func, offsetof(Func, code));
    Ir* instance = loadFixed(IrType::i64(), func, offsetof(Func, instance));
    Ir* first = callPointer(code, in.index, popArguments(signature, instance));
    forgetBound();
    pushResults(signature, first);
}

// ---------------------------------------------------------------- Tail calls

void FunctionLowering::leaveTailCall(const Signature& callee, Ir* instance, Ir* code) {
    Ir* ctx = context();
    const size_t first = stack_.size() - callee.params.size();
    for (size_t i = 0; i < callee.params.size(); ++i) {
        storeSlot(callee.params[i], ctx, offsetof(ThreadContext, tailArgs) + i * sizeof(Slot), stack_[first + i]);
    }
    const auto store = [&](size_t offset, Ir* value) {
        b_.build_store(IrType::i64(), ctx, static_cast<int32_t>(offset), value);
    };
    store(offsetof(ThreadContext, tailInstance), instance);
    store(offsetof(ThreadContext, tailCode), code);
    store(offsetof(ThreadContext, tailThunk), pointer(callee.tail.load(std::memory_order_acquire)));
    if (returnsInRegister(*signature_)) {
        b_.build_ret(zeroOf(signature_->results[0]));
    } else {
        b_.build_ret_void();
    }
}

void FunctionLowering::lowerReturnCall(const Instr& in) {
    const Signature& callee = *batch_.compiled.functionSignature(in.index);
    if (in.index == body_->function) {
        std::vector<Ir*> args;
        for (size_t i = stack_.size() - callee.params.size(); i < stack_.size(); ++i) {
            args.push_back(canonical(stack_[i]));
        }
        b_.build_br(restart_, brass::Span<Ir* const>(args.data(), args.size()));
        return;
    }
    if (module_.functions[in.index].imported) {
        Ir* func = funcOf(in.index);
        Ir* instance = loadFixed(IrType::i64(), func, offsetof(Func, instance));
        leaveTailCall(callee, instance, loadFixed(IrType::i64(), func, offsetof(Func, tailCode)));
    } else {
        leaveTailCall(callee, instance_, loadFixed(IrType::i64(), pointer(batch_.tailCodeTable + in.index), 0));
    }
}

void FunctionLowering::lowerReturnCallIndirect(const Instr& in) {
    Ir* func = checkedFunc(in);
    Ir* instance = loadFixed(IrType::i64(), func, offsetof(Func, instance));
    leaveTailCall(*batch_.compiled.signature(in.index), instance,
                  loadFixed(IrType::i64(), func, offsetof(Func, tailCode)));
}

// ---------------------------------------------------------------- Throws

void FunctionLowering::lowerThrow(const Instr& in) {
    const Signature& signature = *batch_.compiled.signature(module_.tags[in.index].type);
    Ir* ctx = context();
    const size_t first = stack_.size() - signature.params.size();
    for (size_t i = 0; i < signature.params.size(); ++i) {
        storeSlot(signature.params[i], ctx, offsetof(ThreadContext, results) + i * sizeof(Slot), stack_[first + i]);
    }
    Ir* tag = instanceWord(IrType::i64(), layout_.tags + size_t{8} * in.index);
    callSymbol("throwTag", IrType::void_type(), {ctx, tag});
    b_.build_unreachable();
}

void FunctionLowering::lowerThrowRef() {
    callSymbol("throwRef", IrType::void_type(), {pop()});
    b_.build_unreachable();
}

// ---------------------------------------------------------------- Tables and globals

void FunctionLowering::lowerTable(const Instr& in) {
    const auto wide = [&](Ir* v) { return b_.build_zext_i64(v); };
    const auto index = [&](uint64_t v) { return i32(static_cast<int32_t>(v)); };
    const auto addressResult = [&](Ir* v) {
        push(module_.tables[in.index].limits.is64 ? v : b_.build_trunc_i32(v));
    };
    const IrType none = IrType::void_type();
    switch (in.op) {
        case Op::TableGet: {
            Ir* elements = nullptr;
            Ir* at = checkedElement(in.index, pop(), elements);
            Ir* value = b_.build_load_indexed(irType(in.type()), elements, at, 8);
            value->defining_instruction()->set_alias_class(kAliasTables);
            push(value);
            return;
        }
        case Op::TableSet: {
            Ir* value = pop();
            Ir* elements = nullptr;
            Ir* at = checkedElement(in.index, pop(), elements);
            b_.build_store_indexed(irType(in.type()), elements, at, 8, value)->set_alias_class(kAliasTables);
            return;
        }
        case Op::TableSize:
            addressResult(loadAlias(IrType::i64(), tableData(in.index), offsetof(TableData, size), kAliasTables));
            return;
        case Op::TableGrow: {
            Ir* delta = wide(pop());
            Ir* value = bitsOf(pop());
            addressResult(helper("tableGrow", IrType::i64(), {instance_, index(in.index), delta, value}));
            return;
        }
        case Op::TableFill: {
            Ir* count = wide(pop());
            Ir* value = bitsOf(pop());
            Ir* at = wide(pop());
            helper("tableFill", none, {instance_, index(in.index), at, value, count});
            return;
        }
        case Op::TableCopy: {
            Ir* count = wide(pop());
            Ir* from = wide(pop());
            Ir* to = wide(pop());
            helper("tableCopy", none, {instance_, index(in.index), index(in.value), to, from, count});
            return;
        }
        case Op::TableInit: {
            Ir* count = wide(pop());
            Ir* from = wide(pop());
            Ir* to = wide(pop());
            helper("tableInit", none, {instance_, index(in.value), index(in.index), to, from, count});
            return;
        }
        default: helper("elemDrop", none, {instance_, index(in.index)}); return;
    }
}

void FunctionLowering::lowerGlobal(const Instr& in) {
    Ir* base = instance_;
    size_t offset = 0;
    if (in.index < module_.importedGlobals) {
        base = instanceWord(IrType::i64(), layout_.importedGlobals + size_t{8} * in.index);
    } else {
        offset = layout_.globals + sizeof(Slot) * (in.index - module_.importedGlobals);
    }
    if (in.op == Op::GlobalGet) {
        Ir* value = loadSlot(in.type(), base, offset);
        value->defining_instruction()->set_alias_class(kAliasGlobals);
        push(value);
    } else {
        storeSlot(in.type(), base, offset, pop()).set_alias_class(kAliasGlobals);
    }
}

}  // namespace bronze::wasm
