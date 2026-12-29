#include <doctest/doctest.h>

#include "check/prove_property_read.h"
#include "check/prove_property_write.h"
#include "codegen-brass/proof_tests.h"

#include "abi/bronze_abi_layout.h"

#include <functional>
#include <string>
#include <vector>

using namespace bronze;
using namespace bronze::proof_tests;
using check::ReadKey;
using check::ReadParts;
using check::ReadProof;
using check::ReadWorld;
using check::SymValue;
using Object = ReadWorld::Object;
using Entry = ReadWorld::Entry;
using Own = ReadWorld::Own;

TEST_CASE("operator proof: the runtime's read up a prototype chain is the standard's, and so is what it caches") {
    // With the solver's own rewrites, and without them.
    ReadProof proofs[2];
    sideBySide(2, [&](size_t i) { proofs[i] = check::provePropertyRead(check::runtimeRead(), i != 0); });
    for (const ReadProof& p : proofs) {
        MESSAGE("reads: " << p.stats.paths << " paths, " << p.stats.queries << " queries, " << p.stats.undecided
                          << " undecided; an entry left on " << p.left << ", answering later on " << p.answered);
        CHECK_MESSAGE(p.proven, p.failure);
        CHECK(p.stats.undecided == 0);
        CHECK(p.answered > 10);
        CHECK(p.left > p.answered / 2);
    }
}

TEST_CASE("operator proof: a wrong read, or a wrong cache of one, is refuted") {
    struct Wrong {
        const char* name;
        std::function<void(ReadParts&)> make;
    };
    constexpr uint32_t kAccessor = BRONZE_ABI_IC_DEPTH_ACCESSOR_FLAG;
    constexpr uint32_t kAbsent = BRONZE_ABI_IC_DEPTH_ABSENT_FLAG;
    // The walk with a step of it done by `one`, on finding the property.
    const auto walkBy = [](auto one) {
        return [one](ReadWorld& w, Object start) {
            Object holder = start;
            for (uint32_t depth = 0; depth <= w.depthLimit(); ++depth) {
                const auto shape = w.shapeOf(holder);
                Own own;
                if (w.own(shape, own)) return one(w, start, holder, own);
                const SymValue proto = w.prototype(shape);
                if (!w.isObject(proto)) return w.undefined();
                if (w.linkIsProxy(proto) || w.linkIsExotic(proto)) return w.rest(proto);
                holder = w.asObject(proto);
            }
            w.tooDeep();
        };
    };
    // An entry for what the walk found, with no question asked.
    const auto leave = [](ReadWorld& w, Object start, const Own& own, uint32_t depth, bool note = true) {
        w.leave(start, own.slot, own.accessor ? depth | kAccessor : depth, note);
    };
    const std::vector<Wrong> all = {
        {"a getter is called on its holder", [&](ReadParts& p) {
             p.walk = walkBy([](ReadWorld& w, Object, Object holder, const Own& own) {
                 const SymValue held = w.slotValue(holder, own.slot);
                 if (!own.accessor || w.isUndefined(held)) return held;
                 return w.callGetterOn(held, holder.node);
             });
         }},
        {"a missing getter is called", [&](ReadParts& p) {
             p.walk = walkBy([](ReadWorld& w, Object, Object holder, const Own& own) {
                 const SymValue held = w.slotValue(holder, own.slot);
                 return own.accessor ? w.callGetter(held) : held;
             });
         }},
        {"a getter is an answer", [&](ReadParts& p) {
             p.walk = walkBy([](ReadWorld& w, Object, Object holder, const Own& own) { return w.slotValue(holder, own.slot); });
         }},
        {"an inherited property is read from the receiver", [&](ReadParts& p) {
             p.walk = walkBy([](ReadWorld& w, Object start, Object, const Own& own) {
                 return runtime::answerFrom(w, start, own.slot, own.accessor);
             });
         }},
        {"only the receiver and its prototype are asked", [](ReadParts& p) {
             p.walk = [](ReadWorld& w, Object start) {
                 Own own;
                 const auto shape = w.shapeOf(start);
                 if (w.own(shape, own)) return runtime::answerFrom(w, start, own.slot, own.accessor);
                 const SymValue proto = w.prototype(shape);
                 if (!w.isObject(proto)) return w.undefined();
                 if (w.linkIsProxy(proto) || w.linkIsExotic(proto)) return w.rest(proto);
                 const Object holder = w.asObject(proto);
                 if (w.own(w.shapeOf(holder), own)) return runtime::answerFrom(w, holder, own.slot, own.accessor);
                 return w.undefined();
             };
         }},
        {"a typed array on the chain is read by its shape", [](ReadParts& p) {
             p.walk = [](ReadWorld& w, Object start) {
                 Object holder = start;
                 for (uint32_t depth = 0; depth <= w.depthLimit(); ++depth) {
                     const auto shape = w.shapeOf(holder);
                     Own own;
                     if (w.own(shape, own)) return runtime::answerFrom(w, holder, own.slot, own.accessor);
                     const SymValue proto = w.prototype(shape);
                     if (!w.isObject(proto)) return w.undefined();
                     if (!w.linkHasShape(proto)) return w.rest(proto);
                     holder = w.asObject(proto);
                 }
                 w.tooDeep();
             };
         }},
        {"an entry for any receiver", [&](ReadParts& p) {
             p.found = [&](ReadWorld& w, Object start, Object, uint32_t depth, const Own& own) { leave(w, start, own, depth); };
         }},
        {"a dictionary is not noted as read through an entry", [&](ReadParts& p) {
             p.found = [&](ReadWorld& w, Object start, Object holder, uint32_t depth, const Own& own) {
                 if (runtime::foundIsCacheable(w, start, holder, depth)) leave(w, start, own, depth, false);
             };
         }},
        {"an entry past a link nobody watches", [&](ReadParts& p) {
             p.found = [&](ReadWorld& w, Object start, Object, uint32_t depth, const Own& own) {
                 if (w.receiverCacheable(w.shapeOf(start))) leave(w, start, own, depth);
             };
         }},
        {"found nowhere, past a link nobody watches", [](ReadParts& p) {
             p.nowhere = [](ReadWorld& w, Object start) {
                 if (w.receiverCacheable(w.shapeOf(start))) w.leave(start, {}, kAbsent);
             };
         }},
        {"an entry forgets that it names a getter", [](ReadParts& p) {
             p.found = [](ReadWorld& w, Object start, Object holder, uint32_t depth, const Own& own) {
                 if (runtime::foundIsCacheable(w, start, holder, depth)) w.leave(start, own.slot, depth);
             };
         }},
        {"an entry counts one link too few", [&](ReadParts& p) {
             p.found = [&](ReadWorld& w, Object start, Object holder, uint32_t depth, const Own& own) {
                 if (runtime::foundIsCacheable(w, start, holder, depth)) leave(w, start, own, depth ? depth - 1 : 0);
             };
         }},
        {"an entry answers whatever the epoch", [](ReadParts& p) {
             p.cached = [](ReadWorld& w, Object receiver, const Entry& e, SymValue& out) {
                 Entry now = e;
                 now.cached_epoch = w.epoch();
                 return runtime::readThroughEntry(w, receiver, now, out);
             };
         }},
        {"an entry answers whatever the shape", [](ReadParts& p) {
             p.cached = [](ReadWorld& w, Object receiver, const Entry& e, SymValue& out) {
                 Entry any = e;
                 any.cached_shape = w.shapeOf(receiver);
                 return runtime::readThroughEntry(w, receiver, any, out);
             };
         }},
        {"found nowhere is read as a slot", [](ReadParts& p) {
             p.cached = [](ReadWorld& w, Object receiver, const Entry& e, SymValue& out) {
                 Entry own = e;
                 if (runtime::entryIsAbsent(e.cached_depth)) {
                     own.cached_depth = 0;
                     own.cached_slot.node = w.values().context().make_const(0, ReadWorld::kIdBits);
                 }
                 return runtime::readThroughEntry(w, receiver, own, out);
             };
         }},
    };
    std::vector<ReadProof> proofs(all.size());
    sideBySide(all.size(), [&](size_t i) {
        ReadParts parts = check::runtimeRead();
        all[i].make(parts);
        proofs[i] = check::provePropertyRead(parts);
    });
    for (size_t i = 0; i < all.size(); ++i) {
        MESSAGE(std::string(all[i].name) << ": " << proofs[i].failure);
        CHECK_FALSE(proofs[i].proven);
    }
}

TEST_CASE("operator proof: a compiled property read is the standard's, its caches and stub included") {
    constexpr const char* kSource = R"JS(
function read(o) { return o.field; }
function length(o) { return o.length; }
)JS";
    const Compiled compiled[2] = {tryCompile(kSource, false), tryCompile(kSource, true)};
    const std::pair<const char*, ReadKey> all[] = {
        {"read", ReadKey::Named}, {"length", ReadKey::Length}};
    for (const Compiled& c : compiled) REQUIRE_MESSAGE(c.error.empty(), c.error);
    // Each as lowered, and optimized.
    ReadProof proofs[2 * std::size(all)];
    sideBySide(std::size(proofs), [&](size_t i) {
        const Compiled& c = compiled[i % 2];
        const il::Function* f = findIl(c.il, all[i / 2].first);
        const brass::Function* mir = f ? findMir(*c.mir, *f) : nullptr;
        if (mir) proofs[i] = check::proveCompiledRead(*mir, f->firstSourceParam(), all[i / 2].second);
    });
    for (size_t i = 0; i < std::size(proofs); ++i) {
        MESSAGE(std::string(all[i / 2].first) << (i % 2 ? ", optimized: " : ": ") << proofs[i].stats.queries
                                              << " queries, answered by itself in " << proofs[i].answered << " cases "
                                              << proofs[i].failure);
        CHECK(proofs[i].proven);
        CHECK(proofs[i].answered > 100);
        CHECK(proofs[i].stats.undecided == 0);
    }
}

TEST_CASE("operator proof: a miscompiled property read is refuted") {
    const Mutations m = mutateConstants(
        "function read(o) { return o.field; }", "read", {"prop_get_stub"},
        [](const brass::Function& mir, size_t from) { return check::proveCompiledRead(mir, from).proven; });
    MESSAGE(m.made << " constants changed, " << m.refuted << " refuted; accepted:" << m.accepted);
    CHECK(m.refuted >= 10);
}

TEST_CASE("operator proof: the runtime's write up a prototype chain is the standard's, and so is what it caches") {
    ReadProof proofs[2];
    sideBySide(2, [&](size_t i) { proofs[i] = check::provePropertyWrite(check::runtimeWrite(), i != 0); });
    for (const ReadProof& p : proofs) {
        MESSAGE("writes: " << p.failure << " " << p.stats.paths << " paths, " << p.stats.queries << " queries, " << p.stats.undecided
                           << " undecided; an entry left on " << p.left << ", writing later on " << p.answered);
        CHECK_MESSAGE(p.proven, p.failure);
        CHECK(p.stats.undecided == 0);
        CHECK(p.answered > 10);
    }
}

TEST_CASE("operator proof: a wrong write, or a wrong cache of one, is refuted") {
    using W = check::WriteWorld;
    using check::WriteParts;
    struct Wrong {
        const char* name;
        std::function<void(WriteParts&)> make;
    };
    const auto end = [](auto change) {
        return [change](WriteParts& p) {
            const auto walk = p.walk;
            p.walk = [walk, change](W& w, W::Object start) {
                W::Done done = walk(w, start);
                change(w, start, done);
                return done;
            };
        };
    };
    const auto cached = [](auto change) {
        return [change](WriteParts& p) {
            const auto real = p.cached;
            p.cached = [real, change](W& w, W::Object o, const W::Entry& e, W::Done& done) {
                W::Entry other = e;
                change(w, o, other);
                return real(w, o, other, done);
            };
        };
    };
    const std::vector<Wrong> all = {
        {"a refused write is an add", end([](W&, W::Object start, W::Done& d) {
             if (d.kind == W::Done::Refuse) d = {W::Done::Add, start.node};
         })},
        {"an add is made to a closed object", [](WriteParts& p) {
             p.walk = [](W& w, W::Object start) {
                 W::Own own;
                 if (!w.own(w.shapeOf(start), own) && w.prototype(w.shapeOf(start)).isNull()) return w.add(start);
                 return runtime::writeUpChain(w, start);
             };
         }},
        {"an inherited name is no matter", [](WriteParts& p) {
             p.walk = [](W& w, W::Object start) {
                 W::Own own;
                 const W::Shape shape = w.shapeOf(start);
                 if (w.own(shape, own) || !w.extensible(shape)) return runtime::writeUpChain(w, start);
                 return w.add(start);
             };
         }},
        {"an inherited property is stored to", [](WriteParts& p) {
             p.walk = [](W& w, W::Object start) {
                 W::Own own;
                 const W::Shape shape = w.shapeOf(start);
                 const SymValue proto = w.prototype(shape);
                 if (w.own(shape, own) || !w.isObject(proto) || w.linkIsProxy(proto) || w.linkIsExotic(proto)) {
                     return runtime::writeUpChain(w, start);
                 }
                 if (w.own(w.shapeOf(w.asObject(proto)), own) && !own.accessor && own.writable) {
                     return w.store(w.asObject(proto), own.slot);
                 }
                 return runtime::writeUpChain(w, start);
             };
         }},
        {"a missing setter is passed over", end([](W& w, W::Object start, W::Done& d) {
             W::Own own;
             if (d.kind == W::Done::Refuse && w.own(w.shapeOf(start), own) && own.accessor) d = w.store(start, own.slot);
         })},
        {"any own property may be cached, a dictionary's too", [](WriteParts& p) {
             p.own = [](W& w, W::Object start, const W::Own& own) { w.leaveStore(start, own.slot); };
         }},
        {"a setter past a link nobody watches", [](WriteParts& p) {
             p.setter = [](W& w, W::Object start, W::Object, uint32_t depth, const W::Own& own) {
                 w.leave(start, own.slot, depth | BRONZE_ABI_IC_DEPTH_ACCESSOR_FLAG, false);
             };
         }},
        {"a setter is stored over", [](WriteParts& p) {
             p.setter = [](W& w, W::Object start, W::Object, uint32_t, const W::Own& own) { w.leaveStore(start, own.slot); };
         }},
        {"a store's entry speaks of an add", [](WriteParts& p) {
             p.own = [](W& w, W::Object start, const W::Own& own) {
                 if (runtime::storeIsCacheable(w, start)) w.leaveAdd(w.shapeOf(start), own.slot);
             };
         }},
        {"an entry's add whatever the epoch", cached([](W& w, W::Object, W::Entry& e) { e.cached_epoch = w.epoch(); })},
        {"an entry's add to any object", [](WriteParts& p) {
             const auto real = p.cached;
             p.cached = [real](W& w, W::Object o, const W::Entry& e, W::Done& done) {
                 if (real(w, o, e, done)) return true;
                 W::Own own;
                 if (runtime::entryIsAccessor(e.cached_depth) || !(e.cached_epoch == w.epoch()) || w.own(w.shapeOf(o), own)) return false;
                 done = w.add(o);
                 return true;
             };
         }},
        {"an entry whatever the shape", cached([](W& w, W::Object o, W::Entry& e) { e.cached_shape = w.shapeOf(o); })},
        {"an entry counts one link too few", cached([](W&, W::Object, W::Entry& e) {
             if (runtime::entryLinks(e.cached_depth) != 0) --e.cached_depth;
         })},
    };
    std::vector<ReadProof> proofs(all.size());
    sideBySide(all.size(), [&](size_t i) {
        WriteParts parts = check::runtimeWrite();
        all[i].make(parts);
        proofs[i] = check::provePropertyWrite(parts);
    });
    for (size_t i = 0; i < all.size(); ++i) {
        MESSAGE(std::string(all[i].name) << ": " << proofs[i].failure);
        CHECK_FALSE(proofs[i].proven);
    }
}

TEST_CASE("operator proof: a compiled property write is the standard's, its caches and stub included") {
    const std::pair<const char*, bool> all[] = {{"function put(o, v) { o.field = v; }", false},
                                                {"function put(o, v) { \"use strict\"; o.field = v; }", true}};
    ReadProof proofs[2 * std::size(all)];
    sideBySide(std::size(proofs), [&](size_t i) {
        const Compiled c = tryCompile(all[i / 2].first, i % 2 != 0);
        const il::Function* f = c.error.empty() ? findIl(c.il, "put") : nullptr;
        const brass::Function* mir = f ? findMir(*c.mir, *f) : nullptr;
        if (mir) proofs[i] = check::proveCompiledWrite(*mir, f->firstSourceParam(), all[i / 2].second ? check::WriteMode::Strict : check::WriteMode::Sloppy);
    });
    for (size_t i = 0; i < std::size(proofs); ++i) {
        MESSAGE((all[i / 2].second ? "strict" : "sloppy") << (i % 2 ? ", optimized: " : ": ") << proofs[i].stats.queries
                                                          << " queries, writes itself in " << proofs[i].answered
                                                          << " cases, may add in " << proofs[i].left << " " << proofs[i].failure);
        CHECK(proofs[i].proven);
        CHECK(proofs[i].answered > 50);
        CHECK(proofs[i].stats.undecided == 0);
    }
}

TEST_CASE("operator proof: a miscompiled property write is refuted") {
    const Mutations m = mutateConstants(
        "function put(o, v) { o.field = v; }", "put", {"prop_set_stub"},
        [](const brass::Function& mir, size_t from) { return check::proveCompiledWrite(mir, from, check::WriteMode::Sloppy).proven; });
    MESSAGE(m.made << " constants changed, " << m.refuted << " refuted; accepted:" << m.accepted);
    CHECK(m.refuted >= 95);
}
