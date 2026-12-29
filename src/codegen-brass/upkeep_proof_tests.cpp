// The upkeep of the caches: what an inline cache entry trusts stays true
// through every change to an object (check/prove_shape_upkeep.h).

#include "check/prove_shape_upkeep.h"
#include "codegen-brass/proof_tests.h"

#include <doctest/doctest.h>

#include <functional>
#include <vector>

using namespace bronze;
using namespace bronze::proof_tests;
using check::OperatorProof;
using check::UpkeepParts;
using runtime::TableChange;
using W = check::UpkeepWorld;

TEST_CASE("operator proof: what the caches trust stays true through every change to an object") {
    OperatorProof proofs[2];
    sideBySide(2, [&](size_t i) { proofs[i] = check::proveShapeUpkeep(check::runtimeUpkeep(), i != 0); });
    for (const OperatorProof& p : proofs) {
        MESSAGE("upkeep: " << p.stats.paths << " paths, " << p.stats.queries << " queries, " << p.stats.undecided << " undecided");
        CHECK_MESSAGE(p.proven, p.failure);
        CHECK(p.stats.undecided == 0);
    }
}

TEST_CASE("operator proof: a wrong upkeep of the caches is refuted") {
    struct Wrong {
        const char* name;
        std::function<void(UpkeepParts&)> make;
    };
    // The runtime's rule, but for one change.
    const auto but = [](TableChange change, auto instead) {
        return [change, instead](UpkeepParts& p) {
            p.readyTable = [change, instead](W& w, TableChange c) {
                if (c == change) instead(w);
                else runtime::readyTable(w, c);
            };
        };
    };
    const auto tableOnly = [](W& w) {
        if (!w.isTable(w.shape())) w.makeTable();
        else if (w.settled(w.shape())) w.copyTable();
    };
    const auto fresh = [tableOnly](W& w) {
        if (w.isTable(w.shape()) && !w.settled(w.shape()) && w.readCached(w.shape())) w.freshShape();
        else tableOnly(w);
    };
    const auto epoch = [](W& w) {
        if (w.marked(w.shape())) w.moveEpoch();
    };
    const std::vector<Wrong> all = {
        {"an add leaves the epoch", but(TableChange::Add, [=](W& w) { fresh(w); })},
        {"an add leaves the shape a read's entry names", but(TableChange::Add, [=](W& w) { epoch(w); tableOnly(w); })},
        {"a removal leaves the epoch", but(TableChange::Remove, [=](W& w) { fresh(w); w.retireAnswers(); })},
        {"a removal leaves the shape a read's entry names", but(TableChange::Remove, [=](W& w) { epoch(w); tableOnly(w); w.retireAnswers(); })},
        {"a removal leaves the generation", but(TableChange::Remove, [=](W& w) { epoch(w); fresh(w); })},
        {"a move leaves the generation", but(TableChange::Move, [=](W& w) { epoch(w); fresh(w); })},
        {"a move edits a settled table", but(TableChange::Move, [=](W& w) {
             epoch(w);
             if (!w.isTable(w.shape())) w.makeTable();
             else if (w.readCached(w.shape())) runtime::readyTable(w, TableChange::Add);
             w.retireAnswers();
         })},
        {"a name made read-only leaves the epoch", but(TableChange::Refuse, tableOnly)},
        {"a name made read-only in a shared table", but(TableChange::Refuse, [=](W& w) {
             epoch(w);
             if (!w.isTable(w.shape())) w.makeTable();
         })},
        {"another prototype leaves the epoch", [=](UpkeepParts& p) { p.readyPrototypeChange = fresh; }},
        {"another prototype leaves the shape a read's entry names", [=](UpkeepParts& p) {
             p.readyPrototypeChange = [=](W& w) { w.moveEpoch(); tableOnly(w); };
         }},
        {"a prototype's nodes are marked where they are", [](UpkeepParts& p) { p.becomePrototype = [](W& w) { w.mark(); }; }},
        {"a sealed prototype's shape is marked where it is", [](UpkeepParts& p) {
             p.becomePrototype = [](W& w) {
                 if (w.marked(w.shape())) return;
                 if (w.isTable(w.shape())) w.mark();
                 else w.makeMarkedNodes();
             };
         }},
        {"a node added leaves the epoch", [](UpkeepParts& p) { p.readyNodeAdd = [](W&) {}; }},
        {"a prototype's function is overwritten and the epoch stands", [](UpkeepParts& p) { p.readyOverwrite = [](W&, W::Node) {}; }},
        {"a prototype takes the shared seal", [](UpkeepParts& p) {
             p.maySealShared = [](W& w) -> bool { return !w.isTable(w.shape()); };
         }},
    };
    std::vector<OperatorProof> proofs(all.size());
    sideBySide(all.size(), [&](size_t i) {
        UpkeepParts parts = check::runtimeUpkeep();
        all[i].make(parts);
        proofs[i] = check::proveShapeUpkeep(parts);
    });
    for (size_t i = 0; i < all.size(); ++i) {
        MESSAGE(std::string(all[i].name) << ": " << proofs[i].failure);
        CHECK_FALSE(proofs[i].proven);
        CHECK(proofs[i].failure.find("cannot happen") == std::string::npos);
    }
}
