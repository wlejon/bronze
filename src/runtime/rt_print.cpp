// console.log / console.warn / console.error and the timers. Primitives print
// their own text; a container's format is the inspect format's and lives in
// inspect.cpp, which is a recursive walk with its own rules and none of them
// this file's business. The console's other members are builtin_console.cpp's.
//
// The destination is a parameter of every line rather than a module-level
// `FILE*` the entry points swap: `console.warn` and `console.log` must format a
// value IDENTICALLY, so they share one formatter.

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/bigint.h"
#include "runtime/console_line.h"
#include "runtime/fatal.h"
#include "runtime/gc.h"
#include "runtime/number_format.h"
#include "runtime/object.h"
#include "runtime/profile.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/string.h"
#include "runtime/symbol.h"
#include "runtime/value.h"
#include "support/decimal.h"

namespace bronze::runtime {

namespace {

// The open groups' indentation, in columns, one for both streams.
thread_local int g_indent = 0;

void appendUtf8(uint32_t cp, std::string& out) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

// A raw string, at the top level, where node prints it unquoted. Latin-1 code
// units above 0x7F are code points in their own right, so both representations
// re-encode rather than copy bytes out.
std::string stringText(const StringHeader* str) {
    std::string out;
    const uint32_t len = str->getLength();
    out.reserve(len);
    if (str->isLatin1()) {
        const char* data = str->latin1Data();
        for (uint32_t i = 0; i < len; ++i) appendUtf8(static_cast<unsigned char>(data[i]), out);
        return out;
    }
    const uint16_t* u16 = str->utf16Data();
    for (uint32_t i = 0; i < len; ++i) {
        uint32_t cp = u16[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < len) {
            uint32_t low = u16[i + 1];
            if (low >= 0xDC00 && low <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                ++i;
            }
        }
        appendUtf8(cp, out);
    }
    return out;
}

std::string numberText(double num) {
    char buf[64];
    size_t len = 0;
    // console.log distinguishes -0 (inspect formatting), unlike
    // ToString(Number), which yields "0".
    if (num == 0.0 && std::signbit(num)) buf[len++] = '-';
    len += formatJsNumber(num, buf + len);
    return std::string(buf, len);
}

// parseFloat's or parseInt's reading of a text: the longest numeric prefix.
double numericPrefix(const std::string& text, bool integer) {
    size_t i = text.find_first_not_of(" \t\r\n\v\f");
    if (i == std::string::npos) return std::nan("");
    std::string digits;
    const bool negative = text[i] == '-';
    if (text[i] == '-' || text[i] == '+') ++i;
    const auto takeDigits = [&] {
        const size_t from = i;
        while (i < text.size() && text[i] >= '0' && text[i] <= '9') digits.push_back(text[i++]);
        return i > from;
    };
    bool any = takeDigits();
    if (!integer) {
        if (i < text.size() && text[i] == '.') {
            digits.push_back(text[i++]);
            any = takeDigits() || any;
        }
        if (any && i < text.size() && (text[i] == 'e' || text[i] == 'E')) {
            const std::string mantissa = digits;
            digits.push_back(text[i++]);
            if (i < text.size() && (text[i] == '-' || text[i] == '+')) digits.push_back(text[i++]);
            if (!takeDigits()) digits = mantissa;
        }
    }
    if (!any) return std::nan("");
    const double value = decimalToNumber(digits.data(), digits.size());
    return negative ? -value : value;
}

}  // namespace

// ---- a line ------------------------------------------------------------------

// One argument's worth of console.log output. The formatter, and the only one:
// `console.log(a)` and `console.log(a, b)` must format `a` identically.
std::string ConsoleLine::textOf(Value v) const {
    if (v.isNumber()) return numberText(v.asNumber());
    // node prints a bigint with its literal suffix — `10n`, not `10` — so
    // that output distinguishes it from the Number of the same value.
    // `String(10n)` is still "10": ToString and the inspect format are two
    // formats, exactly as they are for a string (quoted when nested).
    if (v.isBigInt()) return rtBigIntToString(v, 10) + "n";
    if (v.isString()) return stringText(v.asString<StringHeader>());
    if (v.isBool()) return v.asBool() ? "true" : "false";
    if (v.isUndefined()) return "undefined";
    if (v.isNull()) return "null";
    if (v.isObject()) return to_ == ConsoleOut::Err ? rtInspectErrorWithStack(v) : rtInspect(v);
    // the hole is internal and never user-visible. Printing it as anything
    // would hide the bug that let it escape.
    if (v.isHole()) fatal("internal: the hole sentinel reached console.log");
    // Unquoted, and the same text `sym.toString()` gives — which is what
    // distinguishes a symbol in output from the string of the same
    // characters, since a top-level string prints unquoted too.
    if (v.isSymbol()) return rtSymbolDescriptiveString(v);
    fatal("internal: console.log reached a value with an unknown tag");
}

bool ConsoleLine::convert(char specifier, Value v, std::string& out) const {
    switch (specifier) {
        case 's':
            out = v.isObject() ? rtInspectToDepth(v, 0, to_ == ConsoleOut::Err) : textOf(v);
            return true;
        case 'd':
        case 'i':
        case 'f':
            if (v.isBigInt() && specifier != 'f') {
                out = textOf(v);
            } else if (v.isObject() || v.isSymbol()) {
                out = "NaN";
            } else if (specifier == 'd') {
                out = numberText(rtToNumber(v));
            } else {
                out = numberText(numericPrefix(textOf(v), specifier == 'i'));
            }
            return true;
        case 'j':
        case 'o':
        case 'O':
            out = rtInspect(v);
            return true;
        // CSS, which a terminal has no use for.
        case 'c': return true;
        default: return false;
    }
}

bool ConsoleLine::fill(Value v) {
    for (size_t i = at_; i + 1 < format_.size(); ++i) {
        if (format_[i] != '%') continue;
        if (format_[i + 1] == '%') {
            text_.append(format_, at_, i + 1 - at_);
            at_ = i + 2;
        } else if (std::string piece; convert(format_[i + 1], v, piece)) {
            text_.append(format_, at_, i - at_);
            text_ += piece;
            at_ = i + 2;
            return true;
        }
        ++i;  // past the character after the '%', whatever it was
    }
    text_.append(format_, at_, std::string::npos);
    formatting_ = false;
    return false;
}

void ConsoleLine::add(Value v) {
    if (pieces_++ == 0) {
        std::string text = textOf(v);
        if (v.isString() && text.find('%') != std::string::npos) {
            format_ = std::move(text);
            at_ = 0;
            formatting_ = true;
        } else {
            text_ = std::move(text);
        }
        return;
    }
    if (formatting_ && fill(v)) return;
    text_.push_back(' ');
    text_ += textOf(v);
}

void ConsoleLine::end() {
    if (formatting_ && pieces_ == 1) {
        // Alone, a string is itself and `%%` is two characters.
        text_ = std::move(format_);
    } else if (formatting_) {
        // Its arguments ran out: what specifiers are left stay as written.
        for (size_t i = at_; i + 1 < format_.size(); ++i) {
            if (format_[i] != '%') continue;
            if (format_[i + 1] == '%') {
                text_.append(format_, at_, i + 1 - at_);
                at_ = i + 2;
            }
            ++i;
        }
        text_.append(format_, at_, std::string::npos);
    }
    rtConsoleWrite(text_, to_);
    text_.clear();
    format_.clear();
    at_ = 0;
    pieces_ = 0;
    formatting_ = false;
}

void rtConsoleWrite(std::string_view line, ConsoleOut to) {
    std::string out;
    out.reserve(line.size() + 1);
    if (g_indent == 0) {
        out.append(line);
    } else {
        const std::string indent(static_cast<size_t>(g_indent), ' ');
        out += indent;
        for (const char c : line) {
            out.push_back(c);
            if (c == '\n') out += indent;
        }
    }
    out.push_back('\n');
    std::FILE* stream = to == ConsoleOut::Err ? stderr : stdout;
    std::fwrite(out.data(), 1, out.size(), stream);
    std::fflush(stream);
}

void rtConsoleWriteValues(uint32_t argc, const uint64_t* argv, ConsoleOut to) {
    ConsoleLine line(to);
    for (uint32_t i = 0; i < argc; ++i) line.add(Value(argv[i]));
    line.end();
}

void rtConsoleIndent(int columns) {
    g_indent += columns;
    if (g_indent < 0) g_indent = 0;
}

namespace {

// The lines generated code is in the middle of handing over.
thread_local ConsoleLine g_out{ConsoleOut::Out};
thread_local ConsoleLine g_err{ConsoleOut::Err};

void writeSpread(uint64_t arrBits, ConsoleOut to) {
    Value v(arrBits);
    if (!v.isObject()) return;
    auto* arr = v.asObject<ArrayHeader>();
    ConsoleLine line(to);
    const uint32_t len = arr->length;
    for (uint32_t i = 0; i < len; ++i) line.add(arr->getElem(i));
    line.end();
}

}  // namespace

extern "C" {

void bronze_print_value(uint64_t valBits) { rtConsoleWriteValues(1, &valBits, ConsoleOut::Out); }

void bronze_print_values(uint32_t argc, const uint64_t* argv) {
    rtConsoleWriteValues(argc, argv, ConsoleOut::Out);
}

// `console.warn` and `console.error`, which differ from `console.log` in the
// destination and in nothing else: same formatter, same joining, same
// terminator. stderr is not a detail — the oracle harness pins stdout
// byte-for-byte, so a library's warnings landing there would make every case
// built over that library pin the chatter as expected output.
void bronze_print_value_err(uint64_t valBits) {
    rtConsoleWriteValues(1, &valBits, ConsoleOut::Err);
}

void bronze_print_values_err(uint32_t argc, const uint64_t* argv) {
    rtConsoleWriteValues(argc, argv, ConsoleOut::Err);
}

void bronze_print_string(const char* s) { rtConsoleWrite(s ? s : "", ConsoleOut::Out); }

void bronze_print_spread(uint64_t arrBits) { writeSpread(arrBits, ConsoleOut::Out); }
void bronze_print_spread_err(uint64_t arrBits) { writeSpread(arrBits, ConsoleOut::Err); }

// The pieces of one call in generated code: each argument in turn, then the
// newline, which writes the line. The space between two is the line's own to
// put, since a format takes its arguments without one.
void bronze_print_f64(double v) { g_out.add(Value::fromDouble(v)); }
void bronze_print_i32(int32_t v) { g_out.add(Value::fromDouble(static_cast<double>(v))); }
void bronze_print_dynamic(uint64_t valBits) { g_out.add(Value(valBits)); }
void bronze_print_space() {}
void bronze_print_newline() { g_out.end(); }

void bronze_print_f64_err(double v) { g_err.add(Value::fromDouble(v)); }
void bronze_print_i32_err(int32_t v) { g_err.add(Value::fromDouble(static_cast<double>(v))); }
void bronze_print_dynamic_err(uint64_t valBits) { g_err.add(Value(valBits)); }
void bronze_print_space_err() {}
void bronze_print_newline_err() { g_err.end(); }

}  // extern "C"

namespace {

uint64_t consoleLogFn(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    bronze_print_values(argc, argv);
    return Value::fromUndefined().rawBits();
}
uint64_t consoleInfoFn(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    bronze_print_values(argc, argv);
    return Value::fromUndefined().rawBits();
}
uint64_t consoleDebugFn(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    bronze_print_values(argc, argv);
    return Value::fromUndefined().rawBits();
}
uint64_t consoleWarnFn(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    bronze_print_values_err(argc, argv);
    return Value::fromUndefined().rawBits();
}
uint64_t consoleErrorFn(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    bronze_print_values_err(argc, argv);
    return Value::fromUndefined().rawBits();
}

thread_local std::unordered_map<std::string, std::chrono::steady_clock::time_point> g_consoleTimers;

std::string consoleTimerLabel(const RootedArgs& args) {
    if (args[0].isUndefined()) return "default";
    Rooted<Value> s{rtValueToString(args[0])};
    return rtUtf8Chars(s.get().asString<StringHeader>());
}

uint64_t consoleTimeFn(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    const std::string label = consoleTimerLabel(args);
    if (g_consoleTimers.find(label) != g_consoleTimers.end()) {
        rtConsoleWrite("Warning: Timer '" + label + "' already exists", ConsoleOut::Err);
        return Value::fromUndefined().rawBits();
    }
    g_consoleTimers.emplace(label, std::chrono::steady_clock::now());
    return Value::fromUndefined().rawBits();
}

uint64_t consoleTimeLogOrEnd(uint32_t argc, const uint64_t* argv, bool endTimer) {
    RootedArgs args(argc, argv);
    const std::string label = consoleTimerLabel(args);
    auto it = g_consoleTimers.find(label);
    if (it == g_consoleTimers.end()) {
        rtConsoleWrite("Warning: No such label '" + label + "' for console." +
                           (endTimer ? "timeEnd" : "timeLog") + "()",
                       ConsoleOut::Err);
        return Value::fromUndefined().rawBits();
    }
    const auto now = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(now - it->second).count();
    if (endTimer) g_consoleTimers.erase(it);
    char elapsed[64];
    std::snprintf(elapsed, sizeof elapsed, ": %.3fms", ms);
    std::string text = label + elapsed;
    // The values after the label, joined as console.log joins them.
    for (uint32_t i = 1; !endTimer && i < args.count(); ++i) {
        const Value v = args[i];
        text += " " + (v.isString() ? stringText(v.asString<StringHeader>()) : rtInspect(v));
    }
    rtConsoleWrite(text, ConsoleOut::Out);
    return Value::fromUndefined().rawBits();
}

uint64_t consoleTimeEndFn(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    return consoleTimeLogOrEnd(argc, argv, /*endTimer=*/true);
}

uint64_t consoleTimeLogFn(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    return consoleTimeLogOrEnd(argc, argv, /*endTimer=*/false);
}

const NativeMethod kConsoleMethods[] = {
    {"log", consoleLogFn, 0, 0},
    {"info", consoleInfoFn, 0, 0},
    {"debug", consoleDebugFn, 0, 0},
    {"warn", consoleWarnFn, 0, 0},
    {"error", consoleErrorFn, 0, 0},
    {"time", consoleTimeFn, 0, 0},
    {"timeEnd", consoleTimeEndFn, 0, 0},
    {"timeLog", consoleTimeLogFn, 0, 0},
};

thread_local Value g_consoleObject = Value::fromUndefined();

}  // namespace

Value rtConsoleNamespace() {
    if (g_consoleObject.isObject()) return g_consoleObject;

    Rooted<Value> obj{Value::fromObject(
        ObjectHeader::create(rtHeap(), rtArena(), rtNewRootShape(rtObjectPrototype())))};
    obj.get().asObject<ObjectHeader>()->header.flags = HeapKind::Plain;

    for (const NativeMethod& fn : kConsoleMethods) {
        profileNameNative(reinterpret_cast<const void*>(fn.code), "console", fn.name);
        Rooted<Value> key{rtMakeString(fn.name)};
        Rooted<Value> val{rtNativeFunction(fn.code, fn.arity, fn.name, fn.length)};
        obj.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, val);
    }
    rtInstallConsoleMembers(obj);

    g_consoleObject = obj.get();
    rtHeap().add_permanent_root(&g_consoleObject);
    return g_consoleObject;
}

}  // namespace bronze::runtime
