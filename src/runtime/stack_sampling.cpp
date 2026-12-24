#include "runtime/stack_sampling.h"

#include <brass/debug/jit_unwind_registry.hpp>

#ifdef _WIN32
#include <windows.h>
#endif

namespace bronze::runtime::sampling {

#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))

uint32_t walkStack(const void* context, uint64_t* pcs, uint64_t* sps, uint32_t maxFrames) {
    CONTEXT ctx = *static_cast<const CONTEXT*>(context);
    uint32_t n = 0;
    // The stack bounds, so the leaf-frame return-address read below can never
    // touch memory outside the target's stack.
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
        void* handlerData = nullptr;
        DWORD64 establisher = 0;
        ::RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, ctx.Rip,
                           const_cast<PRUNTIME_FUNCTION>(static_cast<const RUNTIME_FUNCTION*>(entry)), &ctx, &handlerData,
                           &establisher, nullptr);
        if (ctx.Rsp != 0 && stackLo != 0 && (ctx.Rsp < stackLo || ctx.Rsp > stackHi)) break;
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

uint32_t walkStack(const void* context, uint64_t* pcs, uint64_t* sps, uint32_t maxFrames) {
    const auto& ctx = *static_cast<const LinuxX64Context*>(context);
    const uint64_t lo = ctx.stackLo, hi = ctx.stackHi;
    // (hi - fp, not fp + 16: a garbage %rbp near the top of the address space,
    // from code built without frame pointers, wrapped past `hi`.)
    auto validRecord = [&](uint64_t fp) { return fp >= lo && fp < hi && hi - fp >= 16 && (fp & 7) == 0; };
    if (maxFrames == 0 || ctx.pc == 0 || hi == 0) return 0;
    uint32_t n = 0;
    if (sps) sps[n] = ctx.sp;
    pcs[n++] = ctx.pc;
    uint64_t fp = ctx.fp;
    while (n < maxFrames && validRecord(fp)) {
        const auto* rec = reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(fp));
        const uint64_t next = rec[0];
        const uint64_t ret = rec[1];
        if (ret == 0) break;
        if (sps) sps[n] = fp + 16;
        pcs[n++] = ret;
        if (next <= fp) break;
        fp = next;
    }
    return n;
}

#else

uint32_t walkStack(const void*, uint64_t*, uint64_t*, uint32_t) { return 0; }

#endif

}  // namespace bronze::runtime::sampling
