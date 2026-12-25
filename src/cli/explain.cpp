#include "cli/explain.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <utility>

#include "support/suggest.h"

namespace bronze::cli {

namespace debug = embed::debug;

namespace {

constexpr size_t kMaxNotes = 32;
// A program that throws all the time as part of its work is not slowed down by
// this for all of it.
constexpr uint32_t kMaxSeen = 5000;
constexpr size_t kMaxValues = 12;
constexpr size_t kValueLimit = 160;
constexpr int kMaxInherited = 16;

std::string slashed(std::string path) {
    std::replace(path.begin(), path.end(), '\\', '/');
    return path;
}

std::string trimmed(const std::string& text) {
    const size_t from = text.find_first_not_of(" \t");
    if (from == std::string::npos) return {};
    std::string out = text.substr(from, text.find_last_not_of(" \t") + 1 - from);
    if (out.size() > 100) {
        size_t cut = 100;
        while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80) --cut;
        out.resize(cut);
        out += "...";
    }
    return out;
}

std::string placeText(const debug::Location& at) { return at.file + ":" + std::to_string(at.line); }

// Nothing useful: what a program most often did not mean to have.
bool isMissing(embed::Value v) {
    return v.isUndefined() || v.isNull() || (v.isNumber() && std::isnan(v.asNumber()));
}

}  // namespace

bool Explainer::isHidden(const std::string& file) const {
    const std::string path = slashed(file);
    return std::any_of(hidden_.begin(), hidden_.end(),
                       [&](const std::string& folder) { return path.find(folder) != std::string::npos; });
}

std::string Explainer::lineOf(const debug::Frame& frame, const debug::Location& at) {
    return lines_.line(at.file, at.line, [&] { return debug::scriptText(frame.script); });
}

// Where the value at `path` was put there, as far as the text tells.
std::string Explainer::origin(debug::Paused& at, size_t frame, const std::string& path) {
    const debug::Frame& f = at.frames()[frame];
    if (const std::optional<debug::Location> written = at.writtenAt(frame, path)) {
        const std::string text = trimmed(lineOf(f, *written));
        return "written at " + placeText(*written) + (text.empty() ? "" : ": " + text);
    }
    if (path.find_first_of(".[") != std::string::npos || frame + 1 >= at.frames().size()) return {};
    // A parameter's comes from the call.
    for (const debug::Scope& s : at.scopes(frame)) {
        const bool here = std::find(s.names.begin(), s.names.end(), path) != s.names.end();
        if (here && s.kind == DebugScope::Kind::Function) {
            const debug::Frame& caller = at.frames()[frame + 1];
            const std::string text = trimmed(lineOf(caller, caller.location));
            return "not written here; the call is at " + placeText(caller.location) + (text.empty() ? "" : ": " + text);
        }
        if (here || s.kind == DebugScope::Kind::Function) break;
    }
    return {};
}

// For "ReferenceError: totl is not defined", the name in scope nearest to it.
static std::string nearestInScope(debug::Paused& at, size_t frame) {
    const std::string text = debug::describe(at.value());
    const std::string head = "ReferenceError: ";
    const size_t from = text.find(head);
    const size_t end = text.find(" is not defined");
    if (from == std::string::npos || end == std::string::npos || end <= from + head.size()) return {};
    Suggestion name(text.substr(from + head.size(), end - from - head.size()));
    for (const debug::Scope& s : at.scopes(frame)) {
        for (const std::string& n : s.names) name.offer(n);
    }
    return name.found();
}

// For `a.b` that is not there, the nearest member of `a` or of what it
// inherits from.
static std::string nearestMember(debug::Paused& at, size_t frame, const std::string& path) {
    const size_t dot = path.rfind('.');
    if (dot == std::string::npos) return {};
    const std::string member = path.substr(dot + 1);
    if (member.find('[') != std::string::npos) return {};
    const embed::CallResult r = at.evaluate("Object(" + path.substr(0, dot) + ")", frame);
    if (r.thrown || !embed::isObject(r.value)) return {};
    Suggestion name(member);
    embed::Persistent object(r.value);
    for (int depth = 0; depth < kMaxInherited; ++depth) {
        embed::Persistent parent;
        for (const debug::Variable& v : at.properties(object.get())) {
            if (v.name == "[[Prototype]]") parent.set(v.value.get());
            // It is there, and undefined.
            else if (v.name == member) return {};
            else name.offer(v.name);
        }
        if (!embed::isObject(parent.get())) break;
        object.set(parent.get());
    }
    return name.found();
}

std::string Explainer::describeFrame(debug::Paused& at, size_t frame) {
    const debug::Frame& f = at.frames()[frame];
    std::string out = f.location.file + ":" + std::to_string(f.location.line) + ":" + std::to_string(f.location.column);
    if (!f.function.empty()) out += " in " + f.function;
    out += "\n" + excerpt(lineOf(f, f.location), f.location.line, f.location.column, "  ");

    if (const std::string meant = nearestInScope(at, frame); !meant.empty()) out += "    did you mean " + meant + "?\n";
    std::set<std::string> shown;
    for (std::string path : at.mentioned(frame)) {
        if (shown.size() >= kMaxValues) break;
        embed::CallResult r = at.evaluate(path, frame);
        // `a.b.c` where `a.b` is not there: what `a.b` is says more.
        while (r.thrown) {
            const size_t dot = path.rfind('.');
            if (dot == std::string::npos) break;
            path.resize(dot);
            r = at.evaluate(path, frame);
        }
        if (r.thrown) {
            if (shown.insert(path).second) out += "    " + path + " is not initialized yet\n";
            continue;
        }
        if (embed::isFunction(r.value) || !shown.insert(path).second) continue;
        const embed::Persistent value(r.value);
        out += "    " + path + " = " + debug::describe(value.get(), kValueLimit) + "\n";
        if (!isMissing(value.get())) continue;
        if (value.get().isUndefined()) {
            const std::string meant = nearestMember(at, frame, path);
            if (!meant.empty()) out += "      there is no such member: did you mean " + meant + "?\n";
        }
        const std::string from = origin(at, frame, path);
        if (!from.empty()) out += "      " + from + "\n";
    }
    return out;
}

debug::Resume Explainer::paused(debug::Paused& at) {
    if (at.reason() != debug::PauseReason::Exception) return debug::Resume::Continue;
    // Values belong to the heap of the thread that threw.
    if (at.thread() != 1) return debug::Resume::Continue;
    std::lock_guard<std::mutex> lock(mutex_);
    if (++seen_ > kMaxSeen) return debug::Resume::Continue;
    const std::vector<debug::Frame>& frames = at.frames();
    size_t frame = 0;
    while (frame < frames.size() && (frames[frame].location.line == 0 || isHidden(frames[frame].location.file))) ++frame;
    if (frame == frames.size()) return debug::Resume::Continue;
    Note note;
    note.value.set(at.value());
    note.text = describeFrame(at, frame);
    notes_.push_back(std::move(note));
    if (notes_.size() > kMaxNotes) notes_.pop_front();
    return debug::Resume::Continue;
}

std::string Explainer::of(embed::Value thrown) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = notes_.rbegin(); it != notes_.rend(); ++it) {
        if (it->value.get().rawBits() == thrown.rawBits()) return it->text;
    }
    return {};
}

}  // namespace bronze::cli
