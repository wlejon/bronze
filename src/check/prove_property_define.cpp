#include "check/prove_property_define.h"

namespace bronze::check {

using namespace brass::verify;
using Node = PathExplorer::Node;

DefineWorld::DefineWorld(PathExplorer& explorer, Node program, Node receiver, const Fields& fields, const ReadWorld* earlier)
    : WriteWorld(explorer, program, receiver, earlier), fields_(fields) {
    // Another each time, and the same to the standard.
    value_ = at("given_value", {}, 64);
    getter_ = at("given_getter", {}, 64);
    setter_ = at("given_setter", {}, 64);
}

DefineWorld::Shape DefineWorld::shapeOf(Object o) {
    const Shape shape = WriteWorld::shapeOf(o);
    if (earlier_) {
        const auto unchanged = [&](const char* what) {
            return ctx_.make_binary(BVOp::Eq, at(what, {shape.node}, 1), at(what, {shape.node}, 1, false), 1);
        };
        explorer_.assume(either(at("dictionary", {shape.node}, 1, false), both(unchanged("enumerable"), unchanged("configurable"))));
    }
    return shape;
}

SymBool DefineWorld::own(Shape s, Own& out) {
    const SymBool present = WriteWorld::own(s, out);
    if (!present) return present;
    out.enumerable = truth(at("enumerable", {s.node}, 1));
    out.configurable = truth(at("configurable", {s.node}, 1));
    return present;
}

DefineWorld::Done DefineWorld::addValue(Object o, bool writable, bool enumerable, bool configurable) {
    if (onNew && writable && enumerable && configurable) {
        onAdd = [this](WriteWorld&, Object, Shape next, Word slot) {
            explorer_.assume(both(at("enumerable", {next.node}, 1), at("configurable", {next.node}, 1)));
            onNew(*this, next, slot);
        };
        WriteWorld::add(o);
    }
    return {false, false, false, writable, enumerable, configurable, orUndefined(fields_.hasValue, value_), 0};
}

DefineWorld::Done DefineWorld::asIs(Object o) {
    Own held;
    if (!own(shapeOf(o), held)) return {false, true};
    const bool accessor = held.accessor;
    return {false, false, accessor, !accessor && held.writable, held.enumerable, held.configurable,
            slotValue(o, held.slot).bits, accessor ? setterValue(o, held.slot).bits : 0};
}

DefineWorld::Done DefineWorld::store(Object o, Word slot) {
    Done done = asIs(o);
    Own held;
    // A store beside the property changes another.
    if (!done.absent && !done.accessor && own(shapeOf(o), held) && slot == held.slot) done.value = value_;
    return done;
}

DefineWorld::Done DefineWorld::storePair(Object o, Word slot) {
    Done done = asIs(o);
    Own held;
    if (!done.absent && done.accessor && own(shapeOf(o), held) && slot == held.slot) {
        if (fields_.hasGet) done.value = getter_;
        if (fields_.hasSet) done.setter = setter_;
    }
    return done;
}

DefineWorld::Done DefineWorld::becomeValue(Object o, const Own& own, bool kept, bool writable, bool enumerable, bool configurable) {
    const Node value = fields_.hasValue ? value_ : kept ? slotValue(o, own.slot).bits : undefined().bits;
    return {false, false, false, writable, enumerable, configurable, value, 0};
}

DefineWorld::Done DefineWorld::becomePair(Object o, const Own& own, bool kept, bool enumerable, bool configurable) {
    const Node getter = fields_.hasGet ? getter_ : kept ? slotValue(o, own.slot).bits : undefined().bits;
    const Node setter = fields_.hasSet ? setter_ : kept ? setterValue(o, own.slot).bits : undefined().bits;
    return {false, false, true, false, enumerable, configurable, getter, setter};
}

DefineWorld::Done DefineWorld::standardDefine(Object o) {
    const Fields& Desc = fields_;
    const bool isAccessorDescriptor = Desc.hasGet || Desc.hasSet;
    const bool isDataDescriptor = Desc.hasValue || Desc.hasWritable;
    const Shape shape = shapeOf(o);
    Own current;
    // 2. If current is undefined, then
    if (!own(shape, current)) {
        // a. If extensible is false, return false.
        if (!extensible(shape)) return {true};
        // c. If IsAccessorDescriptor(Desc) is true, create an own accessor
        //    property, each attribute's value the field's, or its default.
        const bool enumerable = Desc.hasEnumerable ? Desc.wantEnumerable : false;
        const bool configurable = Desc.hasConfigurable ? Desc.wantConfigurable : false;
        if (isAccessorDescriptor) {
            return {false, false, true, false, enumerable, configurable, orUndefined(Desc.hasGet, getter_), orUndefined(Desc.hasSet, setter_)};
        }
        // d. Else, an own data property.
        return {false, false, false, Desc.hasWritable ? Desc.wantWritable : false, enumerable, configurable, orUndefined(Desc.hasValue, value_), 0};
    }
    const bool currentIsAccessor = current.accessor;
    const Node currentValue = slotValue(o, current.slot).bits;  // [[Value]], or [[Get]]
    const Node currentSet = currentIsAccessor ? setterValue(o, current.slot).bits : 0;
    Done done = asIs(o);
    // 4. If Desc does not have any fields, return true.
    if (!isAccessorDescriptor && !isDataDescriptor && !Desc.hasEnumerable && !Desc.hasConfigurable) return done;
    // 5. If current.[[Configurable]] is false, then
    if (!current.configurable) {
        // a. If Desc has a [[Configurable]] field and it is true, return false.
        if (Desc.hasConfigurable && Desc.wantConfigurable) return {true};
        // b. If Desc has an [[Enumerable]] field that is not current's, return false.
        if (Desc.hasEnumerable && Desc.wantEnumerable != current.enumerable) return {true};
        // c. If IsGenericDescriptor(Desc) is false and the two are not both
        //    accessors or both data, return false.
        if ((isAccessorDescriptor || isDataDescriptor) && isAccessorDescriptor != currentIsAccessor) return {true};
        if (currentIsAccessor) {
            // d.i, ii. A [[Get]] or [[Set]] that is not current's: return false.
            if (Desc.hasGet && !sameAs(currentValue, getter_)) return {true};
            if (Desc.hasSet && !sameAs(currentSet, setter_)) return {true};
        } else if (!current.writable) {
            // e.i. If Desc has a [[Writable]] field and it is true, return false.
            if (Desc.hasWritable && Desc.wantWritable) return {true};
            // e.ii. If Desc has a [[Value]] field, return SameValue(it, current.[[Value]]).
            if (Desc.hasValue) {
                if (!sameAs(currentValue, value_)) return {true};
                return done;
            }
        }
    }
    // 6. a, b. Of the other kind: what Desc lacks is current's for
    //    [[Configurable]] and [[Enumerable]], and the default for the rest.
    if (isAccessorDescriptor && !currentIsAccessor) {
        done.accessor = true;
        done.writable = false;
        done.value = orUndefined(Desc.hasGet, getter_);
        done.setter = orUndefined(Desc.hasSet, setter_);
    } else if (isDataDescriptor && currentIsAccessor) {
        done.accessor = false;
        done.writable = Desc.hasWritable && Desc.wantWritable;
        done.value = orUndefined(Desc.hasValue, value_);
        done.setter = 0;
    } else {
        // c. Else, each field of Desc is the attribute's value.
        if (Desc.hasValue) done.value = value_;
        if (Desc.hasWritable) done.writable = Desc.wantWritable;
        if (Desc.hasGet) done.value = getter_;
        if (Desc.hasSet) done.setter = setter_;
    }
    if (Desc.hasEnumerable) done.enumerable = Desc.wantEnumerable;
    if (Desc.hasConfigurable) done.configurable = Desc.wantConfigurable;
    // 7. Return true.
    return done;
}

SymBool DefineWorld::same(const Done& a, const Done& b) {
    if (a.refused || b.refused) return truth(ctx_.make_const(a.refused == b.refused ? 1 : 0, 1));
    const bool alike = a.absent == b.absent && a.accessor == b.accessor && a.writable == b.writable &&
                       a.enumerable == b.enumerable && a.configurable == b.configurable;
    if (!alike || a.absent) return truth(ctx_.make_const(0, 1));
    const auto equal = [&](Node x, Node y) { return ctx_.make_binary(BVOp::Eq, x, y, 1); };
    return truth(a.accessor ? both(equal(a.value, b.value), equal(a.setter, b.setter)) : equal(a.value, b.value));
}

DefineParts runtimeDefine() {
    using W = DefineWorld;
    return {
        [](W& w, W::Object o, const Fields& d) { return runtime::defineProperty(w, o, d); },
        [](W& w, W::Object o, const W::Own& own) {
            if (runtime::definedIsCacheable(w, o, own)) w.leaveStore(o, own.slot);
        },
        [](W& w, W::Shape next, W::Word slot) { w.leaveAdd(next, slot); },
        [](W& w, W::Object receiver, const W::Entry& e, W::Done& done) { return runtime::writeThroughEntry(w, receiver, e, done); },
    };
}

static std::vector<Fields> allFields() {
    std::vector<Fields> all;
    for (int n = 0; n < 3 * 3 * 3 * 8; ++n) {
        Fields d;
        const auto attribute = [](int k, bool& has, bool& want) { has = k != 0, want = k == 2; };
        attribute(n % 3, d.hasEnumerable, d.wantEnumerable);
        attribute(n / 3 % 3, d.hasConfigurable, d.wantConfigurable);
        attribute(n / 9 % 3, d.hasWritable, d.wantWritable);
        const int held = n / 27;
        d.hasValue = (held & 1) != 0, d.hasGet = (held & 2) != 0, d.hasSet = (held & 4) != 0;
        // 6.2.6.5 step 9 lets no descriptor be both.
        if ((d.hasGet || d.hasSet) && (d.hasValue || d.hasWritable)) continue;
        all.push_back(d);
    }
    return all;
}

static std::string nameOf(const Fields& d) {
    std::string out;
    const auto add = [&](bool has, const char* what, int want = -1) {
        if (has) out += (out.empty() ? "" : ", ") + std::string(what) + (want < 0 ? "" : want ? ": true" : ": false");
    };
    add(d.hasValue, "value"), add(d.hasGet, "get"), add(d.hasSet, "set"), add(d.hasWritable, "writable", d.wantWritable);
    add(d.hasEnumerable, "enumerable", d.wantEnumerable), add(d.hasConfigurable, "configurable", d.wantConfigurable);
    return " {" + out + "}";
}

ReadProof provePropertyDefine(const DefineParts& parts, bool raw) {
    ReadProof proof;
    for (const Fields& d : allFields()) {
        const bool complete = d.hasValue && d.wantWritable && d.wantEnumerable && d.wantConfigurable;
        BVContext ctx(raw);
        const Node first = ctx.make_var("first", ReadWorld::kIdBits), second = ctx.make_var("second", ReadWorld::kIdBits);
        const Node program = ctx.make_var("program", 32);
        PathExplorer explorer(ctx, ctx.make_const(1, 1));
        const auto compare = [&](const char* which, DefineWorld& w, const DefineWorld::Done& got, const DefineWorld::Done& want) {
            if (!proof.failure.empty() || w.same(got, want)) return;
            proof.failure = which + nameOf(d) + (got.refused == want.refused ? " leaves another property than the standard's"
                                                 : got.refused               ? " is refused, and not by the standard"
                                                                             : " is made, and refused by the standard");
        };
        const bool all = explorer.explore([&] {
            if (!proof.failure.empty()) return;
            try {
                DefineWorld ours(explorer, program, first, d);
                // Only a site that gives a value and every attribute has an entry.
                if (complete) ours.onValue = parts.found, ours.onNew = parts.added;
                DefineWorld standards(explorer, program, first, d);
                const DefineWorld::Done got = parts.define(ours, ours.object(first), d);
                compare("defining", ours, got, standards.standardDefine(standards.object(first)));
                if (!ours.entry()) return;
                ++proof.left;
                DefineWorld later(explorer, program, second, d, &ours), laters(explorer, program, second, d, &ours);
                DefineWorld::Done done;
                if (!parts.cached(later, later.object(second), *ours.entry(), done)) return;
                ++proof.answered;
                compare("an entry, defining", later, done, laters.standardDefine(laters.object(second)));
            } catch (const PathExplorer::PathFailure& e) {
                if (proof.failure.empty()) proof.failure = e.what();
            }
        }, 1u << 14);
        if (!all && proof.failure.empty()) proof.failure = "too many paths";
        proof.add(explorer.stats());
        if (!proof.failure.empty()) break;
    }
    proof.proven = proof.failure.empty();
    return proof;
}

}  // namespace bronze::check
