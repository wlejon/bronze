#pragma once

#include <cstdint>
#include "runtime/gc.h"
#include "runtime/value.h"

namespace bronze::runtime {

// The async generator object's internal slots: Frame is its body's brass
// coroutine frame (runtime/coro.h).
namespace AsyncGeneratorSlot {
enum : uint32_t {
    Brand = 0,  // `true`, as a generator's
    State = 1,
    Frame = 2,
    Function = 3,  // as a generator's
    Queue = 4,
    kCount = 5,
};
}

enum class AsyncGeneratorState : uint32_t {
    SuspendedStart = 0,
    SuspendedYield = 1,
    Executing = 2,
    DrainingQueue = 3,
    Completed = 4,
};

void rtInstallAsyncGeneratorPrototype(Rooted<Value>& proto);

}  // namespace bronze::runtime
