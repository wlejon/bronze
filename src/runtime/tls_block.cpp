// The per-thread ABI data block (bronze_abi.h, `bronze_tls_block`): the one
// definition of the block and the accessor generated code calls once per
// function prologue. The initializers are all compile-time constants, so the
// thread_local is constant-initialized and the accessor is a bare
// TLS-address computation with no init guard on any path.
//
// Per-thread first-touch setup — the allocation window, the computed-read
// cache's table, the exception cell's permanent-root registration — happens where each concern already
// lives (Heap's constructor, exception.cpp), not here: the defaults below
// are correct for a thread that has run nothing yet, and every write that
// changes them goes through the runtime, which initializes lazily.

#include "runtime/tls_block.h"
#include "runtime/heap.h"
#include "runtime/profile.h"
#include "runtime/rt_state.h"
#include "runtime/stack_locals.h"

#include <brass/gc/fiber.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <pthread.h>
#if defined(__APPLE__)
#include <sys/resource.h>
#endif
#endif

#include "abi/bronze_abi.h"

static_assert(offsetof(bronze_tls_block, proto_epoch) == BRONZE_TLS_PROTO_EPOCH_OFF);
static_assert(offsetof(bronze_tls_block, alloc_cursor) == BRONZE_TLS_ALLOC_CURSOR_OFF);
static_assert(offsetof(bronze_tls_block, alloc_limit) == BRONZE_TLS_ALLOC_LIMIT_OFF);
static_assert(offsetof(bronze_tls_block, plain_shape) == BRONZE_TLS_PLAIN_SHAPE_OFF);
static_assert(offsetof(bronze_tls_block, array_method_tbl) == BRONZE_TLS_ARRAY_METHOD_TBL_OFF);
static_assert(offsetof(bronze_tls_block, elem_cache_tbl) == BRONZE_TLS_ELEM_CACHE_TBL_OFF);
static_assert(offsetof(bronze_tls_block, elem_set_cache_tbl) ==
              BRONZE_TLS_ELEM_SET_CACHE_TBL_OFF);
static_assert(offsetof(bronze_tls_block, ta_length_tbl) == BRONZE_TLS_TA_LENGTH_TBL_OFF);
static_assert(offsetof(bronze_tls_block, stack_limit) == BRONZE_TLS_STACK_LIMIT_OFF);
static_assert(offsetof(bronze_tls_block, module_deltas) == BRONZE_TLS_MODULE_DELTAS_OFF);
static_assert(offsetof(bronze_tls_block, gc_cell_header) == BRONZE_TLS_GC_CELL_HEADER_OFF);
static_assert(offsetof(bronze_tls_block, realm_slot) == BRONZE_TLS_REALM_SLOT_OFF);
static_assert(offsetof(bronze_tls_block, array_hole_epoch) == BRONZE_TLS_ARRAY_HOLE_EPOCH_OFF);
static_assert(offsetof(bronze_tls_block, key_header_tbl) == BRONZE_TLS_KEY_HEADER_TBL_OFF);
static_assert(offsetof(bronze_tls_block, key_header_count) == BRONZE_TLS_KEY_HEADER_COUNT_OFF);
static_assert(offsetof(bronze_tls_block, array_index_hazard) == BRONZE_TLS_ARRAY_INDEX_HAZARD_OFF);
static_assert(offsetof(bronze_tls_block, array_elems_tag_mask) == BRONZE_TLS_ARRAY_ELEMS_TAG_MASK_OFF);
static_assert(offsetof(bronze_tls_block, young_base) == BRONZE_TLS_YOUNG_BASE_OFF);
static_assert(offsetof(bronze_tls_block, young_span) == BRONZE_TLS_YOUNG_SPAN_OFF);
static_assert(offsetof(bronze_tls_block, mega_prop) == BRONZE_TLS_MEGA_PROP_OFF);
static_assert(offsetof(bronze_tls_block, plain_shapes) == BRONZE_TLS_PLAIN_SHAPES_OFF);
static_assert(sizeof(bronze_tls_block::plain_shapes) == 8 * (BRONZE_ABI_OBJ_OVERFLOW_SLOT + 1));
static_assert(offsetof(bronze_tls_block, array_shape) == BRONZE_TLS_ARRAY_SHAPE_OFF);
static_assert(offsetof(bronze_tls_block, gc_memento_header) == BRONZE_TLS_GC_MEMENTO_HEADER_OFF);
static_assert(offsetof(bronze_tls_block, collection_shapes) == BRONZE_TLS_COLLECTION_SHAPES_OFF);
static_assert(offsetof(bronze_tls_block, for_in_epoch) == BRONZE_TLS_FOR_IN_EPOCH_OFF);
static_assert(offsetof(bronze_tls_block, for_in_guard) == BRONZE_TLS_FOR_IN_GUARD_OFF);
static_assert(offsetof(bronze_tls_block, global_read_epoch) == BRONZE_TLS_GLOBAL_READ_EPOCH_OFF);
static_assert(offsetof(bronze_tls_block, global_read_cells) == BRONZE_TLS_GLOBAL_READ_CELLS_OFF);
static_assert(offsetof(bronze_tls_block, global_read_cell_count) == BRONZE_TLS_GLOBAL_READ_CELL_COUNT_OFF);
static_assert(offsetof(bronze_tls_block, array_proto_bits) == BRONZE_TLS_ARRAY_PROTO_BITS_OFF);
static_assert(offsetof(bronze_tls_block, bare_array_elems_tag_mask) ==
              BRONZE_TLS_BARE_ARRAY_ELEMS_TAG_MASK_OFF);
static_assert(offsetof(bronze_tls_block, mega_instanceof) == BRONZE_TLS_MEGA_INSTANCEOF_OFF);
static_assert(offsetof(bronze_tls_block, latin1_char_table) == BRONZE_TLS_LATIN1_CHAR_TABLE_OFF);
static_assert(offsetof(bronze_tls_block, string_ic_shape) == BRONZE_TLS_STRING_IC_SHAPE_OFF);
static_assert(offsetof(bronze_tls_block, typeof_strings) == BRONZE_TLS_TYPEOF_STRINGS_OFF);
static_assert(offsetof(bronze_tls_block, function_shape) == BRONZE_TLS_FUNCTION_SHAPE_OFF);
static_assert(offsetof(bronze_tls_block, symbol_iterator_bits) == BRONZE_TLS_SYMBOL_ITERATOR_BITS_OFF);
static_assert(offsetof(bronze_tls_block, array_values_fn_bits) == BRONZE_TLS_ARRAY_VALUES_FN_BITS_OFF);
static_assert(offsetof(bronze_tls_block, relocation_epoch_ptr) == BRONZE_TLS_RELOCATION_EPOCH_PTR_OFF);
static_assert(offsetof(bronze_tls_block, collection_brands) == BRONZE_TLS_COLLECTION_BRANDS_OFF);
static_assert(offsetof(bronze_tls_block, barrier_val_base) == BRONZE_TLS_BARRIER_VAL_BASE_OFF);
static_assert(offsetof(bronze_tls_block, barrier_val_span) == BRONZE_TLS_BARRIER_VAL_SPAN_OFF);
static_assert(BRONZE_TLS_BARRIER_VAL_SPAN_OFF == BRONZE_TLS_BARRIER_VAL_BASE_OFF + 8);
static_assert(offsetof(brass::gc::Heap::BarrierRange, base) == 0);
static_assert(offsetof(brass::gc::Heap::BarrierRange, span) == 8);
static_assert(sizeof(brass::gc::Heap::BarrierRange) == 2 * sizeof(uint64_t));
// The inline-allocation window is the collector's young bump region in place
// (heap.cpp, bind_thread): brass's {top, end} pair.
static_assert(offsetof(bronze_tls_block, alloc_limit) ==
              offsetof(bronze_tls_block, alloc_cursor) + offsetof(brass::gc::Heap::AllocationBuffer, end));
static_assert(offsetof(brass::gc::Heap::AllocationBuffer, top) == 0);
static_assert(sizeof(brass::gc::Heap::AllocationBuffer) == 2 * sizeof(uint64_t));

namespace bronze::runtime {

// proto_epoch starts at BRONZE_ABI_PROTO_EPOCH_FIRST, nonzero so that a
// zeroed IC entry (epoch word 0) can never match a live epoch, and even so
// that the block reads as no object's header (bronze_abi.h).
//
// At namespace scope rather than inside the accessor, so that tls_block.h can
// name it and the runtime's own reads of it become a few instructions instead
// of a call. The initializer is still all compile-time constants, so
// this is still constant-initialized with no guard.
// ta_length_tbl before this thread builds its typed-array intrinsics: epoch
// word 0, which no live epoch equals, so the inline `length` read always
// misses into the helper. Read-only; nothing writes through the pointer.
static constexpr uint64_t kNoTypedArrayLengthTable[BRONZE_ABI_TA_LENGTH_TBL_WORDS] = {};

// The constants sit right below the block, each at the offset compiled code
// reads it at (BRONZE_TLS_CONSTANT_OFF), all within a one-byte displacement.
static_assert(offsetof(bronze_tls_area, block) == 8 * BRONZE_TLS_CONSTANT_COUNT, "constants abut the block");
static_assert(BRONZE_TLS_CONSTANT_OFF(0) >= -128, "constants within a one-byte displacement");

constinit thread_local bronze_tls_area g_tls_area = {
#define BRONZE_TLS_CONSTANT_WORD(v) static_cast<uint64_t>(v),
    /*constants=*/{BRONZE_TLS_CONSTANTS(BRONZE_TLS_CONSTANT_WORD)},
#undef BRONZE_TLS_CONSTANT_WORD
    /*block=*/{
        /*proto_epoch=*/BRONZE_ABI_PROTO_EPOCH_FIRST,
        /*alloc_cursor=*/0,
        /*alloc_limit=*/0,
        /*plain_shape=*/0,
        /*array_method_tbl=*/nullptr,
        /*elem_cache_tbl=*/nullptr,
        /*elem_set_cache_tbl=*/nullptr,
        /*stack_limit=*/0,
        /*module_deltas=*/nullptr,
        /*gc_cell_header=*/0,
        /*realm_slot=*/0,
        /*ta_length_tbl=*/const_cast<uint64_t*>(kNoTypedArrayLengthTable),
        /*array_hole_epoch=*/0,
        /*key_header_tbl=*/nullptr,
        /*key_header_count=*/0,
        /*array_index_hazard=*/0,
        /*array_elems_tag_mask=*/0xFFFF000000000000ULL,
        /*young_base=*/0,
        /*young_span=*/0,
        /*mega_prop=*/{},
        /*plain_shapes=*/{},
        /*array_shape=*/0,
        /*gc_memento_header=*/0,
        /*collection_shapes=*/{},
        /*for_in_epoch=*/0x3FF0000000000000ULL,  // 1.0
        /*for_in_guard=*/0,
        /*global_read_epoch=*/1,
        /*global_read_cells=*/0,
        /*global_read_cell_count=*/0,
        /*array_proto_bits=*/0,
        /*bare_array_elems_tag_mask=*/0xFFFF000000000000ULL,
        /*mega_instanceof=*/{},
        /*latin1_char_table=*/nullptr,
        /*string_ic_shape=*/0,
        /*typeof_strings=*/nullptr,
        /*function_shape=*/0,
        /*symbol_iterator_bits=*/0,
        /*array_values_fn_bits=*/0,
        /*relocation_epoch_ptr=*/nullptr,
        /*collection_brands=*/{},
        /*barrier_val_base=*/0,
        /*barrier_val_span=*/0,
    },
};

namespace {

// The thread's stack, [low, high), from the OS; both zero when it cannot be
// asked, which leaves the limit disarmed rather than wrong.
void threadStackBounds(uintptr_t& low, uintptr_t& high) {
    low = 0;
    high = 0;
#if defined(_WIN32)
    ULONG_PTR lo = 0, hi = 0;
    GetCurrentThreadStackLimits(&lo, &hi);
    low = static_cast<uintptr_t>(lo);
    high = static_cast<uintptr_t>(hi);
#elif defined(__APPLE__)
    char marker = 0;
    const uintptr_t cur_sp = reinterpret_cast<uintptr_t>(&marker);
    uintptr_t addr = reinterpret_cast<uintptr_t>(pthread_get_stackaddr_np(pthread_self()));
    size_t size = pthread_get_stacksize_np(pthread_self());
    if (pthread_main_np()) {
        struct rlimit rl;
        if (getrlimit(RLIMIT_STACK, &rl) == 0) {
            if (rl.rlim_cur >= RLIM_INFINITY || rl.rlim_cur == 0) {
                size = 8 * 1024 * 1024;
            } else {
                size = static_cast<size_t>(rl.rlim_cur);
            }
        } else {
            size = 8 * 1024 * 1024;
        }
    }
    if (addr > cur_sp) {
        high = addr;
        low = (high > size) ? (high - size) : 0;
    } else {
        low = addr;
        high = low + size;
    }
#else
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) == 0) {
        void* addr = nullptr;
        size_t size = 0;
        if (pthread_attr_getstack(&attr, &addr, &size) == 0) {
            low = reinterpret_cast<uintptr_t>(addr);
            high = low + size;
        }
        pthread_attr_destroy(&attr);
    }
#endif
    // Code runs on at most kMaxStackBytes of it: the stack every platform's
    // main thread gets by default (bronze links its Windows executables with
    // /STACK:8388608). A larger RLIMIT_STACK (CI's macOS runners have 64 MB)
    // otherwise sets how deep a recursion goes before its RangeError, and a
    // young collection scans every frame of the stack, so a recursion that
    // allocates each frame ran 8x deeper and collected over an 8x longer stack
    // each time: oracle case direct_call_throws's harvest build went from
    // 1.5 s to past two minutes.
    constexpr uintptr_t kMaxStackBytes = 8 * 1024 * 1024;
    if (high > low && high - low > kMaxStackBytes) low = high - kMaxStackBytes;
}

// What the check leaves below the limit: room for the runtime to build the
// RangeError — its message, its stack trace, the property store — and for
// whatever the host does with it, all on the same stack. A quarter of a
// small stack, so a 256 KB worker still gets three quarters of it.
constexpr uintptr_t kStackReserveBytes = 128 * 1024;

}  // namespace

}  // namespace bronze::runtime

extern "C" bronze_tls_block* bronze_tls_block_addr(void) {
    return &bronze::runtime::g_tls_area.block;
}

namespace bronze::runtime {

namespace {

// The running stack's real limit (tls_block.h). Per stack: a fiber starts
// with none, and whoever runs code on it sets one from its bounds
// (compartment.cpp); the block's copy follows it.
thread_local uintptr_t g_stackLimit = 0;

std::atomic_ref<uint64_t> blockLimit(bronze_tls_block* tls) noexcept {
    return std::atomic_ref<uint64_t>(tls->stack_limit);
}

// Registered by hand rather than with registerStackLocalWord: the restore
// also puts the entered stack's limit in the block, which an interrupt armed
// for the stack being left must not follow onto it.
[[maybe_unused]] const int g_stackLimitLocal = [] {
    brass::gc::StackLocal local;
    local.save = [](void** slot) { *slot = reinterpret_cast<void*>(g_stackLimit); };
    local.restore = [](void** slot, bool fresh) {
        g_stackLimit = fresh ? 0 : reinterpret_cast<uintptr_t>(*slot);
        blockLimit(&g_tls_area.block).store(g_stackLimit, std::memory_order_relaxed);
    };
    return brass::gc::register_stack_local(local);
}();

}  // namespace

uintptr_t rtStackLimit() noexcept { return g_stackLimit; }

void rtSetStackLimit(uintptr_t limit) noexcept {
    g_stackLimit = limit;
    blockLimit(&g_tls_area.block).store(limit, std::memory_order_relaxed);
}

uintptr_t rtStackLimitFor(uintptr_t low, uintptr_t high) noexcept {
    if (high <= low) return 0;
    const uintptr_t size = high - low;
    const uintptr_t reserve = size >= 4 * kStackReserveBytes ? kStackReserveBytes : size / 4;
    return low + reserve;
}

void rtArmInterrupt(bronze_tls_block* tls) noexcept {
    blockLimit(tls).store(kInterruptArmed, std::memory_order_relaxed);
}

void rtDisarmInterrupt() noexcept {
    blockLimit(&g_tls_area.block).store(g_stackLimit, std::memory_order_relaxed);
}

BRONZE_NOINLINE void bronze_tls_enter_slow(uintptr_t cur_sp) {
    uintptr_t limit = g_stackLimit;
    if (limit == 0) {
        // The thread's first entry into generated code. That code calls brass
        // directly (brass_coro_create allocates a generator's frame on
        // Heap::current()), so the thread's heap is bound before it runs, not
        // on the runtime's first allocation.
        rtHeap();
        uintptr_t low = 0, high = 0;
        threadStackBounds(low, high);
        limit = rtStackLimitFor(low, high);
    }
    if (limit != 0 && cur_sp <= limit + 32 * 1024) {
        // Near or past the limit. When the limit is the one this thread's
        // own stack gives and the entry is on that stack, a recursion that
        // passes through the runtime (a call the runtime makes for compiled
        // code, every call of an interpreted one) has reached it, and the
        // callee's prologue raising the RangeError is the answer: moving the
        // limit down at each such entry let the recursion run off the stack.
        // Any other limit near this entry does not describe the stack it is
        // on (bounds misread, or a stack the limit was not computed for), and
        // the entry gets the reserve below where it stands.
        uintptr_t low = 0, high = 0;
        if (auto* f = brass::gc::Fiber::current()) {
            f->stack_bounds(low, high);
        } else {
            threadStackBounds(low, high);
        }
        const bool own = low < cur_sp && cur_sp <= high && limit == rtStackLimitFor(low, high);
        if (!own) {
            limit = cur_sp > kStackReserveBytes ? cur_sp - kStackReserveBytes : 0;
        }
    }
    // Through the setter: an interrupt armed on this thread stays armed only
    // if nothing changed (the store below would drop it otherwise, and the
    // scheduler's next tick arms it again).
    if (limit != g_stackLimit) rtSetStackLimit(limit);
}

}  // namespace bronze::runtime

extern "C" void* bronze_tls_enter(void) {
    const uintptr_t limit = bronze::runtime::rtStackLimit();
#if defined(__GNUC__) || defined(__clang__)
    const uintptr_t cur_sp = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
#else
    char marker = 0;
    const uintptr_t cur_sp = reinterpret_cast<uintptr_t>(&marker);
#endif
    if (BRONZE_UNLIKELY(limit == 0 || cur_sp <= limit + 32 * 1024)) {
        bronze::runtime::bronze_tls_enter_slow(cur_sp);
    }
    return &bronze::runtime::g_tls_area.block;
}

// A loop backedge's interrupt poll (brass Module::interrupt_poll) found the
// stack pointer below `stack_limit`, which in a loop means the limit is the
// armed one: put the real limit back and service the interrupt.
extern "C" void bronze_interrupt_poll(void) {
    bronze::runtime::rtDisarmInterrupt();
    bronze::runtime::rtServiceInterrupt();
}

