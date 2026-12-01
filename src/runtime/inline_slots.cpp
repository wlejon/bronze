// The inline capacity an object is allocated with (shape.h `inline_slots`),
// as the compiler predicted it: packed into FunctionHeader::statics_materialized
// (bits 1..6), a class prototype gets kOverflowSlot inline slots, and everything
// else gets the default four.

#include <cstdint>

#include "runtime/fn.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"

namespace bronze::runtime {

void rtNoteInstanceInlineSlots(const void*, uint32_t) {}

uint32_t rtInstanceInlineSlots(const FunctionHeader* fn) {
    if (fn == nullptr || fn->native_base != 0) return Shape::kDefaultInlineSlots;
    return Shape::clampInlineSlots(fn->predictedInlineSlots());
}

uint32_t rtPrototypeInlineSlots(const FunctionHeader* fn) {
    if (fn == nullptr || (fn->function_flags & BRONZE_ABI_FN_FLAG_CLASS_CTOR) == 0) {
        return Shape::kDefaultInlineSlots;
    }
    return Shape::kOverflowSlot;
}

}  // namespace bronze::runtime
