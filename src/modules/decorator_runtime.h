#pragma once

#include <string_view>

namespace bronze::modules {

// The specifier the parser imports a decorated class's helpers from, and the
// text of the module it names. The loader supplies it; no file holds it.
inline constexpr std::string_view kDecoratorRuntimeSpecifier = "bronze:decorators";
std::string_view decoratorRuntimeSource();

}  // namespace bronze::modules
