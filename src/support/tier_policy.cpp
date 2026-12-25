#include "support/tier_policy.h"

#include <cstdlib>
#include <fstream>

namespace bronze::support {

namespace {

std::string environment(const char* name) {
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
}

TierPolicy readPolicy() {
    TierPolicy p;
    const std::string tiers = environment("BRONZE_TIERS");
    if (tiers == "0") p.tiers = TierPolicy::Tiers::Interpreted;
    if (tiers == "2") p.tiers = TierPolicy::Tiers::Optimized;
    if (const std::string path = environment("BRONZE_TIERS_SKIP"); !path.empty()) {
        std::ifstream in(path, std::ios::binary);
        for (std::string line; std::getline(in, line);) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (!line.empty()) p.skipped.insert(line);
        }
    }
    p.listPath = environment("BRONZE_TIERS_LIST");
    return p;
}

}  // namespace

bool TierPolicy::mayOptimize(std::string_view name) const {
    if (skipped.empty()) return true;
    constexpr std::string_view kWrapper = "__wrapper_";
    if (name.substr(0, kWrapper.size()) == kWrapper) name.remove_prefix(kWrapper.size());
    return skipped.count(std::string(name)) == 0;
}

const TierPolicy& tierPolicy() {
    static const TierPolicy policy = readPolicy();
    return policy;
}

void appendTierList(const std::vector<std::string>& lines) {
    std::ofstream out(tierPolicy().listPath, std::ios::binary | std::ios::app);
    for (const std::string& line : lines) out << line << '\n';
}

}  // namespace bronze::support
