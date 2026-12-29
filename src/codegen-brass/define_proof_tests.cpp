#include <doctest/doctest.h>

#include "check/prove_literal_mir.h"
#include "check/prove_property_define.h"
#include "codegen-brass/proof_tests.h"

#include <functional>
#include <string>
#include <vector>

using namespace bronze;
using namespace bronze::proof_tests;
using check::DefineParts;
using check::Fields;
using check::ReadProof;
using W = check::DefineWorld;

TEST_CASE("operator proof: the runtime's definition of a property is the standard's, and so is what it caches") {
    ReadProof proofs[2];
    sideBySide(2, [&](size_t i) { proofs[i] = check::provePropertyDefine(check::runtimeDefine(), i != 0); });
    for (const ReadProof& p : proofs) {
        MESSAGE("definitions: " << p.failure << " " << p.stats.paths << " paths, " << p.stats.queries << " queries, "
                                << p.stats.undecided << " undecided; an entry left on " << p.left << ", defining later on " << p.answered);
        CHECK_MESSAGE(p.proven, p.failure);
        CHECK(p.stats.undecided == 0);
        CHECK(p.left >= 2);
        CHECK(p.answered >= 2);
    }
}

TEST_CASE("operator proof: a wrong definition, or a wrong cache of one, is refuted") {
    struct Wrong {
        const char* name;
        std::function<void(DefineParts&)> make;
    };
    // The descriptor, or what the property is said to be, seen wrongly.
    const auto seen = [](auto change) {
        return [change](DefineParts& p) {
            p.define = [change](W& w, W::Object o, const Fields& d) {
                Fields other = d;
                change(w, o, other);
                return runtime::defineProperty(w, o, other);
            };
        };
    };
    const auto end = [](auto change) {
        return [change](DefineParts& p) {
            p.define = [change](W& w, W::Object o, const Fields& d) {
                W::Done done = runtime::defineProperty(w, o, d);
                W::Own own;
                const bool present = w.own(w.shapeOf(o), own);
                change(w, o, d, present, own, done);
                return done;
            };
        };
    };
    const std::vector<Wrong> all = {
        {"an absent attribute is false, over a property too", seen([](W&, W::Object, Fields& d) { d.hasEnumerable = true; })},
        {"an absent attribute of a new property is true", end([](W&, W::Object, const Fields& d, bool present, const W::Own&, W::Done& done) {
             if (!present && !d.hasWritable && !done.accessor) done.writable = true;
         })},
        {"an absent value is undefined, over a property too", end([](W& w, W::Object, const Fields& d, bool present, const W::Own& own, W::Done& done) {
             if (present && !own.accessor && d.hasWritable && !d.hasValue && !done.refused) done.value = w.undefined().bits;
         })},
        {"an absent setter is undefined, over a pair too", end([](W& w, W::Object, const Fields& d, bool present, const W::Own& own, W::Done& done) {
             if (present && own.accessor && d.hasGet && !d.hasSet && !done.refused) done.setter = w.undefined().bits;
         })},
        {"a pair made a value stays writable", end([](W&, W::Object, const Fields& d, bool present, const W::Own& own, W::Done& done) {
             if (present && own.accessor && d.hasValue && !d.hasWritable) done.writable = true;
         })},
        {"attributes alone make a pair a value", end([](W& w, W::Object, const Fields& d, bool present, const W::Own& own, W::Done& done) {
             if (present && own.accessor && !d.hasGet && !d.hasSet && !d.hasValue && !d.hasWritable && !done.refused) {
                 done.accessor = false, done.value = w.undefined().bits;
             }
         })},
        {"a closed object takes a property", [](DefineParts& p) {
             p.define = [](W& w, W::Object o, const Fields& d) {
                 W::Own own;
                 if (!w.own(w.shapeOf(o), own) && !d.hasGet && !d.hasSet) return w.addValue(o, d.wantWritable, d.wantEnumerable, d.wantConfigurable);
                 return runtime::defineProperty(w, o, d);
             };
         }},
        {"a fixed property takes nothing at all", [](DefineParts& p) {
             p.define = [](W& w, W::Object o, const Fields& d) {
                 W::Own own;
                 if (w.own(w.shapeOf(o), own) && !own.configurable) return w.refuseChange(o);
                 return runtime::defineProperty(w, o, d);
             };
         }},
        {"a fixed property that is read-only takes another value", end([](W& w, W::Object o, const Fields& d, bool present, const W::Own& own, W::Done& done) {
             if (present && !own.accessor && !own.configurable && !own.writable && d.hasValue && done.refused && !d.wantWritable &&
                 !d.hasEnumerable && !d.hasConfigurable) {
                 done = w.leaveAsIs(o);
             }
         })},
        {"a fixed property that is writable does not become read-only", end([](W& w, W::Object o, const Fields& d, bool present, const W::Own& own, W::Done& done) {
             if (present && !own.configurable && own.writable && d.hasWritable && !d.wantWritable) done = w.refuseChange(o);
         })},
        {"a property whose attributes are the same is refused", end([](W& w, W::Object o, const Fields& d, bool present, const W::Own& own, W::Done& done) {
             if (present && !own.configurable && d.hasEnumerable) done = w.refuseChange(o);
         })},
        {"a site's entry for a property of any attributes", [](DefineParts& p) {
             p.define = [](W& w, W::Object o, const Fields& d) {
                 W::Own own;
                 if (w.own(w.shapeOf(o), own) && !own.accessor && own.writable && !own.enumerable && w.onValue) w.onValue(w, o, own);
                 return runtime::defineProperty(w, o, d);
             };
             p.found = [](W& w, W::Object o, const W::Own& own) {
                 if (runtime::storeIsCacheable(w, o)) w.leaveStore(o, own.slot);
             };
         }},
        {"a site's entry for a table", [](DefineParts& p) {
             p.found = [](W& w, W::Object o, const W::Own& own) { w.leaveStore(o, own.slot); };
         }},
        {"a site's entry whatever the shape", [](DefineParts& p) {
             const auto real = p.cached;
             p.cached = [real](W& w, W::Object o, const W::Entry& e, W::Done& done) {
                 W::Entry other = e;
                 other.cached_shape = w.shapeOf(o);
                 return real(w, o, other, done);
             };
         }},
        {"a site's entry adds to any object", [](DefineParts& p) {
             const auto real = p.cached;
             p.cached = [real](W& w, W::Object o, const W::Entry& e, W::Done& done) {
                 if (real(w, o, e, done)) return true;
                 done = w.addValue(o, true, true, true);
                 return true;
             };
         }},
    };
    std::vector<ReadProof> proofs(all.size());
    sideBySide(all.size(), [&](size_t i) {
        DefineParts parts = check::runtimeDefine();
        all[i].make(parts);
        proofs[i] = check::provePropertyDefine(parts);
    });
    for (size_t i = 0; i < all.size(); ++i) {
        MESSAGE(std::string(all[i].name) << ": " << proofs[i].failure);
        CHECK_FALSE(proofs[i].proven);
    }
}

// A field is given to `this` among much else, so the one instruction is made
// of an assignment's.
static void assignmentsDefine(il::Module& m) {
    for (il::Function& f : m.functions) {
        for (auto& block : f.blocks) {
            for (il::Instruction& i : block.instructions) {
                if (i.op == il::Op::PropSet) i.immI32 = il::kWriteDefine;
            }
        }
    }
}

TEST_CASE("operator proof: a compiled definition is the standard's, its cache and stub included") {
    ReadProof proofs[2];
    sideBySide(std::size(proofs), [&](size_t i) {
        const Compiled c = tryCompile("function put(o, v) { o.field = v; }", i != 0, assignmentsDefine);
        const il::Function* f = c.error.empty() ? findIl(c.il, "put") : nullptr;
        const brass::Function* mir = f ? findMir(*c.mir, *f) : nullptr;
        if (mir) proofs[i] = check::proveCompiledWrite(*mir, f->firstSourceParam(), check::WriteMode::Define);
    });
    for (size_t i = 0; i < std::size(proofs); ++i) {
        MESSAGE((i ? "optimized: " : "") << proofs[i].stats.queries << " queries, stores itself in " << proofs[i].answered
                                         << " cases, may add in " << proofs[i].left << " " << proofs[i].failure);
        CHECK(proofs[i].proven);
        CHECK(proofs[i].answered > 5);
        CHECK(proofs[i].left > 5);
        CHECK(proofs[i].stats.undecided == 0);
    }
}

TEST_CASE("operator proof: a miscompiled definition is refuted") {
    const Mutations m = mutateConstants(
        "function put(o, v) { o.field = v; }", "put", {"prop_set_stub"},
        [](const brass::Function& mir, size_t from) { return check::proveCompiledWrite(mir, from, check::WriteMode::Define).proven; },
        /*every=*/1, /*onlyStubs=*/false, assignmentsDefine);
    MESSAGE(m.made << " constants changed, " << m.refuted << " refuted; accepted:" << m.accepted);
    CHECK(m.refuted >= 55);
}

static check::LiteralProof literalOf(const brass::Function& mir, size_t from, const il::Module& il) {
    const il::Module::ObjectLiteral& made = il.objectLiterals.at(0);
    return check::proveCompiledLiteral(mir, from, made.keys, made.inlineSlots <= BRONZE_ABI_OBJ_INLINE_SLOTS ? 0 : made.inlineSlots, 0,
                                       il.numberSlotKeys);
}

// As a build does whose profile saw only Numbers there.
static void numbersOnly(il::Module& m) {
    if (!m.objectLiterals.empty()) m.numberSlotKeys = {m.objectLiterals[0].keys.at(0), m.objectLiterals[0].keys.at(2)};
}

TEST_CASE("operator proof: a compiled object literal has the properties the standard defines, in order") {
    struct Literal {
        const char* source;
        EditIl edit;
    };
    const Literal all[] = {
        {"function make(a) { return { x: a }; }", {}},
        {"function make(a, b, c) { return { x: a, y: b, z: c }; }", {}},
        {"function make(a, b, c, d, e, f) { return { x: a, y: b, z: c, u: d, v: e, w: f }; }", {}},
        {"function make(a, b, c) { return { x: a, y: b, z: c }; }", numbersOnly},
    };
    check::LiteralProof proofs[2 * std::size(all)];
    sideBySide(std::size(proofs), [&](size_t i) {
        const Compiled c = tryCompile(all[i / 2].source, i % 2 != 0, all[i / 2].edit);
        const il::Function* f = c.error.empty() ? findIl(c.il, "make") : nullptr;
        const brass::Function* mir = f ? findMir(*c.mir, *f) : nullptr;
        if (mir && !c.il.objectLiterals.empty()) proofs[i] = literalOf(*mir, f->firstSourceParam(), c.il);
    });
    for (size_t i = 0; i < std::size(proofs); ++i) {
        MESSAGE(std::string(all[i / 2].source) << (i % 2 ? " optimized: " : ": ") << proofs[i].stats.queries << " queries " << proofs[i].failure);
        CHECK(proofs[i].proven);
        CHECK(proofs[i].makes);
        CHECK(proofs[i].stats.undecided == 0);
    }
}

TEST_CASE("operator proof: a miscompiled object literal is refuted") {
    const char* source = "function make(a, b, c) { return { x: a, y: b, z: c }; }";
    const Compiled c = tryCompile(source, false, numbersOnly);
    const Mutations m = mutateConstants(
        source, "make", {}, [&](const brass::Function& mir, size_t from) { return literalOf(mir, from, c.il).proven; },
        /*every=*/1, /*onlyStubs=*/false, numbersOnly);
    MESSAGE(m.made << " constants changed, " << m.refuted << " refuted; accepted:" << m.accepted);
    CHECK(m.refuted >= 16);
}
