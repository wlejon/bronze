#include <doctest/doctest.h>

#include "check/prove_property_write.h"
#include "check/prove_super_mir.h"
#include "codegen-brass/proof_tests.h"

#include <string>
#include <vector>

using namespace bronze;
using namespace bronze::proof_tests;
using check::ReadProof;
using check::SuperUse;

TEST_CASE("operator proof: the runtime's write from one object onto another is the standard's") {
    ReadProof proofs[2];
    sideBySide(2, [&](size_t i) { proofs[i] = check::proveWriteOnto(check::runtimeWriteOnto(), i != 0); });
    for (const ReadProof& p : proofs) {
        MESSAGE("writes onto another: " << p.stats.paths << " paths, " << p.stats.queries << " queries, " << p.stats.undecided << " undecided");
        CHECK_MESSAGE(p.proven, p.failure);
        CHECK(p.stats.undecided == 0);
        CHECK(p.stats.paths > 30);
    }
}

TEST_CASE("operator proof: a wrong write from one object onto another is refuted") {
    using W = check::WriteWorld;
    struct Wrong {
        const char* name;
        check::WriteOnto walk;
    };
    const check::WriteOnto right = check::runtimeWriteOnto();
    const Wrong all[] = {
        {"the write lands where the walk began", [&](W& w, W::Object start, W::Object receiver) {
             W::Done d = right(w, start, receiver);
             if (d.kind == W::Done::Add) d.object = start.node;
             return d;
         }},
        {"the receiver's own chain is asked", [&](W& w, W::Object, W::Object receiver) { return right(w, receiver, receiver); }},
        {"the receiver's accessor is replaced", [&](W& w, W::Object start, W::Object receiver) {
             W::Done d = right(w, start, receiver);
             W::Own own;
             if (d.kind == W::Done::Refuse && w.own(w.shapeOf(receiver), own) && own.accessor) d = w.store(receiver, own.slot);
             return d;
         }},
        {"the receiver's accessor is called", [&](W& w, W::Object start, W::Object receiver) {
             W::Done d = right(w, start, receiver);
             W::Own own;
             if (d.kind == W::Done::Refuse && w.own(w.shapeOf(receiver), own) && own.accessor) {
                 d = runtime::writeBySetter(w, receiver, own.slot);
             }
             return d;
         }},
        {"a read-only name of the receiver is written", [&](W& w, W::Object start, W::Object receiver) {
             W::Done d = right(w, start, receiver);
             W::Own own;
             if (d.kind == W::Done::Refuse && w.own(w.shapeOf(receiver), own) && !own.accessor && !own.writable) d = w.store(receiver, own.slot);
             return d;
         }},
        {"a closed receiver is added to", [&](W& w, W::Object start, W::Object receiver) {
             W::Done d = right(w, start, receiver);
             W::Own own;
             if (d.kind == W::Done::Refuse && !w.own(w.shapeOf(receiver), own)) d = {W::Done::Add, receiver.node};
             return d;
         }},
        {"what the chain has is no matter", [&](W& w, W::Object, W::Object receiver) -> W::Done {
             W::Own own;
             const W::Shape shape = w.shapeOf(receiver);
             if (w.own(shape, own)) return own.accessor || !own.writable ? W::Done{W::Done::Refuse} : w.store(receiver, own.slot);
             if (!w.extensible(shape)) return {W::Done::Refuse};
             return {W::Done::Add, receiver.node};
         }},
    };
    std::vector<ReadProof> proofs(std::size(all));
    sideBySide(std::size(all), [&](size_t i) { proofs[i] = check::proveWriteOnto(all[i].walk); });
    for (size_t i = 0; i < std::size(all); ++i) {
        INFO(all[i].name << ": " << proofs[i].failure);
        CHECK_FALSE(proofs[i].proven);
        CHECK(proofs[i].failure.find("ends in") != std::string::npos);
    }
}

namespace {
constexpr const char* kSuper = R"JS(
class A {}
class B extends A {
    read() { return super.field; }
    write(v) { super.field = v; }
    readAt(k) { return super[k]; }
    writeAt(k, v) { super[k] = v; }
}
globalThis.B = B;
)JS";
}  // namespace

TEST_CASE("operator proof: a compiled use of super is the standard's, its cell and stub included") {
    const Compiled compiled[2] = {tryCompile(kSuper, false), tryCompile(kSuper, true)};
    for (const Compiled& c : compiled) REQUIRE_MESSAGE(c.error.empty(), c.error);
    const std::pair<const char*, SuperUse> all[] = {
        {"read", SuperUse::Read}, {"write", SuperUse::Write}, {"readAt", SuperUse::ComputedRead}, {"writeAt", SuperUse::ComputedWrite}};
    ReadProof proofs[2 * std::size(all)];
    sideBySide(std::size(proofs), [&](size_t i) {
        const Compiled& c = compiled[i % 2];
        const il::Function* f = findIl(c.il, "B." + std::string(all[i / 2].first));
        const brass::Function* mir = f ? findMir(*c.mir, *f) : nullptr;
        if (mir) proofs[i] = check::proveCompiledSuper(*mir, f->firstSourceParam(), all[i / 2].second, true);
    });
    for (size_t i = 0; i < std::size(proofs); ++i) {
        MESSAGE(std::string(all[i / 2].first) << (i % 2 ? ", optimized: " : ": ") << proofs[i].stats.queries << " queries, answered by itself in "
                                              << proofs[i].answered << " cases " << proofs[i].failure);
        CHECK(proofs[i].proven);
        CHECK(proofs[i].stats.undecided == 0);
        if (i < 2) CHECK(proofs[i].answered >= 18);
    }
}

TEST_CASE("operator proof: a miscompiled super read is refuted") {
    const Mutations m = mutateConstants(kSuper, "B.read", {"super_get_stub"}, [](const brass::Function& mir, size_t from) {
        return check::proveCompiledSuper(mir, from, SuperUse::Read, true).proven;
    });
    MESSAGE(m.made << " constants changed, " << m.refuted << " refuted; accepted:" << m.accepted);
    CHECK(m.refuted >= 20);
}
