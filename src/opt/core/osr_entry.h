#pragma once

// A function entered at one of its loops. A frame running `fn` interpreted,
// at a backedge to `header`, is finished by a function of its own, made from
// the IL the frame's function was made from: its parameters are the values
// live into the header, its entry goes straight to the header, and the rest
// is every block that can still run. It goes through the optimizer like any
// function, with what the frame's run taught the IC sites, so a loop entered
// halfway runs the code it would have run entered at its top.

#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

#include "il/il.h"
#include "opt/core/cfg.h"

namespace bronze::opt {

/// What a frame's value is held as in the parameter that carries it.
enum class OsrHeld : uint8_t {
    AsIs,   // the value, of its IL type
    I32,    // a dynamic value that is a Number holding an int32, as an i32
    F64,    // a dynamic value that is a Number, as an f64
};

struct OsrParam {
    ValueId value = kNoValue;   // of the function entered
    OsrHeld held = OsrHeld::AsIs;
};

struct OsrFunction {
    il::Function function;
    std::vector<OsrParam> params;   // its parameters, in order
};

/// `held` says how each value live into the header is to be carried, or
/// nothing when the frame does not have it: such a value is only good when it
/// is a constant, which the entry makes again. Empty when there is no such
/// function: a coroutine's body, a value a handler reads that an enclosing
/// loop defines, a value the frame does not have.
std::optional<OsrFunction> enterAtLoop(const il::Function& fn, BlockId header,
                                       const std::function<std::optional<OsrHeld>(ValueId, il::Type)>& held);

}  // namespace bronze::opt
