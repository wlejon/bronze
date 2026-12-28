#pragma once

#include "check/path_explorer.h"
#include "check/prove_operators.h"
#include "runtime/elem_table.h"

#include <functional>
#include <optional>

namespace bronze::check {

// The tables of computed reads and writes (runtime/elem_table.h): an entry is
// never about another property than the one the key it is found by names.
//
// By induction over what is done to a table. Its rows are any for which this
// holds, and each operation leaves them so:
//   - what an entry says, if anything, is of the property its kind, witness and
//     string name;
//   - its string never moves, and its witness is that string's hash;
//   - its ident, if there is one, is of a string with the same characters, and
//     is noted for the collector's pass if that string can move.
// What a key names is an uninterpreted function of it: of a Number's bits, of a
// boolean, of a string's characters, which are one of its address and of the
// time; a collection is what lies between two times, and leaves alone only the
// strings that do not move.
class TableWorld {
public:
    using Node = PathExplorer::Node;
    struct Word {
        TableWorld* world = nullptr;
        Node node = 0;
        SymBool operator==(const Word& o) const { return world->same(node, o.node); }
    };
    using Shape = Word;
    using Witness = Word;
    using Text = Word;
    // The way of the pair in question, 0 or 1, for one that is a row.
    struct Index : Word {
        int way = 0;
    };
    struct Value : Word {
        Node kind = 0;
        SymBool isNumber() const { return world->is(kind, kNumber); }
        SymBool isString() const { return world->is(kind, kString); }
    };
    struct Said {
        Word cached_shape;
        Node about = 0;  // the property, of the shape, that it was read for
        Node real = 0;   // it says anything
    };
    struct Entry {
        Said ic;
        Word witness;
        Text key;
        Word kind;
        Word key_ident;
        Node hits = 0;
        Node dictionary = 0;
    };
    using Key = runtime::TableKey<TableWorld, Word>;
    static constexpr uint32_t kBits = 6;
    enum : uint64_t { kEmpty = 0, kNumber = 1, kString = 2, kBoolean = 3 };

    explicit TableWorld(PathExplorer& explorer);

    // What the runtime's templates ask of their world.
    Entry& row(const Index& i) { return rows_[i.way]; }
    Index homeOf(Word shape, Word witness);
    Index beside(const Index& i);
    SymBool empty(const Entry& e) { return is(e.kind.node, kEmpty); }
    Word noText() { return {this, num(0)}; }
    SymBool isText(Word t) { return truth(isnt(sameNode(t.node, num(0)))); }
    SymBool sameText(const Value& v, Word t) { return same(text(v.node), text(t.node)); }
    Word textOf(const Value& v) { return {this, v.node}; }
    Word identOf(const Word& v) { return {this, v.node}; }
    Word noIdent() { return {this, num(0)}; }
    void noteIdent(const Index& i) { noted_[i.way] = num(1, 1); }
    SymBool moves(Word ident) { return truth(movable(ident.node)); }
    SymBool stays(const Value& v) { return truth(isnt(movable(v.node))); }
    bool keep(Word live, Word& kept);
    SymBool dictionaryForm(const Entry& e) { return truth(e.dictionary); }
    SymBool readOften(const Entry& e) { return truth(e.hits); }
    void forgetReads(Entry& e) { e.hits = num(0, 1); }
    void clear(Entry& e) { e.ic.real = num(0, 1); }

    // Any key, any two rows as they should be, and whether they still are.
    Value anyKey(const char* name);
    Key keyOf(const Value& v);
    Node nameOf(const Value& v);
    void anyRows();
    Node asTheyShouldBe();
    Word any(const char* name, uint32_t width = kBits) { return {this, ctx_.make_var(name, width)}; }
    Index anyIndex(const char* name) { return {any(name), 0}; }
    Said foundFor(const Value& v, Word shape);

    // As generated code finds an entry for the key: by a string's bits, or by
    // the kind and the witness of any other. What it says, is it of the key?
    Node foundByCode(const Entry& e, const Value& v);
    Node speaksOf(const Entry& e, const Value& v);
    bool holds(Node claim) { return SymBool{&explorer_, claim}; }
    Node implies(Node a, Node b) { return either(isnt(a), b); }

    // A collection.
    void collected() { now_ = 1; }
    void sweep(const std::function<void(TableWorld&, const Index&)>& row);

private:
    Node num(uint64_t v, uint32_t width = kBits) { return ctx_.make_const(v, width); }
    Node sameNode(Node a, Node b) { return ctx_.make_binary(brass::verify::BVOp::Eq, a, b, 1); }
    SymBool same(Node a, Node b) { return truth(sameNode(a, b)); }
    SymBool is(Node a, uint64_t v) { return truth(sameNode(a, num(v, ctx_.width(a)))); }
    SymBool truth(Node n) { return SymBool{&explorer_, n}; }
    Node both(Node a, Node b) { return ctx_.make_binary(brass::verify::BVOp::And, a, b, 1); }
    Node either(Node a, Node b) { return ctx_.make_binary(brass::verify::BVOp::Or, a, b, 1); }
    Node isnt(Node a) { return ctx_.make_unary(brass::verify::BVOp::Not, a, 1); }
    Node movable(Node string) { return ctx_.make_uf("movable", {string}, 1); }
    Node text(Node string);
    Node hash(Node characters) { return ctx_.make_uf("hash", {characters}, kBits); }
    Node named(Node kind, Node bits, Node string);
    Node asItShouldBe(const Entry& e, Node noted);

    PathExplorer& explorer_;
    brass::verify::BVContext& ctx_;
    Entry rows_[2];
    Node noted_[2] = {};
    uint64_t now_ = 0;
    uint32_t kept_ = 0;
};

// What is done to a table.
struct TableParts {
    std::function<bool(TableWorld&, TableWorld::Shape, const TableWorld::Key&, TableWorld::Index&)> find;
    std::function<void(TableWorld&, const TableWorld::Index&, const TableWorld::Key&, TableWorld::Text, const TableWorld::Said&)> install;
    std::function<bool(TableWorld&, TableWorld::Shape, const TableWorld::Key&, TableWorld::Index&)> point;
    std::function<void(TableWorld&, const TableWorld::Index&)> sweep;
    std::function<bool(TableWorld&, const TableWorld::Value&)> cellTakes;
};
TableParts runtimeTable();
OperatorProof proveElementTable(const TableParts& parts, bool raw = false);

}  // namespace bronze::check
