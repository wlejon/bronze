// Names only the host can answer (embed::setNamedGlobalHook), as a page's
// elements by their id: `in` agrees with a read of the name.

#include <doctest/doctest.h>

#include <string>
#include <string_view>

#include "embed/embed.h"
#include "eval/eval.h"
#include "runtime/gc.h"

namespace {

namespace embed = bronze::embed;

bool present = true;

embed::NamedGlobal elementById(std::string_view name) {
    embed::NamedGlobal out;
    if (present && name == "someElement") {
        out.value = embed::fromDouble(7);
        out.found = true;
    }
    out.settled = false;
    return out;
}

struct Hooked {
    Hooked() { embed::setNamedGlobalHook(&elementById); }
    ~Hooked() {
        embed::setNamedGlobalHook(nullptr);
        embed::forgetAbsentGlobals();
    }
};

std::string run(const std::string& source) {
    bronze::eval::installDefaultDynamicHooks();
    bronze::eval::EvalOptions options;
    options.filename = "named_global.js";
    options.livesForProcess = true;
    const embed::CallResult r = bronze::eval::evalScript(source, options);
    CHECK(!r.thrown);
    return embed::toUtf8(r.value);
}

}  // namespace

TEST_CASE("named globals: `in` on the global object asks the host last") {
    bronze::ShadowStackFrame frame;
    const Hooked hooked;
    const std::string source =
        "(() => {\n"
        "  const out = [];\n"
        "  for (let i = 0; i < 3; i++) {\n"
        "    out.push('someElement' in globalThis, Reflect.has(globalThis, 'someElement'));\n"
        "  }\n"
        "  out.push('otherElement' in globalThis, 'Array' in globalThis, 'someElement' in {});\n"
        "  return out.join();\n"
        "})()";
    present = true;
    CHECK(run(source) == "true,true,true,true,true,true,false,true,false");
    present = false;
    CHECK(run(source) == "false,false,false,false,false,false,false,true,false");
}
