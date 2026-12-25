#pragma once

#include <cstdint>
#include <string>

// Source maps (ECMA-426) of the scripts a program was compiled from: a script
// whose last `//# sourceMappingURL=` names a map, inline or beside the file,
// has its positions reported in the files the map names.
//
// Nothing is read until a position in the script is first reported, by an
// error's stack or a profile; the answer, no map included, is kept after that.
namespace bronze::runtime {

// Replaces a position in a compiled script (1-based line, 1-based byte column)
// by the one its map gives. False, and nothing changed, when the script has no
// map, or its map says nothing of that position. Any thread.
bool toOriginalPosition(std::string& file, uint32_t& line, uint32_t& col);

}  // namespace bronze::runtime
