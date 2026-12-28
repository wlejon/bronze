#pragma once

#include "abi/bronze_abi.h"
#include <cstddef>

// The per-thread ABI block, reachable WITHOUT a call.
//
// `bronze_tls_block_addr` is the ABI: generated code reads the block from a
// pinned register, or calls it where none is pinned (il_call_entry.cpp's
// tls), so from that side it is usually a register read. The runtime's own side is the
// opposite shape — one-line readers (the interrupt word, the stack limit, the
// allocation cursor) each fetch the block, read one word and return, and every
// one of those fetches was a call through the DLL's own export thunk. The chunk-4 sampler measured
// `bronze_tls_block_addr` at 0.94 % of the `many_meshes` frame, which is what
// a call that should have been three instructions costs at that rate.
//
// So the block is a namespace-scope `thread_local` and this is the inline way
// in. `bronze_tls_block_addr` still exists, still returns this address, and is
// still the only thing generated code and hosts may use: what changed is that
// code compiled INTO the runtime image no longer goes through it.
//
// The initializer is a constant aggregate and the declaration says so
// (constinit), so no reader, in this file or any other, tests for a dynamic
// initializer before it takes the address.

namespace bronze::runtime {

// The block with the constants below it (bronze_abi_tls.h, bronze_tls_area).
extern constinit thread_local bronze_tls_area g_tls_area;

inline bronze_tls_block* rtTls() noexcept {
    return &g_tls_area.block;
}

// ---- the stack limit and interrupts ------------------------------------------
//
// `stack_limit` is two things to generated code: the limit every prologue
// compares its stack pointer with, and the word every loop backedge compares
// it with too (brass's interrupt poll, Module::interrupt_poll). The runtime
// keeps the REAL limit of the running stack beside it, per stack
// (runtime/stack_locals.h: a compartment's fiber has its own), and arming an
// interrupt stores UINT64_MAX over the block's copy, which no stack pointer
// is above: the next prologue or backedge on that thread calls into the
// runtime (bronze_stack_overflow / bronze_interrupt_poll), which puts the
// real limit back and services the interrupt (rtServiceInterrupt).

inline constexpr uint64_t kInterruptArmed = UINT64_MAX;

// The running stack's real limit; 0 is none (no check).
uintptr_t rtStackLimit() noexcept;
// Throws the RangeError generated prologues throw when the running stack is
// past its limit. For C++ whose recursion follows a program's data (nested
// arrays, a proxy of a proxy) without a generated frame at every level.
// `reserve` is how much further than the limit the caller needs.
void rtCheckNativeStack(size_t reserve = 0);
// Sets the running stack's real limit (and the block's copy).
void rtSetStackLimit(uintptr_t limit) noexcept;
// The limit for a stack spanning [low, high): its low end plus the reserve
// the RangeError is built in (a quarter of a small stack).
uintptr_t rtStackLimitFor(uintptr_t low, uintptr_t high) noexcept;
// Arms an interrupt on the thread whose block `tls` is. Any thread; a store.
void rtArmInterrupt(bronze_tls_block* tls) noexcept;
// Puts the real limit back over an armed one, on the calling thread.
void rtDisarmInterrupt() noexcept;
// What an armed interrupt runs, on the interrupted thread, once the limit is
// back: the compartment scheduler's check (compartment.cpp), which may
// suspend the running fiber or throw a TerminationException.
void rtServiceInterrupt();

}  // namespace bronze::runtime
