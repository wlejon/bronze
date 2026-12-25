// The console's members past log, info, debug, warn, error and the timers
// (rt_print.cpp), in node's output: each writes through the same lines.

#include <algorithm>
#include <climits>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/builtin_object.h"
#include "runtime/console_line.h"
#include "runtime/gc.h"
#include "runtime/heap.h"
#include "runtime/map.h"
#include "runtime/object.h"
#include "runtime/profile.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/stack_trace.h"
#include "runtime/string.h"
#include "runtime/value.h"

namespace bronze::runtime {
namespace {

uint64_t undefinedBits() { return Value::fromUndefined().rawBits(); }

std::string textOfString(Value v) { return rtUtf8Chars(v.asString<StringHeader>()); }

// ---- assert, trace ----------------------------------------------------------

// `prefix`, with the arguments from `first` on after it: a string joins it as
// `prefix: text`, so that it may be a format as well.
void writePrefixed(const std::string& prefix, RootedArgs& args, uint32_t first, ConsoleOut to) {
    ConsoleLine line(to);
    uint32_t next = first;
    std::string head = prefix;
    if (next < args.count() && args[next].isString()) head += ": " + textOfString(args[next++]);
    Rooted<Value> headVal{rtMakeString(head)};
    line.add(headVal.get());
    for (; next < args.count(); ++next) line.add(args[next]);
    line.end();
}

uint64_t consoleAssert(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    if (!bronze_truthy(args[0].rawBits())) writePrefixed("Assertion failed", args, 1, ConsoleOut::Err);
    return undefinedBits();
}

uint64_t consoleTrace(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    writePrefixed("Trace", args, 0, ConsoleOut::Err);
    // The frames alone: the header line the walk writes is an Error's.
    const std::string stack = bronze_format_stack_trace(Value::fromUndefined());
    if (const size_t frames = stack.find('\n'); frames != std::string::npos) {
        rtConsoleWrite(std::string_view(stack).substr(frames + 1), ConsoleOut::Err);
    }
    return undefinedBits();
}

// ---- count ------------------------------------------------------------------

thread_local std::unordered_map<std::string, uint64_t> g_consoleCounts;

std::string labelOf(RootedArgs& args) {
    if (args[0].isUndefined()) return "default";
    Rooted<Value> text{rtValueToString(args[0])};
    return textOfString(text.get());
}

uint64_t consoleCount(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    const std::string label = labelOf(args);
    const uint64_t count = ++g_consoleCounts[label];
    rtConsoleWrite(label + ": " + std::to_string(count), ConsoleOut::Out);
    return undefinedBits();
}

uint64_t consoleCountReset(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    const std::string label = labelOf(args);
    if (g_consoleCounts.erase(label) == 0) {
        rtConsoleWrite("Warning: Count for '" + label + "' does not exist", ConsoleOut::Err);
    }
    return undefinedBits();
}

// ---- dir, group, clear ------------------------------------------------------

uint64_t consoleDir(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    int depth = 2;
    if (args[1].isObject()) {
        Rooted<Value> key{rtMakeString("depth")};
        const Value asked(bronze_elem_get(args[1].rawBits(), key.get().rawBits()));
        if (asked.isNull()) {
            depth = INT_MAX;
        } else if (asked.isNumber()) {
            const double levels = asked.asNumber();
            if (levels >= static_cast<double>(INT_MAX)) {
                depth = INT_MAX;
            } else if (levels >= 0) {
                depth = static_cast<int>(levels);
            }
        }
    }
    rtConsoleWrite(rtInspectToDepth(args[0], depth), ConsoleOut::Out);
    return undefinedBits();
}

uint64_t consoleDirxml(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    rtConsoleWriteValues(argc, argv, ConsoleOut::Out);
    return undefinedBits();
}

constexpr int kGroupColumns = 2;

uint64_t consoleGroup(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    if (argc > 0) rtConsoleWriteValues(argc, argv, ConsoleOut::Out);
    rtConsoleIndent(kGroupColumns);
    return undefinedBits();
}

uint64_t consoleGroupEnd(uint64_t, uint64_t, uint32_t, const uint64_t*) {
    rtConsoleIndent(-kGroupColumns);
    return undefinedBits();
}

// Clears a terminal only, and what a program writes here is as often a file.
uint64_t consoleClear(uint64_t, uint64_t, uint32_t, const uint64_t*) { return undefinedBits(); }

// ---- table ------------------------------------------------------------------

struct Column {
    std::string name;
    std::vector<std::string> cells;
};

// How many terminal columns a text takes: two for the East Asian wide blocks
// and emoji, none for a combining mark.
size_t displayWidth(const std::string& s) {
    size_t width = 0;
    for (size_t i = 0; i < s.size();) {
        const auto lead = static_cast<unsigned char>(s[i]);
        const size_t length = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
        uint32_t cp = length == 1 ? lead : lead & (0xFFu >> (length + 1));
        for (size_t k = 1; k < length && i + k < s.size(); ++k) {
            cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3Fu);
        }
        i += length;
        if (cp >= 0x300 && cp <= 0x36F) continue;
        const bool wide = (cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x2E80 && cp <= 0xA4CF) ||
                          (cp >= 0xAC00 && cp <= 0xD7A3) || (cp >= 0xF900 && cp <= 0xFAFF) ||
                          (cp >= 0xFF00 && cp <= 0xFF60) || (cp >= 0x1F300 && cp <= 0x1FAFF) ||
                          (cp >= 0x20000 && cp <= 0x3FFFD);
        width += wide ? 2 : 1;
    }
    return width;
}

std::string renderTable(const std::vector<Column>& columns, size_t rows) {
    std::vector<size_t> widths;
    for (const Column& c : columns) {
        size_t width = displayWidth(c.name);
        for (const std::string& cell : c.cells) width = std::max(width, displayWidth(cell));
        widths.push_back(width);
    }
    const auto rule = [&](const char* left, const char* middle, const char* right) {
        std::string out = left;
        for (size_t i = 0; i < widths.size(); ++i) {
            if (i > 0) out += middle;
            for (size_t k = 0; k < widths[i] + 2; ++k) out += "\u2500";
        }
        return out + right;
    };
    const auto row = [&](auto&& cellOf) {
        std::string out = "\u2502";
        for (size_t i = 0; i < columns.size(); ++i) {
            const std::string& cell = cellOf(i);
            out += " " + cell + std::string(widths[i] - displayWidth(cell), ' ') + " \u2502";
        }
        return out;
    };
    static const std::string kEmpty;
    std::string out = rule("\u250C", "\u252C", "\u2510") + "\n";
    out += row([&](size_t i) -> const std::string& { return columns[i].name; }) + "\n";
    out += rule("\u251C", "\u253C", "\u2524") + "\n";
    for (size_t r = 0; r < rows; ++r) {
        out += row([&](size_t i) -> const std::string& {
            return r < columns[i].cells.size() ? columns[i].cells[r] : kEmpty;
        }) + "\n";
    }
    return out + rule("\u2514", "\u2534", "\u2518");
}

uint16_t heapKindOf(Value v) { return v.asObject<HeapObjectHeader>()->flags; }

// What one cell shows: an object of more than two keys is only named.
std::string cellText(Value v) {
    Rooted<Value> held{v};
    int depth = 0;
    if (v.isObject() && heapKindOf(v) != HeapKind::Array && heapKindOf(v) != HeapKind::Function) {
        const Value keys(bronze_object_keys(held.get().rawBits()));
        if (keys.asObject<ArrayHeader>()->length > 2) depth = -1;
    }
    return rtInspectToDepth(held.get(), depth);
}

void setCell(Column& column, size_t row, std::string text) {
    if (column.cells.size() <= row) column.cells.resize(row + 1);
    column.cells[row] = std::move(text);
}

// The rows' own keys as columns, in the order an object holding them all would
// list them: the array indices ascending, then the rest as first met.
void orderColumns(std::vector<Column>& columns) {
    std::stable_sort(columns.begin(), columns.end(), [](const Column& a, const Column& b) {
        uint32_t ia = 0;
        uint32_t ib = 0;
        const bool na = rtIsIntegerLikeKey(a.name, ia);
        const bool nb = rtIsIntegerLikeKey(b.name, ib);
        return na && (!nb || ia < ib);
    });
}

uint64_t consoleTable(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    if (!args[0].isObject() || heapKindOf(args[0]) == HeapKind::Function) {
        rtConsoleWriteValues(argc > 0 ? 1 : 0, argv, ConsoleOut::Out);
        return undefinedBits();
    }

    if (rtIsMapOrSet(args[0])) {
        const bool isSet = rtIsSetKind(args[0]);
        std::vector<Column> columns(isSet ? 2 : 3);
        columns[0].name = "(iteration index)";
        if (!isSet) columns[1].name = "Key";
        columns.back().name = "Values";
        size_t row = 0;
        // `used` is asked again at each step, and the map read again: a cell's
        // keys allocate.
        for (uint32_t slot = 0; slot < args[0].asObject<MapHeader>()->used(); ++slot) {
            if (!args[0].asObject<MapHeader>()->liveAt(slot)) continue;
            setCell(columns[0], row, std::to_string(row));
            setCell(columns[1], row,cellText(args[0].asObject<MapHeader>()->keyAt(slot)));
            if (!isSet) setCell(columns[2], row, cellText(args[0].asObject<MapHeader>()->valueAt(slot)));
            ++row;
        }
        rtConsoleWrite(renderTable(columns, row), ConsoleOut::Out);
        return undefinedBits();
    }

    // The second argument names the columns to show, and only those.
    const bool chosen = args[1].isObject() && heapKindOf(args[1]) == HeapKind::Array;
    std::vector<Column> columns;
    std::unordered_map<std::string, size_t> columnOf;
    const auto columnNamed = [&](const std::string& name) {
        const auto [it, added] = columnOf.emplace(name, columns.size());
        if (added) columns.push_back({name, {}});
        return it->second;
    };
    Column index{"(index)", {}};
    Column values{"Values", {}};
    bool anyPrimitive = false;

    Rooted<Value> rowKeys{Value(bronze_object_keys(args[0].rawBits()))};
    const uint32_t rows = rowKeys.get().asObject<ArrayHeader>()->length;
    for (uint32_t r = 0; r < rows; ++r) {
        Rooted<Value> rowKey{rowKeys.get().asObject<ArrayHeader>()->getElem(r)};
        setCell(index, r, textOfString(rowKey.get()));
        Rooted<Value> item{Value(bronze_elem_get(args[0].rawBits(), rowKey.get().rawBits()))};
        if (!item.get().isObject()) {
            anyPrimitive = true;
            setCell(values, r, cellText(item.get()));
            continue;
        }
        Rooted<Value> keys{chosen ? args[1] : Value(bronze_object_keys(item.get().rawBits()))};
        for (uint32_t k = 0; k < keys.get().asObject<ArrayHeader>()->length; ++k) {
            Rooted<Value> key{rtValueToString(keys.get().asObject<ArrayHeader>()->getElem(k))};
            const size_t column = columnNamed(textOfString(key.get()));
            // The row's own keys are its own; a chosen one is asked for.
            bool enumerable = false;
            if (chosen && !rtOwnPropertyOf(item, key.get(), enumerable)) continue;
            Rooted<Value> cell{Value(bronze_elem_get(item.get().rawBits(), key.get().rawBits()))};
            std::string text = cellText(cell.get());
            setCell(columns[column], r, std::move(text));
        }
    }

    orderColumns(columns);
    columns.insert(columns.begin(), std::move(index));
    if (anyPrimitive) columns.push_back(std::move(values));
    rtConsoleWrite(renderTable(columns, rows), ConsoleOut::Out);
    return undefinedBits();
}

const NativeMethod kConsoleMembers[] = {
    {"assert", consoleAssert, 0, 0},
    {"clear", consoleClear, 0, 0},
    {"count", consoleCount, 0, 0},
    {"countReset", consoleCountReset, 0, 0},
    {"dir", consoleDir, 0, 0},
    {"dirxml", consoleDirxml, 0, 0},
    {"group", consoleGroup, 0, 0},
    {"groupCollapsed", consoleGroup, 0, 0},
    {"groupEnd", consoleGroupEnd, 0, 0},
    {"table", consoleTable, 0, 0},
    {"trace", consoleTrace, 0, 0},
};

}  // namespace

void rtInstallConsoleMembers(Rooted<Value>& console) {
    for (const NativeMethod& fn : kConsoleMembers) {
        profileNameNative(reinterpret_cast<const void*>(fn.code), "console", fn.name);
        Rooted<Value> key{rtMakeString(fn.name)};
        Rooted<Value> val{rtNativeFunction(fn.code, fn.arity, fn.name, fn.length)};
        console.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, val);
    }
}

}  // namespace bronze::runtime
