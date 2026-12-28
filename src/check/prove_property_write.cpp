#include "check/prove_property_write.h"

#include "abi/bronze_abi.h"

namespace bronze::check {

using namespace brass::verify;
using Node = PathExplorer::Node;

WriteWorld::WriteWorld(PathExplorer& explorer, Node program, Node receiver, const ReadWorld* earlier)
    : ReadWorld(explorer, program, receiver, earlier) {
    writes_ = true;
}

WriteWorld::Word WriteWorld::noEpoch() { return {this, ctx_.make_const((uint64_t{1} << kIdBits) - 1, kIdBits)}; }

// The shape an object at `s` has after the add: a child of it in the tree.
WriteWorld::Shape WriteWorld::nextOf(Shape s) { return {{this, at("next", {s.node}, kIdBits)}}; }

// What the tests of the entry's shape say (object.cpp): its parent, its own
// node's name, attributes and slot. The rest is what a node of the tree is.
SymBool WriteWorld::isPlainAddOf(Shape next, Shape shape, Word slot) {
    const auto equal = [&](Node a, Node b) { return ctx_.make_binary(BVOp::Eq, a, b, 1); };
    const Node child = both(equal(at("parent", {next.node}, kIdBits, false), shape.node),
                            both(at("node_of_name", {next.node}, 1, false),
                                 both(at("plain", {next.node}, 1, false), equal(at("node_slot", {next.node}, kIdBits, false), slot.node))));
    return truth(child);
}

WriteWorld::Done WriteWorld::add(Object o) {
    if (onAdd) {
        const Shape before = shapeOf(o);
        const Shape next = nextOf(before);
        const Word slot{this, at("node_slot", {next.node}, kIdBits, false)};
        const auto equal = [&](Node a, Node b) { return ctx_.make_binary(BVOp::Eq, a, b, 1); };
        // An object at a dictionary moves to no other shape.
        const Node tree = isnt(at("dictionary", {before.node}, 1));
        const Node made = both(equal(at("parent", {next.node}, kIdBits, false), before.node),
                               both(at("node_of_name", {next.node}, 1, false), at("plain", {next.node}, 1, false)));
        explorer_.assume(either(isnt(tree), both(made, both(saysPlain(next.node, slot.node), isnt(at("dictionary", {next.node}, 1))))));
        if (truth(tree)) onAdd(*this, o, next, slot);
    }
    return {Done::Add, o.node};
}

WriteWorld::Done WriteWorld::addAs(Object o, Shape, Word) { return {Done::Add, o.node}; }

void WriteWorld::leaveStore(Object start, Word slot) { entry_ = Entry{shapeOf(start), slot, 0, noEpoch()}; }
void WriteWorld::leaveAdd(Shape next, Word slot) { entry_ = Entry{next, slot, 0, epoch()}; }

WriteWorld::Done WriteWorld::standardSet(Object o) { return standardSetFrom(o, o, 0); }

// 10.1.9.1 OrdinarySet and 10.1.9.2 OrdinarySetWithOwnDescriptor.
WriteWorld::Done WriteWorld::standardSetFrom(Object o, Object receiver, uint32_t links) {
    if (links > kLinks) tooDeep();
    // 10.1.9.1, 1. Let ownDesc be ? O.[[GetOwnProperty]](P).
    const Shape shape = shapeOf(o);
    Own ownDesc;
    const bool present = own(shape, ownDesc);
    // 1. If ownDesc is undefined, then
    if (!present) {
        // a. Let parent be ? O.[[GetPrototypeOf]]().
        const SymValue parent = prototype(shape);
        // b. If parent is not null, return ? parent.[[Set]](P, V, Receiver).
        if (!parent.isNull()) {
            if (isKind(asObject(parent).node, Kind::Shaped)) return standardSetFrom(asObject(parent), receiver, links + 1);
            return restOfWrite(parent);
        }
        // c. Else, set ownDesc to a data descriptor, all of it true.
    }
    // 2. If IsDataDescriptor(ownDesc) is true, then
    if (!present || !ownDesc.accessor) {
        // a. If ownDesc.[[Writable]] is false, return false.
        if (present && !ownDesc.writable) return {Done::Refuse};
        // b. If Receiver is not an Object, return false.
        // c. Let existingDescriptor be ? Receiver.[[GetOwnProperty]](P).
        const Shape held = shapeOf(receiver);
        Own existing;
        // d. If existingDescriptor is not undefined, then
        if (own(held, existing)) {
            // i. If IsAccessorDescriptor(existingDescriptor) is true, return false.
            if (existing.accessor) return {Done::Refuse};
            // ii. If existingDescriptor.[[Writable]] is false, return false.
            if (!existing.writable) return {Done::Refuse};
            // iii, iv. Return ? Receiver.[[DefineOwnProperty]](P, { [[Value]]: V }).
            return {Done::Store, receiver.node, existing.slot.node};
        }
        // e. Else, return ? CreateDataProperty(Receiver, P, V), which is
        //    false for an object nothing can be added to.
        if (!extensible(held)) return {Done::Refuse};
        return {Done::Add, receiver.node};
    }
    // 3. Assert: IsAccessorDescriptor(ownDesc) is true.
    // 4. Let setter be ownDesc.[[Set]].
    const SymValue setter = setterValue(o, ownDesc.slot);
    // 5. If setter is undefined, return false.
    if (setter.isUndefined()) return {Done::Refuse};
    // 6. Perform ? Call(setter, Receiver, « V »).
    return callSetter(setter);
}

SymBool WriteWorld::same(const Done& a, const Done& b) {
    Node equal = ctx_.make_const(a.kind == b.kind ? 1 : 0, 1);
    if (a.kind == b.kind) {
        const auto and_ = [&](Node x, Node y) { equal = both(equal, ctx_.make_binary(BVOp::Eq, x, y, 1)); };
        if (a.kind == Done::Store || a.kind == Done::Add || a.kind == Done::Rest) and_(a.object, b.object);
        if (a.kind == Done::Store) and_(a.slot, b.slot);
        if (a.kind == Done::Call) and_(a.setter, b.setter);
    }
    return truth(equal);
}

WriteParts runtimeWrite() {
    using W = WriteWorld;
    return {
        [](W& w, W::Object start) { return runtime::writeUpChain(w, start); },
        [](W& w, W::Object start, const W::Own& own) {
            if (runtime::storeIsCacheable(w, start)) w.leaveStore(start, own.slot);
        },
        [](W& w, W::Object start, W::Object holder, uint32_t depth, const W::Own& own) {
            if (runtime::setterIsCacheable(w, start, holder, depth)) {
                w.leave(start, own.slot, depth | BRONZE_ABI_IC_DEPTH_ACCESSOR_FLAG, false);
            }
        },
        [](W& w, W::Object, W::Shape next, W::Word slot) { w.leaveAdd(next, slot); },
        [](W& w, W::Object receiver, const W::Entry& e, W::Done& done) {
            return runtime::writeThroughEntry(w, receiver, e, done);
        },
    };
}

// How the two end apart; empty: they do not.
static std::string apart(const char* which, WriteWorld& w, const WriteWorld::Done& got, const WriteWorld::Done& want) {
    if (w.same(got, want)) return "";
    static constexpr const char* kEnds[] = {"nothing", "a store", "an add", "a setter called", "a refusal", "the rest elsewhere"};
    return std::string(which) + " ends in " + kEnds[got.kind] +
           (got.kind == want.kind ? " to something else than the standard's" : std::string(", the standard's in ") + kEnds[want.kind]);
}

ReadProof provePropertyWrite(const WriteParts& parts, bool raw) {
    ReadProof proof;
    BVContext ctx(raw);
    const Node first = ctx.make_var("first", ReadWorld::kIdBits), second = ctx.make_var("second", ReadWorld::kIdBits);
    const Node program = ctx.make_var("program", 32);
    PathExplorer explorer(ctx, ctx.make_const(1, 1));
    const auto compare = [&](const char* which, WriteWorld& w, const WriteWorld::Done& got, const WriteWorld::Done& want) {
        if (proof.failure.empty()) proof.failure = apart(which, w, got, want);
    };
    const auto entryIs = [](const WriteWorld::Entry& e) {
        return runtime::entryIsAccessor(e.cached_depth) ? "a setter's entry" : "an entry";
    };
    const bool all = explorer.explore([&] {
        if (!proof.failure.empty()) return;
        try {
            WriteWorld walk(explorer, program, first);
            walk.onOwn = parts.own;
            walk.onSetter = parts.setter;
            walk.onAdd = parts.added;
            WriteWorld standards(explorer, program, first);
            const WriteWorld::Done got = parts.walk(walk, walk.object(first));
            compare("the walk", walk, got, standards.standardSet(standards.object(first)));
            if (!walk.entry()) return;
            ++proof.left;
            WriteWorld later(explorer, program, second, &walk);
            WriteWorld laters(explorer, program, second, &walk);
            WriteWorld::Done done;
            if (!parts.cached(later, later.object(second), *walk.entry(), done)) return;
            ++proof.answered;
            compare(entryIs(*walk.entry()), later, done, laters.standardSet(laters.object(second)));
        } catch (const PathExplorer::PathFailure& e) {
            if (proof.failure.empty()) proof.failure = e.what();
        }
    }, 1u << 16);
    if (!all && proof.failure.empty()) proof.failure = "too many paths";
    proof.add(explorer.stats());
    proof.proven = proof.failure.empty();
    return proof;
}

WriteOnto runtimeWriteOnto() {
    return [](WriteWorld& w, WriteWorld::Object start, WriteWorld::Object receiver) { return runtime::writeUpChainOnto(w, start, receiver); };
}

ReadProof proveWriteOnto(const WriteOnto& walk, bool raw) {
    ReadProof proof;
    BVContext ctx(raw);
    const Node start = ctx.make_var("start", ReadWorld::kIdBits), receiver = ctx.make_var("receiver", ReadWorld::kIdBits);
    const Node program = ctx.make_var("program", 32);
    PathExplorer explorer(ctx, ctx.make_const(1, 1));
    const bool all = explorer.explore([&] {
        if (!proof.failure.empty()) return;
        try {
            WriteWorld ours(explorer, program, receiver), standards(explorer, program, receiver);
            const WriteWorld::Done got = walk(ours, ours.object(start), ours.object(receiver));
            const WriteWorld::Done want = standards.standardSetFrom(standards.object(start), standards.object(receiver), 0);
            if (proof.failure.empty()) proof.failure = apart("the walk", ours, got, want);
        } catch (const PathExplorer::PathFailure& e) {
            if (proof.failure.empty()) proof.failure = e.what();
        }
    }, 1u << 16);
    if (!all && proof.failure.empty()) proof.failure = "too many paths";
    proof.add(explorer.stats());
    proof.proven = proof.failure.empty();
    return proof;
}

}  // namespace bronze::check
