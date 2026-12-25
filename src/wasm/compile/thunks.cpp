#include "wasm/compile/thunks.h"

#include "wasm/compile/jit.h"
#include "wasm/compile/lower.h"

#include <mutex>
#include <stdexcept>
#include <unordered_set>

namespace bronze::wasm {

namespace {

constexpr auto kResults = offsetof(ThreadContext, results);

// Builds one function of a signature's four.
class ThunkBuilder {
public:
    ThunkBuilder(brass::Module& ir, const Signature& signature) : ir_(ir), signature_(signature) {}

    void enter() {
        const std::vector<Ir*> params =
            begin("enter", IrType::i64(), {IrType::i64(), IrType::i64(), IrType::i32(), IrType::i64()});
        Ir* func = params[0];
        Ir* ctx = params[1];
        Ir* slots = params[3];
        Ir* code = b_.build_load(IrType::ptr(), func, static_cast<int32_t>(offsetof(Func, code)));
        Ir* instance = b_.build_load(IrType::i64(), func, static_cast<int32_t>(offsetof(Func, instance)));
        Ir* first = callWith(code, instance, slots, 0);
        const std::vector<ValType>& results = signature_.results;
        for (size_t i = 0; i < results.size(); ++i) {
            Ir* value = i == 0 && first ? first : load(results[i], ctx, kResults + i * sizeof(Slot));
            store(results[i], slots, i * sizeof(Slot), value);
        }
        b_.build_ret(b_.build_iconst_i64(0));
    }

    void host() {
        const std::vector<ValType>& args = signature_.params;
        const std::vector<ValType>& results = signature_.results;
        const std::vector<Ir*> params = begin("host", irReturn(signature_), irParams(signature_));
        const size_t count = args.size() + results.size();
        Ir* slots = b_.build_alloca(static_cast<uint32_t>((count == 0 ? 1 : count) * sizeof(Slot)), 16);
        for (size_t i = 0, at = 1; i < args.size(); ++i) {
            const size_t offset = i * sizeof(Slot);
            if (args[i] == ValType::V128) {
                store(ValType::I64, slots, offset, params[at++]);
                store(ValType::I64, slots, offset + 8, params[at++]);
            } else {
                store(args[i], slots, offset, params[at++]);
            }
        }
        b_.build_call("hostCall", IrType::void_type(), {params[0], slots});
        Ir* ctx = b_.build_load(IrType::i64(), params[0], static_cast<int32_t>(offsetof(HostInstance, ctx)));
        Ir* first = nullptr;
        for (size_t i = 0; i < results.size(); ++i) {
            Ir* value = load(results[i], slots, (args.size() + i) * sizeof(Slot));
            if (i == 0 && returnsInRegister(signature_)) {
                first = value;
            } else {
                store(results[i], ctx, kResults + i * sizeof(Slot), value);
            }
        }
        leave(first);
    }

    void tail() {
        Ir* ctx = begin("tail", irReturn(signature_), {IrType::i64()})[0];
        Ir* code = b_.build_load(IrType::ptr(), ctx, static_cast<int32_t>(offsetof(ThreadContext, tailCode)));
        Ir* instance = b_.build_load(IrType::i64(), ctx, static_cast<int32_t>(offsetof(ThreadContext, tailInstance)));
        leave(callWith(code, instance, ctx, offsetof(ThreadContext, tailArgs)));
    }

    void drain() {
        constexpr auto kPending = static_cast<int32_t>(offsetof(ThreadContext, tailThunk));
        Ir* ctx = begin("drain", irReturn(signature_), {IrType::i64()})[0];
        IrBlock* loop = b_.create_block();
        IrBlock* done = b_.create_block();
        b_.build_br(loop);
        fn_->append_block(loop);
        b_.position_at_end(loop);
        Ir* thunk = b_.build_load(IrType::ptr(), ctx, kPending);
        b_.build_store(IrType::i64(), ctx, kPending, b_.build_iconst_i64(0));
        Ir* first = b_.build_call_indirect(thunk, irReturn(signature_), {ctx});
        Ir* next = b_.build_load(IrType::i64(), ctx, kPending);
        b_.build_br_if(b_.build_ne(next, b_.build_iconst_i64(0)), loop, done);
        fn_->append_block(done);
        b_.position_at_end(done);
        leave(first);
    }

    std::string symbol(const char* name) const { return name + std::to_string(signature_.id); }

private:
    std::vector<Ir*> begin(const char* name, IrType result, const std::vector<IrType>& types) {
        fn_ = ir_.create_function(symbol(name), result, brass::Span<const IrType>(types.data(), types.size()));
        b_ = brass::Builder(*fn_);
        IrBlock* entry = b_.append_block();
        std::vector<Ir*> params;
        for (IrType t : types) params.push_back(b_.add_block_param(entry, t));
        return params;
    }
    void leave(Ir* first) {
        if (first) {
            b_.build_ret(first);
        } else {
            b_.build_ret_void();
        }
        fn_->rebuild_cfg_predecessors();
    }
    Ir* load(ValType type, Ir* base, size_t offset) {
        const auto at = static_cast<int32_t>(offset);
        return type == ValType::V128 ? b_.build_vload(IrType::i32x4(), base, at) : b_.build_load(irType(type), base, at);
    }
    void store(ValType type, Ir* base, size_t offset, Ir* value) {
        const auto at = static_cast<int32_t>(offset);
        if (type == ValType::V128) {
            b_.build_vstore(IrType::i32x4(), base, at, value);
        } else {
            b_.build_store(irType(type), base, at, value);
        }
    }
    // Calls with the arguments in the slots at `offset` of `base`.
    Ir* callWith(Ir* code, Ir* instance, Ir* base, size_t offset) {
        std::vector<Ir*> args{instance};
        for (size_t i = 0; i < signature_.params.size(); ++i) {
            const size_t at = offset + i * sizeof(Slot);
            if (signature_.params[i] == ValType::V128) {
                args.push_back(load(ValType::I64, base, at));
                args.push_back(load(ValType::I64, base, at + 8));
            } else {
                args.push_back(load(signature_.params[i], base, at));
            }
        }
        return b_.build_call_indirect(code, irReturn(signature_), brass::Span<Ir* const>(args.data(), args.size()));
    }

    brass::Module& ir_;
    const Signature& signature_;
    brass::Function* fn_ = nullptr;
    brass::Builder b_;
};

}  // namespace

void compileSignatureThunks(std::span<const Signature* const> signatures) {
    static std::mutex mutex;
    // Never freed: the code is reachable from the signatures for good.
    static auto* const engines = new std::vector<std::unique_ptr<brass::codegen::JitExecutionEngine>>;

    const std::lock_guard<std::mutex> lock(mutex);
    std::vector<const Signature*> missing;
    std::unordered_set<const Signature*> seen;
    for (const Signature* signature : signatures) {
        if (signature && !signature->drain.load(std::memory_order_acquire) && seen.insert(signature).second) {
            missing.push_back(signature);
        }
    }
    if (missing.empty()) return;

    brass::Module ir("wasm-thunks");
    prepareIrModule(ir);
    for (const Signature* signature : missing) {
        ThunkBuilder builder(ir, *signature);
        builder.enter();
        builder.host();
        builder.tail();
        builder.drain();
    }
    engines->push_back(loadIr(ir, false));
    const brass::codegen::JitExecutionEngine& engine = *engines->back();
    for (const Signature* signature : missing) {
        const ThunkBuilder names(ir, *signature);
        const auto publish = [&](std::atomic<const void*>& slot, const char* name) {
            const void* code = engine.get_symbol_address(names.symbol(name));
            if (!code) throw std::runtime_error("code generation lost " + names.symbol(name));
            slot.store(code, std::memory_order_release);
        };
        publish(signature->enter, "enter");
        publish(signature->host, "host");
        publish(signature->tail, "tail");
        publish(signature->drain, "drain");
    }
}

}  // namespace bronze::wasm
