#pragma once

#include "check/prove_property_read.h"
#include "runtime/property_write.h"

namespace bronze::check {

// Writing a named property against ECMA-262, as prove_property_read.h has
// reading one: the runtime's walk and the entries it leaves, in the same world
// of objects at two times. What is compared is what a write ends in.
//
// More that the caches' upkeep promises, each stated where it is used:
//   - every object made a prototype has its shape marked, and while the epoch
//     stands a marked shape says the same of the name's being writable too;
//   - a shape that is no dictionary, or is a sealed one that objects share,
//     says the same of that for good;
//   - an object is closed to new properties only at a dictionary;
//   - the shape after an add has the shape before as its parent and the same
//     prototype, holds the name it was made for, and the parent does not.
class WriteWorld : public ReadWorld {
public:
    struct Done {
        enum Kind { Nothing, Store, Add, Call, Refuse, Rest } kind = Nothing;
        Node object = 0;  // stored to, or added to; the link that does the rest
        Node slot = 0;    // stored to
        Node setter = 0;  // called on the receiver
    };

    WriteWorld(PathExplorer& explorer, Node program, Node receiver, const ReadWorld* earlier = nullptr);

    SymValue setterValue(Object o, Word slot) { return values().value(at("setter", {o.node, slot.node}, 64)); }
    SymBool extensible(Shape s) { return truth(at("extensible", {s.node}, 1)); }
    bool overridable(Shape, const Own&) { return false; }
    SymBool storeCacheable(Shape s) { return truth(either(isnt(at("dictionary", {s.node}, 1)), both(at("sealed", {s.node}, 1), at("shared", {s.node}, 1)))); }
    SymBool isPlainAddOf(Shape next, Shape shape, Word slot);

    Done store(Object o, Word slot) { return {Done::Store, o.node, slot.node}; }
    Done add(Object o);
    Done addAs(Object o, Shape next, Word slot);
    Done callSetter(SymValue setter) { return {Done::Call, 0, 0, setter.bits}; }
    Done refuseReadOnly(Object, const Own&) { return {Done::Refuse}; }
    Done refuseNoSetter() { return {Done::Refuse}; }
    Done refuseClosed(Object) { return {Done::Refuse}; }
    Done restOfWrite(SymValue link) { return {Done::Rest, asObject(link).node}; }
    void foundOwn(Object start, const Own& own) {
        if (onOwn) onOwn(*this, start, own);
    }
    void foundSetter(Object start, Object holder, uint32_t depth, const Own& own) {
        if (onSetter) onSetter(*this, start, holder, depth, own);
    }
    std::function<void(WriteWorld&, Object, const Own&)> onOwn;
    std::function<void(WriteWorld&, Object, Object, uint32_t, const Own&)> onSetter;
    std::function<void(WriteWorld&, Object, Shape, Word)> onAdd;

    // The entry a store leaves, whose epoch is none there ever is; and an add's.
    void leaveStore(Object start, Word slot);
    void leaveAdd(Shape next, Word slot);
    Word noEpoch();

    // OrdinarySet(O, P, V, O).
    Done standardSet(Object o);
    SymBool same(const Done& a, const Done& b);

    // OrdinarySet(O, P, V, Receiver), `links` up from where it began.
    Done standardSetFrom(Object o, Object receiver, uint32_t links);

private:
    Shape nextOf(Shape s);
};

// The parts of a write: the walk; whether to leave an entry for an own
// property, a setter, or the add that was made; and the write an entry does.
struct WriteParts {
    std::function<WriteWorld::Done(WriteWorld&, WriteWorld::Object)> walk;
    std::function<void(WriteWorld&, WriteWorld::Object, const WriteWorld::Own&)> own;
    std::function<void(WriteWorld&, WriteWorld::Object, WriteWorld::Object, uint32_t, const WriteWorld::Own&)> setter;
    std::function<void(WriteWorld&, WriteWorld::Object, WriteWorld::Shape, WriteWorld::Word)> added;
    std::function<bool(WriteWorld&, WriteWorld::Object, const WriteWorld::Entry&, WriteWorld::Done&)> cached;
};
WriteParts runtimeWrite();
ReadProof provePropertyWrite(const WriteParts& parts, bool raw = false);

// The write whose receiver is another object than the walk starts at.
using WriteOnto = std::function<WriteWorld::Done(WriteWorld&, WriteWorld::Object start, WriteWorld::Object receiver)>;
WriteOnto runtimeWriteOnto();
ReadProof proveWriteOnto(const WriteOnto& walk, bool raw = false);

// A compiled function of two parameters that writes the second to a named
// property of the first, in strict code or not, or gives the first that
// property (`{x: v}`, a class field: 7.3.7 CreateDataProperty): its inline store, the stub and
// the thread's table behind that, do what the standard's write does. As in
// proveCompiledRead, an entry stands for what the first proof shows of it, and
// a call of the runtime for the write itself. `left` counts the cases where it
// may add the property, `answered` those where it stores or calls a setter.
enum class WriteMode { Sloppy, Strict, Define };  // as il.h has them
ReadProof proveCompiledWrite(const brass::Function& mir, size_t firstSourceParam, WriteMode mode);

}  // namespace bronze::check
