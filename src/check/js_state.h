#pragma once

// Where two walks of one function are, the standard's steps (js_steps.h) and the
// compiled function's instructions, and what each holds there.

#include "check/js_steps.h"
#include "check/js_terms.h"
#include "il/il.h"

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <vector>

namespace bronze::check::js_compare {

using js_terms::kNoTerm;
using js_terms::Term;

// What a function takes for granted of a binding of a scope around it, for
// whoever makes the function to answer for.
struct Use {
    bool written = false;      // it may write it
    bool initialized = false;  // it reads it unasked, so it must have a value whenever the function runs
    bool fixed = false;        // it reads it once a run, so nothing may write it while it runs
    bool constant = false;     // a write of it throws
    bool assigned = false;     // it writes it and expects no throw
    bool nullishIsNone = false;  // it takes undefined there for no value
    std::optional<double> number;  // it takes it for a `const` that is this number
    std::optional<uint32_t> function;  // it calls it as this function of the module
    // And gives it the record so many links up from the one it closes over
    // itself. Where that record is made it is a cell (SharedCell::kMadeOver).
    std::set<uint32_t> over;
    void add(const Use& o) {
        written |= o.written;
        initialized |= o.initialized;
        fixed |= o.fixed;
        constant |= o.constant;
        assigned |= o.assigned;
        nullishIsNone |= o.nullishIsNone;
        if (o.number) number = o.number;
        if (o.function) function = o.function;
        over.insert(o.over.begin(), o.over.end());
    }
    bool operator==(const Use&) const = default;
};

// Where compiled code keeps a binding from outside: a slot of a record so many
// links up from the one the function closes over, or from the module's; or
// what the module has for it without one.
struct Place {
    enum Of : uint8_t { Closure, Module, Function, Global, Fixed } of = Closure;
    uint32_t up = 0;
    uint32_t slot = 0;
    auto operator<=>(const Place&) const = default;
};

// A binding a function may reach that is out in the world: any code run may run it.
struct SharedCell {
    Term source;  // the standard's record, and the name in it
    std::string name;
    Term compiled;  // the compiled record, and the slot; kNoTerm: it is not read there, only taken for granted
    uint32_t slot;
    // In place of a slot: the function in the binding closes over `compiled`.
    static constexpr uint32_t kMadeOver = UINT32_MAX;
    auto operator<=>(const SharedCell&) const = default;
};
using SharedCells = std::map<SharedCell, Use>;

// A record's parent, and what is in it; kNoTerm: not initialized.
struct SourceRecord {
    Term parent = kNoTerm;
    std::map<std::string, Term> values;
    std::set<std::string> constants;
};
struct CompiledRecord {
    Term parent = kNoTerm;
    std::vector<Term> slots;
};

// What compiled code made before the source does. Until something is given it,
// nothing can tell when it was made.
struct Early {
    std::string name;
    std::vector<Term> args;
    uint32_t function = UINT32_MAX;
    Term scope = kNoTerm;
    Term made = kNoTerm;
};

struct State {
    // The standard's steps.
    js_steps::At at = 0;
    std::map<js_steps::Reg, Term> registers;
    // The compiled function. An instruction that is two operations has a
    // `phase`, and what the first gave.
    il::BlockId block = 0;
    size_t instruction = 0;
    uint32_t phase = 0;
    Term held = kNoTerm;
    Term thrown = kNoTerm;
    std::map<il::ValueId, Term> values;
    // Whether it was given the number of its arguments (Comparison::isCounted), and
    // whether a list it made of them is somebody's now.
    enum Counted : uint8_t { NotCounted, IsCounted, IsGivenAway } counted = NotCounted;
    // How the function was resumed, a number, until each side has asked.
    Term sourceResumed = kNoTerm;
    Term compiledResumed = kNoTerm;

    std::map<Term, SourceRecord> source;
    std::map<Term, CompiledRecord> compiled;
    // The bindings outside, where this function has written them since other
    // code last ran; otherwise they are what they are in this `epoch`.
    std::map<std::string, Term> sourceOutside;
    std::map<Place, Term> compiledOutside;
    Term epoch = kNoTerm;

    std::vector<Early> early;
    // What is in the arrays compiled code passes arguments in, which are none
    // of the program's (Comparison::lists_).
    std::map<Term, std::vector<Term>> lists;
    Term module = kNoTerm;  // the module's record, once the top level has made it
    std::map<Term, bool> facts;  // which Booleans are known
    SharedCells shared;
    // It stands for more states than were met.
    bool widened = false;
    // What a side threw out of the function, while the other is still on its way.
    Term sourceThrew = kNoTerm;
    Term compiledThrew = kNoTerm;
    // It goes on past the loop's head it is at.
    bool sourcePasses = false;
    bool compiledPasses = false;
    // How many heads of a loop in a row only one of the two came to.
    uint32_t alone = 0;
};

// A function object made on the way: the compiled function, the record it
// closes over, and the bindings it reaches. Or an object or an array made with
// such in it, which is no function but reaches what they do.
struct Made {
    static constexpr uint32_t kHolds = UINT32_MAX;
    uint32_t function = 0;
    Term scope = kNoTerm;
    SharedCells cells;
    enum : uint8_t { NoClass, Class, Extending } of = NoClass;  // the constructor of a class, which may extend another
};
using MadeFunctions = std::map<Term, Made>;

// Which registers and values are still read from a point on.
class Liveness {
public:
    Liveness(const js_steps::Steps& steps, const il::Function& fn);
    const std::set<js_steps::Reg>& registersAt(js_steps::At at) const { return registers_[at]; }
    std::set<il::ValueId> valuesAt(il::BlockId block, size_t instruction) const;
    bool isLoopHead(il::BlockId block) const { return heads_[block]; }

private:
    const il::Function& fn_;
    std::vector<std::set<js_steps::Reg>> registers_;
    std::vector<std::set<il::ValueId>> atEntry_;
    std::vector<bool> heads_;
};

// The state both `known` and `met` are cases of, two at one point of both
// walks. False if there is none this can say.
struct Joined {
    State state;
    bool covered = false;  // `met` is a case of `known` itself
};
bool join(js_terms::Terms& terms, MadeFunctions& made, const Liveness& live, const State& known, const State& met, Joined& out);

// The value of a binding outside in an epoch nothing has written it in.
Term outsideValue(js_terms::Terms& terms, const std::string& name, Term epoch);

}  // namespace bronze::check::js_compare
