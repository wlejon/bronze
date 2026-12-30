// The errors that compiled code throws by itself, where no operation of the
// runtime's finds the fault.

#include "abi/bronze_abi.h"
#include "runtime/exception.h"
#include "runtime/profile.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/string.h"
#include "runtime/value.h"

namespace bronze::runtime {

extern "C" {

// 9.1.1.3.4 GetThisBinding on a derived constructor's environment before
// `super()` has returned. The message is V8's, which is what a program that
// prints one compares against.
uint64_t bronze_this_unbound() {
    recordHelperCall("bronze_this_unbound");
    return rtThrowReferenceError(
               "Must call super constructor in derived class before accessing 'this' or "
               "returning from derived constructor")
        .rawBits();
}

// 10.2.2 [[Construct]] step 10.c: a derived constructor's `return` of a value
// that is neither an object nor undefined.
uint64_t bronze_derived_return_error() {
    recordHelperCall("bronze_derived_return_error");
    return rtThrowTypeError("Derived constructors may only return object or undefined").rawBits();
}

// An error of any kind, with any message.
uint64_t bronze_raise(int32_t kind, uint64_t messageBits) {
    recordHelperCall("bronze_raise");
    static constexpr ErrorKind kKinds[] = {ErrorKind::TypeError, ErrorKind::ReferenceError, ErrorKind::RangeError, ErrorKind::SyntaxError};
    return rtThrowError(kKinds[kind & 3], rtUtf8Chars(Value(messageBits).asString<StringHeader>())).rawBits();
}

}  // extern "C"

}  // namespace bronze::runtime
