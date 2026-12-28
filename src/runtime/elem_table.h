#pragma once

#include <utility>

namespace bronze::runtime {

// The tables that remember what a computed read or write (`o[k]`, `o[k] = v`)
// found for a pair of a shape and a key (elem_ic.h), and what keeps each entry
// about one pair: an entry is only ever about the property its key words name,
// and the string its `key_ident` holds, while it holds one, spells that name.
//
// Templates over the world they run in, as property_read.h's are, so one source
// is what the runtime keeps its tables with (elem_ic.cpp) and what is proven to
// keep them so (check/prove_element_table.h).
//
// A World has Entry (elem_ic.h's fields), Index, Shape, Value, Text (the string
// an entry names), Ident (a string's bits) and
//     row(index)                   the entry there
//     homeOf(shape, witness), beside(index)
//                                  the two ways a pair may be at
//     noText(), isText(text), sameText(value, text),
//     identOf(value or text), noIdent()
//     keep(live, kept)             a copy of the string that stays where it is;
//                                  false when no more are made
//     noteIdent(index)             the row's ident may be of a string that moves
//     moves(ident)                 it is of one that was collected or moved now
//     dictionaryForm(entry), readOften(entry), forgetReads(entry)
//     clear(entry)                 it says nothing of any shape

// A key as the tables look it up. The kind and the witness are the whole of a
// Number's or a boolean's identity; a string's witness is its hash.
template <class World, class Kind>
struct TableKey {
    Kind kind;
    typename World::Witness witness;
    typename World::Value value;
    bool isString;
};

template <class World, class Entry, class Key>
bool entryNames(World& w, const Entry& e, const Key& k) {
    if (!(e.kind == k.kind) || !(e.witness == k.witness)) return false;
    if (!k.isString) return true;
    // The hash agreed; the characters decide.
    return w.isText(e.key) && w.sameText(k.value, e.key);
}

template <class World, class Key>
void latchIdent(World& w, typename World::Index at, const Key& k) {
    if (!k.isString) return;
    w.row(at).key_ident = w.identOf(k.value);
    w.noteIdent(at);
}

// Where the pair is, or the bucket a fill of it goes to and false. A pair found
// beside its bucket that generated code has read from there often enough takes
// the bucket, and the pair that held it goes beside.
template <class World, class Key>
bool findPair(World& w, typename World::Shape shape, const Key& k, typename World::Index& at) {
    const typename World::Index home = w.homeOf(shape, k.witness);
    const typename World::Index beside = w.beside(home);
    const auto holds = [&](typename World::Index way) {
        const auto& e = w.row(way);
        // A dictionary's entry answers only by its generation (elem_ic.h).
        return !w.dictionaryForm(e) && e.ic.cached_shape == shape && entryNames(w, e, k);
    };
    at = home;
    if (!holds(home)) {
        if (!holds(beside)) return false;
        if (w.readOften(w.row(beside))) {
            std::swap(w.row(home), w.row(beside));
            w.forgetReads(w.row(home));
            w.forgetReads(w.row(beside));
            w.noteIdent(home);
            w.noteIdent(beside);
        } else {
            at = beside;
        }
    }
    latchIdent(w, at, k);
    return true;
}

// Writes the entry at `at`: `filled` is what a read of the key found, and
// `live` the key as a string, if it is one. A pair the fill displaces from its
// own bucket moves to the way beside it.
template <class World, class Key, class Filled>
bool installPair(World& w, typename World::Index at, const Key& k, typename World::Text live, const Filled& filled) {
    typename World::Text kept = w.noText();
    if (k.isString && !w.keep(live, kept)) return false;
    auto& e = w.row(at);
    const auto samePair = [&] {
        return e.kind == k.kind && e.witness == k.witness && e.ic.cached_shape == filled.cached_shape &&
               (!k.isString || e.key == kept);
    };
    if (!w.empty(e) && !samePair() && w.homeOf(e.ic.cached_shape, e.witness) == at) {
        const typename World::Index beside = w.beside(at);
        w.row(beside) = e;
        w.forgetReads(w.row(beside));
        w.noteIdent(beside);
    }
    e.ic = filled;
    e.witness = k.witness;
    e.kind = k.kind;
    e.key = kept;
    e.key_ident = k.isString ? w.identOf(live) : w.noIdent();
    w.noteIdent(at);
    return true;
}

// The entry the write table has for the pair, made to be about its key if it is
// not: what it said of another key's slot is forgotten with that key.
template <class World, class Key>
bool pointAtKey(World& w, typename World::Shape shape, const Key& k, typename World::Index& at) {
    at = w.homeOf(shape, k.witness);
    auto& e = w.row(at);
    if (entryNames(w, e, k)) {
        latchIdent(w, at, k);
        return true;
    }
    typename World::Text kept = w.noText();
    if (k.isString && !w.keep(w.textOf(k.value), kept)) return false;
    w.clear(e);
    e.witness = k.witness;
    e.kind = k.kind;
    e.key = kept;
    e.key_ident = k.isString ? w.identOf(k.value) : w.noIdent();
    w.noteIdent(at);
    return true;
}

// Inside a collection, of every row noted: an address is used again only after
// one, so an ident that outlives it is of a string that stays.
template <class World>
void sweepIdent(World& w, typename World::Index at) {
    auto& e = w.row(at);
    if (!(e.key_ident == w.noIdent()) && w.moves(e.key_ident)) e.key_ident = w.noIdent();
}

// May a site's cell (elem_cell.cpp) hold the key, by its bits alone? A string
// only if it never moves: nothing sweeps cells.
template <class World>
bool cellTakesKey(World& w, typename World::Value key) {
    if (key.isNumber()) return true;
    return key.isString() && w.stays(key);
}

}  // namespace bronze::runtime
