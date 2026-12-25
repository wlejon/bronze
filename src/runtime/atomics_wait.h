#pragma once

// Process-wide wait/notify table and thread-local async-waiter registry for
// Atomics.wait / Atomics.notify / Atomics.waitAsync (ECMA-262 25.4).

#include <atomic>
#include <cstdint>
#include <functional>

#include "runtime/value.h"

namespace bronze::runtime {

// ECMA-262 25.4.3.13 Atomics.wait(typedArray, index, value, timeout)
Value rtAtomicsWait(Value viewVal, Value indexVal, Value expectedVal, Value timeoutVal);

// ECMA-262 25.4.3.8 Atomics.notify(typedArray, index, count)
Value rtAtomicsNotify(Value viewVal, Value indexVal, Value countVal);

// ECMA-262 25.4.3.15 Atomics.waitAsync(typedArray, index, value, timeout)
Value rtAtomicsWaitAsync(Value viewVal, Value indexVal, Value expectedVal, Value timeoutVal);

// The same table by address, for WebAssembly's memory.atomic.wait and notify.
// The wait blocks while the aligned 4 or 8 bytes at `addr` are `expected`
// (sign-extended), for `timeoutNs` or, if that is negative, until notified, and
// services interrupts, so it may throw. 0 notified, 1 not equal, 2 timed out.
// The caller keeps the memory alive.
uint32_t rtAtomicsWaitAddress(const void* addr, uint32_t width, int64_t expected, int64_t timeoutNs);
// How many waiters it woke, `count` at most.
uint32_t rtAtomicsNotifyAddress(const void* addr, uint32_t count);

// Settles any async waiters on the current thread that have been notified or
// whose finite deadline has elapsed, enqueuing their promise reactions.
void rtDrainAsyncAtomicsWaiters();

// Lock-free check whether any async waiter on the current thread is already
// ready to settle (notified or past deadline) or already in the settling list.
bool rtHasReadyAsyncAtomicsWaiters() noexcept;

// Detaches/drops any still-pending async waiters owned by the exiting thread.
void rtClearThreadAsyncAtomicsWaiters() noexcept;

// Wakes all synchronous Atomics.wait waiters so threads checking
// rtTerminationRequested() can exit immediately instead of waiting on a slice.
void rtWakeAllSyncAtomicsWaiters() noexcept;

// Per-thread callback invoked from Atomics.notify when an async waiter registered
// on that thread is notified, so an idle Worker or event loop can wake at once.
using AtomicsWaitWakeFn = void (*)(void* arg);
void rtSetAtomicsWaitWakeCallback(AtomicsWaitWakeFn fn, void* arg) noexcept;
// A call to that callback any thread may make for the calling thread, and one
// that does nothing once the callback is replaced or the thread is gone. Empty
// with no callback set.
std::function<void()> rtAsyncWaker();

// Remaining ms until the earliest finite Atomics.waitAsync deadline on the calling
// thread, 0.0 if any async waiter is already ready/settling, or +infinity when none.
double rtNextAsyncAtomicsTimeoutMs() noexcept;

// Helpers for aligned/unaligned atomic accesses in builtin_shared_memory.cpp.
uint64_t rtAtomicLoadBytes(const uint8_t* ptr, uint32_t width) noexcept;
void rtAtomicStoreBytes(uint8_t* ptr, uint32_t width, uint64_t value) noexcept;
uint64_t rtAtomicRmwBytes(uint8_t* ptr, uint32_t width, int op, uint64_t operand) noexcept;
uint64_t rtAtomicCompareExchangeBytes(uint8_t* ptr, uint32_t width, uint64_t expected,
                                      uint64_t replacement) noexcept;

}  // namespace bronze::runtime
