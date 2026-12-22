#pragma once

// A native function's options object, with the names it takes declared once.
//
//     Options o(args[1], "tape.adam", {"lr", "beta1", "beta2"});
//     const double lr = o.number("lr", 1e-3);
//
// A key the caller passes that is not declared throws a TypeError naming it and
// listing what the function takes. A key the function reads that is not
// declared throws an Error on any call that reads it, so the list cannot fall
// behind the code.
//
// Only a plain object is checked. undefined, null, a primitive, an array, a
// typed array, a proxy or a host class instance passes the constructor, and
// what the function reads from it is what getProperty answers.

#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "embed/embed.h"

namespace bronze::embed {

// The first own enumerable string key of a plain object that is not in `known`;
// nullopt when there is none or `obj` is not a plain object. Runs no program
// code.
BRONZE_EMBED_API std::optional<std::string> firstKeyNotIn(Value obj, std::span<const std::string_view> known);

class Options {
public:
    Options(Value opts, std::string_view fn, std::initializer_list<std::string_view> known)
        : obj_(opts), fn_(fn), known_(known) {
        if (auto key = firstKeyNotIn(opts, known_)) throwUnknown(*key);
    }

    // The object itself, for a value that is handed on whole.
    Value value() const { return obj_.get(); }
    const std::string& fn() const { return fn_; }
    bool present() const { return isObject(obj_.get()); }

    // The option's value; undefined when it is absent or there is no object.
    Value get(std::string_view key) const {
        requireDeclared(key);
        const Value o = obj_.get();
        return isObject(o) ? getProperty(o, key) : undefined();
    }
    bool has(std::string_view key) const { return !isUndefined(get(key)); }

    // `fallback` when the option is absent or of another type.
    double number(std::string_view key, double fallback) const {
        const Value v = get(key);
        return isNumber(v) ? toDouble(v) : fallback;
    }
    bool flag(std::string_view key, bool fallback) const {
        const Value v = get(key);
        return isBool(v) ? toBool(v) : fallback;
    }
    std::string string(std::string_view key, std::string_view fallback = {}) const {
        const Value v = get(key);
        return isString(v) ? toUtf8(v) : std::string(fallback);
    }

private:
    void requireDeclared(std::string_view key) const {
        for (std::string_view k : known_) {
            if (k == key) return;
        }
        throwError(fn_ + ": reads option '" + std::string(key) + "' without declaring it");
    }
    [[noreturn]] void throwUnknown(const std::string& key) const {
        std::string msg = fn_ + ": no option '" + key + "'";
        const char* sep = " (it takes ";
        for (std::string_view k : known_) {
            msg += sep;
            msg += k;
            sep = ", ";
        }
        if (!known_.empty()) msg += ")";
        throwTypeError(msg);
    }

    Persistent obj_;
    std::string fn_;
    std::vector<std::string_view> known_;
};

}  // namespace bronze::embed
