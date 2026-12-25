#include "embed/embed_coverage.h"

#include <algorithm>
#include <map>
#include <mutex>
#include <set>
#include <utility>

#include "embed/embed_debug_state.h"
#include "runtime/atomic_ref.h"
#include "support/source.h"

namespace bronze::embed::debug {

namespace {

struct Covered {
    std::mutex mutex;
    std::set<uint32_t> scripts;  // by their first site
};

Covered& covered() {
    static auto* c = new Covered();
    return *c;
}

// The flag is on a site until it has run (embed_debug_thread.cpp).
bool hasRun(uint32_t site) {
    uint8_t* flags = siteFlags();
    if (!flags || site >= kMaxSites) return false;
    return (runtime::AtomicRef<uint8_t>(flags[site]).load(std::memory_order_relaxed) & kCoverageFlag) == 0;
}

void flagScript(uint32_t id, bool on) {
    const LoadedScript* script = scriptOf(id);
    if (!script) return;
    for (uint32_t i = 0; i < script->data.sites.size(); ++i) flagSite(id + i, kCoverageFlag, on);
}

// Which functions had a statement of their own run, the nested ones' aside.
std::vector<bool> enteredFunctions(const LoadedScript& script) {
    std::vector<bool> entered(script.data.functions.size());
    for (uint32_t i = 0; i < script.data.sites.size(); ++i) {
        if (hasRun(script.base + i)) entered[script.data.sites[i].function] = true;
    }
    return entered;
}

}  // namespace

void coverScript(uint32_t id) {
    const LoadedScript* script = scriptOf(id);
    if (!script || script->base != id) return;
    Covered& c = covered();
    std::lock_guard<std::mutex> lock(c.mutex);
    if (c.scripts.insert(id).second) flagScript(id, true);
}

void resetCoverage() {
    Covered& c = covered();
    std::lock_guard<std::mutex> lock(c.mutex);
    for (const uint32_t id : c.scripts) flagScript(id, true);
}

void stopCoverage() {
    Covered& c = covered();
    std::lock_guard<std::mutex> lock(c.mutex);
    for (const uint32_t id : c.scripts) flagScript(id, false);
    c.scripts.clear();
}

std::vector<uint32_t> coveredScripts() {
    Covered& c = covered();
    std::lock_guard<std::mutex> lock(c.mutex);
    return {c.scripts.begin(), c.scripts.end()};
}

std::vector<FunctionRange> functionCoverage(uint32_t id) {
    Covered& c = covered();
    std::lock_guard<std::mutex> lock(c.mutex);
    const LoadedScript* script = c.scripts.count(id) != 0 ? scriptOf(id) : nullptr;
    if (!script) return {};
    const DebugScript& data = script->data;
    const LineTable table(data.text);
    const std::vector<uint32_t>& starts = table.lineStarts();
    const auto size = static_cast<uint32_t>(data.text.size());
    const auto offset = [&](uint32_t line, uint32_t column) {
        if (line == 0 || line > starts.size()) return size;
        return std::min(starts[line - 1] + (column == 0 ? 0 : column - 1), size);
    };
    const std::vector<bool> entered = enteredFunctions(*script);
    std::vector<FunctionRange> out;
    for (size_t f = 0; f < data.functions.size(); ++f) {
        const DebugFunction& fn = data.functions[f];
        FunctionRange r;
        r.name = fn.name;
        r.begin = f == 0 ? 0 : offset(fn.line, fn.column);
        r.end = f == 0 ? size : offset(fn.endLine, fn.endColumn);
        r.reached = entered[f];
        out.push_back(std::move(r));
    }
    return out;
}

std::vector<FileCoverage> coverage() {
    std::map<std::string, std::map<uint32_t, bool>> lines;
    std::map<std::string, std::map<std::pair<uint32_t, std::string>, bool>> functions;
    Covered& c = covered();
    std::lock_guard<std::mutex> lock(c.mutex);
    for (const uint32_t id : c.scripts) {
        LoadedScript* script = scriptOf(id);
        if (!script) continue;
        const DebugScript& data = script->data;
        const std::vector<bool> entered = enteredFunctions(*script);
        for (uint32_t i = 0; i < data.sites.size(); ++i) {
            const bool ran = hasRun(id + i);
            // A closing brace is not something to have tested.
            if (data.sites[i].kind == DebugSiteKind::End) continue;
            const Location at = script->written(id + i);
            const auto [it, added] = lines[at.file].emplace(at.line, ran);
            if (!added) it->second = it->second && ran;
        }
        for (size_t f = 0; f < data.functions.size(); ++f) {
            const DebugFunction& fn = data.functions[f];
            if (f == 0 && fn.name.empty()) continue;  // the file's top level
            const Location at = script->written(id + fn.firstSite);
            bool& reached = functions[at.file][{at.line, fn.name}];
            reached = reached || entered[f];
        }
    }
    std::vector<FileCoverage> out;
    for (const auto& [file, numbers] : lines) {
        FileCoverage f;
        f.file = file;
        for (const auto& [line, reached] : numbers) f.lines.push_back({line, reached});
        for (const auto& [at, reached] : functions[file]) f.functions.push_back({at.second, at.first, reached});
        out.push_back(std::move(f));
    }
    return out;
}

}  // namespace bronze::embed::debug
