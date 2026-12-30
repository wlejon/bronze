#pragma once

// The private names of classes (ECMA-262 6.2.12), and the bindings that a class
// has of its own for them, with names that no source can spell.
//
// An accessor is two elements, one for each half, and an object has both
// whichever the class has: that is what tells whether it has the name.

#include "ast/ast.h"

#include <algorithm>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

namespace bronze::check::js_private {

struct Name {
    enum { Field, Method, Accessor } kind = Field;
    bool isStatic = false, getter = false, setter = false;
    std::string name;
};

inline std::string setterOf(const std::string& name) { return name + "\x01set"; }
inline std::string functionOf(const std::string& name) { return name + "\x01" "fn"; }
inline std::string setterFunctionOf(const std::string& name) { return name + "\x01setfn"; }
inline std::string functionOf(const ast::ClassMethod& m) {
    return m.accessor == ast::AccessorKind::Setter ? setterFunctionOf(m.name) : functionOf(m.name);
}

// Those that a class declares, each once, in the order they come.
inline std::vector<Name> namesOf(const std::vector<ast::ClassMethod>& elements) {
    std::vector<Name> all;
    for (const ast::ClassMethod& m : elements) {
        if (!m.isPrivate()) continue;
        auto at = std::find_if(all.begin(), all.end(), [&](const Name& p) { return p.name == m.name; });
        if (at == all.end()) {
            all.push_back({});
            at = std::prev(all.end());
            at->name = m.name;
        }
        at->isStatic = m.isStatic;
        at->kind = m.isField ? Name::Field : m.accessor == ast::AccessorKind::None ? Name::Method : Name::Accessor;
        at->getter |= m.accessor == ast::AccessorKind::Getter;
        at->setter |= m.accessor == ast::AccessorKind::Setter;
    }
    return all;
}

// What a name is in the innermost of these classes, the last, that declares it.
inline std::optional<Name> find(const std::vector<const std::vector<ast::ClassMethod>*>& classes, const std::string& name) {
    for (size_t i = classes.size(); i-- > 0;) {
        for (const Name& p : namesOf(*classes[i])) {
            if (p.name == name) return p;
        }
    }
    return std::nullopt;
}

}  // namespace bronze::check::js_private
