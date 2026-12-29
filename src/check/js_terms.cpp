#include "check/js_terms.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <iterator>
#include <limits>

namespace bronze::check::js_terms {

namespace {

bool isAny(std::string_view name, std::initializer_list<std::string_view> of) { return std::find(of.begin(), of.end(), name) != of.end(); }

bool isPrimitive(Kind k) { return k != Kind::Any && k != Kind::Object; }
// Both known, and of no value in common.
bool apart(Kind a, Kind b) {
    if (a == Kind::Any || b == Kind::Any || a == b) return false;
    const auto numeric = [](Kind k) { return k == Kind::Number || k == Kind::BigInt || k == Kind::Numeric; };
    return !(numeric(a) && numeric(b) && (a == Kind::Numeric || b == Kind::Numeric));
}

}  // namespace

Kind joined(Kind a, Kind b) {
    if (a == b) return a;
    const auto numeric = [](Kind k) { return k == Kind::Number || k == Kind::BigInt || k == Kind::Numeric; };
    return numeric(a) && numeric(b) ? Kind::Numeric : Kind::Any;
}

Term Terms::make(Node n) {
    Key key{n.form, n.kind, n.text, n.number, n.of};
    const auto [at, fresh] = made_.try_emplace(std::move(key), static_cast<Term>(nodes_.size()));
    if (fresh) nodes_.push_back(std::move(n));
    return at->second;
}

Term Terms::number(double d) {
    if (std::isnan(d)) d = std::numeric_limits<double>::quiet_NaN();
    return make({Form::Constant, Kind::Number, {}, std::bit_cast<uint64_t>(d), {}});
}
double Terms::numberOf(Term t) const { return std::bit_cast<double>(nodes_[t].number); }

Term Terms::negated(Term b) {
    if (isTrue(b)) return boolean(false);
    if (isFalse(b)) return boolean(true);
    if (isApply(b, "not")) return nodes_[b].of[0];
    return apply("not", {b}, Kind::Boolean);
}

Term Terms::truth(Term v) {
    const Kind k = kind(v);
    if (k == Kind::Boolean) return v;
    if (k == Kind::Undefined || k == Kind::Null) return boolean(false);
    if (k == Kind::Object) return boolean(true);
    if (isConstant(v) && k == Kind::Number) return boolean(numberOf(v) != 0 && !std::isnan(numberOf(v)));
    if (isConstant(v) && k == Kind::String) return boolean(!nodes_[v].text.empty());
    return apply("to boolean", {v}, Kind::Boolean);
}

Term Terms::same(Term a, Term b) {
    if (apart(kind(a), kind(b))) return boolean(false);
    if (isConstant(a) && isConstant(b) && kind(a) == kind(b) && kind(a) != Kind::BigInt) {
        return boolean(kind(a) == Kind::Number ? numberOf(a) == numberOf(b) : a == b);
    }
    // A Boolean beside one that is known is it or its opposite.
    for (const auto& [x, y] : {std::pair{a, b}, std::pair{b, a}}) {
        if (kind(x) == Kind::Boolean && isTrue(y)) return x;
        if (kind(x) == Kind::Boolean && isFalse(y)) return negated(x);
        if (isApply(x, "typeof") && isConstant(y)) {
            const std::string& is = nodes_[y].text;
            const Kind of = kind(nodes_[x].of[0]);
            const bool mayBe = of == Kind::Object    ? isAny(is, {"object", "function"})
                               : of == Kind::Numeric ? isAny(is, {"number", "bigint"})
                                                     : isAny(is, {"undefined", "object", "boolean", "number", "string", "symbol", "bigint", "function"});
            if (!mayBe) return boolean(false);
        }
    }
    // It does not matter which is asked about which.
    return apply("===", {std::min(a, b), std::max(a, b)}, Kind::Boolean);
}

Term Terms::typeOf(Term v) {
    switch (kind(v)) {
        case Kind::Undefined: return string("undefined");
        case Kind::Null: return string("object");
        case Kind::Boolean: return string("boolean");
        case Kind::Number: return string("number");
        case Kind::String: return string("string");
        case Kind::BigInt: return string("bigint");
        default: return apply("typeof", {v}, Kind::String);
    }
}

Term Terms::isNullish(Term v) {
    const Kind k = kind(v);
    if (k == Kind::Undefined || k == Kind::Null) return boolean(true);
    return k == Kind::Any ? apply("is nullish", {v}, Kind::Boolean) : boolean(false);
}

Term Terms::isObject(Term v) {
    const Kind k = kind(v);
    if (k == Kind::Any) return apply("is object", {v}, Kind::Boolean);
    return boolean(k == Kind::Object);
}

Outcome Terms::perform(std::string_view name, const std::vector<Term>& given) {
    std::vector<Term> in = given;
    const auto converts = [&](Term t) {
        const Kind k = kind(t);
        return k == Kind::Undefined || k == Kind::Null || k == Kind::Boolean || (k == Kind::String && name != "+");
    };
    const auto certain = [&](Term t) { return converts(t) || kind(t) == Kind::Number; };
    // What is certain to become a Number does so unseen.
    if (isAny(name, {"-", "*", "/", "%", "**", "&", "|", "^", "<<", ">>", ">>>", "to int32", "to numeric", "negate", "bitwise not", "step up", "step down"}) ||
        (name == "+" && std::all_of(in.begin(), in.end(), certain))) {
        for (Term& t : in) {
            if (converts(t)) t = perform("to number", {t}).value;
        }
    }
    const auto is = [](Term t) {
        Outcome o;
        o.value = t;
        return o;
    };
    const auto happens = [&](Kind gives) {
        Outcome o;
        o.event = true;
        o.name = std::string(name);
        o.args = in;
        o.gives = gives;
        return o;
    };
    const auto numbers = [&] { return std::all_of(in.begin(), in.end(), [&](Term t) { return kind(t) == Kind::Number; }); };
    const auto known = [&] { return numbers() && std::all_of(in.begin(), in.end(), [&](Term t) { return isConstant(t); }); };

    if (name == "to boolean") return is(truth(in[0]));
    if (name == "not") return is(negated(in[0]));
    if (name == "===" || name == "strict equal") return is(same(in[0], in[1]));
    if (name == "!==") return is(negated(same(in[0], in[1])));
    if (name == "typeof") return is(typeOf(in[0]));
    if (name == "power base") {
        if (isPrimitive(kind(in[0])) && kind(in[0]) != Kind::Numeric && kind(in[0]) != Kind::BigInt) return perform("to number", in);
        return happens(Kind::Number);
    }
    if (name == "==" || name == "!=") {
        const Kind a = kind(in[0]), b = kind(in[1]);
        const auto nullish = [](Kind k) { return k == Kind::Undefined || k == Kind::Null; };
        Term equal = kNoTerm;
        if (nullish(a)) equal = isNullish(in[1]);
        else if (nullish(b)) equal = isNullish(in[0]);
        else if (a == b && isPrimitive(a) && a != Kind::Numeric) equal = same(in[0], in[1]);
        if (equal != kNoTerm) return is(name == "==" ? equal : negated(equal));
        // The one question both are answers to.
        Outcome o = happens(Kind::Boolean);
        o.name = "==";
        o.negates = name == "!=";
        return o;
    }
    if (isAny(name, {"<", ">", "<=", ">="})) {
        // Two Strings are compared as such; of any others that hide no code, the numbers they are.
        if (std::all_of(in.begin(), in.end(), certain) && !(kind(in[0]) == Kind::String && kind(in[1]) == Kind::String)) {
            for (Term& t : in) {
                if (converts(t)) t = perform("to number", {t}).value;
            }
        }
        if (!numbers()) return happens(Kind::Boolean);
        if (known()) {
            const double a = numberOf(in[0]), b = numberOf(in[1]);
            return is(boolean(name == "<" ? a < b : name == ">" ? a > b : name == "<=" ? a <= b : a >= b));
        }
        return is(apply(name, in, Kind::Boolean));
    }
    if (isAny(name, {"&", "|", "^", "<<", ">>", ">>>"})) {
        if (!numbers()) return happens(Kind::Numeric);
        // Each makes int32s of its operands, once or twice being the same.
        std::vector<Term> of = in;
        for (Term& t : of) {
            if (isApply(t, "to int32")) t = nodes_[t].of[0];
        }
        return is(apply(name, std::move(of), Kind::Number));
    }
    if (isAny(name, {"+", "-", "*", "/", "%", "**"})) {
        const auto isNumber = [&](Term t, double v) { return kind(t) == Kind::Number && isConstant(t) && numberOf(t) == v; };
        if (!numbers()) {
            // Beside a Number, all but a BigInt becomes a Number, and a BigInt is refused.
            if (name == "**" && isNumber(in[1], 2)) {
                Outcome o = perform("power base", {in[0]});
                if (!o.event) return perform("*", {o.value, o.value});
                o.squares = true;
                return o;
            }
            if (name == "*" && isNumber(in[1], 1)) return perform("to number", {in[0]});
            if (name == "*" && isNumber(in[0], 1)) return perform("to number", {in[1]});
            return happens(name == "+" ? Kind::Any : Kind::Numeric);
        }
        if (name == "*" && isNumber(in[1], 1)) return is(in[0]);
        if (name == "*" && isNumber(in[0], 1)) return is(in[1]);
        if (name == "**") {
            if (isConstant(in[1]) && numberOf(in[1]) == 2) return perform("*", {in[0], in[0]});
            return is(apply(name, in, Kind::Number));
        }
        if (known()) {
            const double a = numberOf(in[0]), b = numberOf(in[1]);
            return is(number(name == "+" ? a + b : name == "-" ? a - b : name == "*" ? a * b : name == "/" ? a / b : std::fmod(a, b)));
        }
        return is(apply(name, in, Kind::Number));
    }
    if (name == "to int32") {
        if (!numbers()) return happens(Kind::Number);
        return is(apply(name, in, Kind::Number));
    }
    if (name == "negate" || name == "bitwise not") {
        if (!numbers()) return happens(Kind::Numeric);
        if (name == "bitwise not") return perform("^", {in[0], number(-1)});
        if (known()) return is(number(-numberOf(in[0])));
        return is(apply(name, in, Kind::Number));
    }
    if (name == "to number") {
        const Kind k = kind(in[0]);
        if (k == Kind::Number) return is(in[0]);
        if (k == Kind::Undefined) return is(number(std::nan("")));
        if (k == Kind::Null) return is(number(0));
        if (k == Kind::Boolean && isConstant(in[0])) return is(number(isTrue(in[0]) ? 1 : 0));
        if (k == Kind::Boolean || k == Kind::String) return is(apply(name, in, Kind::Number));
        return happens(Kind::Number);
    }
    if (name == "to numeric") {
        const Kind k = kind(in[0]);
        return k == Kind::Number || k == Kind::Numeric || k == Kind::BigInt ? is(in[0]) : happens(Kind::Numeric);
    }
    if (name == "step up" || name == "step down") {
        if (numbers()) return perform(name == "step up" ? "+" : "-", {in[0], number(1)});
        return is(apply(name, in, Kind::Numeric));
    }
    if (name == "to string") {
        const Kind k = kind(in[0]);
        if (k == Kind::String) return is(in[0]);
        if (k != Kind::Any && k != Kind::Object) return is(apply(name, in, Kind::String));
        return happens(Kind::String);
    }
    if (name == "to property key") {
        // (base, key): a key that is no object is as good as its own.
        return isPrimitive(kind(in[1])) ? is(in[1]) : happens(Kind::Any);
    }
    if (isAny(name, {"get", "set", "set strict", "define", "delete", "delete strict", "define accessor enumerable"})) {
        Outcome o = happens(name.starts_with("delete") ? Kind::Boolean : Kind::Any);
        // An index known here is the name it spells.
        if (const Term k = in[1]; isConstant(k) && kind(k) == Kind::Number) {
            const double d = numberOf(k);
            if (d >= 0 && d < 4294967295.0 && std::floor(d) == d) o.args[1] = string(std::to_string(static_cast<uint64_t>(d)));
        }
        // Nothing replaces Math, nor its functions.
        const Node& base = nodes_[in[0]];
        if (name == "get" && base.form == Form::Apply && base.text == "global Math" && isConstant(in[1])) {
            return is(apply("Math." + nodes_[in[1]].text, {}, Kind::Any));
        }
        return o;
    }
    if (isAny(name, {"closure", "construct"}) || name.starts_with("array") || name.starts_with("object")) {
        return happens(name == "closure" || name == "construct" ? Kind::Any : Kind::Object);
    }
    if (name == "join") return happens(Kind::String);
    if (isAny(name, {"super call", "super call with each"})) return happens(Kind::Object);
    if (name == "type error") return is(apply("TypeError", in, Kind::Object));
    if (isAny(name, {"in", "instanceof", "iterator step", "still has", "has private"}) || name.starts_with("is ")) return happens(Kind::Boolean);
    if (isAny(name, {"iterator rest", "rest of", "regular expression", "check iterator result"})) return happens(Kind::Object);
    return happens(Kind::Any);
}

std::string Terms::shown(Term t) const {
    if (t == kNoTerm) return "nothing";
    const Node& n = nodes_[t];
    switch (n.form) {
        case Form::Constant: {
            if (n.kind == Kind::Number) {
                std::string s = std::to_string(numberOf(t));
                if (s.find('.') != std::string::npos) {
                    while (s.back() == '0') s.pop_back();
                    if (s.back() == '.') s.pop_back();
                }
                return s;
            }
            return n.kind == Kind::String ? '"' + n.text + '"' : n.text;
        }
        case Form::Symbol: return "v" + std::to_string(n.number);
        case Form::SourceRecord: return "scope" + std::to_string(n.number);
        case Form::CompiledRecord: return "env" + std::to_string(n.number);
        case Form::Apply: break;
    }
    std::string s = n.text;
    if (n.of.empty()) return s;
    s += "(";
    for (size_t i = 0; i < n.of.size(); ++i) s += (i ? ", " : "") + shown(n.of[i]);
    return s + ")";
}

}  // namespace bronze::check::js_terms
