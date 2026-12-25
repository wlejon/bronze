#pragma once

#include <string>
#include <vector>
#include "abi/bronze_abi.h"
#include "runtime/value.h"

namespace bronze::runtime {

void bronze_register_code_ranges_internal(const void* ranges, uint32_t count);
void bronze_unregister_code_ranges_internal(const void* ranges, uint32_t count);
const bronze_code_range* find_code_range(const void* pc);

// A pc inside compiled JS: the function's code range and the source position
// of the instruction there, read off the pc table the backend emitted
// (bronze_pc_entry). Falls back to the function's definition position when
// the table has no entry at or before the pc. `pc` is the instruction's own
// address, so a caller frame passes its return address minus one — the byte
// of the call, not the instruction after it. `file` is the source file of
// that position, which is not always the descriptor's: a program's merged top
// level holds every imported module's top-level statements.
struct CodeSite {
    const bronze_code_range* range = nullptr;
    // The function the position is in: the range's own, or, inside a call
    // compiled in place, that call's callee (bronze_inline_frame).
    const bronze_fn_desc* desc = nullptr;
    uint32_t line = 0;
    uint32_t col = 0;
    const char* file = nullptr;
    // The position's inline frame in `range` (1-based), 0 for the range's own
    // code.
    uint32_t inline_frame = 0;
};
// False when `pc` is in no registered code range, or in one with no descriptor.
// The site is the innermost frame at `pc`; outer_code_site steps out of it.
bool find_code_site(const void* pc, CodeSite& out);
// The frame around an inlined one: the function its call was compiled into,
// at the call's position. False for a range's own code, which has none.
bool outer_code_site(CodeSite& site);


// A run of a unit's lines that came from another file: from `line` on (until
// the next span), the text is `file`'s from `fileLine` on. `cols` is how much
// of the span's first line the unit itself put before it.
struct SourceSpan {
    uint32_t line = 1;
    std::string file;
    uint32_t fileLine = 1;
    uint32_t cols = 0;
};
// The files a unit an embedder joined of several (a page's classic scripts)
// is made of, in line order: a stack trace names those. Replaces what was said
// of `unit` before; empty forgets it. Process-wide, any thread.
void setSourceSpans(const std::string& unit, std::vector<SourceSpan> spans);
// A position in a unit by the one in the file it came from; unchanged when
// nothing was said of the unit.
void toSourceSpan(std::string& file, uint32_t& line, uint32_t& col);

// Where the innermost frame of the calling thread is, when that is JS of the program's own (false in a builtin):
// in `file`, which is one of its image's own pointers, at a 1-based line and byte column.
struct JsPosition {
    const bronze_fn_desc* desc = nullptr;
    const char* file = nullptr;
    uint32_t line = 0;
    uint32_t col = 0;
};
bool rtInnermostJsPosition(JsPosition& out);
// A registered function of `file` (the same pointer) whose code `has` answers for, or null.
const bronze_fn_desc* rtDescInFile(const char* file, bool (*has)(const void* code));

struct StackSite;  // stack_call_sites.h
// The text of a stack taken now, and its lines taken apart when `sites` asks.
std::string bronze_format_stack_trace(Value errorObj, Value skipFn = Value::fromUndefined(),
                                      std::vector<StackSite>* sites = nullptr);
void bronze_install_stack(Value errorObj, Value skipFn = Value::fromUndefined());

// Walks up to a few native frames to name the innermost compiled JS caller
// (`@fnName:line`) for runtime profiling without JS heap allocations.
bool findCurrentJsCaller(char* outBuf, size_t outSize);

}  // namespace bronze::runtime
