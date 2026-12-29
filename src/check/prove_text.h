#pragma once

#include "check/path_explorer.h"
#include "check/prove_operators.h"
#include "runtime/text_units.h"

#include <functional>
#include <string>
#include <vector>

namespace bronze::check {

// The world of runtime/text_units.h over texts of a known length whose units
// may be any. How a word of a text changes the hash is a function of the two,
// and nothing more is known of it.
class TextWorld {
public:
    using Node = PathExplorer::Node;
    using Unit = Node;
    using Word = Node;
    struct Text {
        std::vector<Node> units;
        bool narrow = false;
        Node known = 0, hash = 0;  // whether its hash was worked out, and what it is then
    };

    // Of the runtime's textHash, or a wrong one, which also made what is known.
    using Hash = std::function<Node(TextWorld&, const Text&)>;
    TextWorld(PathExplorer& explorer, const Hash& hash) : explorer_(explorer), ctx_(explorer.context()), hash_(hash) {}
    Text text(const std::string& name, uint32_t length, bool narrow);
    // Two texts that may be one object.
    void mayBeOne(const Text& a, const Text& b);

    SymBool sameObject(const Text&, const Text&) { return {&explorer_, one_}; }
    uint32_t length(const Text& t) { return static_cast<uint32_t>(t.units.size()); }
    bool narrow(const Text& t) { return t.narrow; }
    Unit unit(const Text& t, uint32_t i);
    SymBool sameUnit(Unit u, Unit v) { return {&explorer_, same(u, v)}; }
    SymBool unitBefore(Unit u, Unit v) { return {&explorer_, ctx_.make_binary(BVOp::Ult, u, v, 1)}; }
    Unit unitOr(Unit u, Unit v) { return ctx_.make_binary(BVOp::Or, u, v, 16); }
    Unit noUnit() { return ctx_.make_const(0, 16); }
    SymBool fitsByte(Unit u) { return {&explorer_, ctx_.make_binary(BVOp::Ult, u, ctx_.make_const(0x100, 16), 1)}; }
    SymBool sameStorage(const Text& a, const Text& b);
    SymBool hashKnown(const Text& t) { return {&explorer_, t.known}; }
    Word knownHash(const Text& t) { return t.hash; }
    SymBool sameHash(Word g, Word h) { return {&explorer_, same(g, h)}; }
    Word seed(uint32_t perWord, uint32_t length) {
        return ctx_.make_uf("seed", {ctx_.make_const(perWord, 8), ctx_.make_const(length, 32)}, 64);
    }
    Word step(Word h, Word word) { return ctx_.make_uf("step", {h, word}, 64); }
    Word top(Word h) { return h; }
    Word noWord() { return ctx_.make_const(0, 64); }
    Word withUnit(Word word, Unit u, uint32_t up);
    Word bytesWord(const Text& t, uint32_t at, uint32_t n);

    // The standard's, of the units alone.
    Node areSame(const Text& a, const Text& b);
    Node isBefore(const Text& a, const Text& b);
    Node same(Node a, Node b) { return ctx_.make_binary(BVOp::Eq, a, b, 1); }

private:
    using BVOp = brass::verify::BVOp;
    PathExplorer& explorer_;
    brass::verify::BVContext& ctx_;
    const Hash& hash_;
    Node one_ = 0;
};

struct TextParts {
    std::function<bool(TextWorld&, const TextWorld::Text&, const TextWorld::Text&)> same, before;
    TextWorld::Hash hash;
    static TextParts runtime();
};

// For every two texts of up to so many units each, held either way: `same`
// answers whether their units are, whatever of their hashes is known; `before`
// answers the standard's step; and texts of the same units have one hash.
OperatorProof proveTextSame(const TextParts& parts, uint32_t most);
OperatorProof proveTextBefore(const TextParts& parts, uint32_t most);
OperatorProof proveTextHash(const TextParts& parts, uint32_t most);

}  // namespace bronze::check
