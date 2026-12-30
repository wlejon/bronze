#pragma once

// A program's functions as they were compiled, against the source: each does
// what ECMA-262 has it do, in the same order, on the same values.
//
// The standard's steps (js_steps.h) and the lowered function (il/il.h) are
// walked side by side over values nothing is known of. Between two operations
// that may run code of the program's, each side goes on alone; at one, both must
// have come to the same with the same operands, and go on alike whether it gives
// a value or throws. Two ways that meet, and every way round a loop, go on as
// one state that stands for all (js_state.h), so what is shown is shown of every
// run, however long.
//
// The bindings a function object reaches are looked at each time code runs that
// may run it: what the standard's record holds and what the compiled record
// holds must be the same then, and what that function may write is unknown on
// both sides after. What a function takes for granted of a scope around it
// (js_state.h Use) is asked of the function that makes it.

#include "ast/ast.h"
#include "check/js_state.h"
#include "il/il.h"

#include <map>
#include <set>
#include <string>
#include <vector>

namespace bronze::check {

struct JsFunctionCheck {
    enum Verdict {
        Same,        // it does what the source says
        NotCovered,  // it has something this does not walk: `why`
        Different,   // a run on which the two part: `why`
        NotShown,    // they part in a state that may stand for no run
    } verdict = NotCovered;
    std::string why;
    std::string name;
    uint32_t function = 0;  // in the module
    size_t states = 0;      // walked
    size_t events = 0;      // the operations both came to
    // Of one that is the same: whether the functions it is written in are too.
    // They are asked for its name and what it takes for granted of the scopes
    // around it, which nobody has said of it otherwise.
    bool settled = false;
};

struct JsProgramCheck {
    std::vector<JsFunctionCheck> functions;
    size_t count(JsFunctionCheck::Verdict v) const {
        size_t n = 0;
        for (const JsFunctionCheck& f : functions) n += f.verdict == v;
        return n;
    }
};

// Every function of `lowered`, the module as lowering left it, that was made
// from a function of `source`.
JsProgramCheck compareWithSource(const ast::Module& source, const il::Module& lowered);

}  // namespace bronze::check
