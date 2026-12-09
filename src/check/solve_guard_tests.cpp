// The solver reads a guard's bounds into the values it then sizes: an early
// return on `a < 1 || b < 1 || c < 1` bounds all three below, however the
// `||` chain nests. Without the bounds, a * a may pass 2^53 and the function
// is refused as undecidable.

#include <string>

#include <doctest/doctest.h>

#include "check/solve_fn.h"

using namespace bronze;

TEST_CASE("Solver: an early return on a chain of || bounds every variable in it") {
    const char* shapes[] = {
        // (p || q) || r, how `a < 1 || b < 1 || c < 1` parses
        "function f(a, b, c) { if (a < 1 || b < 1 || c < 1) return 0;"
        " if (a > 99 || b > 99 || c > 99) return 0;"
        " return a * a + b * b === c * c && a < b && a > 20; }",
        // p || (q || r)
        "function f(a, b, c) { if (a < 1 || (b < 1 || c < 1)) return 0;"
        " if (a > 99 || (b > 99 || c > 99)) return 0;"
        " return a * a + b * b === c * c && a < b && a > 20; }",
        // four terms
        "function f(a, b, c, d) { if (a < 1 || b < 1 || c < 1 || d < 1) return 0;"
        " if (a > 99 || b > 99 || c > 99 || d > 99) return 0;"
        " return a * a + b * b + c * c === d * d && a > 10; }",
    };
    for (const char* src : shapes) {
        CAPTURE(std::string(src));
        auto res = check::solveJsFunction(src);
        CHECK(res.error == "");
        REQUIRE(res.sat());
        const auto& v = res.args;
        if (v.size() == 3) {
            CHECK(v[0] * v[0] + v[1] * v[1] == v[2] * v[2]);
            CHECK(v[0] > 20);
            CHECK(v[0] < v[1]);
        } else {
            REQUIRE(v.size() == 4);
            CHECK(v[0] * v[0] + v[1] * v[1] + v[2] * v[2] == v[3] * v[3]);
        }
        for (int64_t x : v) {
            CHECK(x >= 1);
            CHECK(x <= 99);
        }
    }
}
