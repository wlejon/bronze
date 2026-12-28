#include "check/prove_property_read.h"

#include "abi/bronze_abi.h"

#include <utility>

namespace bronze::check {

using namespace brass::verify;
using Node = PathExplorer::Node;

namespace {
constexpr uint32_t kRankBits = 2;
static_assert(ReadWorld::kLinks < 1u << kRankBits);
}  // namespace

ReadWorld::ReadWorld(PathExplorer& explorer, Node program, Node receiver, const ReadWorld* earlier)
    : explorer_(explorer), ctx_(explorer.context()), values_(explorer), program_(program), receiver_(receiver), earlier_(earlier) {}

// A function of `of` and the time: this world's, or the first.
Node ReadWorld::at(const char* what, std::vector<Node> of, uint32_t width, bool now) {
    // Of nothing but the time: still of a variable, by which the explorer sees
    // which facts bear on which.
    if (of.empty()) of.push_back(program_);
    of.push_back(ctx_.make_const(now && earlier_ ? 1 : 0, 1));
    return ctx_.make_uf(what, of, width);
}

Node ReadWorld::kindIs(Node object, Kind kind) {
    return ctx_.make_binary(BVOp::Eq, ctx_.make_uf("kind", {object}, 2), ctx_.make_const(static_cast<uint64_t>(kind), 2), 1);
}

// No dictionary, or a sealed one.
Node ReadWorld::settled(Node shape, bool now) {
    return either(isnt(at("dictionary", {shape}, 1, now)), at("sealed", {shape}, 1, now));
}

// `shape` says of the key, now, what `earlierShape` did at the first time.
Node ReadWorld::says(Node shape, Node earlierShape) {
    const auto unchanged = [&](const char* what, uint32_t width) {
        return ctx_.make_binary(BVOp::Eq, at(what, {shape}, width), at(what, {earlierShape}, width, false), 1);
    };
    return both(unchanged("holds", 1), both(unchanged("accessor", 1), both(unchanged("slot", kIdBits), both(unchanged("leads", 1), unchanged("prototype", kIdBits)))));
}

Node ReadWorld::saysWritable(Node shape, Node earlierShape) {
    return ctx_.make_binary(BVOp::Eq, at("writable", {shape}, 1), at("writable", {earlierShape}, 1, false), 1);
}

// `shape` holds the key, a plain property at `slot`.
Node ReadWorld::saysPlain(Node shape, Node slot) {
    return both(both(at("holds", {shape}, 1), at("writable", {shape}, 1)),
                both(isnt(at("accessor", {shape}, 1)), ctx_.make_binary(BVOp::Eq, at("slot", {shape}, kIdBits), slot, 1)));
}

Node ReadWorld::Object::value() const {
    BVContext& c = world->ctx_;
    return c.make_concat(c.make_const(uint64_t{BRONZE_ABI_TAG_OBJECT} << (BRONZE_ABI_VALUE_TAG_SHIFT - kIdBits), 64 - kIdBits), node);
}

ReadWorld::Shape ReadWorld::shapeOf(Object o) {
    const Node shape = at("shape", {o.node}, kIdBits);
    const Node proto = at("prototype", {shape}, kIdBits);
    const Node leads = at("leads", {shape}, 1);
    // Chains end.
    const auto rank = [&](Node object) { return at("rank", {object}, kRankBits); };
    explorer_.assume(either(isnt(leads), ctx_.make_binary(BVOp::Ult, rank(proto), rank(o.node), 1)));
    explorer_.assume(ctx_.make_binary(BVOp::Ule, rank(o.node), ctx_.make_const(kLinks, kRankBits), 1));
    // What becomes a prototype.
    const Node beside = kindIs(proto, Kind::Beside);
    explorer_.assume(either(isnt(both(leads, beside)), at("hazard", {}, 1)));
    const Node link = at("shape", {proto}, kIdBits);
    explorer_.assume(either(isnt(leads), either(at("dictionary", {link}, 1), at("marked", {link}, 1))));
    if (writes_) {
        explorer_.assume(either(isnt(leads), at("marked", {link}, 1)));
        explorer_.assume(either(at("extensible", {shape}, 1), at("dictionary", {shape}, 1)));
        explorer_.assume(isnt(ctx_.make_binary(BVOp::Eq, at("epoch", {}, kIdBits), ctx_.make_const((uint64_t{1} << kIdBits) - 1, kIdBits), 1)));
    }
    if (earlier_) {
        // The shape says what it did.
        Node kept = settled(shape, false);
        if (earlier_->noted_) kept = either(kept, ctx_.make_binary(BVOp::Eq, shape, *earlier_->noted_, 1));
        explorer_.assume(either(isnt(kept), says(shape, shape)));
        // The link does, while the epoch stands.
        const Node was = at("shape", {o.node}, kIdBits, false);
        const Node watched = either(at("marked", {was}, 1, false),
                                    both(at("dictionary", {was}, 1, false), at("sealed", {was}, 1, false)));
        const Node stands = ctx_.make_binary(BVOp::Eq, at("epoch", {}, kIdBits), at("epoch", {}, kIdBits, false), 1);
        explorer_.assume(either(isnt(both(stands, watched)), says(shape, was)));
        if (writes_) {
            const Node plain = either(isnt(at("dictionary", {shape}, 1, false)), at("shared", {shape}, 1, false));
            explorer_.assume(either(isnt(plain), saysWritable(shape, shape)));
            explorer_.assume(either(isnt(both(stands, at("marked", {was}, 1, false))), saysWritable(shape, was)));
            // A shape of the tree stays one.
            explorer_.assume(either(at("dictionary", {shape}, 1, false), isnt(at("dictionary", {shape}, 1))));
        }
    }
    return {{this, shape}};
}

SymBool ReadWorld::own(Shape s, Own& out) {
    out.slot = {this, at("slot", {s.node}, kIdBits)};
    out.accessor = truth(at("accessor", {s.node}, 1));
    if (writes_) out.writable = truth(at("writable", {s.node}, 1));
    return truth(at("holds", {s.node}, 1));
}
SymValue ReadWorld::slotValue(Object o, Word slot) { return values_.value(at("held", {o.node, slot.node}, 64)); }
SymValue ReadWorld::prototype(Shape s) {
    return values_.value(ctx_.make_ite(at("leads", {s.node}, 1), object(at("prototype", {s.node}, kIdBits)).value(),
                                       ctx_.make_const(BRONZE_ABI_NULL_BITS, 64)));
}
SymValue ReadWorld::undefined() { return values_.value(ctx_.make_const(BRONZE_ABI_UNDEFINED_BITS, 64)); }

SymBool ReadWorld::linkIsExotic(SymValue v) {
    // A String wrapper is told from another object only once the hazard is set.
    return truth(either(kindIs(asObject(v).node, Kind::Shapeless), both(kindIs(asObject(v).node, Kind::Beside), at("hazard", {}, 1))));
}
SymBool ReadWorld::linkHasShape(SymValue v) {
    return truth(either(kindIs(asObject(v).node, Kind::Shaped), kindIs(asObject(v).node, Kind::Beside)));
}
SymBool ReadWorld::linkCacheable(Shape s) { return truth(either(settled(s.node), at("marked", {s.node}, 1))); }
SymBool ReadWorld::receiverCacheable(Shape s) { return truth(either(settled(s.node), at("roomy", {s.node}, 1))); }

SymValue ReadWorld::callGetterOn(SymValue getter, Node receiver) {
    ++calls_;
    return values_.value(at("called", {getter.bits, receiver}, 64));
}
SymValue ReadWorld::rest(SymValue link) {
    ++calls_;
    return values_.value(at("link_get", {asObject(link).node, receiver_}, 64));
}
void ReadWorld::tooDeep() { throw PathExplorer::PathFailure("walks past the end of a chain"); }

void ReadWorld::found(Object start, Object holder, uint32_t depth, const Own& own) {
    if (onFound) onFound(*this, start, holder, depth, own);
}
SymValue ReadWorld::nowhere(Object start) {
    if (onNowhere) onNowhere(*this, start);
    return undefined();
}

void ReadWorld::leave(Object start, Word slot, uint32_t depth, bool note) {
    const Shape shape = shapeOf(start);
    entry_ = Entry{shape, slot, depth, epoch()};
    // A dictionary out of room is not kept track of.
    if (note && receiverCacheable(shape)) noted_ = shape.node;
}

SymValue ReadWorld::standardGet(Object o, uint32_t links) {
    if (links > kLinks) tooDeep();
    // 1. Let desc be ? O.[[GetOwnProperty]](P).
    const Shape shape = shapeOf(o);
    Own desc;
    const bool present = own(shape, desc);
    // 2. If desc is undefined, then
    if (!present) {
        // a. Let parent be ? O.[[GetPrototypeOf]]().
        const SymValue parent = prototype(shape);
        // b. If parent is null, return undefined.
        if (parent.isNull()) return undefined();
        // c. Return ? parent.[[Get]](P, Receiver): this again, for an
        //    ordinary object; any other has one of its own.
        if (isKind(asObject(parent).node, Kind::Shaped)) return standardGet(asObject(parent), links + 1);
        return rest(parent);
    }
    // 3. If IsDataDescriptor(desc) is true, return desc.[[Value]].
    if (!desc.accessor) return slotValue(o, desc.slot);
    // 4. Assert: IsAccessorDescriptor(desc) is true.
    // 5. Let getter be desc.[[Get]].
    const SymValue getter = slotValue(o, desc.slot);
    // 6. If getter is undefined, return undefined.
    if (getter.isUndefined()) return undefined();
    // 7. Return ? Call(getter, Receiver).
    return callGetter(getter);
}

ReadParts runtimeRead() {
    return {
        [](ReadWorld& w, ReadWorld::Object start) { return runtime::readUpChain(w, start); },
        [](ReadWorld& w, ReadWorld::Object start, ReadWorld::Object holder, uint32_t depth, const ReadWorld::Own& own) {
            if (!runtime::foundIsCacheable(w, start, holder, depth)) return;
            w.leave(start, own.slot, own.accessor ? depth | BRONZE_ABI_IC_DEPTH_ACCESSOR_FLAG : depth);
        },
        [](ReadWorld& w, ReadWorld::Object start) {
            if (runtime::nowhereIsCacheable(w, start)) w.leave(start, {}, BRONZE_ABI_IC_DEPTH_ABSENT_FLAG);
        },
        [](ReadWorld& w, ReadWorld::Object receiver, const ReadWorld::Entry& e, SymValue& out) {
            return runtime::readThroughEntry(w, receiver, e, out);
        },
    };
}

ReadProof provePropertyRead(const ReadParts& parts, bool raw) {
    ReadProof proof;
    BVContext ctx(raw);
    const Node first = ctx.make_var("first", ReadWorld::kIdBits), second = ctx.make_var("second", ReadWorld::kIdBits);
    const Node firstThis = ctx.make_var("first_this", ReadWorld::kIdBits), secondThis = ctx.make_var("second_this", ReadWorld::kIdBits);
    const Node program = ctx.make_var("program", 32);
    PathExplorer explorer(ctx, ctx.make_const(1, 1));
    const auto compare = [&](const char* which, SymValue got, ReadWorld& ours, SymValue want, ReadWorld& standards) {
        if (!proof.failure.empty()) return;
        if (ours.calls() != standards.calls()) proof.failure = std::string(which) + " runs other code than the standard's";
        else if (!ours.values().sameBits(got, want)) proof.failure = std::string(which) + " answers something else than the standard's";
    };
    const bool all = explorer.explore([&] {
        if (!proof.failure.empty()) return;
        try {
            ReadWorld walk(explorer, program, firstThis);
            walk.onFound = parts.found;
            walk.onNowhere = parts.nowhere;
            ReadWorld walked(explorer, program, firstThis);
            const SymValue got = parts.walk(walk, walk.object(first));
            compare("the walk", got, walk, walked.standardGet(walked.object(first)), walked);
            if (!walk.entry()) return;
            ++proof.left;
            ReadWorld later(explorer, program, secondThis, &walk);
            ReadWorld laters(explorer, program, secondThis, &walk);
            SymValue out;
            if (!parts.cached(later, later.object(second), *walk.entry(), out)) return;
            ++proof.answered;
            compare("an entry", out, later, laters.standardGet(laters.object(second)), laters);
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
