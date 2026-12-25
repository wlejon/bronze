#pragma once

#include "embed/embed.h"

namespace bronze::host {

// `Bronze.heap`: what the program's heap holds and what keeps it.
//   report(limit?)            everything, by bytes
//   mark()                    a number standing for the heap as it is
//   since(mark, limit?)       what there is more of than at the mark
//   leaks(fn, {warmup, runs}) what each run of `fn` leaves behind
// Each answers { objects, bytes, groups, largest, text }, `text` being the
// same for a person to read.
embed::Value buildHeapNamespace();

}  // namespace bronze::host
