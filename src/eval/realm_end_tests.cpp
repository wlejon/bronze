// What is left of a realm once it has ended (a closed frame's, a page's before
// the next), and of a class once nothing names it.

#include <doctest/doctest.h>

#include <string>

#include "embed/embed.h"
#include "embed/embed_host_class.h"
#include "eval/eval.h"
#include "runtime/rt_state.h"

namespace embed = bronze::embed;

namespace {

std::string run(const std::string& source) {
    const auto r = bronze::eval::evalScript(source);
    return (r.thrown ? "threw " : "") + embed::toUtf8(r.value);
}

size_t shapesLeft() {
    embed::collectGarbage();
    embed::collectGarbage();
    return bronze::runtime::rtWeakRootShapeCount();
}

embed::HostClass& nodeClass() {
    static auto* c = new embed::HostClass();
    return *c;
}

}  // namespace

TEST_CASE("a realm's classes go with it") {
    bronze::eval::installDefaultDynamicHooks();
    auto once = [] {
        bronze::Realm* realm = embed::createRealm();
        {
            const embed::RealmScope in(realm);
            nodeClass().install("RealmEndNode", 0, nullptr, [](embed::ObjectBuilder& proto) {
                proto.set("kind", embed::fromUtf8("node"));
            });
            CHECK(run("class A { a() { return 1; } } class B extends A { b() { return this.a() + 1; } }"
                      "class C extends Map { c() { return this.size; } }"
                      "function F() {} F.prototype = { f: 3 };"
                      "String([new B().b(), new C([[1, 2]]).c(), new F().f, RealmEndNode.prototype.kind])") ==
                  "2,1,3,node");
        }
        embed::destroyRealm(realm);
    };
    for (int i = 0; i < 3; ++i) once();
    const size_t before = shapesLeft();
    for (int i = 0; i < 20; ++i) once();
    CHECK(shapesLeft() <= before + 2);
}

TEST_CASE("a class made again and again is not kept, and what an object needs of one is") {
    bronze::eval::installDefaultDynamicHooks();
    CHECK(run("globalThis.make = (n) => { class P { p() { return n; } } class Q extends P { q() { return this.p() * 2; } }"
              " const o = {}; Object.setPrototypeOf(o, new Q()); return [new Q(), o, new (class extends Array { r() { return this.length; } })(3)]; };"
              "globalThis.kept = make(7); String(kept[0].q())") == "14");
    const size_t before = shapesLeft();
    CHECK(run("for (let i = 0; i < 200; i++) make(i); 'ok'") == "ok");
    CHECK(shapesLeft() <= before + 8);
    // Its classes have no name left; the objects still have all of them.
    CHECK(run("String([kept[0].q(), kept[1].q(), kept[2].r(), kept[0].constructor.name,"
              " Object.getPrototypeOf(Object.getPrototypeOf(kept[0])).p.call()])") == "14,14,3,Q,7");
    CHECK(run("const again = new kept[0].constructor(); String(again.q())") == "14");
    run("delete globalThis.kept; delete globalThis.make; ''");
}
