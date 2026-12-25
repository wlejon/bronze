// The runtime half of the builtin objects written in JavaScript
// (selfhost_objects.h): the lazy run of their libraries' entries, and the
// helpers their intrinsics call (lower_selfhost.cpp, kHelpers).

#include "runtime/selfhost_objects.h"

#include <array>
#include <cmath>
#include <string>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/bigint.h"
#include "runtime/builtin_object.h"
#include "runtime/builtin_regexp_internal.h"
#include "runtime/date.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/fn.h"
#include "runtime/heap.h"
#include "runtime/host_globals.h"
#include "runtime/locale_hooks.h"
#include "runtime/locale_tag.h"
#include "runtime/lockdown.h"
#include "runtime/module_instance.h"
#include "runtime/object.h"
#include "runtime/realm.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/string.h"
#include "runtime/symbol.h"
#include "runtime/text_segments.h"
#include "runtime/time_zone.h"
#include "runtime/wall_clock.h"

// The libraries' entries (src/selfhost, built by bronze_stage0).
extern "C" void bronze_temporal_main();
extern "C" void bronze_segmenter_main();

namespace bronze::runtime {

namespace {

constexpr size_t kCount = static_cast<size_t>(SelfHostedObject::Count);

struct Row {
    const char* name;  // what the library's `$Provide` says
    void (*entry)();
};
constexpr Row kRows[kCount] = {
    {"Temporal", &bronze_temporal_main},
    {"Date.prototype.toTemporalInstant", &bronze_temporal_main},
    {"Intl.DateTimeFormat of Temporal", &bronze_temporal_main},
    {"Intl.Segmenter", &bronze_segmenter_main},
};

thread_local std::array<Value, kCount> t_objects{};

}  // namespace

Value rtSelfHostedObject(SelfHostedObject id) {
    const auto i = static_cast<size_t>(id);
    if (t_objects[i].isUndefined()) {
        const RealmlessScope realmless;
        rtRunAsLazyInit([&] {
            if (!rtRunEntryForEveryRealm(kRows[i].entry)) {
                fatal("self-hosted objects: a library's entry registered no module instance");
            }
        });
        if (t_objects[i].isUndefined()) {
            fatal((std::string("self-hosted objects: the library provided no ") + kRows[i].name).c_str());
        }
    }
    return t_objects[i];
}

bool rtTemporalParts(Value v, TemporalParts& out) {
    // (Before the library has run on this thread there is no such object.)
    constexpr auto kId = SelfHostedObject::TemporalToFormat;
    if (!v.isObject() || t_objects[static_cast<size_t>(kId)].isUndefined()) return false;
    const uint64_t bits = v.rawBits();
    Rooted<Value> read{Value(bronze_dynamic_call(t_objects[static_cast<size_t>(kId)].rawBits(),
                                                 Value::fromUndefined().rawBits(), 1, &bits))};
    if (read.get().isUndefined()) return false;
    // zoned.js's numbers: Instant, PlainDateTime, PlainDate, PlainTime,
    // PlainYearMonth, PlainMonthDay, ZonedDateTime.
    const int kind = static_cast<int>(read.get().asObject<ArrayHeader>()->getElem(1).asNumber());
    if (kind == 6) {
        rtThrowTypeError("Intl.DateTimeFormat takes no Temporal.ZonedDateTime, which has a time zone of its own; "
                         "use its toLocaleString, or its toInstant()");
    }
    out.ms = read.get().asObject<ArrayHeader>()->getElem(0).asNumber();
    out.year = kind != 3 && kind != 5;
    out.month = kind != 3;
    out.day = kind != 3 && kind != 4;
    out.time = kind == 0 || kind == 1 || kind == 3;
    out.exact = kind == 0;
    return true;
}

}  // namespace bronze::runtime

using namespace bronze;
using namespace bronze::runtime;

namespace {

std::string textOf(uint64_t bits) {
    const Value v(bits);
    return v.isString() ? rtUtf8Chars(v.asString<StringHeader>()) : std::string();
}

// `prototype[Symbol.toStringTag]`, which each class of a specification has.
void tagClass(Rooted<Value>& cls, const std::string& name) {
    Rooted<Value> key{rtMakeString("prototype")};
    Rooted<Value> proto{Value(bronze_elem_get(cls.get().rawBits(), key.get().rawBits()))};
    if (!proto.get().isObject()) fatal(("self-hosted objects: " + name + " is no class").c_str());
    rtDefineToStringTag(proto, name.c_str());
}

bool isFunction(Value v) { return v.isObject() && v.asObject<HeapObjectHeader>()->flags == HeapKind::Function; }

TextUnits unitsOf(const StringHeader* s) {
    TextUnits t;
    if (s->isLatin1()) t.latin1 = reinterpret_cast<const uint8_t*>(s->latin1Data());
    else t.utf16 = s->utf16Data();
    t.length = s->getLength();
    return t;
}

}  // namespace

extern "C" {

// `$Provide(name, value)`: one of the objects a library is for.
uint64_t bronze_sh_provide(uint64_t nameBits, uint64_t valueBits) {
    const std::string name = textOf(nameBits);
    for (size_t i = 0; i < kCount; ++i) {
        if (name != kRows[i].name) continue;
        if (t_objects[i].isUndefined()) rtHeap().add_permanent_root(&t_objects[i]);
        t_objects[i] = Value(valueBits);
        rtHardenGraph(t_objects[i]);
        return Value::fromUndefined().rawBits();
    }
    fatal(("self-hosted objects: $Provide names " + name + ", which selfhost_objects.cpp does not list").c_str());
}

// `$Freeze(value)`: what `$Provide` does to what it is given, for an object no
// provided one leads to.
uint64_t bronze_sh_freeze(uint64_t bits) {
    rtHardenGraph(Value(bits));
    return Value::fromUndefined().rawBits();
}

// `$Class(name, cls)`: `cls`, its prototype tagged with `name`.
uint64_t bronze_sh_class(uint64_t nameBits, uint64_t clsBits) {
    Rooted<Value> cls{Value(clsBits)};
    tagClass(cls, textOf(nameBits));
    return cls.get().rawBits();
}

// `$Namespace(name, members)`: a namespace object as a specification has one,
// its members not enumerable and it tagged with its name. A class among them
// is tagged `name.member`.
uint64_t bronze_sh_namespace(uint64_t nameBits, uint64_t membersBits) {
    const std::string name = textOf(nameBits);
    Rooted<Value> members{Value(membersBits)};
    Rooted<Value> proto{rtObjectPrototype()};
    ObjectHeader* made = ObjectHeader::create(rtHeap(), rtArena(), rtNewProgramRootShape(proto.get()));
    made->header.flags = HeapKind::Plain;
    Rooted<Value> out{Value::fromObject(made)};
    const uint64_t arg[1] = {members.get().rawBits()};
    Rooted<Value> names{Value(rtObjectGetOwnPropertyNames(0, 0, 1, arg))};
    const uint32_t count = names.get().asObject<ArrayHeader>()->length;
    for (uint32_t i = 0; i < count; ++i) {
        Rooted<Value> key{names.get().asObject<ArrayHeader>()->getElem(i)};
        Rooted<Value> value{Value(bronze_elem_get(members.get().rawBits(), key.get().rawBits()))};
        const std::string member = rtUtf8Chars(key.get().asString<StringHeader>());
        if (isFunction(value.get()) && member[0] >= 'A' && member[0] <= 'Z') tagClass(value, name + "." + member);
        out.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, value, nullptr,
                                                    /*enumerable=*/false, /*defineOwn=*/true);
    }
    rtDefineToStringTag(out, name.c_str());
    return out.get().rawBits();
}

// `$Try(f, x)`: `f(x)`, or undefined when it throws. What a library has for
// `try`: a landing pad in its object would need the unwinder's personality
// routine under brass's name, which a program that links it need not have.
uint64_t bronze_sh_try(uint64_t fBits, uint64_t xBits) {
    try {
        return bronze_dynamic_call(fBits, Value::fromUndefined().rawBits(), 1, &xBits);
    } catch (const brass::runtime::BrassException&) {
        return Value::fromUndefined().rawBits();
    }
}

// ---- values

uint64_t bronze_sh_symbol(uint64_t nameBits) {
    const std::string name = textOf(nameBits);
    if (name == "iterator") return Value::fromSymbol(rtSymbolIterator()).rawBits();
    if (name == "toStringTag") return Value::fromSymbol(rtSymbolToStringTag()).rawBits();
    fatal(("self-hosted objects: $Symbol(\"" + name + "\")").c_str());
}

uint64_t bronze_sh_regexp(uint64_t sourceBits) {
    Rooted<Value> source{Value(sourceBits)};
    return rtMakeRegExp(source, "").rawBits();
}

// An integral Number as a BigInt.
uint64_t bronze_sh_bigint(uint64_t nBits) {
    BigNum value;
    const Value n(nBits);
    if (!n.isNumber() || !BigNum::fromDoubleExact(n.asNumber(), value)) {
        fatal("self-hosted objects: $BigInt of what is no integer");
    }
    return rtMakeBigInt(value).rawBits();
}

// A BigInt as the nearest Number.
uint64_t bronze_sh_number(uint64_t bits) { return Value::fromDouble(rtBigIntToNumber(Value(bits))).rawBits(); }

// 7.1.13 ToBigInt.
uint64_t bronze_sh_to_bigint(uint64_t bits) {
    BigNum value;
    if (!rtToBigInt(Value(bits), value)) return Value::fromUndefined().rawBits();
    return rtMakeBigInt(value).rawBits();
}

// 7.1.1 ToPrimitive with hint string.
uint64_t bronze_sh_to_primitive(uint64_t bits) {
    Rooted<Value> v{Value(bits)};
    return rtToPrimitive(v, ToPrimitiveHint::String).rawBits();
}

// The Number nearest to the quotient of two BigInts, the second above zero.
uint64_t bronze_sh_quotient(uint64_t aBits, uint64_t bBits) {
    const BigNum a = rtBigIntValue(Value(aBits));
    BigNumError err{};
    // 128 bits more than the quotient's own, and one that says whether there
    // is anything after them: all a rounding to 53 bits can depend on.
    constexpr int kExtra = 128;
    BigNum q, rest;
    BigNum::divmod(BigNum::shiftLeft(a, BigNum::fromInt64(kExtra), err), rtBigIntValue(Value(bBits)), q, rest);
    q = BigNum::shiftLeft(q, BigNum::fromInt64(1), err);
    if (!rest.isZero()) q = BigNum::add(q, BigNum::fromInt64(a.isNegative() ? -1 : 1));
    return Value::fromDouble(std::ldexp(q.toDouble(), -(kExtra + 1)) + 0.0).rawBits();
}

// ---- the clock and the time zones

uint64_t bronze_sh_now_ms() { return Value::fromDouble(rtWallClockMs()).rawBits(); }

uint64_t bronze_sh_default_zone() { return rtMakeString(datetime::defaultTimeZone()).rawBits(); }

// The name of the time zone `name` names, or undefined: in the database's
// spelling, and one that is a link to another ("Asia/Calcutta") kept.
uint64_t bronze_sh_zone_name(uint64_t nameBits) {
    std::string name;
    const std::string given = textOf(nameBits);
    if (given == "Z" || given == "z" ||
        (!datetime::systemZoneName(given, name) && !datetime::resolveTimeZone(given, name))) {
        return Value::fromUndefined().rawBits();
    }
    return rtMakeString(name).rawBits();
}

// Whether two names bronze_sh_zone_name answered are one zone's.
uint64_t bronze_sh_same_zone(uint64_t aBits, uint64_t bBits) {
    const auto zoneOf = [](const std::string& name) {
        const std::string target = datetime::systemZoneTarget(name);
        std::string canonical;
        return datetime::resolveTimeZone(target, canonical) ? canonical : target;
    };
    return Value::fromBool(zoneOf(textOf(aBits)) == zoneOf(textOf(bBits))).rawBits();
}

// What a zone's clocks add to the UTC time value `ms`.
uint64_t bronze_sh_zone_offset(uint64_t nameBits, uint64_t msBits) {
    return Value::fromDouble(datetime::timeZoneOffsetMs(Value(msBits).asNumber(), textOf(nameBits))).rawBits();
}

// Date.prototype.toLocaleString's text, a host's when it gives that, with no
// fields but the options'.
uint64_t bronze_sh_locale_date(uint64_t msBits, uint64_t localesBits, uint64_t optionsBits) {
    RootedBlock args(2);
    args.set(0, Value(localesBits));
    args.set(1, Value(optionsBits));
    uint64_t hosts = 0;
    if (rtRunLocaleHook(LocaleHook::DateToLocaleString, msBits, 2, args.data(), hosts)) return hosts;
    Value out = Value::fromUndefined();
    rtFormatDateLocale(Value(msBits).asNumber(), 2, args.data(), false, false, out);
    return out.rawBits();
}

// ---- locales and text

// The first locale of `locales`, or the default one.
uint64_t bronze_sh_locale(uint64_t localesBits) {
    const std::vector<std::string> tags = rtCanonicalLocaleList(Value(localesBits));
    return rtMakeString(tags.empty() ? "en-US" : tags[0]).rawBits();
}

// `locales` as an Array: what no locale changes supports them all.
uint64_t bronze_sh_locales(uint64_t localesBits) {
    return rtLocaleArray(rtCanonicalLocaleList(Value(localesBits))).rawBits();
}

// text_segments.h over a string: the boundary after `from` for the kind
// 0, 1, 2; one at or before `at`; whether a segment is a word.
uint64_t bronze_sh_next_break(uint64_t textBits, uint64_t fromBits, uint64_t kindBits) {
    const TextUnits text = unitsOf(Value(textBits).asString<StringHeader>());
    return Value::fromDouble(nextTextBreak(text, static_cast<uint32_t>(Value(fromBits).asNumber()),
                                           static_cast<SegmentKind>(static_cast<uint8_t>(Value(kindBits).asNumber()))))
        .rawBits();
}

uint64_t bronze_sh_line_start(uint64_t textBits, uint64_t atBits) {
    const TextUnits text = unitsOf(Value(textBits).asString<StringHeader>());
    return Value::fromDouble(lineStartBefore(text, static_cast<uint32_t>(Value(atBits).asNumber()))).rawBits();
}

uint64_t bronze_sh_word_like(uint64_t textBits) {
    return Value::fromBool(isWordLike(unitsOf(Value(textBits).asString<StringHeader>()))).rawBits();
}

}  // extern "C"
