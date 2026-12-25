// Functions compiled from text: with objects as their scope chain
// (eval/scoped_function.h), and by classes that extend Function.

#include <doctest/doctest.h>

#include <string>
#include <string_view>
#include <vector>

#include "embed/embed.h"
#include "embed/embed_debug.h"
#include "eval/eval.h"
#include "eval/scoped_function.h"
#include "runtime/gc.h"

namespace {

namespace embed = bronze::embed;
namespace debug = bronze::embed::debug;

bronze::eval::EvalOptions named(const char* filename) {
    bronze::eval::installDefaultDynamicHooks();
    bronze::eval::EvalOptions options;
    options.filename = filename;
    options.livesForProcess = true;
    return options;
}

embed::Value value(const std::string& source) {
    const embed::CallResult r = bronze::eval::evalScript(source, named("scoped_function.js"));
    CHECK(!r.thrown);
    return r.value;
}

std::string text(const std::string& source) { return embed::toUtf8(value(source)); }

embed::CallResult handler(std::string_view body, const std::vector<embed::Value>& scopes) {
    return bronze::eval::compileScopedFunction("onclick", "event", body, scopes, named("handler.js"));
}

}  // namespace

TEST_CASE("scoped function: the last object is asked first, then the others, then the globals") {
    bronze::ShadowStackFrame frame;
    const embed::Value document = value("({ id: 'document', title: 'a title', write() { return this.id; } })");
    const embed::Value form = value("({ id: 'form', action: 'send' })");
    const embed::Value element = value("({ id: 'element' })");
    const embed::CallResult made = handler(
        "return [id, action, title, write(), this === undefined ? 'none' : this.id, event, typeof Array].join();",
        {document, form, element});
    REQUIRE(!made.thrown);
    REQUIRE(embed::isFunction(made.value));
    CHECK(embed::toUtf8(embed::getProperty(made.value, "name")) == "onclick");
    const embed::Value args[] = {embed::fromUtf8("click")};
    const embed::CallResult r = embed::call(made.value, element, args);
    REQUIRE(!r.thrown);
    CHECK(embed::toUtf8(r.value) == "element,send,a title,document,element,click,function");
}

TEST_CASE("scoped function: it stores to the object that has the name") {
    bronze::ShadowStackFrame frame;
    const embed::Value element = value("({ hits: 1 })");
    const embed::CallResult made = handler("hits += 2;", {element});
    REQUIRE(!made.thrown);
    CHECK(!embed::call(made.value, element, {}).thrown);
    CHECK(embed::toDouble(embed::getProperty(element, "hits")) == 3);
}

TEST_CASE("scoped function: a text that is no body is a SyntaxError") {
    bronze::ShadowStackFrame frame;
    for (const char* body : {"if (", "} , function () {", "}); globalThis.escaped = 1; (function () {"}) {
        const embed::CallResult made = handler(body, {});
        REQUIRE(made.thrown);
        CHECK(embed::toUtf8(embed::getProperty(made.value, "name")) == "SyntaxError");
    }
    CHECK(text("typeof escaped") == "undefined");
    CHECK(!handler("return 1; // the end", {}).thrown);
}

TEST_CASE("with: a SyntaxError in strict code only") {
    bronze::ShadowStackFrame frame;
    CHECK(text("new Function('o', 'with (o) { return a; }')({ a: 'found' })") == "found");
    CHECK(text("(() => { try { new Function('o', '\"use strict\"; with (o) {}'); return 'taken'; }"
               " catch (e) { return e.name; } })()") == "SyntaxError");
}

TEST_CASE("class extends Function") {
    bronze::ShadowStackFrame frame;
    CHECK(text("(() => {\n"
               "  class F extends Function {\n"
               "    constructor(body) { super('x', body); this.extra = 1; }\n"
               "    twice(v) { return this(this(v)); }\n"
               "  }\n"
               "  const f = new F('return x * 3');\n"
               "  return [f(2), f.twice(1), f.extra, f instanceof F, f instanceof Function,\n"
               "          Object.getPrototypeOf(f) === F.prototype, typeof f].join();\n"
               "})()") == "6,9,1,true,true,true,function");
}

TEST_CASE("debugger: names inside with are its object's") {
    bronze::ShadowStackFrame frame;
    struct Stop final : debug::Delegate {
        int stops = 0;
        Stop() { REQUIRE(debug::attach(this)); }
        ~Stop() override { debug::detach(); }
        debug::Resume paused(debug::Paused& at) override {
            ++stops;
            CHECK(embed::toDouble(at.evaluate("a * 100 + b").value) == 102);
            CHECK(!at.evaluate("a = 5").thrown);
            CHECK(!at.evaluate("b = 6").thrown);
            CHECK(at.evaluate("nowhere").thrown);
            const std::vector<debug::Scope> scopes = at.scopes(0);
            bool seen = false;
            for (size_t i = 0; i < scopes.size(); ++i) {
                if (scopes[i].kind != bronze::DebugScope::Kind::With) continue;
                seen = true;
                CHECK(scopes[i].names == std::vector<std::string>{"a"});
                CHECK(!at.setVariable(0, i, "a", embed::fromDouble(7)).thrown);
            }
            CHECK(seen);
            return debug::Resume::Continue;
        }
    } stop;
    debug::BreakpointSpec spec;
    spec.file = "with_debug.js";
    spec.line = 3;
    debug::setBreakpoint(spec);
    const embed::CallResult r = bronze::eval::evalScript(
        "function f(o, b) {\n"
        "  with (o) {\n"
        "    return a * 10 + b;\n"
        "  }\n"
        "}\n"
        "f({ a: 1 }, 2);\n",
        named("with_debug.js"));
    REQUIRE(!r.thrown);
    CHECK(embed::toDouble(r.value) == 76);
    CHECK(stop.stops == 1);
}
