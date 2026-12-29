// One step of each side of a comparison (js_comparison.h).

#include "check/js_comparison.h"

#include "abi/bronze_abi.h"

#include <cmath>
#include <utility>

namespace bronze::check::js_compare {

using js_steps::Do;
using js_steps::Literal;

namespace {

// The runtime's function that gives a function its name (8.4.5).
constexpr const char* kNamesFunction = "names functions";

const char* writes(int32_t mode) {
    switch (mode) {
        case 0: return "set";
        case il::kWriteStrict: return "set strict";
        // An array literal's element is defined as any property of a literal.
        case il::kWriteDefine:
        case il::kWriteLiteralElement: return "define";
        default: throw NotCovered{"a write of another kind"};
    }
}

}  // namespace

// -- the standard's steps -------------------------------------------------------------

std::optional<Stop> Comparison::sourceStep(State& s) {
    const Step& step = steps_.steps[s.at];
    if (step.loops && !s.sourcePasses) return Stop{};
    const auto gives = [&](Term v) {
        s.registers[step.out] = v;
        sourceGoesOn(s, step.next);
        return std::nullopt;
    };
    const auto throws = [&](Term v) -> std::optional<Stop> {
        if (sourceThrows(s, v)) return std::nullopt;
        Stop stop;
        stop.what = Stop::Throws;
        stop.value = v;
        return stop;
    };
    const auto asks = [&](Term condition) {
        Stop stop;
        stop.what = Stop::Question;
        stop.condition = condition;
        return stop;
    };
    switch (step.what) {
        case Do::Const:
            switch (step.kind) {
                case Literal::Undefined: return gives(terms_.undefined());
                case Literal::Null: return gives(terms_.null());
                case Literal::True: return gives(terms_.boolean(true));
                case Literal::False: return gives(terms_.boolean(false));
                case Literal::Number: return gives(terms_.number(step.number));
                case Literal::String: return gives(terms_.string(step.text));
                case Literal::BigInt: return gives(terms_.constant(Kind::BigInt, step.text));
            }
            break;
        case Do::Move: return gives(in(s, step, 0));
        case Do::Template: return gives(terms_.apply("template", {terms_.string(step.text)}, Kind::Object));
        case Do::NewRecord: {
            SourceRecord r;
            r.parent = in(s, step, 0);
            for (size_t i = 0; i < step.names.size(); ++i) {
                r.values[step.names[i]] = kNoTerm;
                if (step.immutable[i]) r.constants.insert(step.names[i]);
            }
            const Term t = terms_.record(true);
            s.source[t] = std::move(r);
            return gives(t);
        }
        case Do::CopyRecord: {
            const Term t = terms_.record(true);
            s.source[t] = s.source.at(in(s, step, 0));
            return gives(t);
        }
        case Do::Initialize: {
            const Term r = in(s, step, 0), v = in(s, step, 1);
            s.source.at(r).values.at(step.text) = v;
            sourceGoesOn(s, step.next);
            return std::nullopt;
        }
        case Do::IsUndefined: return gives(terms_.same(in(s, step, 0), terms_.undefined()));
        case Do::IsNullish: return gives(terms_.isNullish(in(s, step, 0)));
        case Do::Reaches:
            if (const auto f = program_.functionOf(step.function)) needs_.reached[*f].insert({s.block, s.instruction});
            sourceGoesOn(s, step.next);
            return std::nullopt;
        case Do::Jump: sourceGoesOn(s, step.next); return std::nullopt;
        case Do::Test: {
            const Term c = in(s, step, 0);
            const auto is = known(s, c);
            if (!is) return asks(c);
            sourceGoesOn(s, *is ? step.next : step.other);
            return std::nullopt;
        }
        case Do::Read:
        case Do::Write: {
            const bool reads = step.what == Do::Read;
            const std::string& name = step.text;
            Term r = in(s, step, 0);
            while (s.source.contains(r) && !s.source.at(r).values.contains(name)) r = s.source.at(r).parent;
            if (const auto at = s.source.find(r); at != s.source.end()) {
                Term& held = at->second.values.at(name);
                if (held == kNoTerm) return throws(referenceError(name));
                if (reads) return gives(held);
                if (at->second.constants.contains(name)) return throws(immutableError(name));
                // No function made here runs now, so one that reads it once a run is none the wiser.
                held = in(s, step, 1);
                sourceGoesOn(s, step.next);
                return std::nullopt;
            }
            // 6.2.5.6 steps 4 and 5: a name no scope of the program binds is a property of the global object.
            // (`arguments` is bound by every function, with nothing in the source that says so.)
            if (!reads && name != "eval" && name != "arguments" && !program_.facts().bound.contains(name)) {
                Stop stop;
                stop.what = Stop::Operation;
                stop.name = step.strict ? "set global strict" : "set global";
                stop.args = {terms_.string(name), in(s, step, 1)};
                return stop;
            }
            if (name == "undefined" || name == "NaN" || name == "Infinity") {
                if (!reads) throw NotCovered{"a write of `" + name + "`"};
                place({Place::Fixed, 0, name == "undefined" ? 0u : name == "NaN" ? 1u : 2u}, name);
                return gives(name == "undefined" ? terms_.undefined() : terms_.number(name == "NaN" ? std::nan("") : HUGE_VAL));
            }
            if (name == "eval") throw NotCovered{"`" + name + "`"};
            const auto written = s.sourceOutside.find(name);
            const Term held = written != s.sourceOutside.end() ? written->second : outside(s, name);
            unasked(name);
            // Lockdown keeps the first two, and what is in them. No program can write the last.
            if (((name == "Math" && module_.mathPinned) || (name == "Number" && module_.numberPinned) || name == "globalThis") && !program_.facts().bound.contains(name)) {
                need(name, [](Use& u) { u.fixed = u.initialized = true; });
            }
            if (!reads && name == steps_.itself) throw NotCovered{"a write of the function expression's own name"};
            takesForNumber(name);
            if (const auto f = calls_.find(name); f != calls_.end()) need(name, [&](Use& u) { u.function = f->second; });
            const Term empty = isEmpty(held);
            const auto is = hasValue(s, name) ? std::optional(false) : known(s, empty);
            if (!is) return asks(empty);
            if (*is) {
                // Compiled so only where no scope around has the name (closureMade).
                if (step.ofTypeOf && soft_.contains(name)) return gives(terms_.undefined());
                return throws(referenceError(name));
            }
            if (reads) return gives(inIt(name, held));
            if (refused_.contains(name)) need(name, [](Use& u) { u.constant = true; });
            if (use(name).constant) return throws(immutableError(name));
            need(name, [](Use& u) { u.written = u.assigned = true; });
            if (use(name).fixed) part(s, "`" + name + "` is written here and read once for all");
            s.sourceOutside[name] = in(s, step, 1);
            sourceGoesOn(s, step.next);
            return std::nullopt;
        }
        case Do::Bind: {
            Term r = in(s, step, 0);
            while (s.source.contains(r) && !s.source.at(r).values.contains(step.text)) r = s.source.at(r).parent;
            Term& held = s.source.at(r).values.at(step.text);
            if (held != kNoTerm) return throws(referenceError(step.text));
            held = in(s, step, 1);
            sourceGoesOn(s, step.next);
            return std::nullopt;
        }
        case Do::Closure: {
            Stop stop;
            stop.what = Stop::Operation;
            stop.name = "closure";
            stop.args = {terms_.string(step.text)};
            stop.node = step.function;
            stop.scope = in(s, step, 0);
            return stop;
        }
        case Do::Perform: {
            std::vector<Term> args;
            for (size_t i = 0; i < step.in.size(); ++i) args.push_back(in(s, step, i));
            if (closesNothing(s, step.text, args)) return gives(terms_.undefined());
            if (step.text == "resumption") return gives(std::exchange(s.sourceResumed, kNoTerm));
            const Outcome o = perform(s, step.text, args);
            if (!o.event) return gives(o.value);
            Stop stop;
            stop.what = Stop::Operation;
            stop.name = o.name;
            stop.args = o.args;
            stop.gives = o.gives;
            stop.squares = o.squares;
            stop.negates = o.negates;
            return stop;
        }
        case Do::Return: {
            Stop stop;
            stop.what = Stop::Returns;
            stop.value = in(s, step, 0);
            return stop;
        }
        case Do::Throw: return throws(in(s, step, 0));
    }
    throw NotCovered{"a step of another kind"};
}

// -- the compiled function --------------------------------------------------------------

std::optional<Stop> Comparison::performs(State& s, const il::Instruction& i, std::string_view name, std::vector<Term> args) {
    const Outcome o = perform(s, name, args);
    if (!o.event) {
        if (i.result != il::kNoValue) s.values[i.result] = o.value;
        ++s.instruction;
        s.phase = 0;
        s.held = kNoTerm;
        return std::nullopt;
    }
    Stop stop;
    stop.what = Stop::Operation;
    stop.name = o.name;
    stop.args = o.args;
    stop.gives = o.gives;
    stop.squares = o.squares;
            stop.negates = o.negates;
    return stop;
}

bool Comparison::areParameters(const il::Instruction& i, size_t from) const {
    const size_t first = fn_.firstSourceParam();
    if (i.operands.size() - from != fn_.params.size() - first) return false;
    for (size_t k = from; k < i.operands.size(); ++k) {
        if (i.operands[k] != first + k - from) return false;
    }
    return true;
}

// Where a function was given only how many arguments there are, it makes the
// list of them by itself: an array of what each parameter came with, as long as
// that. The instruction past such a list made here, or 0.
size_t Comparison::listMadeAt(const State& s) const {
    if (!isCounted(s)) return 0;
    const std::vector<il::Instruction>& all = fn_.blocks[s.block].instructions;
    const il::Instruction& made = all[s.instruction];
    const size_t first = fn_.firstSourceParam(), n = fn_.params.size() - first;
    const size_t last = s.instruction + n + 1;
    if (static_cast<size_t>(made.immI32) != n || last >= all.size()) return 0;
    const auto puts = [&](const il::Instruction& i, const std::string& name) {
        return i.op == il::Op::PropSet && key(i.keyIndex) == name && i.operands[0] == made.result;
    };
    for (size_t k = 0; k < n; ++k) {
        const il::Instruction& i = all[s.instruction + 1 + k];
        if (!puts(i, std::to_string(k)) || i.immI32 != il::kWriteLiteralElement || i.operands[1] != first + k) return 0;
    }
    return puts(all[last], "length") && value(s, all[last].operands[1]) == count_ ? last + 1 : 0;
}

// The template object that is asked for here, and made in a block of its own if
// it is not there yet: the block makes two arrays of strings, the object of
// them for the same site, and goes on where one that is there does.
std::optional<std::string> Comparison::templateAt(const State& s) const {
    using il::Op;
    const std::vector<il::Instruction>& here = fn_.blocks[s.block].instructions;
    const il::Instruction& cached = here[s.instruction];
    if (s.instruction + 2 >= here.size() || !program_.isOnlyTemplate(cached)) return std::nullopt;
    const il::Instruction &asks = here[s.instruction + 1], &goes = here.back();  // reads may be moved to between
    if (asks.op != Op::IsNullish || asks.operands != std::vector<il::ValueId>{cached.result}) return std::nullopt;
    if (goes.op != Op::Branch || goes.operands != std::vector<il::ValueId>{asks.result} || !goes.target.args.empty()) return std::nullopt;
    if (goes.elseTarget.args != std::vector<il::ValueId>{cached.result}) return std::nullopt;
    std::map<il::ValueId, std::string> strings;
    std::map<il::ValueId, std::pair<size_t, std::string>> arrays;  // how many are there, and which
    std::map<il::ValueId, size_t> lengths;
    std::optional<std::string> content;
    il::ValueId made = il::kNoValue;
    for (const il::Instruction& i : fn_.blocks[goes.target.block].instructions) {
        if (i.op == Op::CreateArray && !content) {
            lengths[i.result] = static_cast<size_t>(i.immI32);
            arrays[i.result] = {};
        } else if (i.op == Op::Box && i.operands.empty()) {
            strings[i.result] = js_steps::pieceOfTemplate(&key(i.keyIndex));
        } else if (i.op == Op::ConstUndefined) {
            strings[i.result] = js_steps::pieceOfTemplate(nullptr);
        } else if (i.op == Op::PropSet && i.immI32 == il::kWriteLiteralElement && !content) {
            const auto to = arrays.find(i.operands[0]);
            const auto what = strings.find(i.operands[1]);
            if (to == arrays.end() || what == strings.end() || key(i.keyIndex) != std::to_string(to->second.first)) return std::nullopt;
            ++to->second.first;
            to->second.second += what->second;
        } else if (i.op == Op::TemplateObject && !content && i.immI32 == cached.immI32) {
            const auto cooked = arrays.find(i.operands[0]), raw = arrays.find(i.operands[1]);
            if (cooked == arrays.end() || raw == arrays.end() || cooked == raw) return std::nullopt;
            for (const auto& a : {cooked, raw}) {
                if (a->second.first != lengths[a->first]) return std::nullopt;
            }
            content = js_steps::placeOfTemplate(cached.span) + cooked->second.second + "raw " + raw->second.second;
            made = i.result;
        } else if (i.op == Op::Jump && content && i.target.block == goes.elseTarget.block && i.target.args == std::vector<il::ValueId>{made}) {
            return content;
        } else {
            return std::nullopt;
        }
    }
    return std::nullopt;
}

std::optional<Stop> Comparison::compiledStep(State& s) {
    if (s.instruction == 0 && s.phase == 0 && live_.isLoopHead(s.block) && !s.compiledPasses) return Stop{};
    const il::Instruction& i = fn_.blocks[s.block].instructions.at(s.instruction);
    using il::Op;
    std::vector<Term> of;
    for (const il::ValueId v : i.operands) of.push_back(value(s, v));
    const auto gives = [&](Term v) {
        s.values[i.result] = v;
        ++s.instruction;
        return std::nullopt;
    };
    const auto throws = [&](Term v) -> std::optional<Stop> {
        if (compiledThrows(s, v)) return std::nullopt;
        Stop stop;
        stop.what = Stop::Throws;
        stop.value = v;
        return stop;
    };
    const auto asks = [&](Term condition) {
        Stop stop;
        stop.what = Stop::Question;
        stop.condition = condition;
        return stop;
    };
    const auto as = [&](std::string_view name) { return performs(s, i, name, of); };
    switch (i.op) {
        case Op::ConstF64: return gives(terms_.number(i.immF64));
        case Op::ConstI32: return gives(terms_.number(i.immI32));
        case Op::ConstBool: return gives(terms_.boolean(i.immI32 != 0));
        case Op::ConstUndefined: return gives(terms_.undefined());
        case Op::ConstNull: return gives(terms_.null());
        case Op::ConstBigInt: return gives(terms_.constant(Kind::BigInt, key(i.keyIndex)));
        case Op::Box: return gives(of.empty() ? terms_.string(key(i.keyIndex)) : of[0]);
        case Op::Unbox:
            if (i.type == il::Type::F64) return as("to number");
            if (i.type == il::Type::Bool) return as("to boolean");
            // Of the number of a way out of a loop (opt/core/outline_loops.h).
            if (i.type == il::Type::I32 && terms_.isConstant(of[0]) && terms_.kind(of[0]) == Kind::Number) return gives(of[0]);
            break;
        case Op::NumTruthy: return as("to boolean");
        case Op::Add: return as("+");
        case Op::Sub:
            if (i.type == il::Type::Dynamic && i.immI32 == il::kSubConvertsPowBase) {
                if (of[1] != terms_.number(0)) part(s, "takes something from the base of a power");
                return performs(s, i, "power base", {of[0]});
            }
            return as("-");
        case Op::Mul: return as("*");
        case Op::Div: return as("/");
        case Op::Mod: return as("%");
        case Op::Pow: return as("**");
        case Op::Neg: return as("negate");
        case Op::BitAnd: return as("&");
        case Op::BitOr: return as("|");
        case Op::BitXor: return as("^");
        case Op::Shl: return as("<<");
        case Op::Shr: return as(">>");
        case Op::UShr: return as(">>>");
        case Op::BitNot: return as("bitwise not");
        case Op::ToInt32: return as("to int32");
        case Op::ToNumeric: return as("to numeric");
        case Op::NumericStep: return as(i.immI32 > 0 ? "step up" : "step down");
        case Op::ToPropertyKey: return as("to property key");
        case Op::Print: return as("print");
        case Op::PrintErr: return as("print error");
        case Op::ToStr: return as("to string");
        case Op::TypeOf: return as("typeof");
        case Op::ConcatBegin:
        case Op::ConcatAppend: return as("+");
        case Op::ConcatEnd: return gives(of[0]);
        case Op::ConcatN: return as("join");
        case Op::CmpLt: case Op::RelLt: return as("<");
        case Op::CmpGt: case Op::RelGt: return as(">");
        case Op::CmpLe: case Op::RelLe: return as("<=");
        case Op::CmpGe: case Op::RelGe: return as(">=");
        case Op::CmpEq: case Op::StrictEq: return as("===");
        case Op::CmpNe: return as("!==");
        case Op::LooseEq: return as("==");
        case Op::In: return as("in");
        case Op::InstanceOf: return as("instanceof");
        case Op::IsNullish:
            // Of the `this` around an arrow, it asks whether `super()` has bound it.
            if (unbound_.contains(i.operands[0]) && terms_.isApply(of[0], "outside")) return gives(hasValue(s, "this") ? terms_.boolean(false) : isEmpty(of[0]));
            return gives(terms_.isNullish(of[0]));
        case Op::IsNumber: return gives(terms_.same(terms_.typeOf(of[0]), terms_.string("number")));
        case Op::IsObject: return gives(terms_.isObject(of[0]));
        case Op::TypeOfIs: {
            static constexpr const char* kNames[] = {"undefined", "object", "boolean", "number", "string", "symbol", "bigint", "function", "none of them"};
            return gives(terms_.same(terms_.typeOf(of[0]), terms_.string(kNames[i.immI32])));
        }
        case Op::PropGet: return performs(s, i, "get", {of[0], terms_.string(key(i.keyIndex))});
        case Op::ElemGet: return as("get");
        case Op::PropSet:
            return performs(s, i, writes(i.immI32), {of[0], terms_.string(key(i.keyIndex)), of[1]});
        case Op::ElemSet: return as(writes(il::writeMode(i)));
        case Op::PropDelete: return performs(s, i, i.immI32 != 0 ? "delete strict" : "delete", {of[0], terms_.string(key(i.keyIndex))});
        case Op::ElemDelete: return as(i.immI32 != 0 ? "delete strict" : "delete");
        case Op::AccessorDef:
        case Op::AccessorDefComputed:
            if (i.op == Op::AccessorDef) of.insert(of.begin() + 1, terms_.string(key(i.keyIndex)));
            return as(i.immI32 == 0 ? "define accessor" : "define accessor enumerable");
        case Op::MethodDef: return performs(s, i, "define method", {of[0], terms_.string(key(i.keyIndex)), of[1]});
        case Op::MethodDefComputed: return as("define method");
        case Op::DefineOwnAttr: {
            const auto says = [&](int32_t there, int32_t is, const char* name) {
                return (i.immI32 & there) == 0 ? std::string{} : std::string((i.immI32 & is) != 0 ? " " : " not ") + name;
            };
            return performs(s, i,
                            "define own" + says(BRONZE_ABI_DESC_HAS_VALUE, BRONZE_ABI_DESC_HAS_VALUE, "value") +
                                says(BRONZE_ABI_DESC_HAS_WRITABLE, BRONZE_ABI_DESC_WRITABLE, "writable") +
                                says(BRONZE_ABI_DESC_HAS_ENUMERABLE, BRONZE_ABI_DESC_ENUMERABLE, "enumerable") +
                                says(BRONZE_ABI_DESC_HAS_CONFIGURABLE, BRONZE_ABI_DESC_CONFIGURABLE, "configurable"),
                            {of[0], terms_.string(key(i.keyIndex)), of[1]});
        }
        case Op::ClassExtend: return as("extend class");
        case Op::PrivateNew: return as("object of a private name");
        case Op::PrivateGet: return as("private get");
        case Op::PrivateSet: return as("private set");
        case Op::PrivateAdd: return as("private add");
        case Op::PrivateHas: return as("has private");
        case Op::PrivateMisuse: return throws(terms_.apply("TypeError", {terms_.string(key(i.keyIndex)), terms_.number(i.immI32)}, Kind::Object));
        case Op::SuperGet: return performs(s, i, "super get", {of[0], terms_.string(key(i.keyIndex)), of[1]});
        case Op::SuperSet: return performs(s, i, i.immI32 ? "super set strict" : "super set", {of[0], terms_.string(key(i.keyIndex)), of[1], of[2]});
        case Op::SuperBase: return as("super constructor");
        case Op::SuperCall:
        case Op::SuperCallSpread: {
            // The new object, which the base may give another for, is nothing's before it gives one.
            if (of[1] != self_) part(s, "calls super() on what is not the object `new` made");
            const bool inPlace = i.op == Op::SuperCall || unpack(s, of);
            of.erase(of.begin() + 1);
            return as(inPlace ? "super call" : "super call with each");
        }
        case Op::GetNewTarget:
            if (newTarget_ == kNoTerm) throw NotCovered{"`new.target` where there is none"};
            return gives(newTarget_);
        case Op::IterOpen: return as("iterate");
        case Op::IterStep: return as("iterator step");
        case Op::IterValue: return as("iterator value");
        case Op::IterRest: return as("iterator rest");
        case Op::IterClose:
            if (closesNothing(s, "iterator close", of)) {
                ++s.instruction;
                return std::nullopt;
            }
            return as(i.immI32 != 0 ? "iterator close quietly" : "iterator close");
        case Op::AsyncIterOpen: return as("async iterate");
        case Op::AsyncIterNext: return as("async iterator next");
        case Op::AsyncIterClose:
            if (closesNothing(s, "async iterator close", of)) return gives(terms_.undefined());
            return as(i.immI32 != 0 ? "async iterator close quietly" : "async iterator close");
        case Op::IterDelegate:
            if (of[1] == terms_.number(BRONZE_ABI_DELEGATE_CHECK)) return performs(s, i, "check iterator result", {of[2]});
            return as("delegate to iterator");
        case Op::CoroSuspend: {
            static constexpr const char* kKinds[] = {"suspend start", "suspend yield", "suspend await", "suspend delegate"};
            return as(kKinds[static_cast<uint32_t>(i.immI32) & BRONZE_ABI_SUSPEND_KIND_MASK]);
        }
        case Op::CoroMode:
            if (s.compiledResumed == kNoTerm) part(s, "asks how it was resumed where it was not just resumed");
            return gives(std::exchange(s.compiledResumed, kNoTerm));
        case Op::PatternCheck: return as(i.immI32 != 0 ? "check for an object pattern" : "check for an array pattern");
        case Op::ObjectRest: return as("rest of");
        case Op::IsPlainArray: return as("is a plain array");
        case Op::IsDenseArray:
            if ((i.immI32 & ~il::kDenseIndexMask) != 0) break;
            return performs(s, i, "is a dense array to", {of[0], terms_.number(i.immI32)});
        case Op::IsTypedArray:
            if (i.immI32 == (il::kTypedArrayAnyKind | il::kTypedArrayPristineLength)) return as("is a typed array as made");
            if (i.immI32 == (static_cast<int32_t>(BRONZE_ABI_TA_KIND_FLOAT32) | il::kTypedArrayPristineLength)) return as("is a Float32Array as made");
            break;
        case Op::ForInKeys: return as(i.immI32 == il::kForInOwnKeysForOf ? "own keys to visit" : "keys to visit");
        case Op::ForInGuard: return as("removals before");
        case Op::ForInSame: return as("is without removals since");
        case Op::ForInLive: return as("still has");
        case Op::ObjectLitProto: return as("set prototype");
        case Op::ObjectSpread: return as("copy properties");
        case Op::ArrayAppend:
            if (const auto list = s.lists.find(of[0]); list != s.lists.end()) {
                list->second.push_back(of[1]);
                ++s.instruction;
                return std::nullopt;
            }
            return as("append");
        case Op::ArraySpread: return as("append each");
        case Op::ApplyArgs:
            // The list is as many of the parameters as there are arguments.
            if (!isCounted(s) || of[2] != count_ || !areParameters(i, 3)) part(s, "forwards something else than its arguments");
            of = {of[0], of[1], list_};
            [[fallthrough]];
        case Op::MethodCall:
        case Op::MethodCallSpread: {
            // The property is read, and then what it is is called.
            if (s.phase == 0) {
                const Outcome o = perform(s, "get", {of[0], terms_.string(key(i.keyIndex))});
                if (o.event) {
                    Stop stop;
                    stop.what = Stop::Operation;
                    stop.name = o.name;
                    stop.args = o.args;
                    return stop;
                }
                s.held = o.value;
                s.phase = 1;
            }
            of.insert(of.begin(), s.held);
            return as(i.op != Op::MethodCallSpread || unpack(s, of) ? "call" : "call with each");
        }
        case Op::DynamicCall:
            if (terms_.isApply(of[0], kNamesFunction)) return performs(s, i, "name function", {of.at(2), of.at(3)});
            return as("call");
        case Op::DynamicCallSpread: return as(unpack(s, of) ? "call" : "call with each");
        case Op::Construct: return as("construct");
        case Op::ConstructSpread: return as(unpack(s, of) ? "construct" : "construct with each");
        case Op::PrintSpread: return as(unpack(s, of) ? "print" : "print with each");
        case Op::PrintSpreadErr: return as(unpack(s, of) ? "print error" : "print error with each");
        case Op::Call: {
            const il::Function& callee = module_.functions[i.calleeIndex];
            if (callee.isExternal) {
                if (callee.name == "bronze_iter_skip") return as("iterator skip");
                if (callee.name == "bronze_regexp_literal") return as("regular expression");
                if (callee.name == "bronze_sloppy_this") return gives(terms_.apply("sloppy this", of, Kind::Object));
                if (callee.name == "bronze_to_property_key") return performs(s, i, "to property key", {terms_.undefined(), of[0]});
                if (callee.name == "bronze_get_prototype_of") return as("prototype of home");
                if (callee.name == "bronze_super_elem_get") return as("super get");
                if (callee.name == "bronze_super_elem_set") {
                    const auto strict = known(s, of[4]);
                    if (!strict) break;
                    of.pop_back();
                    return as(*strict ? "super set strict" : "super set");
                }
                if (callee.name == "bronze_put_unresolved") {
                    const auto strict = known(s, of[2]);
                    if (!strict) break;
                    return performs(s, i, *strict ? "set global strict" : "set global", {of[0], of[1]});
                }
                if (callee.name == "bronze_this_unbound") return throws(referenceError("this"));
                if (callee.name == "bronze_derived_return_error") return throws(terms_.apply("TypeError", {terms_.string("derived return")}, Kind::Object));
                if (callee.name == kSuperAgain) {
                    std::vector<Term> args{of[0], of[1]};
                    const bool inPlace = unpack(s, args);
                    return performs(s, i, inPlace ? "super call" : "super call with each", args);
                }
                throw NotCovered{"a call of the runtime's " + callee.name};
            }
            // A function of the module by its name; what it has no argument for is undefined.
            std::vector<Term> args(of.begin() + static_cast<std::ptrdiff_t>(callee.firstSourceParam()), of.end());
            if (callee.needsArguments) throw NotCovered{"a direct call of a function with `arguments`"};
            if (callee.hasRestParam && !unpack(s, args)) throw NotCovered{"a direct call with an array for a rest parameter"};
            if (!program_.nodeOf(i.calleeIndex)) throw NotCovered{"a call of a function that is not one of the source's"};
            if (callee.needsThis && of[callee.needsEnv ? 1 : 0] != terms_.undefined()) throw NotCovered{"a direct call with a receiver"};
            Term scope = kNoTerm;
            uint32_t up = 0;
            if (callee.needsEnv) {
                scope = of[0];
                up = i.callEnvHops == il::Instruction::kNoEnvHops ? 0 : i.callEnvHops;
                for (; up > 0 && s.compiled.contains(scope); --up) scope = s.compiled.at(scope).parent;
            }
            Term called;
            if (program_.isTopLevel(i.calleeIndex) && !isTop_) {
                if (callee.needsEnv) throw NotCovered{"a call of a function of the module with a scope"};
                need(callee.name, [](Use& u) { u.fixed = u.initialized = true; });
                place({Place::Function, 0, i.calleeIndex}, callee.name);
                called = outside(s, callee.name);
            } else {
                called = functionItself(i.calleeIndex);
            }
            args.insert(args.begin(), {called, terms_.undefined()});
            Stop stop = *performs(s, i, "call", args);
            stop.function = i.calleeIndex;
            stop.scope = scope;
            stop.scopeUp = up;
            return stop;
        }
        case Op::FunctionRef: {
            if (isTop_ && program_.isTopLevel(i.calleeIndex)) return gives(functionItself(i.calleeIndex));
            if (!program_.isTopLevel(i.calleeIndex)) throw NotCovered{"a function object of a scope's function that is one for all"};
            const std::string& name = module_.functions[i.calleeIndex].name;
            need(name, [](Use& u) { u.fixed = u.initialized = true; });
            place({Place::Function, 0, i.calleeIndex}, name);
            return gives(outside(s, name));
        }
        case Op::GlobalGet: {
            const std::string& name = key(i.keyIndex);
            if (name == "__bronze_name_function") return gives(terms_.apply(kNamesFunction, {}, Kind::Object));
            place({Place::Global, 0, i.keyIndex}, name);
            const bool pinned = (name == "Math" && module_.mathPinned) || (name == "globalThis" && !program_.facts().bound.contains(name));
            need(name, [&](Use& u) {
                u.initialized = true;
                u.fixed = u.fixed || pinned;
            });
            return gives(outside(s, name));
        }
        case Op::ResolveName: {
            const std::string& name = key(i.keyIndex);
            place({Place::Global, 0, i.keyIndex}, name);
            const Term v = outside(s, name);
            const auto is = known(s, isEmpty(v));
            if (!is) return asks(isEmpty(v));
            if (*is && i.immI32 != 0) return gives(terms_.undefined());
            return *is ? throws(referenceError(name)) : gives(v);
        }
        case Op::CreateFunction: {
            Stop stop;
            stop.what = Stop::Operation;
            stop.name = "closure";
            const uint32_t name = module_.functions[i.calleeIndex].nameKeyIndex;
            stop.args = {terms_.string(name < module_.keyConstants.size() ? key(name) : "?")};
            stop.function = i.calleeIndex;
            stop.scope = of[0];
            return stop;
        }
        case Op::ObjectLiteral: {
            std::string name = "object";
            for (const uint32_t k : module_.objectLiterals.at(static_cast<size_t>(i.immI32)).keys) {
                name += " " + std::to_string(key(k).size()) + ":" + key(k);
            }
            return as(name);
        }
        case Op::CreateObject: return as("object");
        case Op::TemplateCached: {
            const auto made = templateAt(s);
            if (!made) throw NotCovered{"a template object made in another way"};
            // There is one from the first time on, and what makes it cannot be told from that.
            return gives(terms_.apply("template", {terms_.string(*made)}, Kind::Object));
        }
        case Op::ArrayLiteral: return as("array");
        case Op::CreateArray:
            if (const size_t past = listMadeAt(s); past != 0) {
                s.values[i.result] = list_;
                s.instruction = past;
                return std::nullopt;
            }
            if (lists_.contains(i.result)) {
                const Term list = terms_.symbol(Kind::Object);
                s.lists[list] = {};
                return gives(list);
            }
            if (i.immI32 == 0) return as("array");
            return performs(s, i, "array of length", {terms_.number(i.immI32)});
        case Op::EnvCreate: {
            const Term t = terms_.record(false);
            s.compiled[t] = {of[0], std::vector<Term>(static_cast<size_t>(i.immI32), terms_.undefined())};
            return gives(t);
        }
        case Op::ModuleEnvGet: return gives(isTop_ ? s.module : moduleRecord_);
        case Op::ModuleEnvSet:
            if (!isTop_ || s.module != kNoTerm) break;
            s.module = of[0];
            ++s.instruction;
            return std::nullopt;
        case Op::EnvInitTdz: {
            const Found f = slot(s, i, of[0]);
            if (f.record == kNoTerm) break;
            s.compiled.at(f.record).slots[f.slot] = kNoTerm;
            ++s.instruction;
            return std::nullopt;
        }
        case Op::EnvSet: {
            const Found f = slot(s, i, of[0]);
            if (f.record != kNoTerm) s.compiled.at(f.record).slots[f.slot] = of[1];
            else s.compiledOutside[f.place] = of[1];
            ++s.instruction;
            return std::nullopt;
        }
        case Op::EnvGet:
        case Op::EnvGetTdz: {
            if (key(i.keyIndex) == "%fields") throw NotCovered{"fields that are a function of their own"};
            const Found f = slot(s, i, of[0]);
            const bool asked = i.op == Op::EnvGetTdz;
            if (f.record == kNoTerm && f.name == kSuperState) {
                need(f.name, [&](Use& u) { u.nullishIsNone = true; });
                return gives(outside(s, "this"));
            }
            if (asked && f.name == "this") throw NotCovered{"`this` asked for a value"};
            if (f.record != kNoTerm) {
                const Term v = s.compiled.at(f.record).slots[f.slot];
                if (v != kNoTerm) return gives(v);
                if (!asked) part(s, "a slot without a value is read unasked");
                return throws(referenceError(key(i.keyIndex)));
            }
            need(f.name, [&](Use& u) {
                u.initialized |= !asked && !hasValue(s, f.name);
                u.fixed |= i.envImmutable;
            });
            const Term v = outsideCompiled(s, f);
            const auto is = hasValue(s, f.name) ? std::optional(false) : known(s, isEmpty(v));
            if (!is) return asks(isEmpty(v));
            return *is ? throws(referenceError(f.name)) : gives(inIt(f.name, v));
        }
        case Op::ImmutableAssign: return throws(immutableError(key(i.keyIndex)));
        case Op::ExcTake: {
            if (s.thrown == kNoTerm) part(s, "takes an exception where there is none");
            const Term v = std::exchange(s.thrown, kNoTerm);
            return gives(v);
        }
        case Op::Jump: enter(s, i.target); return std::nullopt;
        case Op::Branch: {
            const auto is = known(s, of[0]);
            if (!is) return asks(of[0]);
            enter(s, *is ? i.target : i.elseTarget);
            return std::nullopt;
        }
        case Op::Ret: {
            Stop stop;
            stop.what = Stop::Returns;
            stop.value = of.empty() ? terms_.undefined() : of[0];
            return stop;
        }
        case Op::Throw: return throws(of[0]);
        default: break;
    }
    throw NotCovered{std::string("the instruction ") + il::opName(i.op)};
}

}  // namespace bronze::check::js_compare
