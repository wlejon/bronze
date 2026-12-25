// What a stopped statement names, and which statement gave a name its value,
// read off the script's sites (support/debug_script.h).

#include <algorithm>

#include "embed/embed_debug_state.h"

namespace bronze::embed::debug {

namespace {

bool writes(const DebugSite& s, const std::string& path) {
    return std::find(s.writes.begin(), s.writes.end(), path) != s.writes.end();
}

// The scope that declares `name`, seen from `scope`.
uint32_t declaredIn(const DebugScript& data, uint32_t scope, const std::string& name) {
    for (uint32_t s = scope; s < data.scopes.size(); s = data.scopes[s].parent) {
        const std::vector<DebugName>& names = data.scopes[s].names;
        if (std::any_of(names.begin(), names.end(), [&](const DebugName& n) { return n.name == name; })) return s;
    }
    return DebugScope::kNoParent;
}

}  // namespace

std::vector<std::string> Paused::mentioned(size_t frame) const {
    std::vector<std::string> out;
    if (frame >= impl_.entries.size()) return out;
    const uint32_t number = impl_.entries[frame].site;
    const LoadedScript* script = scriptOf(number);
    if (!script) return out;
    const DebugSite& site = script->site(number);
    out = site.reads;
    for (const std::string& w : site.writes) {
        if (std::find(out.begin(), out.end(), w) == out.end()) out.push_back(w);
    }
    return out;
}

std::optional<Location> Paused::writtenAt(size_t frame, const std::string& path) const {
    if (frame >= impl_.entries.size()) return std::nullopt;
    const uint32_t number = impl_.entries[frame].site;
    LoadedScript* script = scriptOf(number);
    if (!script) return std::nullopt;
    const DebugScript& data = script->data;
    const DebugSite& here = script->site(number);
    const std::string root = path.substr(0, path.find_first_of(".["));
    const uint32_t declared = root == "this" ? DebugScope::kNoParent : declaredIn(data, here.scope, root);
    if (root != "this" && declared == DebugScope::kNoParent) return std::nullopt;

    // The nearest before it in the same function; else, for a name from
    // further out, the only statement that writes it.
    const uint32_t self = number - script->base;
    std::optional<uint32_t> before;
    std::vector<uint32_t> elsewhere;
    for (uint32_t i = 0; i < data.sites.size(); ++i) {
        const DebugSite& s = data.sites[i];
        if (i == self || !writes(s, path)) continue;
        if (root != "this" && declaredIn(data, s.scope, root) != declared) continue;
        if (s.function == here.function) {
            if (i < self) before = i;
        } else {
            elsewhere.push_back(i);
        }
    }
    if (before) return script->written(script->base + *before);
    if (elsewhere.size() == 1) return script->written(script->base + elsewhere.front());
    return std::nullopt;
}

}  // namespace bronze::embed::debug
