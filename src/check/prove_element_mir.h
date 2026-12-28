#pragma once

#include "check/prove_property_read.h"

#include <cstddef>
#include <optional>

namespace brass {
class Function;
}

namespace bronze::check {

// The machine IR of `o[k]`, for every receiver and every key, against the
// standard's read, its site's cell and the module's stubs included.
//
// It is run once for each thing the site's cell and the thread's table can say
// of the receiver's shape and the key: that they are of another pair, or whose
// slot holds the property, how many links up, by the shape or by a
// dictionary's generation. What an entry of this pair says is what the read is
// by the proofs of the tables (check/prove_element_table.h) and of reading
// through an entry (check/prove_property_read.h). What an Array, a typed array
// and a String hold at an index is where their headers say.
//
// `index`: the key, for source that names it as a literal (`o[3]`).
ReadProof proveCompiledElementRead(const brass::Function& mir, size_t firstSourceParam,
                                   std::optional<double> index = std::nullopt);

// And of `o[k] = v`: every word it writes is one the standard's write calls for,
// and each of those is written, or the runtime is asked, once, to do that write.
ReadProof proveCompiledElementWrite(const brass::Function& mir, size_t firstSourceParam, bool strict,
                                    std::optional<double> index = std::nullopt);

}  // namespace bronze::check
