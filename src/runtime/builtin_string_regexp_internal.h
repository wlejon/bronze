#pragma once

// The pieces shared by the two halves of the string/regexp protocol: the
// String.prototype members that TRIAGE a pattern argument
// (builtin_string_regexp.cpp) and the RegExp.prototype symbol-keyed members
// that IMPLEMENT the algorithms (builtin_regexp_symbols.cpp).
//
// What lives here is everything that answers "given one match, what text comes
// out": 22.1.3.19.1 GetSubstitution and the replacer-call protocol around it.
// Both halves need it because the two replacement algorithms are genuinely
// different — a string search value is matched LITERALLY and never reaches the
// matcher (22.1.3.19 step 3), a RegExp one runs 22.2.6.11 — while `$&`, `$1`
// and a function replacer mean exactly the same thing in both. One copy, so
// they cannot disagree.
//
// UTF-16 code units are the currency here, as everywhere in builtin_string.cpp:
// a string is stored Latin-1 or UTF-16 and every result is rebuilt from units.

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/exception.h"
#include "runtime/fn.h"
#include "runtime/object.h"
#include "runtime/proxy.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/string.h"
#include "runtime/value.h"

namespace bronze::runtime {
namespace string_regexp {

using Units = std::vector<uint16_t>;

inline Units unitsOf(Value str) { return rtStringUnits(str.asString<StringHeader>()); }

inline Value stringOf(const Units& units) { return rtStringFromUnits(units); }

inline Units slice(const Units& units, size_t from, size_t to) {
    if (from > units.size()) from = units.size();
    if (to > units.size()) to = units.size();
    if (to < from) to = from;
    return Units(units.begin() + static_cast<std::ptrdiff_t>(from),
                 units.begin() + static_cast<std::ptrdiff_t>(to));
}

inline void appendUnitsSlice(Units& out, const Units& units, size_t from, size_t to) {
    if (from > units.size()) from = units.size();
    if (to > units.size()) to = units.size();
    if (to <= from) return;
    out.insert(out.end(), units.begin() + static_cast<std::ptrdiff_t>(from),
               units.begin() + static_cast<std::ptrdiff_t>(to));
}

inline void appendStringUnits(Units& out, const StringHeader* s) {
    const uint32_t len = s->getLength();
    if (len == 0) return;
    if (s->isLatin1()) {
        const auto* data = reinterpret_cast<const uint8_t*>(s->latin1Data());
        out.insert(out.end(), data, data + len);
    } else {
        const uint16_t* data = s->utf16Data();
        out.insert(out.end(), data, data + len);
    }
}

inline Value stringOfSpan(const uint16_t* data, size_t len) {
    if (len == 0) return Value::fromString(StringHeader::emptyInArena(rtArena()));
    if (len == 1 && data[0] <= 0xFF) {
        return Value::fromString(
            StringHeader::latin1CharInArena(rtArena(), static_cast<uint8_t>(data[0])));
    }
    bool latin1 = true;
    for (size_t i = 0; i < len; ++i) {
        if (data[i] > 0xFF) {
            latin1 = false;
            break;
        }
    }
    if (latin1) {
        StringHeader* res = StringHeader::createLatin1(rtHeap(), nullptr, static_cast<uint32_t>(len));
        char* dst = res->latin1Data();
        for (size_t i = 0; i < len; ++i) dst[i] = static_cast<char>(data[i]);
        return Value::fromString(res);
    }
    return Value::fromString(StringHeader::createUTF16(rtHeap(), data, static_cast<uint32_t>(len)));
}

inline Value stringOfSlice(const Units& units, size_t from, size_t to) {
    if (from > units.size()) from = units.size();
    if (to > units.size()) to = units.size();
    if (to < from) to = from;
    return stringOfSpan(units.data() + from, to - from);
}

inline bool isCallable(Value v) { return rtIsCallableValue(v); }

// One match, reduced to what a replacement needs. Holding the pieces rather
// than a match array is what lets `replace` with a `g` pattern run over a long
// string without allocating an array per match.
struct MatchPieces {
    size_t start = 0;
    size_t end = 0;
    std::vector<Units> captures;
    std::vector<bool> present;
    std::vector<std::string> names;
};

// 22.1.3.19.1 GetSubstitution: `$$`, `$&`, `` $` ``, `$'`, `$1`..`$99` and
// `$<name>`. A `$` followed by anything else is a literal `$`, which is the
// specification's rule and not a fallback — `"a".replace("a", "$x")` is "$x".
inline Units substitute(const Units& replacement, const Units& input, size_t matchStart,
                        size_t matchEnd, const std::vector<Units>& captures,
                        const std::vector<bool>& capturePresent,
                        const std::vector<std::string>& captureNames) {
    Units out;
    for (size_t i = 0; i < replacement.size(); ++i) {
        if (replacement[i] != '$' || i + 1 == replacement.size()) {
            out.push_back(replacement[i]);
            continue;
        }
        const uint16_t next = replacement[i + 1];
        if (next == '$') {
            out.push_back('$');
            ++i;
            continue;
        }
        if (next == '&') {
            appendUnitsSlice(out, input, matchStart, matchEnd);
            ++i;
            continue;
        }
        if (next == '`') {
            appendUnitsSlice(out, input, 0, matchStart);
            ++i;
            continue;
        }
        if (next == '\'') {
            appendUnitsSlice(out, input, matchEnd, input.size());
            ++i;
            continue;
        }
        if (next == '<' && !captureNames.empty()) {
            size_t close = i + 2;
            while (close < replacement.size() && replacement[close] != '>') ++close;
            if (close < replacement.size()) {
                // The names are held as UTF-8.
                const Rooted<Value> written{stringOfSlice(replacement, i + 2, close)};
                const std::string name = rtUtf8Chars(written.get().asString<StringHeader>());
                i = close;
                for (size_t g = 0; g < captureNames.size(); ++g) {
                    if (captureNames[g] != name) continue;
                    if (capturePresent[g]) {
                        out.insert(out.end(), captures[g].begin(), captures[g].end());
                        break;
                    }
                }
                continue;
            }
            // No `>`: the `$<` is literal text, which is what the grammar
            // says when the production does not complete.
            out.push_back('$');
            continue;
        }
        if (next >= '0' && next <= '9') {
            // Two digits when they name a group that exists, one otherwise:
            // `$12` is group 12 in a pattern with twelve groups and group 1
            // followed by "2" in a pattern with one.
            size_t index = static_cast<size_t>(next - '0');
            size_t consumed = 1;
            if (i + 2 < replacement.size() && replacement[i + 2] >= '0' &&
                replacement[i + 2] <= '9') {
                const size_t twoDigit = index * 10 + static_cast<size_t>(replacement[i + 2] - '0');
                if (twoDigit >= 1 && twoDigit <= captures.size()) {
                    index = twoDigit;
                    consumed = 2;
                }
            }
            if (index >= 1 && index <= captures.size()) {
                if (capturePresent[index - 1]) {
                    out.insert(out.end(), captures[index - 1].begin(), captures[index - 1].end());
                }
                i += consumed;
                continue;
            }
        }
        out.push_back('$');
    }
    return out;
}

// The replacer function's arguments (22.1.3.19 step 14.g): the matched text,
// then every capture, then the offset, then the whole input, then the groups
// object when the pattern has named groups.
inline Value callReplacer(Rooted<Value>& fn, const MatchPieces& pieces, const Units& input,
                          Rooted<Value>& whole) {
    Rooted<Value> matched{stringOfSlice(input, pieces.start, pieces.end)};
    if (pieces.captures.empty() && pieces.names.empty()) {
        Value argv[3] = {matched.get(), Value::fromDouble(static_cast<double>(pieces.start)),
                         whole.get()};
        Rooted<Value> undefinedThis;
        return Value(bronze_dynamic_call(fn.get().rawBits(), undefinedThis.get().rawBits(), 3,
                                         reinterpret_cast<const uint64_t*>(argv)));
    }
    std::vector<Rooted<Value>> roots;
    roots.reserve(pieces.captures.size());
    for (size_t g = 0; g < pieces.captures.size(); ++g) {
        roots.emplace_back(pieces.present[g]
                               ? stringOfSpan(pieces.captures[g].data(), pieces.captures[g].size())
                               : Value::fromUndefined());
    }
    Rooted<Value> groups;
    if (!pieces.names.empty()) {
        groups.set(Value(bronze_create_object()));
        std::unordered_set<std::string> seenGroupNames;
        for (size_t g = 0; g < pieces.names.size(); ++g) {
            if (pieces.names[g].empty()) continue;
            const bool first = seenGroupNames.insert(pieces.names[g]).second;
            if (first || pieces.present[g]) {
                Rooted<Value> key{rtMakeString(pieces.names[g])};
                Rooted<Value> value{
                    pieces.present[g]
                        ? stringOfSpan(pieces.captures[g].data(), pieces.captures[g].size())
                        : Value::fromUndefined()};
                groups.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, value);
            }
        }
    }

    // The argument vector is filled only once every allocation above is done.
    // A Value read out of its root any earlier is a raw pointer, and the next
    // allocation to trigger a collection moves what it points at — leaving a
    // replacer that is handed the right number of arguments and the wrong
    // bytes.
    std::vector<Value> argv;
    argv.reserve(roots.size() + 4);
    argv.push_back(matched.get());
    for (auto& r : roots) argv.push_back(r.get());
    argv.push_back(Value::fromDouble(static_cast<double>(pieces.start)));
    argv.push_back(whole.get());
    if (!pieces.names.empty()) argv.push_back(groups.get());
    Rooted<Value> undefinedThis;
    return Value(bronze_dynamic_call(fn.get().rawBits(), undefinedThis.get().rawBits(),
                                     static_cast<uint32_t>(argv.size()),
                                     reinterpret_cast<const uint64_t*>(argv.data())));
}

// One replacement, appended to `out`. Shared by every combination of
// (string pattern, RegExp pattern) x (string replacement, function
// replacement), which is why it takes the pieces rather than a match.
inline bool appendReplacement(Units& out, const Units& input, Rooted<Value>& whole,
                              const MatchPieces& pieces, Rooted<Value>& replacement,
                              bool replacerIsFunction) {
    if (!replacerIsFunction) {
        const Units text = unitsOf(replacement.get());
        const Units expanded = substitute(text, input, pieces.start, pieces.end, pieces.captures,
                                          pieces.present, pieces.names);
        out.insert(out.end(), expanded.begin(), expanded.end());
        return true;
    }
    Value produced = callReplacer(replacement, pieces, input, whole);
    Rooted<Value> text{rtValueToString(produced)};
    appendStringUnits(out, text.get().asString<StringHeader>());
    return true;
}

}  // namespace string_regexp
}  // namespace bronze::runtime
