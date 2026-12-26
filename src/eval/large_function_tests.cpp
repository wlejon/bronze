// A long numeric function (a simulation's step, twenty lines of arithmetic over
// typed arrays) is specialized on what its run has seen like a short one, and
// not optimized from its MIR alone, where every element read asks what it reads.
//
// Asserted from the tier timeline, which says who built what, and not by time.

#include <doctest/doctest.h>

#include <string>

#include <brass/runtime/tier_timeline.hpp>

#include "eval/eval.h"

using brass::runtime::TierEvent;
using brass::runtime::TierEventKind;

TEST_CASE("a function of some two thousand instructions is specialized as it runs") {
    std::string body;
    for (int i = 0; i < 30; ++i) {
        body += "for (let i = 0; i < 40; i++) { const q = i * 3, k = I[i] * " + std::to_string(i + 1) +
                "e-3; V[q] += F[q] * k; V[q + 1] += F[q + 1] * k; P[q] += V[q] * 1e-3; P[q + 1] += V[q + 1] * 1e-3; "
                "if (P[q] > 1e9) P[q] = 0; }\n";
    }
    const std::string src = "const P = new Float64Array(120), V = new Float64Array(120), F = new Float64Array(120).fill(2), "
                            "I = new Float64Array(40).fill(1);\nfunction longStep() {\n" + body +
                            "}\nconst until = Date.now() + 60000;\nwhile (!built() && Date.now() < until) longStep();\n"
                            "globalThis.ended = V[3] > 0 && P[4] === P[7];\n";
    bronze::eval::installDefaultDynamicHooks();
    brass::runtime::clear_tier_timeline();
    brass::runtime::enable_tier_timeline(true);

    bool compiled = false, fromMir = false;
    const auto look = [&] {
        for (const TierEvent& e : brass::runtime::tier_timeline_snapshot()) {
            if (e.name != "longStep") continue;
            if (e.kind == TierEventKind::Tier2Compile && e.ok) compiled = true;
            // The program's thread asks; a worker copies the function's MIR
            // only once the build from IL has been given up.
            if (e.kind == TierEventKind::Tier2Enqueue && e.on_worker) fromMir = true;
        }
    };
    bronze::embed::registerGlobal("built", bronze::embed::makeFunction(
        [&](bronze::Value, std::span<const bronze::Value>) -> bronze::Value {
            look();
            return bronze::embed::fromBool(compiled);
        }));
    bronze::eval::EvalOptions opts;
    opts.filename = "long_step.js";
    const auto result = bronze::eval::evalScript(src, opts);
    brass::runtime::enable_tier_timeline(false);
    CHECK_FALSE(result.thrown);
    CHECK(compiled);
    CHECK_FALSE(fromMir);
}
