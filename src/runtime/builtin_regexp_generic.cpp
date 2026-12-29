// `RegExp.prototype`'s symbol-keyed members on a receiver whose `exec` is not
// the intrinsic one: a subclass or an instance that brings its own (a
// transpiler's named groups, a library's syntax extensions). Every step is the
// specification's (22.2.6.8-.14), so the program's `exec`, `flags` and
// `lastIndex` are read, called and written where it says. The receivers with
// the intrinsic `exec` never come here (builtin_regexp_symbols.cpp).

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "abi/bronze_abi.h"
#include "regex/regex.h"
#include "runtime/array.h"
#include "runtime/builtin_regexp_internal.h"
#include "runtime/builtin_string_regexp_internal.h"
#include "runtime/exception.h"
#include "runtime/proxy.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_receivers.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/string.h"
#include "runtime/symbol.h"
#include "runtime/value.h"

namespace bronze::runtime {

using string_regexp::appendStringUnits;
using string_regexp::appendUnitsSlice;
using string_regexp::isCallable;
using string_regexp::stringOfSlice;
using string_regexp::stringOfSpan;
using string_regexp::substitute;
using string_regexp::Units;
using string_regexp::unitsOf;

namespace {

constexpr double kMaxLength = 9007199254740991.0;
constexpr double kMaxSplit = 4294967295.0;

Value read(Rooted<Value>& object, const char* name) {
    Rooted<Value> key{rtMakeString(name)};
    return Value(bronze_elem_get(object.get().rawBits(), key.get().rawBits()));
}

Value readIndex(Rooted<Value>& object, uint32_t index) {
    return Value(bronze_elem_get(object.get().rawBits(), Value::fromDouble(index).rawBits()));
}

void writeLastIndex(Rooted<Value>& re, Value value) {
    Rooted<Value> held{value};
    Rooted<Value> key{rtMakeString("lastIndex")};
    bronze_elem_set(re.get().rawBits(), key.get().rawBits(), held.get().rawBits(), /*strict=*/true);
}

double toLength(Value v) {
    const double n = rtToNumber(v);
    if (!(n > 0)) return 0;
    return std::min(std::floor(n), kMaxLength);
}

bool sameValue(Value a, Value b) {
    if (a.rawBits() == b.rawBits()) return true;
    if (!a.isNumber() || !b.isNumber()) return false;
    const double x = a.asNumber();
    const double y = b.asNumber();
    if (std::isnan(x) || std::isnan(y)) return std::isnan(x) && std::isnan(y);
    return x == y && std::signbit(x) == std::signbit(y);
}

std::string flagsOf(Rooted<Value>& re) {
    Rooted<Value> text{rtValueToString(read(re, "flags"))};
    return rtUtf8Chars(text.get().asString<StringHeader>());
}

bool hasFlag(const std::string& flags, char flag) { return flags.find(flag) != std::string::npos; }

bool isUnicode(const std::string& flags) { return hasFlag(flags, 'u') || hasFlag(flags, 'v'); }

// 22.2.7.3, of an index that may lie past the string's end.
double advance(const Units& input, double index, bool unicode) {
    if (index >= static_cast<double>(input.size())) return index + 1;
    const regex::UnitsView view(reinterpret_cast<const char16_t*>(input.data()), input.size());
    return static_cast<double>(regex::advanceStringIndex(view, static_cast<size_t>(index), unicode));
}

void advanceLastIndex(Rooted<Value>& re, const Units& input, bool unicode) {
    const double at = toLength(read(re, "lastIndex"));
    writeLastIndex(re, Value::fromDouble(advance(input, at, unicode)));
}

Value matchedText(Rooted<Value>& result) { return rtValueToString(readIndex(result, 0)); }

bool isEmptyString(Value v) { return v.asString<StringHeader>()->getLength() == 0; }

void append(Rooted<Value>& array, Rooted<Value>& value) {
    auto* header = array.get().asObject<ArrayHeader>();
    header->setElem(rtHeap(), header->length, value);
}

// 7.3.22 SpeciesConstructor(re, %RegExp%).
Value speciesOf(Rooted<Value>& re) {
    Rooted<Value> ctor{read(re, "constructor")};
    if (ctor.get().isUndefined()) return rtRegExpConstructor("RegExp");
    if (!ctor.get().isObject()) return rtThrowTypeError("the constructor of this RegExp is not an object");
    Rooted<Value> key{Value::fromSymbol(rtSymbolSpecies())};
    Rooted<Value> species{Value(bronze_elem_get(ctor.get().rawBits(), key.get().rawBits()))};
    if (species.get().isUndefined() || species.get().isNull()) return rtRegExpConstructor("RegExp");
    if (!rtIsConstructorValue(species.get())) {
        return rtThrowTypeError("[Symbol.species] of this RegExp is not a constructor");
    }
    return species.get();
}

Value constructLike(Rooted<Value>& re, const std::string& flags) {
    Rooted<Value> ctor{speciesOf(re)};
    Rooted<Value> flagsText{rtMakeString(flags)};
    const uint64_t args[2] = {re.get().rawBits(), flagsText.get().rawBits()};
    return Value(bronze_construct(ctor.get().rawBits(), 2, args));
}

// 22.1.3.19.1 GetSubstitution over what an `exec` answered: `$&` is the text
// it says it matched and `$<name>` a property of its `groups`; the rest is
// `substitute`'s.
Units expand(const Units& text, const Units& input, size_t start, size_t end, const Units& matched,
             const std::vector<Units>& captures, const std::vector<bool>& present, Rooted<Value>& groups) {
    Units out;
    size_t from = 0;
    const auto flush = [&](size_t to) {
        const Units piece(text.begin() + static_cast<std::ptrdiff_t>(from),
                          text.begin() + static_cast<std::ptrdiff_t>(to));
        const Units made = substitute(piece, input, start, end, captures, present, {});
        out.insert(out.end(), made.begin(), made.end());
    };
    for (size_t i = 0; i + 1 < text.size(); ++i) {
        if (text[i] != '$') continue;
        if (text[i + 1] == '&') {
            flush(i);
            out.insert(out.end(), matched.begin(), matched.end());
            from = i + 2;
        } else if (text[i + 1] == '<' && !groups.get().isUndefined()) {
            const auto close = std::find(text.begin() + static_cast<std::ptrdiff_t>(i) + 2, text.end(),
                                         static_cast<uint16_t>('>'));
            if (close == text.end()) continue;
            flush(i);
            const auto closeAt = static_cast<size_t>(close - text.begin());
            Rooted<Value> name{stringOfSlice(text, i + 2, closeAt)};
            Rooted<Value> value{Value(bronze_elem_get(groups.get().rawBits(), name.get().rawBits()))};
            if (!value.get().isUndefined()) {
                Rooted<Value> string{rtValueToString(value.get())};
                appendStringUnits(out, string.get().asString<StringHeader>());
            }
            from = closeAt + 1;
            i = closeAt;
            continue;
        } else if (text[i + 1] != '$') {
            continue;
        }
        ++i;
    }
    flush(text.size());
    return out;
}

}  // namespace

// 22.2.7.1 RegExpExec.
Value rtRegExpExecOf(Rooted<Value>& re, Rooted<Value>& str) {
    Rooted<Value> exec{read(re, "exec")};
    if (isCallable(exec.get())) {
        const uint64_t arg = str.get().rawBits();
        const Value result(bronze_dynamic_call(exec.get().rawBits(), re.get().rawBits(), 1, &arg));
        if (!result.isObject() && !result.isNull()) {
            return rtThrowTypeError("RegExp exec method returned something other than an Object or null");
        }
        return result;
    }
    if (!rtIsRegExp(re.get())) {
        return rtThrowTypeError("RegExp.prototype.exec called on an incompatible receiver");
    }
    return rtRegExpExec(re, str);
}

Value rtRegExpGenericMatch(Rooted<Value>& re, Rooted<Value>& str) {
    const std::string flags = flagsOf(re);
    if (!hasFlag(flags, 'g')) return rtRegExpExecOf(re, str);
    const Units input = unitsOf(str.get());
    writeLastIndex(re, Value::fromDouble(0));
    Rooted<Value> out{Value(bronze_create_array(0))};
    for (;;) {
        Rooted<Value> result{rtRegExpExecOf(re, str)};
        if (result.get().isNull()) break;
        Rooted<Value> text{matchedText(result)};
        append(out, text);
        if (isEmptyString(text.get())) advanceLastIndex(re, input, isUnicode(flags));
    }
    return out.get().asObject<ArrayHeader>()->length == 0 ? Value::fromNull() : out.get();
}

Value rtRegExpGenericReplace(Rooted<Value>& re, Rooted<Value>& str, Rooted<Value>& replaceValue) {
    const Units input = unitsOf(str.get());
    const bool calls = isCallable(replaceValue.get());
    Rooted<Value> replacement{calls ? replaceValue.get() : rtValueToString(replaceValue.get())};
    const std::string flags = flagsOf(re);
    const bool global = hasFlag(flags, 'g');
    if (global) writeLastIndex(re, Value::fromDouble(0));

    // Every match first: only then is a replacement worked out.
    Rooted<Value> results{Value(bronze_create_array(0))};
    for (;;) {
        Rooted<Value> result{rtRegExpExecOf(re, str)};
        if (result.get().isNull()) break;
        append(results, result);
        if (!global) break;
        Rooted<Value> text{matchedText(result)};
        if (isEmptyString(text.get())) advanceLastIndex(re, input, isUnicode(flags));
    }

    Units out;
    size_t next = 0;
    const uint32_t count = results.get().asObject<ArrayHeader>()->length;
    for (uint32_t r = 0; r < count; ++r) {
        Rooted<Value> result{results.get().asObject<ArrayHeader>()->getElem(r)};
        const double slots = toLength(read(result, "length"));
        const auto groupCount = slots > 1 ? static_cast<uint32_t>(std::min(slots - 1, 65534.0)) : 0U;
        Rooted<Value> matched{matchedText(result)};
        const double at = rtToNumber(read(result, "index"));
        const double inside = std::isnan(at) ? 0 : std::trunc(at);
        const auto position =
            static_cast<size_t>(std::clamp(inside, 0.0, static_cast<double>(input.size())));
        RootedBlock captured(groupCount);
        for (uint32_t g = 0; g < groupCount; ++g) {
            Rooted<Value> value{readIndex(result, g + 1)};
            captured.slots()[g] = value.get().isUndefined() ? value.get() : rtValueToString(value.get());
        }
        Rooted<Value> groups{read(result, "groups")};

        const Units text = unitsOf(matched.get());
        const size_t end = std::min(position + text.size(), input.size());
        Units made;
        if (calls) {
            const uint32_t argc = groupCount + 3 + (groups.get().isUndefined() ? 0U : 1U);
            RootedBlock args(argc);
            Value* slot = args.slots();
            *slot++ = matched.get();
            for (uint32_t g = 0; g < groupCount; ++g) *slot++ = captured.slots()[g];
            *slot++ = Value::fromDouble(static_cast<double>(position));
            *slot++ = str.get();
            if (!groups.get().isUndefined()) *slot = groups.get();
            Rooted<Value> answer{Value(bronze_dynamic_call(
                replacement.get().rawBits(), Value::fromUndefined().rawBits(), argc,
                reinterpret_cast<const uint64_t*>(args.slots())))};
            Rooted<Value> string{rtValueToString(answer.get())};
            made = unitsOf(string.get());
        } else {
            if (!groups.get().isUndefined()) groups.set(rtToObject(groups.get()));
            std::vector<Units> captures(groupCount);
            std::vector<bool> present(groupCount);
            for (uint32_t g = 0; g < groupCount; ++g) {
                const Value value = captured.slots()[g];
                present[g] = !value.isUndefined();
                if (present[g]) captures[g] = unitsOf(value);
            }
            made = expand(unitsOf(replacement.get()), input, position, end, text, captures, present, groups);
        }
        if (position >= next) {
            appendUnitsSlice(out, input, next, position);
            out.insert(out.end(), made.begin(), made.end());
            next = end;
        }
    }
    appendUnitsSlice(out, input, next, input.size());
    return stringOfSpan(out.data(), out.size());
}

Value rtRegExpGenericSearch(Rooted<Value>& re, Rooted<Value>& str) {
    Rooted<Value> before{read(re, "lastIndex")};
    if (!sameValue(before.get(), Value::fromDouble(0))) writeLastIndex(re, Value::fromDouble(0));
    Rooted<Value> result{rtRegExpExecOf(re, str)};
    if (!sameValue(read(re, "lastIndex"), before.get())) writeLastIndex(re, before.get());
    return result.get().isNull() ? Value::fromDouble(-1) : read(result, "index");
}

double rtSplitLimit(Value limit) {
    if (limit.isUndefined()) return kMaxSplit;
    const double n = std::trunc(rtToNumber(limit));
    const double wrapped = std::isfinite(n) ? std::fmod(n, kMaxSplit + 1) : 0;
    return wrapped < 0 ? wrapped + kMaxSplit + 1 : wrapped;
}

Value rtRegExpGenericSplit(Rooted<Value>& re, Rooted<Value>& str, Value limitArg) {
    Rooted<Value> limitValue{limitArg};
    const Units input = unitsOf(str.get());
    std::string flags = flagsOf(re);
    const bool unicode = isUnicode(flags);
    if (!hasFlag(flags, 'y')) flags.push_back('y');
    Rooted<Value> splitter{constructLike(re, flags)};

    Rooted<Value> out{Value(bronze_create_array(0))};
    const double limit = rtSplitLimit(limitValue.get());
    const auto full = [&] { return static_cast<double>(out.get().asObject<ArrayHeader>()->length) >= limit; };
    if (full()) return out.get();
    if (input.empty()) {
        const Value result = rtRegExpExecOf(splitter, str);
        if (result.isNull()) append(out, str);
        return out.get();
    }

    size_t start = 0;
    size_t at = 0;
    while (at < input.size()) {
        writeLastIndex(splitter, Value::fromDouble(static_cast<double>(at)));
        Rooted<Value> result{rtRegExpExecOf(splitter, str)};
        const double ended = result.get().isNull() ? static_cast<double>(start)
                                                   : std::min(toLength(read(splitter, "lastIndex")),
                                                              static_cast<double>(input.size()));
        const auto end = static_cast<size_t>(ended);
        if (end == start) {
            at = static_cast<size_t>(advance(input, static_cast<double>(at), unicode));
            continue;
        }
        Rooted<Value> piece{stringOfSlice(input, start, at)};
        append(out, piece);
        if (full()) return out.get();
        start = end;
        const double slots = toLength(read(result, "length"));
        for (uint32_t g = 1; static_cast<double>(g) < slots; ++g) {
            Rooted<Value> capture{readIndex(result, g)};
            append(out, capture);
            if (full()) return out.get();
        }
        at = start;
    }
    Rooted<Value> rest{stringOfSlice(input, start, input.size())};
    append(out, rest);
    return out.get();
}

Value rtRegExpGenericMatcher(Rooted<Value>& re, bool& global) {
    const std::string flags = flagsOf(re);
    global = hasFlag(flags, 'g');
    Rooted<Value> matcher{constructLike(re, flags)};
    writeLastIndex(matcher, Value::fromDouble(toLength(read(re, "lastIndex"))));
    return matcher.get();
}

Value rtRegExpGenericNext(Rooted<Value>& matcher, Rooted<Value>& str, bool global) {
    Rooted<Value> result{rtRegExpExecOf(matcher, str)};
    if (result.get().isNull() || !global) return result.get();
    const std::string flags = flagsOf(matcher);
    Rooted<Value> text{matchedText(result)};
    if (isEmptyString(text.get())) advanceLastIndex(matcher, unitsOf(str.get()), isUnicode(flags));
    return result.get();
}

}  // namespace bronze::runtime
