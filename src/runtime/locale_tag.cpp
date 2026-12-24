#include "runtime/locale_tag.h"

#include <algorithm>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/exception.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/string.h"

namespace bronze::runtime {

namespace {

bool isDigit(char c) { return c >= '0' && c <= '9'; }
bool isLower(char c) { return c >= 'a' && c <= 'z'; }

bool allOf(std::string_view s, bool letters, bool digits) {
    return std::all_of(s.begin(), s.end(), [&](char c) { return (letters && isLower(c)) || (digits && isDigit(c)); });
}
bool isVariant(std::string_view s) {
    return (s.size() >= 5 && s.size() <= 8) || (s.size() == 4 && isDigit(s[0]));
}

char upper(char c) { return isLower(c) ? static_cast<char>(c - 32) : c; }

}  // namespace

bool canonicalLocaleTag(std::string_view tag, std::string& out) {
    std::vector<std::string> parts(1);
    for (const char c : tag) {
        if (c == '-') parts.emplace_back();
        else parts.back() += (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c;
    }
    for (const std::string& p : parts) {
        if (p.empty() || p.size() > 8 || !allOf(p, true, true)) return false;
    }

    // The language, a script, a region and variants.
    size_t i = 0;
    if (!allOf(parts[0], true, false) || parts[0].size() < 2 || parts[0].size() == 4) return false;
    ++i;
    if (i < parts.size() && parts[i].size() == 4 && allOf(parts[i], true, false)) {
        parts[i][0] = upper(parts[i][0]);
        ++i;
    }
    if (i < parts.size() && ((parts[i].size() == 2 && allOf(parts[i], true, false)) ||
                             (parts[i].size() == 3 && allOf(parts[i], false, true)))) {
        for (char& c : parts[i]) c = upper(c);
        ++i;
    }
    const size_t variants = i;
    for (; i < parts.size() && isVariant(parts[i]); ++i) {
        if (std::find(parts.begin() + static_cast<ptrdiff_t>(variants), parts.begin() + static_cast<ptrdiff_t>(i),
                      parts[i]) != parts.begin() + static_cast<ptrdiff_t>(i)) {
            return false;
        }
    }

    // Extensions, each one letter or digit and what it says; x's is anything.
    std::string seen;
    while (i < parts.size()) {
        if (parts[i].size() != 1 || seen.find(parts[i]) != std::string::npos) return false;
        seen += parts[i];
        const bool isPrivate = parts[i] == "x";
        const size_t first = ++i;
        while (i < parts.size() && (isPrivate || parts[i].size() > 1)) ++i;
        if (i == first) return false;
    }

    out.clear();
    for (const std::string& p : parts) {
        if (!out.empty()) out += '-';
        out += p;
    }
    return true;
}

std::vector<std::string> rtCanonicalLocaleList(Value locales) {
    std::vector<std::string> out;
    if (locales.isUndefined()) return out;
    const auto add = [&](Value tag) {
        const std::string text = rtUtf8Chars(tag.asString<StringHeader>());
        std::string canonical;
        if (!canonicalLocaleTag(text, canonical)) {
            rtThrowRangeError("Incorrect locale information provided: '" + text + "'");
        }
        if (std::find(out.begin(), out.end(), canonical) == out.end()) out.push_back(std::move(canonical));
    };
    if (locales.isString()) {
        add(locales);
        return out;
    }
    Rooted<Value> list{rtToObject(locales)};
    Rooted<Value> lengthKey{rtMakeString("length")};
    const double n = rtToNumber(Value(bronze_elem_get(list.get().rawBits(), lengthKey.get().rawBits())));
    for (double i = 0; i < n; ++i) {
        const uint64_t key = Value::fromDouble(i).rawBits();
        if (!bronze_has_property(key, list.get().rawBits())) continue;
        Rooted<Value> tag{Value(bronze_elem_get(list.get().rawBits(), key))};
        if (!tag.get().isString() && !tag.get().isObject()) rtThrowTypeError("a locale is a string");
        add(rtToStringValue(tag));
    }
    return out;
}

Value rtLocaleArray(const std::vector<std::string>& tags) {
    Rooted<Value> out{Value::fromObject(ArrayHeader::create(rtHeap(), static_cast<uint32_t>(tags.size())))};
    for (uint32_t i = 0; i < tags.size(); ++i) {
        Rooted<Value> tag{rtMakeString(tags[i])};
        out.get().asObject<ArrayHeader>()->setElem(rtHeap(), i, tag);
    }
    return out.get();
}

}  // namespace bronze::runtime
