#pragma once

#include <string>
#include <vector>

#include "runtime/value.h"

// The realm's MODULE REGISTRY: the module namespace object each already-
// evaluated module graph left behind, keyed by the module file's canonical
// path.
//
// It exists because a bronze compilation unit is a whole flattened graph. The
// linker merges every file it reached into one program and renames each file's
// module-level bindings into one namespace (`modules/link.cpp`), so "a module"
// has no runtime existence at all — its top level is ordinary top-level
// declarations of the image it was compiled into. Compile the same file into a
// SECOND image and its statements run a second time, in slots the first image
// cannot see. That is right for two independent programs and wrong for two
// compilations that share a realm: a host that compiles a page and then
// compiles a test script against it means one instance of the page's modules,
// the way one module map per context meant it.
//
// So a unit PUBLISHES a namespace for each file it evaluated, and a later unit
// compiled in the same realm treats a path already published as EXTERNAL: it
// parses the file for its export names, emits no statements for it, and binds
// each export from the registry instead (`ModuleOptions::moduleRegistry`).
//
// Per REALM and not per process, because a realm is the boundary a module map
// has in the language: an iframe's document is a different set of module
// instances from its parent's, and the two must not answer each other's
// imports.
//
// What the registry holds is the namespace EXOTIC object (10.4.6), which is
// what makes an export read through it a read of the exporting module's own
// binding rather than of a copy — the namespace's members are getters over the
// canonical slots.

namespace bronze::runtime {

// Publish `ns` under `path` in the current realm, replacing any earlier entry.
// Replacement rather than a refusal: a host that reloads an app compiles the
// page again, and the new instance is the one the next unit must see.
void rtModulePublish(const std::string& path, Value ns);

// As a program publishes the modules it evaluates: before the module's
// statements run, so that one which imports it back finds it. `unit` is the
// program's entry. Then it has run, or, of every module of the unit that has
// not, that it threw `error`: ECMA-262 16.2.1.6.1.3 keeps a module's evaluation
// error, and every later import of the module throws it.
void rtModuleBegin(const std::string& path, Value ns, const std::string& unit);
void rtModuleRan(const std::string& path);
void rtModuleUnitFailed(const std::string& unit, Value error);
// Before any of them: the program `unit` will evaluate the module, and `end` is
// the promise of when it has. Then, for one it has not begun: that a module it
// imports threw `error` (false where it has been begun, or is not claimed); and
// that none of those will be evaluated after all.
void rtModuleClaim(const std::string& path, const std::string& unit, Value end);
bool rtModuleClaimFailed(const std::string& path, Value error);
void rtModuleReleaseUnit(const std::string& unit);
// Whether the module's evaluation threw, and what.
bool rtModuleError(const std::string& path, Value& error);

// The namespace published for `path` in the current realm, or false when the
// realm has none. False is not "an empty module" — it is the answer that makes
// the caller compile the file instead.
bool rtModuleLookup(const std::string& path, Value& out);

// Forget every published entry for `path` in the current realm (in-place
// hot-swap of one module without clearing sibling modules in the realm).
// Whether it has: false while its statements are running, or waiting at an
// `await`.
bool rtModuleHasRun(const std::string& path);

// The program `unit` awaits at its top level: `promise` is its end. And that
// promise for a module that has not run yet, undefined for any other.
void rtModuleUnitWaits(const std::string& unit, Value promise);
Value rtModuleCompletion(const std::string& path);

bool rtModuleRegistryInvalidate(const std::string& path);

// Forget every module published in the current realm. A host that RELOADS a
// page in the same realm calls this first: without it the new compile treats
// every path the old page evaluated as external and binds the OLD instance —
// an edited module's new exports read as undefined, a deleted one keeps
// answering. Clearing also stops the registry keeping the old graph alive.
void rtModuleRegistryClear();
// Another number for each realm, and for each time its registry is cleared: what
// was being loaded into it is told by that to stop.
uint64_t rtModuleRegistryGeneration();

// Every published path in the current realm, in publication order. This is
// what a compiler consults to decide which specifiers resolve to an instance
// that already exists, so it is a list of keys and never of values.
std::vector<std::string> rtModuleRegistryPaths();
// Those whose statements have not all run.
std::vector<std::string> rtModuleRegistryRunning();

// The intrinsics the linker's generated source calls. Named with the
// `__bronze_` prefix every synthetic identifier uses, resolved by the builtin
// ladder (`rtResolveBuiltinGlobal`) and admitted by lowering
// (`Lowerer::isProvidedGlobal`) so that a generated call lowers to `global.get`
// like any other builtin.
//
// `publish(path, ns)`, or with a unit `publish(path, ns, unit)` and `ran(path)`,
// return undefined; `lookup(path)` throws what the module threw, or a catchable
// TypeError for a path the realm never published, which is a compiler bug
// rather than a program's doing and so is reported rather than fatal.
Value rtModuleRegistryIntrinsic(const std::string& name);

}  // namespace bronze::runtime
