// The top-level `let`, `const` and `class` of one classic script, read and
// written by code compiled apart from it (runtime/script_scope.h).

#include <doctest/doctest.h>

#include <string>

#include "embed/embed.h"
#include "eval/eval.h"
#include "runtime/gc.h"

namespace {

namespace embed = bronze::embed;

embed::CallResult evaluate(const std::string& source, bool classic) {
    bronze::eval::installDefaultDynamicHooks();
    bronze::eval::EvalOptions options;
    options.filename = "script_scope.js";
    options.livesForProcess = true;
    options.classicScript = classic;
    options.classicScriptMarker = "__script";
    return bronze::eval::evalScript(source, options);
}

void script(const std::string& source) { CHECK(!evaluate(source, true).thrown); }

// What an expression of another unit gives, or what it throws, as text.
std::string other(const std::string& expression) {
    const embed::CallResult r = evaluate(
        "(() => { try { return String(" + expression + "); } catch (e) { return e.name + ': ' + e.message; } })()", false);
    CHECK(!r.thrown);
    return embed::toUtf8(r.value);
}

std::string refusal(const std::string& source) {
    const embed::CallResult r = evaluate(source, true);
    return r.thrown ? embed::toUtf8(r.value) : "none";
}

struct Page {
    Page() { embed::clearModuleRegistry(); }
    ~Page() { embed::clearModuleRegistry(); }
};

}  // namespace

TEST_CASE("script scope: another unit reads and writes a script's bindings") {
    bronze::ShadowStackFrame frame;
    const Page page;
    script(
        "let n = 1, word = 'a'; const { p, q: [r] } = { p: 5, q: [6] };\n"
        "class Box { constructor() { this.n = n; } }\n"
        "const readN = () => n;\n"
        "function bump() { n += 10; }");
    CHECK(other("[n, word, p, r, typeof Box, new Box().n].join()") == "1,a,5,6,function,1");
    CHECK(other("(n = 4, readN())") == "4");
    CHECK(other("(bump(), n)") == "14");
    CHECK(other("(word += 'b', word)") == "ab");
    CHECK(other("new Function('return n + p')()") == "19");
    CHECK(other("(0, eval)('n++; readN()')") == "15");
    // Bindings, not properties.
    CHECK(other("['n' in globalThis, globalThis.p, typeof readN].join()") == "false,,function");
    CHECK(other("p = 1") == "TypeError: Assignment to constant variable.");
    CHECK(other("Box = 1") == "TypeError: Assignment to constant variable.");
    CHECK(other("p") == "5");
}

TEST_CASE("script scope: a script after another one, and a joined unit") {
    bronze::ShadowStackFrame frame;
    const Page page;
    script("let a = 1; globalThis.__script = 1; let b = a + 1; const get = () => [a, b].join();");
    script("a = 7; const c = a + b; b = c;");
    CHECK(other("get() + ',' + c") == "7,9,9");
}

TEST_CASE("script scope: the dead zone") {
    bronze::ShadowStackFrame frame;
    const Page page;
    script(
        "globalThis.early = [];\n"
        "const look = new Function('name', 'try { return String(eval(name)); } catch (e) { return e.name; }');\n"
        "early.push(look('late'), look('typeof late'), look('Later'));\n"
        "let late = 3;\n"
        "let made = look('made');\n"
        "class Later {}\n"
        "early.push(look('late'), made, look('typeof Later'));");
    CHECK(other("early.join()") == "ReferenceError,ReferenceError,ReferenceError,3,ReferenceError,function");
}

TEST_CASE("script scope: a script that did not get through leaves the rest in the dead zone") {
    bronze::ShadowStackFrame frame;
    const Page page;
    CHECK(refusal("let before = 1; null.x; let after = 2;") != "none");
    CHECK(other("before") == "1");
    CHECK(other("after") == "ReferenceError: Cannot access 'after' before initialization");
}

TEST_CASE("script scope: a name is declared once") {
    bronze::ShadowStackFrame frame;
    const Page page;
    script("let once = 1; const fixed = 2; var loose1 = 3; function loose2() {}");
    const auto twice = [](const char* n) {
        return std::string("SyntaxError: Identifier '") + n + "' has already been declared";
    };
    CHECK(refusal("globalThis.ran = 1; let once = 2;") == twice("once"));
    CHECK(refusal("var once;") == twice("once"));
    CHECK(refusal("function fixed() {}") == twice("fixed"));
    CHECK(refusal("let loose1;") == twice("loose1"));
    CHECK(refusal("class loose2 {}") == twice("loose2"));
    CHECK(other("[typeof ran, once, fixed, loose1].join()") == "undefined,1,2,3");
    // A var again is no fault, and a property nobody declared is shadowed.
    script("var loose1; globalThis.plain = 'property';");
    script("let plain = 'binding';");
    CHECK(other("[loose1, plain, globalThis.plain].join()") == "3,binding,property");
}

TEST_CASE("script scope: a name the language provides may be shadowed") {
    bronze::ShadowStackFrame frame;
    const Page page;
    CHECK(other("typeof Headers") == "function");
    script("let Headers = 'mine'; const URL = 'also';");
    CHECK(other("[Headers, URL, typeof globalThis.URL].join()") == "mine,also,function");
    embed::clearModuleRegistry();
    CHECK(other("[typeof Headers, typeof URL].join()") == "function,function");
}

TEST_CASE("Function and its siblings make instances of the class that extends them") {
    bronze::ShadowStackFrame frame;
    const Page page;
    script(
        "class F extends Function { constructor(...a) { super(...a); this.tag = 1; } twice(x) { return this(this(x)); } }\n"
        "class G extends F {}\n"
        "class Implicit extends Function {}\n"
        "class H {}\n"
        "class Inside { constructor() { this.made = Function('return 1'); } }\n"
        "const Gen = (function* () {}).constructor;\n"
        "class Steps extends Gen { count() { return [...this()].length; } }\n"
        "const f = new F('x', 'return x + 1');");
    CHECK(other("[Object.getPrototypeOf(f) === F.prototype, f instanceof F, f instanceof Function, f.tag, f.twice(1), f.length, "
                "typeof f.call].join()") == "true,true,true,1,3,1,function");
    CHECK(other("[new G('return 2') instanceof G, new G('return 2')(), new Implicit() instanceof Implicit].join()") == "true,2,true");
    CHECK(other("Object.getPrototypeOf(Reflect.construct(Function, ['return 1'], H)) === H.prototype") == "true");
    CHECK(other("Object.getPrototypeOf(new Inside().made) === Function.prototype") == "true");
    CHECK(other("Object.getPrototypeOf(Function('return 1')) === Function.prototype") == "true");
    CHECK(other("[new Steps('yield 1; yield 2').count(), new Steps() instanceof Gen].join()") == "2,true");
}

TEST_CASE("what a script comes to is its last statement's, and no declaration has one") {
    bronze::ShadowStackFrame frame;
    const Page page;
    const auto comesTo = [](const char* source) {
        const embed::CallResult r = evaluate(source, true);
        CHECK(!r.thrown);
        return embed::toUtf8(r.value);
    };
    CHECK(comesTo("function comesToF() {}") == "undefined");
    CHECK(comesTo("var comesToQ = 3") == "undefined");
    CHECK(comesTo("let comesToL = 1; const comesToC = 2; class ComesToK {}") == "undefined");
    CHECK(comesTo("4; var comesToR = 3; let comesToM = 5") == "4");
    CHECK(comesTo("comesToR = 6") == "6");
}

TEST_CASE("a script's HTML-like comments, which a module has not") {
    bronze::ShadowStackFrame frame;
    const Page page;
    script("<!-- hidden from old browsers\nvar htmlN = 3; <!-- the rest\n--> and this\nhtmlN = htmlN --> 0 ? 'above' : 'not';");
    CHECK(other("htmlN") == "above");
    CHECK(other("(0, eval)('5 <!-- five')") == "5");
    CHECK(other("(() => { let y = 1, x = 0; return [x<!--y, y].join(); })()") == "true,0");
}

TEST_CASE("an accessor on another realm's global that closes over this one's names") {
    bronze::ShadowStackFrame frame;
    const Page page;
    bronze::Realm* inner = embed::createRealm();
    embed::Persistent innerGlobal;
    {
        const embed::RealmScope inside(inner);
        const embed::CallResult r = evaluate("globalThis", false);
        CHECK(!r.thrown);
        innerGlobal.set(r.value);
    }
    const embed::CallResult define = evaluate(
        "(() => { let captured = 5; return (g) => Object.defineProperty(g, 'seen', { get() { return captured++; }, configurable: true }); })()", false);
    CHECK(!define.thrown);
    const bronze::Value args[] = {innerGlobal.get()};
    CHECK(!embed::call(define.value, bronze::Value::fromUndefined(), args).thrown);
    {
        const embed::RealmScope inside(inner);
        CHECK(other("seen") == "5");
        CHECK(other("typeof seen") == "number");
        CHECK(other("globalThis.seen + (() => seen)()") == "15");
    }
    innerGlobal.set(bronze::Value::fromUndefined());
    embed::destroyRealm(inner);
}

TEST_CASE("an accessor runs in the realm it was made in, however it is reached") {
    bronze::ShadowStackFrame frame;
    const Page page;
    bronze::Realm* inner = embed::createRealm();
    embed::Persistent made;
    {
        const embed::RealmScope inside(inner);
        script(
            "globalThis.who = 'inner';\n"
            "class K { get w() { return who; } static get s() { return globalThis.who; } set to(v) { got = v; } }\n"
            "var got = 'none';\n"
            "var mine = { K, get w() { return who; }, get g() { return globalThis; }, set to(v) { got = v; }, told() { return got; } };");
        const embed::CallResult r = evaluate("mine", false);
        CHECK(!r.thrown);
        made.set(r.value);
    }
    const embed::CallResult take = evaluate("(o) => { globalThis.theirs = o; globalThis.who = 'outer'; }", false);
    CHECK(!take.thrown);
    const bronze::Value args[] = {made.get()};
    CHECK(!embed::call(take.value, bronze::Value::fromUndefined(), args).thrown);
    // Each more than once: found, and then from the site's cache.
    const auto thrice = [](const std::string& read) {
        return other("(() => { const out = []; for (let i = 0; i < 3; i++) out.push(" + read + "); return out.join(); })()");
    };
    CHECK(thrice("theirs.w") == "inner,inner,inner");
    CHECK(thrice("theirs['w' + '']") == "inner,inner,inner");
    CHECK(thrice("theirs.g === globalThis") == "false,false,false");
    CHECK(thrice("Object.create(theirs).w") == "inner,inner,inner");
    CHECK(thrice("new theirs.K().w + theirs.K.s") == "innerinner,innerinner,innerinner");
    CHECK(thrice("(theirs.to = i, theirs.told())") == "0,1,2");
    CHECK(thrice("(theirs['t' + 'o'] = i + 5, theirs.told())") == "5,6,7");
    CHECK(thrice("(new theirs.K().to = i + 8, theirs.told())") == "8,9,10");
    CHECK(other("[who, typeof got].join()") == "outer,undefined");
    CHECK(!evaluate("delete globalThis.theirs, delete globalThis.who", false).thrown);
    made.set(bronze::Value::fromUndefined());
    embed::destroyRealm(inner);
}

TEST_CASE("script scope: a page reloaded in its realm declares its names again") {
    bronze::ShadowStackFrame frame;
    const Page page;
    script("let again = 1;");
    embed::clearModuleRegistry();
    CHECK(other("typeof again") == "undefined");
    script("const again = 2;");
    CHECK(other("again") == "2");
}
