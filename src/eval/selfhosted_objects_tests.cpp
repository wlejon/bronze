// The builtins a thread makes when a program first asks for them
// (runtime/selfhost_objects.h), seen by a host: from several realms, of which
// the one that asked first may end, on several threads, and by a set clock.

#include <doctest/doctest.h>

#include <string>
#include <thread>
#include <vector>

#include "embed/embed.h"
#include "embed/embed_repeatable.h"
#include "embed/embed_time.h"
#include "eval/eval.h"

namespace embed = bronze::embed;

namespace {

// What the program ends with, a string.
std::string run(const std::string& source) {
    const auto r = bronze::eval::evalScript(source);
    return (r.thrown ? "threw " : "") + embed::toUtf8(r.value);
}

constexpr const char* kNextMonth = "String(Temporal.PlainDate.from('2026-01-31').add({ months: 1 }))";

}  // namespace

TEST_CASE("Temporal outlives the realm that first asked for it") {
    bronze::eval::installDefaultDynamicHooks();
    bronze::Realm* first = embed::createRealm();
    {
        const embed::RealmScope in(first);
        CHECK(run(kNextMonth) == "2026-02-28");
        CHECK(run("String([...new Intl.Segmenter().segment('ab')].length)") == "2");
        // An addition is the realm's own, as to any builtin; what is there stays.
        CHECK(run("Temporal.PlainDate.prototype.mine = 1; String(Temporal.PlainDate.prototype.mine)") == "1");
        CHECK(run("Temporal.PlainDate.prototype.add = 1; typeof Temporal.PlainDate.prototype.add") == "function");
        CHECK(run("globalThis.Temporal = 5; String(Temporal)") == "5");
    }
    embed::destroyRealm(first);
    bronze::Realm* second = embed::createRealm();
    {
        const embed::RealmScope in(second);
        // What the first realm did is not seen here.
        CHECK(run(kNextMonth) == "2026-02-28");
        CHECK(run("String(Temporal.PlainDate.prototype.mine)") == "undefined");
        CHECK(run("String([...new Intl.Segmenter().segment('abc')].length)") == "3");
    }
    embed::destroyRealm(second);
}

TEST_CASE("Temporal.Now is the host's clock") {
    bronze::eval::installDefaultDynamicHooks();
    embed::setWallClock([]() -> double { return 1798123530500.0; });
    CHECK(run("Temporal.Now.instant().toString()") == "2026-12-24T14:45:30.5Z");
    CHECK(run("Temporal.Now.zonedDateTimeISO('Asia/Tokyo').toString()") == "2026-12-24T23:45:30.5+09:00[Asia/Tokyo]");
    CHECK(run("String(Temporal.Now.plainDateISO('UTC'))") == "2026-12-24");
    embed::setWallClock(nullptr);
}

TEST_CASE("each thread makes its own Temporal") {
    std::vector<std::string> got(4);
    std::vector<std::thread> threads;
    for (std::string& out : got) {
        threads.emplace_back([&out] {
            bronze::eval::installDefaultDynamicHooks();
            out = run(kNextMonth);
            bronze::eval::endThreadPrograms();
        });
    }
    for (std::thread& t : threads) t.join();
    for (const std::string& out : got) CHECK(out == "2026-02-28");
}

TEST_CASE("a host's own Intl: zones, Temporal objects and Date's text") {
    bronze::eval::installDefaultDynamicHooks();
    std::string zone;
    CHECK(embed::resolveTimeZone("america/new_york", zone));
    CHECK(zone == "America/New_York");
    CHECK_FALSE(embed::resolveTimeZone("Mars/Olympus", zone));
    CHECK(embed::timeZoneOffsetMs(1782907200000.0, "America/New_York") == -4 * 3600000.0);   // July 2026
    CHECK(embed::timeZoneOffsetMs(1767225600000.0, "America/New_York") == -5 * 3600000.0);   // January
    CHECK(embed::resolveTimeZone(embed::defaultTimeZone(), zone));

    const double winter = 1767225600000.0, summer2045 = 2382523200000.0;
    CHECK(embed::timeZoneAbbreviation(winter, "America/New_York") == "EST");
    CHECK(embed::timeZoneAbbreviation(summer2045, "America/New_York") == "EDT");
    CHECK(embed::timeZoneAbbreviation(winter, "America/Sao_Paulo") == "GMT-3");
    CHECK(embed::timeZoneAbbreviation(winter, "Asia/Kathmandu") == "GMT+5:45");
    CHECK(embed::timeZoneAbbreviation(winter, "+05:30") == "GMT+5:30");
    CHECK(embed::timeZoneAbbreviation(winter, "UTC") == "UTC");

    embed::TemporalParts parts;
    CHECK_FALSE(embed::temporalParts(embed::fromDouble(1), parts));
    const auto month = bronze::eval::evalScript("Temporal.PlainYearMonth.from('1970-02')");
    REQUIRE(embed::temporalParts(month.value, parts));
    CHECK(parts.ms == 31 * 86400000.0);
    CHECK((parts.year && parts.month && !parts.day && !parts.time && !parts.exact));

    // Temporal's text is the host's when it gives Date's.
    embed::setLocaleMethod(embed::LocaleMethod::DateToLocaleString,
                           [](bronze::Value self, std::span<const bronze::Value> args) {
                               const double ms = embed::toDouble(self);
                               const std::string in = embed::toUtf8(embed::getProperty(args[1], "timeZone"));
                               return embed::fromUtf8(std::to_string(static_cast<long long>(ms)) + " " + in);
                           });
    CHECK(run("Temporal.PlainDate.from('1970-01-02').toLocaleString('en')") == "86400000 UTC");
    embed::setLocaleMethod(embed::LocaleMethod::DateToLocaleString, {});
}
