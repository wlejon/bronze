#include "check/prove_text.h"

namespace bronze::check {

using namespace brass::verify;
using Node = PathExplorer::Node;
using Text = TextWorld::Text;

Text TextWorld::text(const std::string& name, uint32_t length, bool narrow) {
    Text t;
    t.narrow = narrow;
    for (uint32_t i = 0; i < length; ++i) {
        const std::string unit = name + std::to_string(i);
        t.units.push_back(narrow ? ctx_.make_zext(ctx_.make_var(unit, 8), 8) : ctx_.make_var(unit, 16));
    }
    t.known = ctx_.make_var(name + "_known", 1);
    t.hash = hash_(*this, t);
    return t;
}

void TextWorld::mayBeOne(const Text& a, const Text& b) {
    one_ = ctx_.make_const(0, 1);
    if (a.narrow != b.narrow || a.units.size() != b.units.size()) return;
    one_ = ctx_.make_var("one", 1);
    explorer_.assume(ctx_.make_binary(BVOp::Or, ctx_.make_unary(BVOp::Not, one_, 1), areSame(a, b), 1));
}

Node TextWorld::unit(const Text& t, uint32_t i) {
    if (i >= t.units.size()) throw PathExplorer::PathFailure("reads past a text's end");
    return t.units[i];
}

SymBool TextWorld::sameStorage(const Text& a, const Text& b) {
    if (a.narrow != b.narrow || a.units.size() != b.units.size()) {
        throw PathExplorer::PathFailure("compares the bytes of texts held in two ways");
    }
    return {&explorer_, areSame(a, b)};
}

Node TextWorld::withUnit(Word word, Unit u, uint32_t up) {
    const Node wide = ctx_.make_zext(u, 48);
    return ctx_.make_binary(BVOp::Or, word, ctx_.make_binary(BVOp::Shl, wide, ctx_.make_const(up, 64), 64), 64);
}

Node TextWorld::bytesWord(const Text& t, uint32_t at, uint32_t n) {
    if (!t.narrow || n > 8) throw PathExplorer::PathFailure("reads bytes a text does not have");
    Node word = noWord();
    for (uint32_t k = 0; k < n; ++k) word = withUnit(word, unit(t, at + k), 8 * k);
    return word;
}

Node TextWorld::areSame(const Text& a, const Text& b) {
    if (a.units.size() != b.units.size()) return ctx_.make_const(0, 1);
    Node all = ctx_.make_const(1, 1);
    for (size_t i = 0; i < a.units.size(); ++i) all = ctx_.make_binary(BVOp::And, all, same(a.units[i], b.units[i]), 1);
    return all;
}

// 7.2.12, step 3:
//   a. Let lx be the length of px. b. Let ly be the length of py.
//   c. For each integer i such that 0 <= i < min(lx, ly), in ascending order, do
//      i. Let cx be the numeric value of the code unit at index i within px.
//      ii. Let cy be that of the code unit at index i within py.
//      iii. If cx < cy, return true. iv. If cx > cy, return false.
//   d. If lx < ly, return true. Otherwise, return false.
Node TextWorld::isBefore(const Text& a, const Text& b) {
    const size_t lx = a.units.size(), ly = b.units.size();
    Node answer = ctx_.make_const(lx < ly, 1);
    for (size_t i = lx < ly ? lx : ly; i-- > 0;) {
        const Node cx = a.units[i], cy = b.units[i];
        answer = ctx_.make_ite(ctx_.make_binary(BVOp::Ult, cx, cy, 1), ctx_.make_const(1, 1),
                               ctx_.make_ite(ctx_.make_binary(BVOp::Ugt, cx, cy, 1), ctx_.make_const(0, 1), answer));
    }
    return answer;
}

TextParts TextParts::runtime() {
    return {[](TextWorld& w, const Text& a, const Text& b) { return bronze::runtime::sameText(w, a, b); },
            [](TextWorld& w, const Text& a, const Text& b) { return bronze::runtime::textBefore(w, a, b); },
            [](TextWorld& w, const Text& t) { return bronze::runtime::textHash(w, t); }};
}

namespace {

// `claim` answers what is wrong, or nothing, for two texts held in any of the ways.
OperatorProof everyPair(const TextParts& parts, uint32_t most, bool sameLength,
                        const std::function<std::string(PathExplorer&, TextWorld&, const Text&, const Text&)>& claim) {
    OperatorProof proof;
    for (uint32_t an = 0; an <= most; ++an) {
        for (uint32_t bn = sameLength ? an : 0; bn <= (sameLength ? an : most); ++bn) {
            for (int ways = 0; ways < 4; ++ways) {
                BVContext ctx;
                PathExplorer explorer(ctx, ctx.make_const(1, 1));
                std::string failure;
                const bool all = explorer.explore([&] {
                    if (!failure.empty()) return;
                    try {
                        TextWorld w(explorer, parts.hash);
                        const Text a = w.text("a", an, (ways & 1) != 0), b = w.text("b", bn, (ways & 2) != 0);
                        w.mayBeOne(a, b);
                        failure = claim(explorer, w, a, b);
                    } catch (const PathExplorer::PathFailure& e) {
                        failure = e.what();
                    }
                });
                if (!all && failure.empty()) failure = "too many paths";
                proof.add(explorer.stats());
                if (failure.empty()) continue;
                proof.failure = std::to_string(an) + " and " + std::to_string(bn) + " units: " + failure;
                return proof;
            }
        }
    }
    proof.proven = true;
    return proof;
}

}  // namespace

OperatorProof proveTextSame(const TextParts& parts, uint32_t most) {
    return everyPair(parts, most, false, [&](PathExplorer& e, TextWorld& w, const Text& a, const Text& b) -> std::string {
        const bool answer = parts.same(w, a, b);
        return SymBool{&e, w.areSame(a, b)} == answer ? "" : "answers that two texts are the same where they are not, or not where they are";
    });
}

OperatorProof proveTextBefore(const TextParts& parts, uint32_t most) {
    return everyPair(parts, most, false, [&](PathExplorer& e, TextWorld& w, const Text& a, const Text& b) -> std::string {
        const bool answer = parts.before(w, a, b);
        return SymBool{&e, w.isBefore(a, b)} == answer ? "" : "orders two texts another way than the standard";
    });
}

OperatorProof proveTextHash(const TextParts& parts, uint32_t most) {
    return everyPair(parts, most, true, [&](PathExplorer& e, TextWorld& w, const Text& a, const Text& b) -> std::string {
        if (!SymBool{&e, w.areSame(a, b)}) return "";
        return SymBool{&e, w.same(a.hash, b.hash)} ? "" : "one text has two hashes";
    });
}

}  // namespace bronze::check
