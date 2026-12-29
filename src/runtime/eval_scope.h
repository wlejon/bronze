#pragma once

#include <string>

#include "runtime/value.h"

namespace bronze::runtime {

// Direct eval at run time. parse/with_scope.h writes these calls, at the call
// of `eval` and at the head of the code it runs, and they are resolved as the
// module registry's intrinsics are (module_registry.h). Undefined for any
// other name.
//
//   __bronze_direct_eval(f, self, scope, caller, ...args)
//       19.2.1 in the caller's scope when f is the eval function, else
//       f.call(self, ...args). `scope` says what the caller's names are, for
//       the compile; `caller` is [access, ...objects], for the run.
//   __bronze_eval_caller()          that array, in the code being run
//   __bronze_eval_key(v)            7.1.19 ToPropertyKey
//   __bronze_eval_declare(o, "x,y") 19.2.1.3: gives o the variables it does
//       not have; the global object when o is undefined, and then a
//       SyntaxError where a script declared the name with let, const or class
Value rtEvalIntrinsic(const std::string& name);

// 19.2.1 from step 2 on, by the host (host_globals.h DynamicEvalHost). Empty
// `scope`: an indirect eval.
Value rtEvalSource(Value source, const std::string& scope);

}  // namespace bronze::runtime
