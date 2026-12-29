#pragma once

// The values two walks of one function have in common (js_compare.h), as terms
// made once each, so two values are the same where their terms are.
//
// A symbol is a value nothing is known of but its kind: what an operation gave,
// or an argument. What an operation of the standard gives is a term of its
// operands where it runs no code of the program's, and an event, which both
// walks must come to, where it may.

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace bronze::check::js_terms {

using Term = uint32_t;
inline constexpr Term kNoTerm = UINT32_MAX;

enum class Kind : uint8_t { Any, Undefined, Null, Boolean, Number, Numeric, String, BigInt, Object };
Kind joined(Kind a, Kind b);

enum class Form : uint8_t { Constant, Symbol, Apply, SourceRecord, CompiledRecord };

struct Node {
    Form form = Form::Symbol;
    Kind kind = Kind::Any;
    std::string text;      // a constant's spelling, an operation's name
    uint64_t number = 0;   // a Number's bits, a symbol's or a record's own number
    std::vector<Term> of;  // an operation's operands
};

// What an operation comes to.
struct Outcome {
    bool event = false;
    std::string name;        // of an event
    std::vector<Term> args;  // of an event
    Term value = kNoTerm;    // of one that is none
    Kind gives = Kind::Any;  // an event's value
    bool squares = false;    // an event whose value times itself is the operation's
    bool negates = false;    // an event the opposite of whose value is the operation's
};

class Terms {
public:
    Term undefined() { return constant(Kind::Undefined, "undefined"); }
    Term null() { return constant(Kind::Null, "null"); }
    Term boolean(bool b) { return constant(Kind::Boolean, b ? "true" : "false"); }
    Term number(double d);
    Term string(const std::string& s) { return constant(Kind::String, s); }
    Term constant(Kind kind, const std::string& text) { return make({Form::Constant, kind, text, 0, {}}); }
    Term symbol(Kind kind = Kind::Any) { return make({Form::Symbol, kind, {}, next_++, {}}); }
    Term record(bool ofSource) { return make({ofSource ? Form::SourceRecord : Form::CompiledRecord, Kind::Any, {}, next_++, {}}); }
    Term apply(std::string_view name, std::vector<Term> of, Kind kind) {
        return make({Form::Apply, kind, std::string(name), 0, std::move(of)});
    }

    const Node& operator[](Term t) const { return nodes_[t]; }
    Kind kind(Term t) const { return nodes_[t].kind; }
    bool isConstant(Term t) const { return nodes_[t].form == Form::Constant; }
    bool isTrue(Term t) const { return isConstant(t) && kind(t) == Kind::Boolean && nodes_[t].text == "true"; }
    bool isFalse(Term t) const { return isConstant(t) && kind(t) == Kind::Boolean && nodes_[t].text == "false"; }
    bool isApply(Term t, std::string_view name) const { return nodes_[t].form == Form::Apply && nodes_[t].text == name; }
    double numberOf(Term t) const;

    // `name`, an operation as js_steps.h names it, on these values.
    Outcome perform(std::string_view name, const std::vector<Term>& in);
    Term negated(Term boolean);
    Term truth(Term value);
    Term same(Term a, Term b);  // `===`
    Term typeOf(Term value);
    Term isNullish(Term value);
    Term isObject(Term value);

    std::string shown(Term t) const;

private:
    Term make(Node n);
    using Key = std::tuple<Form, Kind, std::string, uint64_t, std::vector<Term>>;
    std::vector<Node> nodes_;
    std::map<Key, Term> made_;
    uint64_t next_ = 0;
};

}  // namespace bronze::check::js_terms
