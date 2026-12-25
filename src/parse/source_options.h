#pragma once

// How one source file is read where the text alone does not say: what JSX
// becomes, which decorators `@` means, and whether a class field defines or
// assigns. The module loader fills these in per file from the tsconfig.json or
// jsconfig.json that governs it, the command line, and the file's own pragma
// comments; a parser given none reads the language's defaults.

#include <string>
#include <string_view>

namespace bronze {

struct JsxOptions {
    // The classic runtime calls `factory`; the automatic one imports jsx, jsxs
    // and Fragment from `<importSource>/jsx-runtime`.
    bool classic = false;
    // jsxDEV from `<importSource>/jsx-dev-runtime`, with the call's position.
    bool development = false;
    std::string importSource = "react";
    std::string factory = "React.createElement";
    std::string fragmentFactory = "React.Fragment";
};

struct SourceOptions {
    JsxOptions jsx;
    // TypeScript's experimentalDecorators: `(target, key, descriptor)` calls
    // after the class exists, and parameter decorators. Off, `@` is the
    // standard's decorators.
    bool legacyDecorators = false;
    // `design:type`, `design:paramtypes` and `design:returntype` beside the
    // legacy decorators, through Reflect.metadata when a program provides it.
    bool decoratorMetadata = false;
    // TypeScript's useDefineForClassFields. Off, a field is an assignment in
    // the constructor and a field without an initializer is nothing.
    bool defineClassFields = true;
};

// `.jsx` and `.tsx`: the extensions in which `<` may open an element.
bool isJsxPath(std::string_view path);

// Applies the pragma comments ahead of the first token: `@jsxRuntime classic`
// or `automatic`, `@jsxImportSource pkg`, `@jsx h`, `@jsxFrag Fragment`.
void applyJsxPragmas(std::string_view source, JsxOptions& options);

}  // namespace bronze
