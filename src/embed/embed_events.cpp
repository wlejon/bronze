// The runtime's Event for a host's own dispatch (embed_events.h).

#include "embed/embed_events.h"

#include "runtime/builtin_web_internal.h"
#include "runtime/event_hooks.h"
#include "runtime/gc.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_state.h"
#include "runtime/string.h"

namespace bronze::embed {

namespace web = runtime::web_detail;

static_assert(EventFlag::Passive == web::kEventPassive && EventFlag::Trusted == web::kEventTrusted &&
              EventFlag::Dispatching == web::kEventDispatching &&
              EventFlag::Uninitialized == web::kEventUninitialized &&
              EventFlag::Bubbles == web::kEventBubbles && EventFlag::Cancelable == web::kEventCancelable &&
              EventFlag::Composed == web::kEventComposed && EventFlag::Canceled == web::kEventCanceled &&
              EventFlag::Stopped == web::kEventStopped && EventFlag::StoppedNow == web::kEventStoppedNow);

bool isEvent(Value v) noexcept { return web::isEventObj(v); }

Value makeEvent(Value proto, std::string_view type, uint32_t flags) {
    ShadowStackFrame frame;
    Rooted<Value> protoRoot{proto};
    // The web builtins are built on first use.
    (void)globalValue("Event");
    Rooted<Value> typeStr{fromUtf8(type)};
    return web::createEventInstance(protoRoot, typeStr, flags);
}

uint32_t eventFlags(Value ev) noexcept { return web::eventStateBits(ev); }

void setEventFlags(Value ev, uint32_t flags, bool on) noexcept { web::setEventStateBits(ev, flags, on); }

std::string eventType(Value ev) { return toUtf8(web::eventTypeValue(ev)); }

void setEventStep(Value ev, Value target, Value currentTarget, int phase) noexcept {
    web::setEventStepSlots(ev, target, currentTarget, static_cast<double>(phase));
}

void setEventHostHooks(const EventHostHooks& hooks) {
    runtime::EventHooks& h = runtime::rtEventHooks();
    h.now = hooks.now;
    h.report = hooks.report;
    h.swapCurrent = hooks.swapCurrent;
    h.composedPath = hooks.composedPath;
}

}  // namespace bronze::embed
