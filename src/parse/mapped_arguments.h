#pragma once

#include "ast/ast.h"

namespace bronze {

// ECMA-262 10.4.4: in a sloppy function whose parameters are plain names,
// `arguments[i]` and the i-th parameter are one variable, when the call passed
// that argument. bronze's `arguments` is an object apart, so the functions
// that could tell get the copying written into them:
//
//     function f(a) { a = 1; return g.apply(this, arguments); }
//
// becomes, with names no source can spell,
//
//     function f(a) {
//       const count = arguments.length;
//       const setA = (v) => { 0 < count && 0 in arguments && (arguments[0] = a); return v; };
//       setA(a = 1);
//       return g.apply(this, arguments);
//     }
//
// and a write to an element of `arguments` is followed by the copies the other
// way. A function is left alone unless it uses `arguments` for more than its
// length and writes a parameter, or writes an element.
//
// Not seen: a write to the object through another name or by a function it is
// passed to (`Object.defineProperty(arguments, ...)` among them), and what a
// direct `eval` writes.
void linkArgumentsToParameters(ast::Module& module);

}  // namespace bronze
