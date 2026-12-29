#pragma once

#include "check/prove_property_write.h"
#include "runtime/property_define.h"

namespace bronze::check {

// The fields a descriptor has, and what the attributes among them are.
struct Fields {
    bool hasValue = false, hasWritable = false, hasEnumerable = false, hasConfigurable = false;
    bool hasGet = false, hasSet = false;
    bool wantWritable = false, wantEnumerable = false, wantConfigurable = false;
};

// Defining a property against ECMA-262 (runtime/property_define.h), in
// prove_property_write.h's world. What is compared is whether the definition is
// refused and, if it is not, all that the property is afterwards.
//
// More that the caches' upkeep promises, used by the entry a literal's or a
// field's site leaves: a shape that is no dictionary says the same of all four
// attributes for good, and the shape after an add has those it was made with.
class DefineWorld : public WriteWorld {
public:
    struct Own : WriteWorld::Own {
        bool enumerable = false;
        bool configurable = false;
    };
    struct Done {
        bool refused = false;
        bool absent = false;  // there is no such property to change
        bool accessor = false, writable = false, enumerable = false, configurable = false;
        Node value = 0;   // or the getter
        Node setter = 0;
    };

    DefineWorld(PathExplorer& explorer, Node program, Node receiver, const Fields& fields, const ReadWorld* earlier = nullptr);

    Shape shapeOf(Object o);
    SymBool own(Shape s, Own& out);
    SymBool storeCacheable(Shape s) { return truth(isnt(at("dictionary", {s.node}, 1))); }

    SymBool sameValue(Object o, Word slot) { return sameAs(slotValue(o, slot).bits, value_); }
    SymBool sameGetter(Object o, Word slot) { return sameAs(slotValue(o, slot).bits, getter_); }
    SymBool sameSetter(Object o, Word slot) { return sameAs(setterValue(o, slot).bits, setter_); }

    Done addValue(Object o, bool writable, bool enumerable, bool configurable);
    Done addPair(Object, bool enumerable, bool configurable) {
        return {false, false, true, false, enumerable, configurable, orUndefined(fields_.hasGet, getter_), orUndefined(fields_.hasSet, setter_)};
    }
    Done store(Object o, Word slot);
    Done storePair(Object o, Word slot);
    Done leaveAsIs(Object o) { return asIs(o); }
    Done becomeValue(Object o, const Own& own, bool kept, bool writable, bool enumerable, bool configurable);
    Done becomePair(Object o, const Own& own, bool kept, bool enumerable, bool configurable);
    Done refuseClosed(Object) { return {true}; }
    Done refuseChange(Object) { return {true}; }
    void foundValue(Object o, const Own& own) {
        if (onValue) onValue(*this, o, own);
    }
    std::function<void(DefineWorld&, Object, const Own&)> onValue;
    std::function<void(DefineWorld&, Shape, Word)> onNew;

    // What a site's entry does (property_write.h writeThroughEntry); one of a
    // definition speaks of no setter.
    Done addAs(Object o, Shape, Word) { return addValue(o, true, true, true); }
    Done callSetter(SymValue) { return {true}; }
    Done refuseNoSetter() { return {true}; }

    // ValidateAndApplyPropertyDescriptor(O, P, O.[[Extensible]], Desc, O.[[GetOwnProperty]](P)).
    Done standardDefine(Object o);
    SymBool same(const Done& a, const Done& b);

private:
    SymBool sameAs(Node held, Node given) { return truth(ctx_.make_uf("same_value", {held, given}, 1)); }
    Node orUndefined(bool has, Node given) { return has ? given : undefined().bits; }
    Done asIs(Object o);

    Fields fields_;
    Node value_, getter_, setter_;
};

// The parts of a definition: what it does; whether a site that gives a value
// and every attribute leaves an entry for the property it stored to, or for the
// one it added; and the definition an entry does.
struct DefineParts {
    std::function<DefineWorld::Done(DefineWorld&, DefineWorld::Object, const Fields&)> define;
    std::function<void(DefineWorld&, DefineWorld::Object, const DefineWorld::Own&)> found;
    std::function<void(DefineWorld&, DefineWorld::Shape, DefineWorld::Word)> added;
    std::function<bool(DefineWorld&, DefineWorld::Object, const DefineWorld::Entry&, DefineWorld::Done&)> cached;
};
DefineParts runtimeDefine();

// For every descriptor there may be, over any object.
ReadProof provePropertyDefine(const DefineParts& parts, bool raw = false);

}  // namespace bronze::check
