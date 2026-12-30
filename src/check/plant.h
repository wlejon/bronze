#pragma once

// One thing changed in a program that was lowered, as a fault in the lowering
// would have it: what a check of the lowering is to notice. The module that
// comes of it still passes the IL verifier.

#include "il/il.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace bronze::check {

// Which change: of a function of the module, and one of the many there are of it.
struct PlantedAt {
    uint32_t function = 0;
    uint64_t seed = 0;

    std::string text() const;                                   // <function>:<seed>
    static std::optional<PlantedAt> read(std::string_view text);
};

struct Planted {
    std::string kind;  // empty: no change was found that the verifier passes
    std::string what;
};

// The same change each time for the same module.
Planted plant(il::Module& module, const PlantedAt& at);

}  // namespace bronze::check
