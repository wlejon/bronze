// console.log / console.warn / console.error. Primitives print their own text;
// a container's format is the inspect format's and lives in inspect.cpp, which
// is a recursive walk with its own rules and none of them this file's business.
//
// The destination is a parameter threaded through every writer rather than a
// module-level `FILE*` the entry points swap: `console.warn` and
// `console.log` must format a value IDENTICALLY, so they share one formatter,
// and a stream held in a variable is a piece of state that a future early
// return could leave pointing at the wrong file.

#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <unordered_map>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/bigint.h"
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

namespace bronze::runtime {

namespace {

void writeUtf8(uint32_t cp, std::FILE* out) {
    if (cp <= 0x7F) {
        std::fputc(static_cast<char>(cp), out);
    } else if (cp <= 0x7FF) {
        std::fputc(static_cast<char>(0xC0 | (cp >> 6)), out);
        std::fputc(static_cast<char>(0x80 | (cp & 0x3F)), out);
    } else if (cp <= 0xFFFF) {
        std::fputc(static_cast<char>(0xE0 | (cp >> 12)), out);
        std::fputc(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)), out);
        std::fputc(static_cast<char>(0x80 | (cp & 0x3F)), out);
    } else {
        std::fputc(static_cast<char>(0xF0 | (cp >> 18)), out);
        std::fputc(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)), out);
        std::fputc(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)), out);
        std::fputc(static_cast<char>(0x80 | (cp & 0x3F)), out);
    }
}

// A raw string, at the top level, where node prints it unquoted. Latin-1 code
// units above 0x7F are code points in their own right, so both representations
// re-encode rather than copy bytes out.
void writeString(const StringHeader* str, std::FILE* out) {
    const uint32_t len = str->getLength();
    if (str->isLatin1()) {
        const char* data = str->latin1Data();
        for (uint32_t i = 0; i < len; ++i) {
            writeUtf8(static_cast<unsigned char>(data[i]), out);
        }
        return;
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
        writeUtf8(cp, out);
    }
}

void writeNumber(double num, std::FILE* out) {
    char buf[64];
    size_t len = 0;
    // console.log distinguishes -0 (inspect formatting), unlike
    // ToString(Number), which yields "0".
    if (num == 0.0 && std::signbit(num)) buf[len++] = '-';
    len += formatJsNumber(num, buf + len);
    std::fwrite(buf, 1, len, out);
}

// One argument's worth of console.log output, with no line terminator. The
// formatter, and the only one: `console.log(a)` and `console.log(a, b)` must
// format `a` identically, so a second spelling of these rules for the
// multi-argument case would be a drift waiting to happen — the same argument
// that put `**` and `Math.pow` on one `rtExponentiate`.
void writeValue(uint64_t valBits, std::FILE* out) {
    Value v(valBits);
    if (v.isNumber()) {
        writeNumber(v.asNumber(), out);
    } else if (v.isInt32()) {
        // Lowering never boxes an Int32 today, but an int32 IS a JS number, so
        // it prints as one rather than reaching the object branch if the fast
        // path ever lands.
        writeNumber(static_cast<double>(static_cast<int32_t>(v.payload())), out);
    } else if (v.isBigInt()) {
        // node prints a bigint with its literal suffix — `10n`, not `10` — so
        // that output distinguishes it from the Number of the same value.
        // `String(10n)` is still "10": ToString and the inspect format are two
        // formats, exactly as they are for a string (quoted when nested).
        const std::string text = rtBigIntToString(v, 10) + "n";
        std::fwrite(text.data(), 1, text.size(), out);
    } else if (v.isString()) {
        writeString(v.asString<StringHeader>(), out);
    } else if (v.isBool()) {
        std::fputs(v.asBool() ? "true" : "false", out);
    } else if (v.isUndefined()) {
        std::fputs("undefined", out);
    } else if (v.isNull()) {
        std::fputs("null", out);
    } else if (v.isObject()) {
        const std::string text = (out == stderr) ? rtInspectErrorWithStack(v) : rtInspect(v);
        std::fwrite(text.data(), 1, text.size(), out);
    } else if (v.isHole()) {
        // the hole is internal and never user-visible. Printing it as anything
        // would hide the bug that let it escape.
        fatal("internal: the hole sentinel reached console.log");
    } else if (v.isSymbol()) {
        // Unquoted, and the same text `sym.toString()` gives — which is what
        // distinguishes a symbol in output from the string of the same
        // characters, since a top-level string prints unquoted too. The one
        // formatter rule holds: this is `rtSymbolDescriptiveString`, the same
        // function the inspect walk uses for a symbol nested in a container.
        const std::string text = rtSymbolDescriptiveString(v);
        std::fwrite(text.data(), 1, text.size(), out);
    } else {
        fatal("internal: console.log reached a value with an unknown tag");
    }
}

// One console call: every argument through `writeValue`, joined with a SINGLE
// space and terminated with one newline. Zero arguments is a bare newline:
// there is nothing to join and the line still ends.
void writeLine(uint32_t argc, const uint64_t* argv, std::FILE* out) {
    for (uint32_t i = 0; i < argc; ++i) {
        if (i > 0) std::fputc(' ', out);
        writeValue(argv[i], out);
    }
    std::fputc('\n', out);
    std::fflush(out);
}

}  // namespace

extern "C" {

void bronze_print_value(uint64_t valBits) {
    writeValue(valBits, stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

void bronze_print_values(uint32_t argc, const uint64_t* argv) {
    writeLine(argc, argv, stdout);
}

// `console.warn` and `console.error`, which differ from `console.log` in the
// destination and in nothing else: same formatter, same joining, same
// terminator. stderr is not a detail — the oracle harness pins stdout
// byte-for-byte, so a library's warnings landing there would make every case
// built over that library pin the chatter as expected output.
void bronze_print_value_err(uint64_t valBits) {
    writeValue(valBits, stderr);
    std::fputc('\n', stderr);
    std::fflush(stderr);
}

void bronze_print_values_err(uint32_t argc, const uint64_t* argv) {
    writeLine(argc, argv, stderr);
}

void bronze_print_string(const char* s) {
    if (s) std::fputs(s, stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

void bronze_print_spread(uint64_t arrBits) {
    Value v(arrBits);
    if (!v.isObject()) return;
    auto* arr = v.asObject<ArrayHeader>();
    if (!arr) return;
    const uint32_t len = arr->length;
    for (uint32_t i = 0; i < len; ++i) {
        if (i > 0) std::fputc(' ', stdout);
        writeValue(arr->getElem(i).rawBits(), stdout);
    }
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

void bronze_print_spread_err(uint64_t arrBits) {
    Value v(arrBits);
    if (!v.isObject()) return;
    auto* arr = v.asObject<ArrayHeader>();
    if (!arr) return;
    const uint32_t len = arr->length;
    for (uint32_t i = 0; i < len; ++i) {
        if (i > 0) std::fputc(' ', stderr);
        writeValue(arr->getElem(i).rawBits(), stderr);
    }
    std::fputc('\n', stderr);
    std::fflush(stderr);
}

void bronze_print_f64(double v) {
    writeValue(Value::fromDouble(v).rawBits(), stdout);
}

void bronze_print_i32(int32_t v) {
    writeValue(Value::fromDouble(static_cast<double>(v)).rawBits(), stdout);
}

void bronze_print_dynamic(uint64_t valBits) {
    writeValue(valBits, stdout);
}

void bronze_print_space() {
    std::fputc(' ', stdout);
}

void bronze_print_newline() {
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

void bronze_print_f64_err(double v) {
    writeValue(Value::fromDouble(v).rawBits(), stderr);
}

void bronze_print_i32_err(int32_t v) {
    writeValue(Value::fromDouble(static_cast<double>(v)).rawBits(), stderr);
}

void bronze_print_dynamic_err(uint64_t valBits) {
    writeValue(valBits, stderr);
}

void bronze_print_space_err() {
    std::fputc(' ', stderr);
}

void bronze_print_newline_err() {
    std::fputc('\n', stderr);
    std::fflush(stderr);
}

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

std::string consoleTimerLabel(uint32_t argc, const uint64_t* argv) {
    if (argc == 0 || Value(argv[0]).isUndefined()) return "default";
    Rooted<Value> s{rtValueToString(Value(argv[0]))};
    return rtUtf8Chars(s.get().asString<StringHeader>());
}

uint64_t consoleTimeFn(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    const std::string label = consoleTimerLabel(argc, argv);
    if (g_consoleTimers.find(label) != g_consoleTimers.end()) {
        std::fprintf(stderr, "Warning: Timer '%s' already exists\n", label.c_str());
        return Value::fromUndefined().rawBits();
    }
    g_consoleTimers.emplace(label, std::chrono::steady_clock::now());
    return Value::fromUndefined().rawBits();
}

uint64_t consoleTimeLogOrEnd(uint32_t argc, const uint64_t* argv, bool endTimer) {
    RootedArgs args(argc, argv);
    const std::string label = consoleTimerLabel(argc, argv);
    auto it = g_consoleTimers.find(label);
    if (it == g_consoleTimers.end()) {
        std::fprintf(stderr, "Warning: No such label '%s' for console.%s()\n", label.c_str(),
                     endTimer ? "timeEnd" : "timeLog");
        return Value::fromUndefined().rawBits();
    }
    const auto now = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(now - it->second).count();
    if (endTimer) g_consoleTimers.erase(it);
    if (!endTimer && argc > 1) {
        std::fprintf(stdout, "%s: %.3fms ", label.c_str(), ms);
        bronze_print_values(argc - 1, argv + 1);
    } else {
        std::fprintf(stdout, "%s: %.3fms\n", label.c_str(), ms);
    }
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

    g_consoleObject = obj.get();
    rtHeap().add_permanent_root(&g_consoleObject);
    return g_consoleObject;
}

}  // namespace bronze::runtime
