#include "check/prove_shape_upkeep.h"

namespace bronze::check {

using namespace brass::verify;
using runtime::TableChange;
using Node = PathExplorer::Node;

UpkeepWorld::UpkeepWorld(PathExplorer& explorer) : explorer_(explorer), ctx_(explorer.context()) {
    changing_ = anyObject("changing");
    current_ = shapeBefore(changing_);
    about_ = var("about", 1);
    value_ = valueBefore(changing_);
}

Node UpkeepWorld::anyObject(const char* name) {
    const Node object = var(name);
    trusted(object);
    // A table of its own has one object.
    for (const Node other : objects_) {
        explorer_.assume(implies(both(ownTable(before(shapeBefore(object))), same(shapeBefore(object), shapeBefore(other))),
                                 same(object, other)));
    }
    objects_.push_back(object);
    return object;
}

Node UpkeepWorld::anyShape(const char* name) {
    const Node shape = var(name);
    trustedShape(shape);
    return shape;
}

void UpkeepWorld::trustedShape(Node shape) {
    const Says s = before(shape);
    explorer_.assume(ctx_.make_binary(BVOp::Ult, shape, num(kOld), 1));
    explorer_.assume(ctx_.make_binary(BVOp::Ult, s.generation, num(kOld), 1));
    explorer_.assume(implies(s.settled, s.table));
    explorer_.assume(implies(s.shared, both(s.settled, isnt(s.marked))));
    explorer_.assume(implies(s.readCached, s.table));
    // A store's entry is of a node or of a shared seal, and never of a
    // prototype's shape.
    explorer_.assume(implies(named(shape), both(isnt(s.marked), either(isnt(s.table), s.shared))));
}

void UpkeepWorld::trusted(Node object) {
    const Node shape = shapeBefore(object);
    trustedShape(shape);
    const Says s = before(shape);
    const Node above = shapeBefore(s.prototype);
    trustedShape(above);
    explorer_.assume(implies(s.leads, before(above).marked));
    explorer_.assume(implies(s.leads, isnt(same(s.prototype, object))));
}

UpkeepWorld::Says UpkeepWorld::before(Node shape) {
    const auto bit = [&](const char* what) { return ctx_.make_uf(what, {shape}, 1); };
    const auto word = [&](const char* what) { return ctx_.make_uf(what, {shape}, kBits); };
    return {bit("holds"), bit("accessor"), word("slot"),    bit("writable"), bit("leads"),       word("prototype"),
            bit("table"), bit("shared"),   bit("settled"), bit("marked"),   bit("read_cached"), word("generation")};
}

UpkeepWorld::Says UpkeepWorld::picked(Node c, const Says& a, const Says& b) {
    return {pick(c, a.holds, b.holds),   pick(c, a.accessor, b.accessor), pick(c, a.slot, b.slot),
            pick(c, a.writable, b.writable), pick(c, a.leads, b.leads),   pick(c, a.prototype, b.prototype),
            pick(c, a.table, b.table),   pick(c, a.shared, b.shared),     pick(c, a.settled, b.settled),
            pick(c, a.marked, b.marked), pick(c, a.readCached, b.readCached), pick(c, a.generation, b.generation)};
}

UpkeepWorld::Says UpkeepWorld::says(Node shape) {
    Says now = before(shape);
    for (const auto& [changed, to] : changes_) now = picked(same(shape, changed), to, now);
    return now;
}

Node UpkeepWorld::keySame(const Says& a, const Says& b) {
    return both(same(a.holds, b.holds), implies(a.holds, both(same(a.accessor, b.accessor), same(a.slot, b.slot))));
}

Node UpkeepWorld::readsSame(const Says& a, const Says& b) {
    return both(keySame(a, b),
                both(same(a.leads, b.leads), implies(a.leads, same(a.prototype, b.prototype))));
}

void UpkeepWorld::edit(const std::function<void(Says&)>& change) {
    Says s = says(current_);
    change(s);
    set(current_, s);
}

SymBool UpkeepWorld::holdsFunction(Node slot) {
    // Asked of the slot the change is of.
    if (slot != changedSlot()) throw PathExplorer::PathFailure("asks of another slot");
    return truth(pick(about_, isFunction(value_), var("other_function", 1)));
}
Node UpkeepWorld::changedSlot() {
    if (slot_ == 0) slot_ = pick(about_, says(current_).slot, var("other_slot"));
    return slot_;
}

// -- what the heap does (runtime/upkeep_world.h) ---------------------------------

void UpkeepWorld::makeTable() {
    Says s = says(current_);
    s.table = num(1, 1);
    s.shared = s.settled = s.readCached = num(0, 1);
    s.generation = fresh();
    current_ = fresh();
    set(current_, s);
}
void UpkeepWorld::copyTable() {
    if (!holds(says(current_).table)) throw PathExplorer::PathFailure("copies the table of an object that has none");
    Says s = says(current_);
    s.shared = s.readCached = num(0, 1);
    s.generation = fresh();
    current_ = fresh();
    set(current_, s);
}
void UpkeepWorld::freshShape() {
    if (!holds(ownTable(says(current_)))) throw PathExplorer::PathFailure("takes the table of a shape with others at it");
    Says s = says(current_);
    s.readCached = num(0, 1);
    // The old shape has no table any more, and says nothing.
    const Node left = current_;
    Says none = s;
    none.holds = var("left_holds", 1);
    none.slot = var("left_slot");
    none.leads = var("left_leads", 1);
    none.table = none.shared = none.settled = num(0, 1);
    set(left, none);
    current_ = fresh();
    set(current_, s);
}
void UpkeepWorld::retireAnswers() {
    if (!holds(says(current_).table)) throw PathExplorer::PathFailure("retires the answers of an object with no table");
    edit([&](Says& s) { s.generation = fresh(); });
}
void UpkeepWorld::mark() {
    edit([&](Says& s) { s.marked = num(1, 1); });
}
void UpkeepWorld::makeMarkedNodes() {
    if (holds(says(current_).table)) throw PathExplorer::PathFailure("copies the nodes of a table");
    Says s = says(current_);
    s.marked = num(1, 1);
    current_ = fresh();
    set(current_, s);
}

// -- the changes -------------------------------------------------------------------

void UpkeepWorld::adds() {
    const Says s = says(current_);
    explorer_.assume(both(isnt(s.settled), implies(about_, isnt(s.holds))));  // extensible, and not there
    edit([&](Says& t) {
        t.holds = either(about_, t.holds);
        t.accessor = pick(about_, var("new_accessor", 1), t.accessor);
        t.slot = pick(about_, var("new_slot"), t.slot);
        t.writable = pick(about_, var("new_writable", 1), t.writable);
    });
}
void UpkeepWorld::removes() {
    explorer_.assume(both(isnt(before(shapeBefore(changing_)).settled), implies(about_, before(shapeBefore(changing_)).holds)));
    edit([&](Says& t) { t.holds = both(isnt(about_), t.holds); });
}
void UpkeepWorld::moves() {
    explorer_.assume(implies(about_, says(current_).holds));
    edit([&](Says& t) {
        t.accessor = pick(about_, isnt(t.accessor), t.accessor);
        t.slot = pick(about_, var("new_slot"), t.slot);
        t.writable = pick(about_, var("new_writable", 1), t.writable);
    });
}
void UpkeepWorld::refuses() {
    edit([&](Says& t) { t.writable = both(isnt(about_), t.writable); });
}
void UpkeepWorld::seals(bool frozen) {
    edit([&](Says& t) {
        if (frozen) t.writable = num(0, 1);
        t.settled = num(1, 1);
    });
}
void UpkeepWorld::takesPrototype() {
    explorer_.assume(isnt(before(shapeBefore(changing_)).settled));
    // The root it takes was made for the new prototype, which marked it.
    const Node above = anyObject("above");
    const Node leads = var("new_leads", 1);
    explorer_.assume(both(isnt(same(above, changing_)), implies(leads, before(shapeBefore(above)).marked)));
    edit([&](Says& t) {
        t.leads = leads;
        t.prototype = above;
    });
}
void UpkeepWorld::takesEdge() {
    const Says from = says(current_);
    explorer_.assume(both(isnt(from.table), implies(about_, isnt(from.holds))));
    // There before or not, a child carries its parent's mark and says the same
    // of every other name.
    const Node child = anyShape("child");
    const Says to = before(child);
    explorer_.assume(both(isnt(to.table), same(to.marked, from.marked)));
    explorer_.assume(pick(about_, both(to.holds, both(same(to.leads, from.leads), same(to.prototype, from.prototype))), saysSame(to, from)));
    current_ = child;
}
void UpkeepWorld::takesSameEdge() {
    const Says from = says(current_);
    explorer_.assume(isnt(from.table));
    const Node child = anyShape("child");
    const Says to = before(child);
    explorer_.assume(both(both(isnt(to.table), same(to.marked, from.marked)), saysSame(to, from)));
    current_ = child;
}
void UpkeepWorld::takesSharedSeal(bool frozen) {
    const Says from = says(current_);
    const Node seal = anyShape("seal");
    const Says to = before(seal);
    explorer_.assume(both(to.shared, readsSame(to, from)));
    explorer_.assume(frozen ? isnt(to.writable) : same(to.writable, from.writable));
    current_ = seal;
}
void UpkeepWorld::stores() { value_ = pick(about_, var("new_value"), value_); }
void UpkeepWorld::storesByEntry() {
    explorer_.assume(named(current_));
    stores();
}

// -- what is trusted ---------------------------------------------------------------

std::string UpkeepWorld::broken() {
    const Node shape = anyShape("any_shape");
    const Node object = anyObject("any"), other = anyObject("another");
    const Says was = before(shape), is = says(shape);
    const Node here = same(shapeNow(object), shape);
    if (!holds(implies(either(isnt(was.table), was.settled),
                       both(saysSame(was, is), both(same(was.table, is.table), same(was.settled, is.settled)))))) {
        return "a node or a settled table says something else";
    }
    if (!holds(implies(both(was.readCached, here), both(both(is.readCached, is.table), readsSame(was, is))))) {
        return "a table a read's entry names says something else";
    }
    if (!holds(implies(both(both(was.table, here), both(was.holds, same(was.generation, is.generation))), keySame(was, is)))) {
        return "a table's generation stands and its key names something else";
    }
    if (!holds(implies(named(shape), both(isnt(is.marked), either(isnt(is.table), is.shared))))) {
        return "a store's entry names the shape of a prototype, or an open table";
    }
    const Says at = before(shapeBefore(object)), now = says(shapeNow(object));
    const Node held = valueBefore(object), holdsNow = pick(same(object, changing_), value_, held);
    if (!moved_) {
        if (!holds(implies(at.marked, both(now.marked, saysSame(at, now))))) return "a prototype changes and the epoch stands";
        if (!holds(implies(both(at.marked, both(at.holds, isFunction(held))), same(held, holdsNow)))) {
            return "a prototype's function changes and the epoch stands";
        }
    }
    if (!holds(implies(both(ownTable(now), same(shapeNow(object), shapeNow(other))), same(object, other)))) {
        return "two objects have one table";
    }
    for (const Says& s : {is, now}) {
        if (!holds(both(implies(s.shared, both(s.settled, isnt(s.marked))), implies(s.settled, s.table)))) {
            return "a shared shape is open, or marked";
        }
    }
    if (!holds(implies(now.leads, says(shapeNow(now.prototype)).marked))) return "a prototype's shape is not marked";
    return {};
}

UpkeepParts runtimeUpkeep() {
    using W = UpkeepWorld;
    return {
        [](W& w, TableChange change) { runtime::readyTable(w, change); },
        [](W& w) { runtime::readyPrototypeChange(w); },
        [](W& w) { runtime::becomePrototype(w); },
        [](W& w) { runtime::readyNodeAdd(w); },
        [](W& w, Node slot) { runtime::readyOverwrite(w, slot); },
        [](W& w) -> bool { return runtime::maySealShared(w); },
    };
}

OperatorProof proveShapeUpkeep(const UpkeepParts& parts, bool raw) {
    using W = UpkeepWorld;
    struct Step {
        const char* name;
        std::function<void(W&)> run;
    };
    const auto table = [&](TableChange change, void (W::*then)()) {
        return [&parts, change, then](W& w) {
            parts.readyTable(w, change);
            (w.*then)();
        };
    };
    const auto seal = [&](bool frozen) {
        return [&parts, frozen](W& w) {
            if (parts.maySealShared(w)) return w.takesSharedSeal(frozen);
            parts.readyTable(w, frozen ? TableChange::Refuse : TableChange::Attributes);
            w.seals(frozen);
        };
    };
    const Step steps[] = {
        {"a name added to a table", table(TableChange::Add, &W::adds)},
        {"a name removed", table(TableChange::Remove, &W::removes)},
        {"a name made an accessor, or a value", table(TableChange::Move, &W::moves)},
        {"a name made read-only", table(TableChange::Refuse, &W::refuses)},
        {"a name's other attributes", [&](W& w) { parts.readyTable(w, TableChange::Attributes); }},
        {"an object sealed", seal(false)},
        {"an object frozen", seal(true)},
        {"another prototype", [&](W& w) {
             parts.readyPrototypeChange(w);
             w.takesPrototype();
         }},
        {"an object made a prototype", [&](W& w) { parts.becomePrototype(w); }},
        {"a name added on the tree", [&](W& w) {
             parts.readyNodeAdd(w);
             w.takesEdge();
         }},
        {"a slot that takes any value from now on", [](W& w) { w.takesSameEdge(); }},
        {"a value stored", [&](W& w) {
             parts.readyOverwrite(w, w.changedSlot());
             w.stores();
         }},
        {"a value stored by an entry", [](W& w) { w.storesByEntry(); }},
    };
    OperatorProof proof;
    for (const Step& step : steps) {
        BVContext ctx(raw);
        PathExplorer explorer(ctx, ctx.make_const(1, 1));
        uint32_t ends = 0;
        const bool all = explorer.explore([&] {
            if (!proof.failure.empty()) return;
            // What the change takes for granted may rule the path out.
            const auto happens = [&] { return !explorer.impossible(explorer.pathCondition()); };
            std::string what;
            try {
                W w(explorer);
                step.run(w);
                if (!happens()) return;
                ++ends;
                what = w.broken();
            } catch (const PathExplorer::PathFailure& e) {
                what = e.what();
            }
            if (!what.empty() && happens()) proof.failure = what;
        }, 1u << 14);
        if (!all && proof.failure.empty()) proof.failure = "too many paths";
        if (ends == 0 && proof.failure.empty()) proof.failure = "cannot happen";
        proof.add(explorer.stats());
        if (!proof.failure.empty()) {
            proof.failure = std::string(step.name) + ": " + proof.failure;
            break;
        }
    }
    proof.proven = proof.failure.empty();
    return proof;
}

}  // namespace bronze::check
