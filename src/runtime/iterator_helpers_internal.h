#pragma once

#include <cstdint>
#include <string>
#include <utility>

#include "runtime/exception.h"
#include "runtime/gc.h"
#include "runtime/value.h"

// The pieces the two iterator-helper translation units share.
//
// ECMA-262 27.1.4 splits along a seam bronze splits on too: a helper that
// returns an ITERATOR (`map`, `filter`, `take`, `drop`, `flatMap`) is lazy and
// carries state, and a helper that returns a VALUE (`reduce`, `toArray`,
// `forEach`, `some`, `every`, `find`) drives the iteration to its end right
// here. The first family is iterator_helpers.cpp, the second
// iterator_terminal.cpp, and what they have in common is exactly this file:
// the three operations of the iterator protocol as the helpers must perform it.
//
// Every one of them performs the protocol GENERICALLY — `next` read off the
// receiver, called, its result's `done` and `value` read as properties. That is
// not a slow path taken for want of a fast one: 27.1.4.1 defines each helper
// over an arbitrary object with a `next`, so a hand-written iterator, a
// generator and a Map's iterator all have to work, and the fast cursor walk
// `for-of` takes cannot be reached from here at all.

namespace bronze::runtime::iterator_helpers {

bool isCallable(Value v);

// 7.4.1 GetIteratorDirect(obj): the `next` method, read ONCE, off the receiver
// itself — there is no @@iterator call here, because the receiver already IS
// the iterator. A TypeError when the receiver is not an object, which is step
// 2 of every helper.
void getIteratorDirect(Rooted<Value>& obj, const char* member, Rooted<Value>& nextOut);

// 7.4.2 GetIteratorFlattenable, which is what `Iterator.from` and `flatMap`
// accept as "something iterable enough". A value with an @@iterator is opened
// through it; a value WITHOUT one is taken to be an iterator already, which is
// the whole point of the operation — `Iterator.from({next(){...}})` works on a
// bare protocol object that no `for-of` would accept.
//
// `allowStringPrimitive` is the spec's primitiveHandling parameter:
// `Iterator.from` iterates a string primitive, `flatMap` refuses every
// primitive by TypeError (a string yielded by the mapper is a mistake far more
// often than an intention to iterate its characters).
void getIteratorFlattenable(Rooted<Value>& value, bool allowStringPrimitive, const char* member,
                            Rooted<Value>& iterOut, Rooted<Value>& nextOut);

// One step of the protocol, as 7.4.8 IteratorStepValue folds it: call `next`,
// check the result is an object, read `done`, and read `value` only when it is
// not (never, with no `out`: IteratorStep). A throw from any of it propagates, leaving the iterator unclosed — the
// iterator's own failure is not a reason to call its `return`.
enum class Step { Produced, Done };
Step stepIterator(Rooted<Value>& iter, Rooted<Value>& next, Rooted<Value>* out);
inline Step stepIterator(Rooted<Value>& iter, Rooted<Value>& next, Rooted<Value>& out) {
    return stepIterator(iter, next, &out);
}

// 7.4.11 IteratorClose. `suppress` discards an error the `return` method
// raises, which is step 6's rule for a close that is already carrying a throw.
void closeIterator(Rooted<Value>& iter, bool suppress);

// IfAbruptCloseIterator (7.4.12) around `body`: a throw out of it closes the
// iterator and the ORIGINAL exception is re-thrown. Every callback a helper
// runs is wrapped in this — a mapper that throws must still leave the
// underlying iterator closed, and its own error must be the one the program
// catches rather than whatever `return` did afterwards.
template <typename Body>
void closeOnThrow(Rooted<Value>& iter, Body&& body) {
    Value caught;
    if (!rtTryCatch(std::forward<Body>(body), caught)) return;
    Rooted<Value> thrown{caught};
    closeIterator(iter, /*suppress=*/true);
    rtThrow(thrown.get());
}

// Close the iterator and throw `message` as a TypeError or a RangeError. The
// argument-validation failures of 27.1.4.1 are spelled this way — `IteratorClose(O,
// error)` — so a bad limit or a non-callable predicate still leaves the
// underlying iterator closed rather than suspended for ever.
void closeAndThrowTypeError(Rooted<Value>& iter, const std::string& message);
void closeAndThrowRangeError(Rooted<Value>& iter, const std::string& message);

// 7.4.13 CreateIterResultObject, in the field order the spec writes it.
Value iterResult(Rooted<Value>& value, bool done);

// Which helper an Iterator Helper object is. One object, one prototype
// (27.1.4.2), and a behaviour per kind.
enum HelperKind : uint32_t {
    KindMap = 0, KindFilter, KindTake, KindDrop, KindFlatMap, KindChunks, KindWindows, KindZip,
    KindConcat
};

// [[GeneratorState]] as 27.1.4.1 uses it for a helper: `Running` exists so that
// a callback which reaches back into the helper it is running inside is the
// TypeError the spec names rather than a re-entrant walk of the same cursor.
// `Start` is a helper no `next` has reached, whose `return` completes it
// before it closes anything.
enum HelperState : uint32_t { StateActive = 0, StateRunning, StateDone, StateStart };

// One `next` of the kinds that live in files of their own, and the close of a
// zip, which holds many iterators.
Step advanceChunks(Rooted<Value>& helper, Rooted<Value>& out);
Step advanceWindows(Rooted<Value>& helper, Rooted<Value>& out);
Step advanceZip(Rooted<Value>& helper, Rooted<Value>& out);
Step advanceConcat(Rooted<Value>& helper, Rooted<Value>& out);
void closeZip(Rooted<Value>& helper);
uint64_t iteratorChunks(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t iteratorWindows(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t iteratorZip(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t iteratorZipKeyed(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);

// The terminal operations (iterator_terminal.cpp), named here so that the ONE
// table of what %Iterator.prototype% carries can live beside the lazy helpers
// in iterator_helpers.cpp. The same arrangement `Array.prototype`'s table uses
// for the members whose bodies live in another file.
uint64_t iteratorReduce(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t iteratorToArray(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t iteratorForEach(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t iteratorSome(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t iteratorEvery(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t iteratorFind(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t iteratorIncludes(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t iteratorConcat(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);

}  // namespace bronze::runtime::iterator_helpers
