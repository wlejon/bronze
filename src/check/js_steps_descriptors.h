#pragma once

// `Object.defineProperty(o, "k", { value: v, enumerable: true })` and
// `Object.defineProperties(o, { k: { value: v } })` where the text says all of
// each descriptor but its `value`: the definitions they are (20.1.2.3,
// 20.1.2.4), as 6.2.6.5 ToPropertyDescriptor would read them.

#include "ast/ast.h"

#include <algorithm>
#include <array>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace bronze::check::js_steps {

// Whether a property of this name is an element: a canonical index below 2^32 - 1.
inline bool isIndex(const std::string& name) {
    if (name.empty() || name.size() > 10 || (name[0] == '0' && name.size() > 1)) return false;
    if (!std::all_of(name.begin(), name.end(), [](char c) { return c >= '0' && c <= '9'; })) return false;
    return std::stoull(name) < 4294967295ull;
}

struct Definition {
    std::string key;
    std::string operation;             // which fields there are, and what the attributes among them are
    const ast::Expr* value = nullptr;  // none without the field
};

// A property that is written `key: expression`, with no key that is worked out.
inline bool isWritten(const ast::ObjectProp& p) {
    return !p.computed() && !p.isMethod && !p.coverInitialized && p.accessor == ast::AccessorKind::None && p.value &&
           !dynamic_cast<const ast::SpreadElement*>(p.value.get());
}

inline std::optional<Definition> definition(const std::string& key, const ast::Expr& descriptor) {
    static const std::array<std::string, 3> attributes{"writable", "enumerable", "configurable"};
    const auto* o = dynamic_cast<const ast::ObjectLit*>(&descriptor);
    if (!o || o->isModuleNamespace) return std::nullopt;
    Definition d;
    d.key = key;
    std::array<std::string, 3> says;
    for (const ast::ObjectProp& p : o->props) {
        if (!isWritten(p)) return std::nullopt;
        if (p.key == "value") {
            if (d.value) return std::nullopt;
            d.value = p.value.get();
            continue;
        }
        const auto at = std::find(attributes.begin(), attributes.end(), p.key);
        const auto* is = dynamic_cast<const ast::BoolLit*>(p.value.get());
        if (at == attributes.end() || !is) return std::nullopt;
        std::string& said = says[static_cast<size_t>(at - attributes.begin())];
        if (!said.empty()) return std::nullopt;
        said = (is->value ? " " : " not ") + p.key;
    }
    d.operation = "define own";
    if (d.value) d.operation += " value";
    for (const std::string& s : says) d.operation += s;
    return d;
}

// None where the text leaves something open, or where the order the keys are
// taken in is not the one they are written in.
inline std::optional<std::vector<Definition>> definitions(const ast::Call& c, const std::string& member) {
    std::vector<Definition> all;
    if (member == "defineProperty") {
        if (c.args.size() != 3 || dynamic_cast<const ast::SpreadElement*>(c.args[0].get())) return std::nullopt;
        const auto* key = dynamic_cast<const ast::StringLit*>(c.args[1].get());
        if (!key || key->value == "__proto__" || isIndex(key->value)) return std::nullopt;
        const auto d = definition(key->value, *c.args[2]);
        if (!d) return std::nullopt;
        all.push_back(*d);
        return all;
    }
    if (member != "defineProperties" || c.args.size() != 2 || dynamic_cast<const ast::SpreadElement*>(c.args[0].get())) return std::nullopt;
    const auto* map = dynamic_cast<const ast::ObjectLit*>(c.args[1].get());
    // Of no key at all it still looks at the object.
    if (!map || map->isModuleNamespace || map->props.empty()) return std::nullopt;
    std::set<std::string> keys;
    for (const ast::ObjectProp& p : map->props) {
        if (!isWritten(p) || p.key == "__proto__" || isIndex(p.key) || !keys.insert(p.key).second) return std::nullopt;
        const auto d = definition(p.key, *p.value);
        if (!d) return std::nullopt;
        all.push_back(*d);
    }
    return all;
}

}  // namespace bronze::check::js_steps
