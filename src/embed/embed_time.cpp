#include "embed/embed_time.h"

#include "runtime/date.h"
#include "runtime/rt_roots.h"
#include "runtime/selfhost_objects.h"

namespace bronze::embed {

std::string defaultTimeZone() { return runtime::datetime::defaultTimeZone(); }

bool resolveTimeZone(std::string_view input, std::string& name) {
    return runtime::datetime::resolveTimeZone(input, name);
}

double timeZoneOffsetMs(double ms, std::string_view zone) { return runtime::datetime::timeZoneOffsetMs(ms, zone); }

std::string timeZoneAbbreviation(double ms, std::string_view zone) {
    return runtime::datetime::timeZoneAbbreviation(ms, zone);
}

std::string timeZoneLongName(double ms, std::string_view zone) {
    return runtime::datetime::timeZoneLongName(ms, zone);
}

bool temporalParts(Value v, TemporalParts& out) {
    ShadowStackFrame frame;
    runtime::TemporalParts parts;
    if (!runtime::rtTemporalParts(v, parts)) return false;
    out = {parts.ms, parts.year, parts.month, parts.day, parts.time, parts.exact};
    return true;
}

Value intlSegmenter() {
    ShadowStackFrame frame;
    return runtime::rtSelfHostedObject(runtime::SelfHostedObject::IntlSegmenter);
}

}  // namespace bronze::embed
