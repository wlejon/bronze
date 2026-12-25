#pragma once

#include "wasm/module.h"
#include "wasm/reader.h"

#include <string>
#include <vector>

// Types as text, read from the binary form.
//
// An index is printed as the module has it. Naming a declared type by another
// index of an equal type would not do inside a recursion group, whose members
// refer to one another: the group read back would be a different one.

namespace bronze::wasm::wat {

struct TypeText {
    // The definitions, one to an entry: "(type (;0;) (func))", or a whole
    // "(rec ...)".
    std::vector<std::string> definitions;
    // Per type, " (param i32) (result i32)" of a function, else empty.
    std::vector<std::string> signatures;
};

// Of a module that decodeModule accepted.
TypeText typeSectionText(const Module& module);

// "i32", "anyref", "(ref null 3)": the value type at the reader's position.
std::string valTypeText(Reader& r);
// "any", "nofunc", "3": the heap type there.
std::string heapTypeText(Reader& r);
// The heap type of a decoded reference type. The caller keeps a TypeNaming of
// the module, by which a declared type gets its index.
std::string heapTypeText(ValType type);

// The immediates of a typed-reference, struct, array or cast instruction, each
// after a space; "" for one that has none.
std::string gcImmediates(Op op, Reader& r);

}  // namespace bronze::wasm::wat
