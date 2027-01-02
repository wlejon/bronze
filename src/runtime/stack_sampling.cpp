#include "runtime/stack_sampling.h"

#include <brass/debug/jit_unwind_registry.hpp>

#ifdef _WIN32
#include <windows.h>
#endif

namespace bronze::runtime::sampling {

#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))

namespace {

// Whether all that RtlVirtualUnwind will read to undo `entry`'s frame lies on
// the stack [lo, hi): its codes gone through as it will, each address looked at
// before it is read. The thread may have been stopped where the frame register
// holds the caller's value, any number at all, or in a part of a function
// whose frame is described by another part (chained), and the unwinder reads
// through it unasked. (A fault there cannot be caught and passed over: its
// dispatch may want a lock the stopped thread has.)
bool staysOnStack(const CONTEXT& ctx, uintptr_t imageBase, const RUNTIME_FUNCTION* entry, uint64_t lo, uint64_t hi) {
    uint64_t regs[16];   // (CONTEXT holds them in the order they are numbered.)
    for (int r = 0; r < 16; ++r) regs[r] = (&ctx.Rax)[r];
    uint64_t& rsp = regs[4];
    const auto readable = [&](uint64_t at, uint64_t bytes) { return at >= lo && at < hi && hi - at >= bytes; };
    const auto word = [](uint64_t at) { return *reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(at)); };
    bool whole = false;   // a chained part's prologue has run, all of it
    for (int part = 0; part < 8; ++part) {
        if (entry->UnwindData & 1) {   // (It names another entry, not its own data.)
            entry = reinterpret_cast<const RUNTIME_FUNCTION*>(imageBase + entry->UnwindData - 1);
            continue;
        }
        const auto* info = reinterpret_cast<const uint8_t*>(imageBase + entry->UnwindData);
        const uint32_t flags = info[0] >> 3, codes = info[2], reg = info[3] & 15, offset = (info[3] >> 4) * 16u;
        const uint64_t at = ctx.Rip - (imageBase + entry->BeginAddress);
        if (at >= info[1]) whole = true;
        const auto code = [&](uint32_t i) { return static_cast<uint32_t>(info[4 + i * 2] | info[5 + i * 2] << 8); };
        const auto slots = [](uint32_t op, uint32_t arg) {
            return op == 1 ? (arg == 0 ? 2u : 3u) : op == 4 || op == 8 ? 2u : op == 5 || op == 9 ? 3u : 1u;
        };
        // What the saves are counted from: the frame register once it is set.
        uint64_t frame = rsp;
        if (reg != 0) {
            bool set = whole;
            for (uint32_t i = 0; !set && i < codes;) {
                const uint32_t op = info[5 + i * 2] & 15, arg = info[5 + i * 2] >> 4;
                if (op == 3) set = at >= info[4 + i * 2];
                i += slots(op, arg);
            }
            if (set) frame = regs[reg] - offset;
        }
        for (uint32_t i = 0; i < codes;) {
            const uint32_t op = info[5 + i * 2] & 15, arg = info[5 + i * 2] >> 4, n = slots(op, arg);
            if (i + n > codes) return false;
            if (whole || at >= info[4 + i * 2]) {
                const uint32_t away = n == 3 ? code(i + 1) | code(i + 2) << 16 : n == 2 ? code(i + 1) : 0;
                switch (op) {
                case 0:   // a push
                    if (!readable(rsp, 8)) return false;
                    if (arg != 4) regs[arg] = word(rsp);
                    rsp += 8;
                    break;
                case 1: rsp += n == 3 ? away : away * 8u; break;
                case 2: rsp += arg * 8u + 8u; break;
                case 3: rsp = regs[reg] - offset; break;
                case 4:   // a register saved
                case 5: {
                    const uint64_t from = frame + (op == 4 ? away * 8u : away);
                    if (!readable(from, 8)) return false;
                    if (arg != 4) regs[arg] = word(from);
                    break;
                }
                case 8:
                case 9:
                    if (!readable(frame + (op == 8 ? away * 16u : away), 16)) return false;
                    break;
                case 6:   // (where an epilogue lies)
                case 7: break;
                default: return false;   // a machine frame: the kernel's
                }
            }
            i += n;
        }
        if (!(flags & UNW_FLAG_CHAININFO)) return readable(rsp, 8);   // the return address
        entry = reinterpret_cast<const RUNTIME_FUNCTION*>(info + 4 + ((codes + 1u) & ~1u) * 2u);
        whole = true;
    }
    return false;
}

}  // namespace

uint32_t walkStack(const void* context, uint64_t* pcs, uint64_t* sps, uint32_t maxFrames) {
    CONTEXT ctx = *static_cast<const CONTEXT*>(context);
    uint32_t n = 0;
    // The stack bounds: nothing below reads a frame from outside them.
    uint64_t stackLo = 0, stackHi = 0;
    {
        MEMORY_BASIC_INFORMATION mbi;
        if (::VirtualQuery(reinterpret_cast<void*>(static_cast<uintptr_t>(ctx.Rsp)), &mbi, sizeof(mbi)) ==
                sizeof(mbi) &&
            mbi.State == MEM_COMMIT) {
            stackLo = reinterpret_cast<uint64_t>(mbi.BaseAddress);
            stackHi = stackLo + mbi.RegionSize;
        }
    }
    while (n < maxFrames && ctx.Rip != 0) {
        if (sps) sps[n] = ctx.Rsp;
        pcs[n++] = ctx.Rip;
        // A return address names the call before it: look the function up
        // by the byte of the call, so a call that ends its function is still
        // inside it.
        const uint64_t lookup = n == 1 ? ctx.Rip : ctx.Rip - 1;
        const void* entry = nullptr;
        uintptr_t imageBase = 0;
        const auto found =
            brass::debug::find_unwind_entry_nonblocking(static_cast<uintptr_t>(lookup), &entry, &imageBase);
        if (found == brass::debug::UnwindPc::Unknown) break;
        if (found == brass::debug::UnwindPc::Leaf) {
            // A true leaf function: the return address is at RSP.
            if (ctx.Rsp < stackLo || ctx.Rsp + 8 > stackHi) break;
            ctx.Rip = *reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(ctx.Rsp));
            ctx.Rsp += 8;
            continue;
        }
        if (!staysOnStack(ctx, imageBase, static_cast<const RUNTIME_FUNCTION*>(entry), stackLo, stackHi)) break;
        void* handlerData = nullptr;
        DWORD64 establisher = 0;
        ::RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, ctx.Rip,
                           const_cast<PRUNTIME_FUNCTION>(static_cast<const RUNTIME_FUNCTION*>(entry)), &ctx, &handlerData,
                           &establisher, nullptr);
        if (ctx.Rsp < stackLo || ctx.Rsp > stackHi) break;
    }
    return n;
}

#elif defined(__APPLE__) && defined(__aarch64__)

uint32_t walkStack(const void* context, uint64_t* pcs, uint64_t* sps, uint32_t maxFrames) {
    auto& ctx = *const_cast<Arm64Context*>(static_cast<const Arm64Context*>(context));
    ctx.lrFrame = false;
    const uint64_t lo = ctx.stackLo, hi = ctx.stackHi;
    // A frame record [fp] = caller's fp, [fp + 8] = return address, inside
    // the stack and 16-byte aligned.
    auto validRecord = [&](uint64_t fp) { return fp >= lo && fp < hi && hi - fp >= 16 && (fp & 15) == 0; };
    if (maxFrames == 0 || ctx.pc == 0 || hi == 0) return 0;
    uint32_t n = 0;
    if (sps) sps[n] = ctx.sp;
    pcs[n++] = ctx.pc;
    uint64_t fp = ctx.fp;
    if (!validRecord(fp)) return n;
    const uint64_t savedLr = reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(fp))[1];
    if (ctx.lr != 0 && ctx.lr != savedLr && n < maxFrames) {
        if (sps) sps[n] = ctx.sp;
        pcs[n++] = ctx.lr;
        ctx.lrFrame = true;
    }
    while (n < maxFrames && validRecord(fp)) {
        const auto* rec = reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(fp));
        const uint64_t ret = rec[1];
        const uint64_t next = rec[0];
        if (ret == 0) break;
        if (sps) sps[n] = fp + 16;
        pcs[n++] = ret;
        if (next <= fp) break;  // the chain only climbs toward the stack's base
        fp = next;
    }
    return n;
}

#elif defined(__linux__) && defined(__x86_64__)

// stack_walk_linux.cpp

#else

uint32_t walkStack(const void*, uint64_t*, uint64_t*, uint32_t) { return 0; }

#endif

}  // namespace bronze::runtime::sampling
