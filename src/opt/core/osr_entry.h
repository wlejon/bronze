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

/// A block at which the function entered gives the call back to its frame,
/// unfinished, and the values it hands over there.
struct OsrCut {
    BlockId block = kNoBlock;
    std::vector<ValueId> values;
    bool toUnseenLoop = false;  // a loop that has not run is on the way from there
    uint32_t raw = 0;   // so many of them, the first, a frame holds as a bare bool or i32
};
inline constexpr uint32_t kOsrCutRawLimit = 256;

/// Where a frame in the loops around `header` leaves them for code better left
/// to the frame. With a loop in it which `ran` says no: that loop, compiled now,
/// would be compiled knowing nothing of what it does, and the frame would finish
/// in it. With no loop in it, and more than a few instructions: it runs once,
/// and the frame would wait for it to be compiled. Code with a loop that has run
/// stays, unless one that has not is there too.
/// Goes by the way there, not by a throw. Empty for a function whose result
/// cannot be told from an exit's record.
std::vector<OsrCut> cutsAfterLoops(const il::Function& fn, BlockId header,
                                          const std::function<bool(const std::vector<BlockId>& loop)>& ran);

/// `fn` with each cut made: the block returns a scope's record, which no
/// value of the language is, of the cut's number times kOsrCutRawLimit plus its
/// `raw`, and its values, boxed. Its parent is null: a scope's is undefined or
/// a scope, and so is that of the record a loop of outlineLoops returns when it
/// is done. What the function returns is dynamic then.
il::Function withCuts(const il::Function& fn, const std::vector<OsrCut>& cuts);

/// `held` says how each value live into the header is to be carried, or
/// nothing when the frame does not have it: such a value is only good when it
/// is a constant, which the entry makes again. Empty when there is no such
/// function: a coroutine's body, a value a handler reads that an enclosing
/// loop defines, a value the frame does not have.
std::optional<OsrFunction> enterAtLoop(const il::Function& fn, BlockId header,
                                       const std::function<std::optional<OsrHeld>(ValueId, il::Type)>& held);

}  // namespace bronze::opt
