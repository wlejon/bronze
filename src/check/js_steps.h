#pragma once

// A function of the source as the steps ECMA-262 takes to run it.
//
// This is a translation of the syntax tree made for being checked against, so
// it decides nothing: every binding lives in a record of its scope, a record is
// made wherever the standard makes one (each pass through a loop's body, each
// copy of a `for` head's bindings), every read of a `let` asks whether it is
// initialized, and a `finally` is written out once for each way into it. Which
// bindings a closure shares, what may stay in a register and which checks can
// be left out are the compiler's claims (src/lower), and it shares no code with
// this.

#include "ast/ast.h"

#include <cstdint>
#include <set>
#include <string>
#include <vector>

namespace bronze::check::js_steps {

using Reg = uint32_t;
using At = uint32_t;
inline constexpr uint32_t kNone = UINT32_MAX;

enum class Do : uint8_t {
    // Of the function alone: no other code can tell when they happen.
    Const,        // out = the literal `text` of kind `kind`
    Move,         // out = in[0]
    NewRecord,    // out = a record of `names` within in[0]; each is uninitialized
    CopyRecord,   // out = a record with the bindings and values of in[0], within what in[0] is within
    Initialize,   // the binding `text` of the record in[0] = in[1]
    Closure,      // out = a function object of `function`, its scope in[0]
    Reaches,      // nothing: the declared `function` can first be had by what follows (js_later.h)
    Test,         // goes to `next` if in[0] is true, a Boolean, and else to `other`
    IsUndefined,  // out = whether in[0] is undefined
    IsNullish,    // out = whether in[0] is undefined or null
    Template,     // out = the template object `text` (placeOfTemplate, pieceOfTemplate)
    // A binding `text`, looked for from the record in[0] outwards. A read of an
    // uninitialized one throws, and so does a write.
    Read,         // out = its value
    Write,        // its value = in[1]
    Bind,         // its value = in[1], which it has none of yet: throws if it has (9.1.1.3.1)
    // An operation of the standard, named by `text`, on `in`: whatever it runs
    // may write any binding a closure can reach. It gives `out`, or throws.
    Perform,
    // The ends.
    Return,       // in[0]
    Throw,        // in[0], to `handler` or out of the function
    Jump,         // to `next`
};

// A template object is told from others by where in the source it is, and said
// to have these strings: the cooked ones, none where an escape has no meaning,
// `raw `, and the raw ones.
inline std::string placeOfTemplate(Span at) {
    return std::to_string(at.file) + ":" + std::to_string(at.begin) + "-" + std::to_string(at.end) + " ";
}
inline std::string pieceOfTemplate(const std::string* s) { return s ? std::to_string(s->size()) + ":" + *s + " " : "undefined "; }

enum class Literal : uint8_t { Undefined, Null, True, False, Number, String, BigInt };

struct Step {
    Do what = Do::Jump;
    Literal kind = Literal::Undefined;
    double number = 0;
    std::string text;
    std::vector<Reg> in;
    Reg out = kNone;
    std::vector<std::string> names;
    std::vector<bool> immutable;          // of NewRecord's names: a write throws
    const ast::Node* function = nullptr;  // of Closure
    At next = kNone;
    At other = kNone;
    // Where a throw goes, and the register it finds the value in; kNone: out
    // of the function.
    At handler = kNone;
    Reg thrown = kNone;
    // The first step of a loop's pass: every way round the loop goes through one.
    bool loops = false;
    bool ofTypeOf = false;  // a Read `typeof` makes: a name nothing binds is undefined
    bool strict = false;
    Span span;
};

struct Steps {
    std::vector<Step> steps;
    uint32_t registers = 0;
    At entry = 0;
    std::string itself;  // the name a function expression has for itself
    // What the function is entered with.
    Reg scope = kNone;  // the record it closes over
    Reg self = kNone;   // `this`
    Reg newTarget = kNone;
    Reg list = kNone;  // `arguments`, where the function has one
    std::vector<Reg> arguments;
    bool rest = false;  // the last is an array of every argument from there on
};

// The steps of a function with these parameters and this body. False, and what
// it was, for syntax this does not translate: such a function is not checked.
struct Source {
    const std::vector<ast::Param>* params = nullptr;
    const std::vector<ast::StmtPtr>* body = nullptr;
    bool strict = false;
    bool isArrow = false;  // its `this` is that of the function around it
    bool isTop = false;    // the statements of the module
    // One that can stop in the middle (js_steps_suspending.h). The top level is async if it awaits.
    bool isAsync = false;
    bool isGenerator = false;
    // Whether `console` and `Math` are the ones a program starts with wherever
    // no scope binds the name. A call of one of console's printing methods is then
    // the operation "print" or "print error", and Math.min and Math.max of many
    // arguments that of two at a time.
    bool consoleKept = false;
    bool mathKept = false;
    // Every name a scope of the program binds.
    const std::set<std::string>* bound = nullptr;
    // The elements of the classes it is written in, the innermost last. A
    // constructor is in its own class.
    std::vector<const std::vector<ast::ClassMethod>*> classes;
    enum { NoConstructor, OfBase, OfDerived } constructs = NoConstructor;
};
bool stepsOf(const Source& source, Steps& out, std::string& unsupported);

// Whether nothing between two steps of an array pattern can change the array's
// elements, `assigned` being whether its names are whatever they find: such a
// one reads a dense array at once.
bool readsAtOnce(const ast::BindingPattern& p, bool assigned);

}  // namespace bronze::check::js_steps
