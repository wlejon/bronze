#pragma once

#include "check/operator_world.h"
#include "check/prove_operators.h"
#include "runtime/property_read.h"

#include <functional>
#include <optional>

namespace bronze::check {

// Reading a named property against ECMA-262: the runtime's walk and its caches,
// then what compiled code makes of them.
//
// The world a read up a prototype chain is proven in (runtime/property_read.h),
// and 10.1.8.1's own steps over the same objects.
//
// Objects are any at all: which shape each has, what a shape says of the key,
// its prototype, what a slot holds, whether a shape is a dictionary, sealed,
// or marked as a prototype's, are uninterpreted functions of the object or the
// shape and of the time asked. There are two times. The runtime walks a chain
// at the first and may leave an entry; at the second, with any other receiver
// and after anything the program did meanwhile, a read may be answered from it.
// What ties the two together is only what the caches' upkeep promises, each a
// fact the world states where it is used:
//   - a shape that is no dictionary, or is one sealed or frozen, says the same
//     of the key for good, and names the same prototype; so does a dictionary
//     noted as read through an entry, for as long as an object is at it;
//   - while the prototype epoch stands, so does every link whose shape is
//     marked as a prototype's, or is a sealed or frozen dictionary;
//   - an object made a prototype has its shape marked, unless that is a
//     dictionary, and one that answers some keys beside its shape (a typed
//     array, a String wrapper) sets the hazard.
// Chains have an end, at most kLinks up.
class ReadWorld {
public:
    using Node = PathExplorer::Node;
    using Value = SymValue;

    // A term compared for being the same.
    struct Word {
        ReadWorld* world = nullptr;
        Node node = 0;
        SymBool operator==(const Word& o) const { return world->same(node, o.node); }
    };
    struct Object : Word {
        Node value() const;  // as a Value
    };
    struct Shape : Word {};
    using SlotNumber = Word;
    struct Own {
        Word slot;
        SymBool accessor;
        SymBool writable;  // told apart only where writes are proven
    };
    struct Entry {
        Shape cached_shape;
        Word cached_slot;
        uint32_t cached_depth = 0;
        Word cached_epoch;
        bool isRealShape() const { return true; }
    };
    static constexpr uint32_t kLinks = 2;
    // Objects, shapes and slots are named by few bits: a path speaks of fewer of
    // each than there are names, so what holds of these holds of any.
    static constexpr uint32_t kIdBits = 6;

    // `program`: what the facts of no one object are of. `earlier`: the world of
    // the first time, for one of the second.
    ReadWorld(PathExplorer& explorer, Node program, Node receiver, const ReadWorld* earlier = nullptr);

    // What the runtime's templates ask of their world.
    uint32_t depthLimit() const { return kLinks; }
    Shape shapeOf(Object o);
    bool hasShape(Shape) const { return true; }
    SymBool sameObject(Object a, Object b) { return a == b; }
    SymBool own(Shape s, Own& out);
    SymValue slotValue(Object o, Word slot);
    SymValue prototype(Shape s);
    SymBool isObject(SymValue v) { return v.isObject(); }
    SymBool isUndefined(SymValue v) { return v.isUndefined(); }
    SymValue undefined();
    SymBool linkIsProxy(SymValue v) { return isKind(asObject(v).node, Kind::Proxy); }
    SymBool linkIsExotic(SymValue v);
    SymBool linkHasShape(SymValue v);
    Object asObject(SymValue v) { return object(ctx_.make_extract(v.bits, kIdBits - 1, 0)); }
    SymBool hazard() { return truth(at("hazard", {}, 1)); }
    Word epoch() { return {this, at("epoch", {}, kIdBits)}; }
    SymBool linkCacheable(Shape s);
    SymBool closedOrShaped(Shape s) { return truth(settled(s.node)); }
    SymBool receiverCacheable(Shape s);
    SymBool marked(Shape s) { return truth(at("marked", {s.node}, 1)); }
    SymBool isDictionary(Shape s) { return truth(at("dictionary", {s.node}, 1)); }
    SymValue callGetter(SymValue getter) { return callGetterOn(getter, receiver_); }
    SymValue callGetterOn(SymValue getter, Node receiver);
    SymValue rest(SymValue link);
    SymValue nowhere(Object start);
    void found(Object start, Object holder, uint32_t depth, const Own& own);
    [[noreturn]] void tooDeep();

    // Leaving an entry, which notes a dictionary as read through one.
    void leave(Object start, Word slot, uint32_t depth, bool note = true);
    // What `found` and `nowhere` are to do besides.
    std::function<void(ReadWorld&, Object, Object, uint32_t, const Own&)> onFound;
    std::function<void(ReadWorld&, Object)> onNowhere;
    const std::optional<Entry>& entry() const noexcept { return entry_; }

    // OrdinaryGet(O, P, Receiver).
    SymValue standardGet(Object o, uint32_t links = 0);

    Object object(Node id) { return {{this, id}}; }
    // How often the program's code was run, or another object's own [[Get]].
    uint32_t calls() const noexcept { return calls_; }
    OperatorWorld& values() noexcept { return values_; }

protected:
    enum class Kind { Shaped, Beside, Shapeless, Proxy };

    Node at(const char* what, std::vector<Node> of, uint32_t width, bool now = true);
    SymBool truth(Node n) { return SymBool{&explorer_, n}; }
    SymBool same(Node a, Node b) { return truth(ctx_.make_binary(brass::verify::BVOp::Eq, a, b, 1)); }
    SymBool isKind(Node object, Kind kind) { return truth(kindIs(object, kind)); }
    Node kindIs(Node object, Kind kind);
    Node settled(Node shape, bool now = true);
    Node both(Node a, Node b) { return ctx_.make_binary(brass::verify::BVOp::And, a, b, 1); }
    Node either(Node a, Node b) { return ctx_.make_binary(brass::verify::BVOp::Or, a, b, 1); }
    Node isnt(Node a) { return ctx_.make_unary(brass::verify::BVOp::Not, a, 1); }
    Node says(Node shape, Node earlierShape);
    Node saysWritable(Node shape, Node earlierShape);
    Node saysPlain(Node shape, Node slot);

    PathExplorer& explorer_;
    brass::verify::BVContext& ctx_;
    OperatorWorld values_;
    Node program_;
    Node receiver_;
    const ReadWorld* earlier_;
    std::optional<Entry> entry_;
    std::optional<Node> noted_;
    uint32_t calls_ = 0;
    bool writes_ = false;
};

// The parts of a read: the walk; whether to leave an entry for what it found,
// or did not; and the read an entry answers.
struct ReadParts {
    std::function<SymValue(ReadWorld&, ReadWorld::Object)> walk;
    std::function<void(ReadWorld&, ReadWorld::Object, ReadWorld::Object, uint32_t, const ReadWorld::Own&)> found;
    std::function<void(ReadWorld&, ReadWorld::Object)> nowhere;
    std::function<bool(ReadWorld&, ReadWorld::Object, const ReadWorld::Entry&, SymValue&)> cached;
};
ReadParts runtimeRead();

struct ReadProof : OperatorProof {
    uint32_t left = 0;      // paths that left an entry
    uint32_t answered = 0;  // paths on which it answered a later read

    void join(const ReadProof& part) {
        OperatorProof::join(part);
        left += part.left;
        answered += part.answered;
    }
};
ReadProof provePropertyRead(const ReadParts& parts, bool raw = false);

// A compiled function of one parameter that returns a named property of it: its
// inline test, and the stub and the thread's table behind that, return what the
// standard's read does, for every value. An entry of the site or the table that
// names the shape of the receiver stands for what the first proof shows of it;
// a call of the runtime, for the read itself. `Length`: the property is
// `length`, which an Array and a String answer from their headers.
enum class ReadKey { Named, Length };
ReadProof proveCompiledRead(const brass::Function& mir, size_t firstSourceParam, ReadKey key = ReadKey::Named);

}  // namespace bronze::check
