#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "runtime/gc.h"
#include "runtime/value.h"

// V8's stack trace API: a realm that assigned a function to
// `Error.prepareStackTrace` (kept as its addition to the frozen `Error`,
// intrinsic_additions.h) has it asked, with the error and an array of call
// sites, for what `stack` holds.
//
// It is asked when the stack is taken, by the constructor, a throw of the
// runtime's own or `Error.captureStackTrace`, and not at the first read of
// `stack`, so that `stack` stays the data property it is: a `name` given to the
// error afterwards is not there yet. One that throws leaves the text. The
// errors made while it runs have text too.
namespace bronze::runtime {

// One line of a stack trace, taken apart.
struct StackSite {
    std::string text;      // the line, after its "at "
    std::string function;  // "f", "Type.method" or a class's name; empty for none
    std::string file;      // empty for a builtin's
    uint32_t line = 0;
    uint32_t col = 0;
    bool constructs = false;
    bool async = false;
};

// The function the current realm set, or undefined when there is none to ask now.
Value rtStackPreparer();

// What `prepare` makes of `error`'s stack. False when it threw.
bool rtPrepareStack(Rooted<Value>& prepare, Rooted<Value>& error, const std::vector<StackSite>& sites,
                    Rooted<Value>& stack);

}  // namespace bronze::runtime
