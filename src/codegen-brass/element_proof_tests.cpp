#include <doctest/doctest.h>

#include "check/prove_element_mir.h"
#include "check/prove_element_table.h"
#include "codegen-brass/proof_tests.h"

#include <functional>
#include <string>
#include <vector>

using namespace bronze;
using namespace bronze::proof_tests;
using check::OperatorProof;
using check::TableParts;
using check::TableWorld;
using Index = TableWorld::Index;
using Key = TableWorld::Key;
using Word = TableWorld::Word;

TEST_CASE("operator proof: an entry of the tables of computed keys is only ever of the property its key names") {
    OperatorProof proofs[2];
    sideBySide(2, [&](size_t i) { proofs[i] = check::proveElementTable(check::runtimeTable(), i != 0); });
    for (const OperatorProof& p : proofs) {
        MESSAGE("tables: " << p.stats.paths << " paths, " << p.stats.queries << " queries, " << p.stats.undecided << " undecided");
        CHECK_MESSAGE(p.proven, p.failure);
        CHECK(p.stats.undecided == 0);
    }
}

TEST_CASE("operator proof: a wrong keeping of the tables of computed keys is refuted") {
    struct Wrong {
        const char* name;
        std::function<void(TableParts&)> make;
    };
    // The runtime's fill, with what it left changed after.
    const auto fillThen = [](auto change) {
        return [change](TableWorld& w, const Index& at, const Key& k, Word live, const TableWorld::Said& filled) {
            const TableWorld::Entry before = w.row(at);
            runtime::installPair(w, at, k, live, filled);
            change(w, at, before);
        };
    };
    const auto findBy = [](auto matches, bool latch = true) {
        return [matches, latch](TableWorld& w, Word shape, const Key& k, Index& at) -> bool {
            at = w.homeOf(shape, k.witness);
            if (!matches(w, w.row(at), shape, k)) return false;
            if (latch) runtime::latchIdent(w, at, k);
            return true;
        };
    };
    const std::vector<Wrong> all = {
        {"two strings of one hash are one key", [&](TableParts& p) {
             p.find = findBy([](TableWorld&, const auto& e, Word shape, const Key& k) -> bool {
                 return e.ic.cached_shape == shape && e.kind == k.kind && e.witness == k.witness;
             });
         }},
        {"a key's kind is not looked at", [&](TableParts& p) {
             p.find = findBy([](TableWorld& w, const auto& e, Word shape, const Key& k) -> bool {
                 return !w.empty(e) && e.ic.cached_shape == shape && e.witness == k.witness &&
                        (!k.isString || w.sameText(k.value, e.key));
             });
         }},
        {"any shape's entry", [&](TableParts& p) {
             p.find = findBy([](TableWorld& w, const auto& e, Word, const Key& k) -> bool { return runtime::entryNames(w, e, k); });
         }},
        {"the string is latched before it is compared", [](TableParts& p) {
             p.find = [](TableWorld& w, Word shape, const Key& k, Index& at) -> bool {
                 at = w.homeOf(shape, k.witness);
                 if (w.row(at).kind == k.kind) runtime::latchIdent(w, at, k);
                 return runtime::findPair(w, shape, k, at);
             };
         }},
        {"a latched string is not noted", [](TableParts& p) {
             p.find = [](TableWorld& w, Word shape, const Key& k, Index& at) -> bool {
                 at = w.homeOf(shape, k.witness);
                 if (!runtime::entryNames(w, w.row(at), k)) return false;
                 if (k.isString) w.row(at).key_ident = w.identOf(k.value);
                 return w.row(at).ic.cached_shape == shape;
             };
         }},
        {"a fill keeps the last string's bits", [&](TableParts& p) {
             p.install = fillThen([](TableWorld& w, const Index& at, const auto& before) { w.row(at).key_ident = before.key_ident; });
         }},
        {"a fill keeps the last key", [&](TableParts& p) {
             p.install = fillThen([](TableWorld& w, const Index& at, const auto& before) {
                 w.row(at).witness = before.witness;
                 w.row(at).kind = before.kind;
                 w.row(at).key = before.key;
             });
         }},
        {"a fill names the string where it is now", [](TableParts& p) {
             p.install = [](TableWorld& w, const Index& at, const Key& k, Word live, const TableWorld::Said& filled) {
                 runtime::installPair(w, at, k, live, filled);
                 if (k.isString) w.row(at).key = live;
             };
         }},
        {"a pair moved beside its bucket is not noted", [](TableParts& p) {
             p.install = [](TableWorld& w, const Index& at, const Key& k, Word live, const TableWorld::Said& filled) {
                 w.row(w.beside(at)) = w.row(at);
                 runtime::installPair(w, at, k, live, filled);
             };
         }},
        {"a write's entry keeps what it said of another key", [](TableParts& p) {
             p.point = [](TableWorld& w, Word shape, const Key& k, Index& at) -> bool {
                 at = w.homeOf(shape, k.witness);
                 const TableWorld::Said said = w.row(at).ic;
                 if (!runtime::pointAtKey(w, shape, k, at)) return false;
                 w.row(at).ic = said;
                 return true;
             };
         }},
        {"the collector's pass is left out", [](TableParts& p) { p.sweep = [](TableWorld&, const Index&) {}; }},
        {"a cell holds any string", [](TableParts& p) {
             p.cellTakes = [](TableWorld&, const TableWorld::Value& key) -> bool { return key.isNumber() || key.isString(); };
         }},
    };
    std::vector<OperatorProof> proofs(all.size());
    sideBySide(all.size(), [&](size_t i) {
        TableParts parts = check::runtimeTable();
        all[i].make(parts);
        proofs[i] = check::proveElementTable(parts);
    });
    for (size_t i = 0; i < all.size(); ++i) {
        MESSAGE(std::string(all[i].name) << ": " << proofs[i].failure);
        CHECK_FALSE(proofs[i].proven);
    }
}

TEST_CASE("operator proof: a compiled computed read is the standard's, its cell and stubs included") {
    constexpr const char* kSource = R"JS(
function read(o, k) { return o[k]; }
function third(o) { return o[2]; }
)JS";
    const Compiled compiled[2] = {tryCompile(kSource, false), tryCompile(kSource, true)};
    for (const Compiled& c : compiled) REQUIRE_MESSAGE(c.error.empty(), c.error);
    // A read whose site has no cell goes to the stub behind it, whatever the key.
    const std::pair<const char*, std::optional<double>> all[] = {{"read", std::nullopt}, {"third", 2.0}, {"elem_get_stub", std::nullopt}};
    check::ReadProof proofs[2 * std::size(all)];
    sideBySide(std::size(proofs), [&](size_t i) {
        const Compiled& c = compiled[i % 2];
        const il::Function* f = findIl(c.il, all[i / 2].first);
        const brass::Function* mir = f ? findMir(*c.mir, *f) : findStub(*c.mir, all[i / 2].first);
        if (mir) proofs[i] = check::proveCompiledElementRead(*mir, f ? f->firstSourceParam() : 0, all[i / 2].second);
    });
    for (size_t i = 0; i < std::size(proofs); ++i) {
        MESSAGE(std::string(all[i / 2].first) << (i % 2 ? ", optimized: " : ": ") << proofs[i].stats.queries
                                              << " queries, answered by itself in " << proofs[i].answered << " cases "
                                              << proofs[i].failure);
        CHECK(proofs[i].proven);
        CHECK(proofs[i].answered > 50);
        CHECK(proofs[i].stats.undecided == 0);
    }
}

namespace {
constexpr const char* kRead = "function read(o, k) { return o[k]; }";
void mostRefuted(const Mutations& m) {
    MESSAGE(m.made << " constants changed, " << m.refuted << " refuted; accepted:" << m.accepted);
    CHECK(m.made > 0);
    CHECK(m.refuted * 10 >= m.made * 6);
}
}  // namespace

TEST_CASE("operator proof: a miscompiled computed read is refuted, its cell's stubs") {
    mostRefuted(mutateConstants(kRead, "read", {"elem_cell_stub", "view_get_stub"}, [](const brass::Function& mir, size_t from) {
        return check::proveCompiledElementRead(mir, from).proven;
    }, 4));
}

TEST_CASE("operator proof: a miscompiled computed read is refuted, the table's stub") {
    mostRefuted(mutateConstants(kRead, "read", {"elem_get_stub"}, [](const brass::Function& mir, size_t) {
        return check::proveCompiledElementRead(*findStub(*mir.parent(), "elem_get_stub"), 0).proven;
    }, 2, true));
}

TEST_CASE("operator proof: a compiled computed write is the standard's, its stub included") {
    constexpr const char* kSource = R"JS(
function sloppy(o, k, v) { o[k] = v; }
function strict(o, k, v) { "use strict"; o[k] = v; }
function third(o, v) { "use strict"; o[2] = v; }
)JS";
    const Compiled compiled[2] = {tryCompile(kSource, false), tryCompile(kSource, true)};
    for (const Compiled& c : compiled) REQUIRE_MESSAGE(c.error.empty(), c.error);
    struct One {
        const char* name;
        bool strict;
        std::optional<double> index;
    };
    const One all[] = {{"sloppy", false, std::nullopt}, {"strict", true, std::nullopt}, {"third", true, 2.0}};
    check::ReadProof proofs[2 * std::size(all)];
    sideBySide(std::size(proofs), [&](size_t i) {
        const Compiled& c = compiled[i % 2];
        const One& one = all[i / 2];
        const il::Function* f = findIl(c.il, one.name);
        const brass::Function* mir = f ? findMir(*c.mir, *f) : nullptr;
        if (mir) proofs[i] = check::proveCompiledElementWrite(*mir, f->firstSourceParam(), one.strict, one.index);
    });
    for (size_t i = 0; i < std::size(proofs); ++i) {
        MESSAGE(std::string(all[i / 2].name) << (i % 2 ? ", optimized: " : ": ") << proofs[i].stats.queries << " queries, writes itself in "
                                             << proofs[i].answered << " cases " << proofs[i].failure);
        CHECK(proofs[i].proven);
        CHECK(proofs[i].answered == 11);
        CHECK(proofs[i].stats.undecided == 0);
    }
}

TEST_CASE("operator proof: a miscompiled computed write is refuted") {
    const Mutations m = mutateConstants(
        "function put(o, k, v) { o[k] = v; }", "put", {"view_set_stub"},
        [](const brass::Function& mir, size_t from) { return check::proveCompiledElementWrite(mir, from, false).proven; });
    MESSAGE(m.made << " constants changed, " << m.refuted << " refuted; accepted:" << m.accepted);
    CHECK(m.refuted * 3 >= m.made * 2);
}
