#include <bronze/bronze_c_api.h>
#include "embed/embed.h"
#include <iostream>

int main() {
    using namespace bronze;

    embed::registerGlobal(
        "nativeAdd",
        embed::makeFunction([](Value, std::span<const Value> args) -> Value {
            double a = args.size() > 0 ? embed::toDouble(args[0]) : 0.0;
            double b = args.size() > 1 ? embed::toDouble(args[1]) : 0.0;
            return embed::fromDouble(a + b);
        }, 2, "nativeAdd"));

    bronze_call_result_t res = bronze_c_eval_script("nativeAdd(19, 23)", 0, nullptr);
    if (res.thrown) {
        std::cerr << embed::uncaughtReport(Value::fromRawBits(res.value)) << "\n";
        bronze_c_stop_background_compiles();
        return 1;
    }

    const double out = embed::toDouble(Value::fromRawBits(res.value));
    std::cout << "nativeAdd(19, 23) = " << out << "\n";
    bronze_c_stop_background_compiles();
    return (out == 42.0) ? 0 : 1;
}
