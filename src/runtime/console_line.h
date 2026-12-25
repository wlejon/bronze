#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "runtime/gc.h"
#include "runtime/value.h"

namespace bronze::runtime {

enum class ConsoleOut { Out, Err };

// One console call's text as it is put together: the arguments joined by a
// space, or, when the first is a string with `%` specifiers and others follow,
// filled into it as node's util.format does. Generated code hands the pieces
// over one at a time and the whole line is written at its end.
//
// Nothing here runs user code or allocates a JS value (il::Op::Print is
// declared so): an object under `%s` is inspected even when it has a toString
// of its own, `%d`, `%i` and `%f` of an object are NaN, and `%j` of an object
// is its inspect text.
class ConsoleLine {
public:
    explicit ConsoleLine(ConsoleOut to) : to_(to) {}

    void add(Value v);
    // Writes the line, indented by the open groups, and is empty again.
    void end();

private:
    std::string textOf(Value v) const;
    bool convert(char specifier, Value v, std::string& out) const;
    // Puts `v` where the next specifier is; false, with the rest of the format
    // written, when there is none.
    bool fill(Value v);

    ConsoleOut to_;
    std::string text_;
    std::string format_;
    size_t at_ = 0;  // how much of format_ is in text_
    uint32_t pieces_ = 0;
    bool formatting_ = false;
};

// A finished line, indented by the open groups and terminated.
void rtConsoleWrite(std::string_view line, ConsoleOut to);
// A whole console call.
void rtConsoleWriteValues(uint32_t argc, const uint64_t* argv, ConsoleOut to);
// console.group's and console.groupEnd's step of the indentation.
void rtConsoleIndent(int columns);

// The members past the five that log and the timers (builtin_console.cpp):
// assert, clear, count, countReset, dir, dirxml, group, groupCollapsed,
// groupEnd, table and trace.
void rtInstallConsoleMembers(Rooted<Value>& console);

}  // namespace bronze::runtime
