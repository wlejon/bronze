#pragma once

#include "check/path_explorer.h"
#include "check/prove_operators.h"
#include "runtime/shape_upkeep.h"

#include <functional>
#include <string>
#include <vector>

namespace bronze::check {

// What the caches trust an object's shape to say (runtime/shape_upkeep.h) stays
// true whatever is done to any object, by induction over what is done.
//
// Objects and shapes are any at all, for which what the caches trust holds. One
// object changes, through the runtime's own templates; then what is trusted is
// asked of any object, any shape and any one key again:
//   - a node of the tree, or a settled table, says the same as before;
//   - so does a table noted as read through an entry, for any object still at it;
//   - while the epoch stands, so does any object whose shape was marked, which
//     still is, and a function in its slot is the same one;
//   - a shape a store's entry names is not marked;
//   - a table's generation stands only while the keys it has name the same;
//   - a table that is not shared has one object; a prototype's shape is marked.
class UpkeepWorld {
public:
    using Node = PathExplorer::Node;
    static constexpr uint32_t kBits = 5;
    struct Shape {
        Node node = 0;
    };
    // What a shape says of the one key asked about, and of itself.
    struct Says {
        Node holds, accessor, slot, writable, leads, prototype;
        Node table, shared, settled, marked, readCached, generation;
    };

    explicit UpkeepWorld(PathExplorer& explorer);

    // What the runtime's templates ask of the object that changes.
    Shape shape() const { return {current_}; }
    SymBool isTable(Shape s) { return truth(says(s.node).table); }
    SymBool settled(Shape s) { return truth(says(s.node).settled); }
    SymBool readCached(Shape s) { return truth(says(s.node).readCached); }
    SymBool marked(Shape s) { return truth(says(s.node).marked); }
    SymBool holdsFunction(Node slot);
    void moveEpoch() { moved_ = true; }
    void makeTable();
    void copyTable();
    void freshShape();
    void retireAnswers();
    void mark();
    void makeMarkedNodes();

    // What is done once the object is ready: to the key asked about or to
    // another.
    Node changedSlot();
    void adds();
    void removes();
    void moves();
    void refuses();
    void seals(bool frozen);
    void takesPrototype();
    void takesEdge();
    void takesSameEdge();  // to a node that says the same: a slot generalized
    void takesSharedSeal(bool frozen);
    void stores();         // through the runtime
    void storesByEntry();  // by a cached entry, if one names the shape

    // Whether what the caches trust still holds; if not, what does not.
    std::string broken();

private:
    using BVOp = brass::verify::BVOp;
    Node num(uint64_t v, uint32_t width = kBits) { return ctx_.make_const(v, width); }
    Node var(const std::string& name, uint32_t width = kBits) { return ctx_.make_var(name, width); }
    Node same(Node a, Node b) { return ctx_.make_binary(BVOp::Eq, a, b, 1); }
    Node both(Node a, Node b) { return ctx_.make_binary(BVOp::And, a, b, 1); }
    Node either(Node a, Node b) { return ctx_.make_binary(BVOp::Or, a, b, 1); }
    Node isnt(Node a) { return ctx_.make_unary(BVOp::Not, a, 1); }
    Node implies(Node a, Node b) { return either(isnt(a), b); }
    Node pick(Node c, Node a, Node b) { return ctx_.make_ite(c, a, b); }
    SymBool truth(Node n) { return {&explorer_, n}; }
    bool holds(Node claim) { return truth(claim); }

    Says before(Node shape);
    Says says(Node shape);
    Says picked(Node c, const Says& a, const Says& b);
    // What the key is and where.
    Node keySame(const Says& a, const Says& b);
    // As a read's entry sees it: what the key is and where, and the prototype.
    Node readsSame(const Says& a, const Says& b);
    Node saysSame(const Says& a, const Says& b) { return both(readsSame(a, b), implies(a.holds, same(a.writable, b.writable))); }
    Node ownTable(const Says& s) { return both(s.table, isnt(s.shared)); }
    Node shapeBefore(Node object) { return ctx_.make_uf("shape", {object}, kBits); }
    Node shapeNow(Node object) { return pick(same(object, changing_), current_, shapeBefore(object)); }
    Node anyObject(const char* name);
    Node anyShape(const char* name);
    // Object and shape as they were, with what was trusted of them.
    void trusted(Node object);
    void trustedShape(Node shape);
    Node named(Node shape) { return ctx_.make_uf("store_names", {shape}, 1); }
    Node valueBefore(Node object) { return ctx_.make_uf("held", {object}, kBits); }
    Node isFunction(Node value) { return ctx_.make_uf("function", {value}, 1); }

    void set(Node shape, const Says& s) { changes_.push_back({shape, s}); }
    void edit(const std::function<void(Says&)>& change);
    Node fresh() { return num(kOld + used_++); }

    // Shapes from here on are made by the change.
    static constexpr uint64_t kOld = 24;

    PathExplorer& explorer_;
    brass::verify::BVContext& ctx_;
    std::vector<std::pair<Node, Says>> changes_;  // the newest last
    Node changing_ = 0;
    Node current_ = 0;
    Node about_ = 0;  // the change is of the key asked about
    Node value_ = 0;  // what the object's slot for it holds now
    Node slot_ = 0;   // the slot a store is to, once asked
    bool moved_ = false;
    uint32_t used_ = 0;
    std::vector<Node> objects_;
};

// What the runtime does before each change.
struct UpkeepParts {
    std::function<void(UpkeepWorld&, runtime::TableChange)> readyTable;
    std::function<void(UpkeepWorld&)> readyPrototypeChange;
    std::function<void(UpkeepWorld&)> becomePrototype;
    std::function<void(UpkeepWorld&)> readyNodeAdd;
    std::function<void(UpkeepWorld&, UpkeepWorld::Node)> readyOverwrite;
    std::function<bool(UpkeepWorld&)> maySealShared;
};
UpkeepParts runtimeUpkeep();
OperatorProof proveShapeUpkeep(const UpkeepParts& parts, bool raw = false);

}  // namespace bronze::check
