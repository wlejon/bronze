#include "check/prove_element_table.h"

#include <iterator>
#include <string>

namespace bronze::check {

using namespace brass::verify;
using Node = PathExplorer::Node;

TableWorld::TableWorld(PathExplorer& explorer) : explorer_(explorer), ctx_(explorer.context()) {}

TableWorld::Index TableWorld::homeOf(Word shape, Word witness) {
    return {{this, ctx_.make_uf("home", {shape.node, witness.node}, kBits)}, 0};
}
TableWorld::Index TableWorld::beside(const Index& i) {
    return {{this, ctx_.make_binary(BVOp::Xor, i.node, num(1), kBits)}, 1 - i.way};
}

// A copy that stays: the string itself, if it does, or another. None is made
// once enough are.
bool TableWorld::keep(Word live, Word& kept) {
    const std::string copy = "copy" + std::to_string(kept_++);
    if (!truth(ctx_.make_var(copy + "_made", 1))) return false;
    kept = any(copy.c_str());
    explorer_.assume(both(isnt(sameNode(kept.node, num(0))),
                          both(isnt(movable(kept.node)), sameNode(text(kept.node), text(live.node)))));
    return true;
}

// What a string at an address spells: the same for good, if it never moves.
Node TableWorld::text(Node string) {
    const auto at = [&](uint64_t time) { return ctx_.make_uf("text", {string, num(time, 1)}, kBits); };
    if (now_ != 0) explorer_.assume(either(movable(string), sameNode(at(0), at(now_))));
    return at(now_);
}

Node TableWorld::named(Node kind, Node bits, Node string) {
    return ctx_.make_ite(sameNode(kind, num(kString, 2)), ctx_.make_uf("name_of_text", {text(string)}, kBits),
                         ctx_.make_uf("name_of", {kind, bits}, kBits));
}

TableWorld::Value TableWorld::anyKey(const char* name) {
    const Value v{any(name), ctx_.make_var(std::string(name) + "_kind", 2)};
    explorer_.assume(isnt(sameNode(v.kind, num(kEmpty, 2))));
    // A string is somewhere.
    explorer_.assume(either(isnt(sameNode(v.kind, num(kString, 2))), isnt(sameNode(v.node, num(0)))));
    return v;
}
Node TableWorld::nameOf(const Value& v) { return named(v.kind, v.node, v.node); }

TableWorld::Key TableWorld::keyOf(const Value& v) {
    const bool string = v.isString();
    return {{this, v.kind}, {this, string ? hash(text(v.node)) : v.node}, v, string};
}

TableWorld::Said TableWorld::foundFor(const Value& v, Word shape) { return {shape, nameOf(v), num(1, 1)}; }

Node TableWorld::asItShouldBe(const Entry& e, Node noted) {
    const Node string = sameNode(e.kind.node, num(kString, 2));
    const Node about = implies(e.ic.real, sameNode(e.ic.about, named(e.kind.node, e.witness.node, e.key.node)));
    const Node kept = both(isnt(sameNode(e.key.node, num(0))),
                           both(isnt(movable(e.key.node)), sameNode(e.witness.node, hash(text(e.key.node)))));
    const Node latched = isnt(sameNode(e.key_ident.node, num(0)));
    const Node ident = both(both(string, sameNode(text(e.key_ident.node), text(e.key.node))),
                            implies(movable(e.key_ident.node), noted));
    const Node something = both(about, both(implies(string, kept), implies(latched, ident)));
    const Node nothing = both(isnt(e.ic.real), isnt(latched));
    return ctx_.make_ite(sameNode(e.kind.node, num(kEmpty, 2)), nothing, something);
}

void TableWorld::anyRows() {
    for (int way = 0; way < 2; ++way) {
        const std::string row = "row" + std::to_string(way) + "_";
        const auto word = [&](const char* name, uint32_t width) { return any((row + name).c_str(), width); };
        rows_[way] = {.ic = {word("shape", kBits), word("about", kBits).node, word("real", 1).node},
                      .witness = word("witness", kBits),
                      .key = word("key", kBits),
                      .kind = word("kind", 2),
                      .key_ident = word("ident", kBits),
                      .hits = word("hits", 1).node,
                      .dictionary = word("dictionary", 1).node};
        noted_[way] = word("noted", 1).node;
    }
    explorer_.assume(asTheyShouldBe());
}
Node TableWorld::asTheyShouldBe() { return both(asItShouldBe(rows_[0], noted_[0]), asItShouldBe(rows_[1], noted_[1])); }

Node TableWorld::foundByCode(const Entry& e, const Value& v) {
    const Node others = both(sameNode(e.kind.node, v.kind), sameNode(e.witness.node, v.node));
    return ctx_.make_ite(sameNode(v.kind, num(kString, 2)), sameNode(e.key_ident.node, v.node), others);
}
Node TableWorld::speaksOf(const Entry& e, const Value& v) { return implies(e.ic.real, sameNode(e.ic.about, nameOf(v))); }

void TableWorld::sweep(const std::function<void(TableWorld&, const Index&)>& row) {
    for (int way = 0; way < 2; ++way) {
        if (truth(noted_[way])) row(*this, Index{any("swept"), way});
        noted_[way] = num(0, 1);
    }
}

TableParts runtimeTable() {
    using W = TableWorld;
    return {
        [](W& w, W::Shape shape, const W::Key& k, W::Index& at) { return runtime::findPair(w, shape, k, at); },
        [](W& w, const W::Index& at, const W::Key& k, W::Text live, const W::Said& filled) {
            runtime::installPair(w, at, k, live, filled);
        },
        [](W& w, W::Shape shape, const W::Key& k, W::Index& at) { return runtime::pointAtKey(w, shape, k, at); },
        [](W& w, const W::Index& at) { runtime::sweepIdent(w, at); },
        [](W& w, const W::Value& key) { return runtime::cellTakesKey(w, key); },
    };
}

OperatorProof proveElementTable(const TableParts& parts, bool raw) {
    OperatorProof proof;
    using W = TableWorld;
    struct Step {
        const char* name;
        std::function<void(W&)> run;
    };
    const auto must = [&](bool holds, const char* what) {
        if (!holds && proof.failure.empty()) proof.failure = what;
    };
    const Step steps[] = {
        {"generated code's reading of an entry", [&](W& w) {
             const W::Value key = w.anyKey("key");
             for (int way = 0; way < 2; ++way) {
                 const W::Entry& e = w.row({w.any("read"), way});
                 must(w.holds(w.implies(w.foundByCode(e, key), w.speaksOf(e, key))), "generated code finds another property's entry");
             }
         }},
        {"a lookup", [&](W& w) {
             const W::Value key = w.anyKey("key");
             const W::Shape shape = w.any("shape");
             W::Index at;
             if (!parts.find(w, shape, w.keyOf(key), at)) return;
             must(w.holds(w.speaksOf(w.row(at), key)), "a lookup finds another property's entry");
             must(w.row(at).ic.cached_shape == shape, "a lookup finds another shape's entry");
         }},
        {"a fill", [&](W& w) {
             const W::Value key = w.anyKey("key");
             // The key as a string, where the read has left it.
             const W::Value live = w.anyKey("live");
             const W::Key k = w.keyOf(key);
             if (k.isString && !(w.sameText(key, w.textOf(live)) && live.isString())) return;
             parts.install(w, w.anyIndex("bucket"), k, w.textOf(live), w.foundFor(key, w.any("shape")));
         }},
        {"a write's lookup", [&](W& w) {
             const W::Value key = w.anyKey("key");
             W::Index at;
             if (!parts.point(w, w.any("shape"), w.keyOf(key), at)) return;
             must(w.holds(w.speaksOf(w.row(at), key)), "a write's lookup gives another property's entry");
             // And the write says what it finds of the pair there.
             w.row(at).ic = w.foundFor(key, w.any("shape_after"));
         }},
        {"a collection", [&](W& w) {
             w.collected();
             w.sweep(parts.sweep);
         }},
        {"a site's cell", [&](W& w) {
             const W::Value kept = w.anyKey("key");
             if (!parts.cellTakes(w, kept)) return;
             const Node name = w.nameOf(kept);
             w.collected();
             w.sweep(parts.sweep);
             const W::Value later = w.anyKey("later");
             if (!(later == kept) || !(W::Word{&w, later.kind} == W::Word{&w, kept.kind})) return;
             must(W::Word{&w, name} == W::Word{&w, w.nameOf(later)}, "a site's cell answers for another property");
         }},
    };
    for (const Step& step : steps) {
        if (!proof.failure.empty()) break;
        BVContext ctx(raw);
        PathExplorer explorer(ctx, ctx.make_const(1, 1));
        const bool all = explorer.explore([&] {
            if (!proof.failure.empty()) return;
            W w(explorer);
            w.anyRows();
            step.run(w);
            must(w.holds(w.asTheyShouldBe()), "leaves an entry that is not of the property its key names");
        });
        if (!all && proof.failure.empty()) proof.failure = "too many paths";
        if (!proof.failure.empty()) proof.failure = std::string(step.name) + ": " + proof.failure;
        proof.add(explorer.stats());
    }
    proof.proven = proof.failure.empty();
    return proof;
}

}  // namespace bronze::check
