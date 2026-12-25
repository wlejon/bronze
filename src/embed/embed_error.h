#pragma once

// Where an error came from, for a host that reports the ones nothing caught
// (window.onerror's file, line and column).

#include <cstdint>
#include <string>

#include "embed/embed.h"

namespace bronze::embed {

struct ErrorPlace {
    std::string file;  // empty when the value names no place
    uint32_t line = 0;    // 1-based, as `column` is
    uint32_t column = 0;
};

// The innermost frame of `thrown`'s `stack` that is in a file: where the Error
// was made, in the source its map names when it has one. A thrown value that
// is no Error, or whose `stack` is not a trace's text, has no place.
BRONZE_EMBED_API ErrorPlace placeOfError(Value thrown);

}  // namespace bronze::embed
