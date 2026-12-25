// What can be seen and done from a stopped frame (embed_debug.h).

#include <algorithm>
#include <span>
#include <utility>

#include "embed/embed_debug_state.h"
#include "runtime/exception.h"
#include "runtime/promise.h"
#include "runtime/rt_convert.h"

namespace bronze::embed::debug {

namespace {

constexpr uint32_t kMaxFrames = 256;
constexpr size_t kMaxSnippets = 512;
constexpr uint32_t kMaxWithNames = 200;

// A frame's name for a scope's closure `depth` scopes out.
Value outward(Value closure, size_t depth) {
    for (size_t i = 0; i < depth && isFunction(closure); ++i) {
        const Value args[] = {fromDouble(kDebugScopeParent)};
        const CallResult r = call(closure, undefined(), args);
        closure = r.thrown ? undefined() : r.value;
    }
    return closure;
}

CallResult failure(const std::string& message) {
    return catchThrow([&]() -> Value { return runtime::rtThrowSyntaxError(message); });
}

// What a name means in scope `from` of a script.
bool resolve(const DebugScript& data, uint32_t from, const std::string& name, Binding& out) {
    uint32_t depth = 0;
    for (uint32_t s = from; s < data.scopes.size(); s = data.scopes[s].parent, ++depth) {
        const std::vector<DebugName>& names = data.scopes[s].names;
        const auto it = std::find_if(names.begin(), names.end(), [&](const DebugName& n) { return n.name == name; });
        if (it == names.end()) continue;
        out.name = name;
        out.depth = depth;
        out.index = static_cast<uint32_t>(it - names.begin());
        out.constant = it->constant;
        return true;
    }
    return false;
}

// How far out of `from` each `with` around it is, the innermost first.
std::vector<uint32_t> withsAround(const DebugScript& data, uint32_t from) {
    std::vector<uint32_t> out;
    uint32_t depth = 0;
    for (uint32_t s = from; s < data.scopes.size(); s = data.scopes[s].parent, ++depth) {
        if (data.scopes[s].kind == DebugScope::Kind::With) out.push_back(depth);
    }
    return out;
}

// The object of the `with` whose scope `closure` is.
Value withObject(Value closure) {
    if (!isFunction(closure)) return undefined();
    const Value args[] = {fromDouble(kDebugScopeObject)};
    const CallResult r = call(closure, undefined(), args);
    return r.thrown ? undefined() : r.value;
}

// `await v` where nothing can be waited for: the promise's value or its throw.
Value settledValue(Value, std::span<const Value> args) {
    const Value v = args.empty() ? undefined() : args[0];
    if (!runtime::rtIsPromiseObject(v)) return v;
    const uint32_t state = runtime::rtPromiseStateOf(v);
    if (state == runtime::PromiseState::Fulfilled) return runtime::rtPromiseResultOf(v);
    if (state == runtime::PromiseState::Rejected) throwValue(runtime::rtPromiseResultOf(v));
    throwError("the promise is still pending, and it cannot settle while the program is stopped");
}

void compile(CompiledSnippet& out, const DebugScript* data, uint32_t scope, const std::string& text) {
    const SnippetCompiler* compiler = snippetCompiler();
    if (!compiler) {
        out.error = "no evaluator is linked in";
        return;
    }
    // Inside a `with` any name may be its object's.
    const std::vector<uint32_t> withs = data ? withsAround(*data, scope) : std::vector<uint32_t>{};
    const auto known = [&](const std::string& name) {
        Binding b;
        return data && (resolve(*data, scope, name, b) || (!withs.empty() && name.find('.') == std::string::npos));
    };
    Snippet snippet;
    if (!compiler->rewrite(text, known, snippet, out.error)) {
        if (out.error.empty()) out.error = "not an expression";
        return;
    }
    Undebugged plain;
    const CallResult made = compiler->run(snippet.source, "<debugger expression>");
    if (made.thrown || !isFunction(made.value)) {
        out.error = made.thrown ? describe(made.value) : "not an expression";
        return;
    }
    out.function.set(made.value);
    out.awaits = snippet.awaits;
    if (out.awaits) out.settled.set(makeFunction(NativeFn(&settledValue), 1));
    Value bindings = makeArray();
    uint32_t n = 0;
    for (const std::string& name : snippet.names) {
        Binding b;
        if (!data) continue;
        const bool bound = resolve(*data, scope, name, b);
        Value around = makeArray();
        uint32_t objects = 0;
        for (const uint32_t depth : withs) {
            if (!bound || depth < b.depth) around = setElement(around, objects++, fromDouble(depth));
        }
        if (!bound && objects == 0) continue;
        bindings = setElement(bindings, n++, fromUtf8(name));
        bindings = setElement(bindings, n++, fromDouble(bound ? static_cast<double>(b.depth) : -1.0));
        bindings = setElement(bindings, n++, fromDouble(b.index));
        bindings = setElement(bindings, n++, fromBool(b.constant));
        bindings = setElement(bindings, n++, around);
    }
    out.bindings.set(bindings);
}

}  // namespace

CallResult evaluateAt(RealmHelper& helper, uint32_t site, Value scope, const std::string& text) {
    const LoadedScript* script = isFunction(scope) ? scriptOf(site) : nullptr;
    const DebugScript* data = script ? &script->data : nullptr;
    const uint32_t scopeIndex = script ? script->site(site).scope : 0;
    const std::string key =
        std::to_string(script ? script->base : 0) + ":" + std::to_string(scopeIndex) + ":" + text;
    if (helper.snippets.size() > kMaxSnippets) helper.snippets.clear();
    auto& entry = helper.snippets[key];
    if (!entry) {
        entry = std::make_unique<CompiledSnippet>();
        compile(*entry, data, scopeIndex, text);
    }
    if (!entry->error.empty()) return failure(entry->error);
    const Value function = entry->function.get();
    const Value bindings = entry->bindings.get();
    Value self = undefined();
    if (data) {
        const Value args[] = {fromDouble(kDebugScopeThis)};
        const CallResult r = call(scope, undefined(), args);
        if (!r.thrown) self = r.value;
    }
    // Whatever the text runs is off the stack again however it ends.
    const Value top = helper.invoke("top", {});
    const Value names = helper.invoke("scope", {scope, bindings});
    const Value args[] = {names, entry->settled.get()};
    const CallResult result = call(function, self, std::span<const Value>(args, entry->awaits ? size_t{2} : size_t{1}));
    helper.invoke("setTop", {top});
    return result;
}

std::string describe(Value v, size_t limit) {
    std::string text;
    if (v.isString()) {
        text = "'";
        for (char c : toUtf8(v)) {
            switch (c) {
                case '\n': text += "\\n"; break;
                case '\r': text += "\\r"; break;
                case '\t': text += "\\t"; break;
                case '\'': text += "\\'"; break;
                case '\\': text += "\\\\"; break;
                default: text += c;
            }
            if (text.size() > limit) break;
        }
        text += "'";
    } else if (!(runtime::rtIsErrorInstance(v) && runtime::rtErrorText(v, text))) {
        std::string raw;
        const CallResult r = catchThrow([&]() -> Value {
            raw = runtime::rtInspect(v);
            return undefined();
        });
        if (r.thrown) raw = "(not shown)";
        bool space = false;
        for (char c : raw) {
            if (c == '\n' || (space && c == ' ')) {
                space = true;
                continue;
            }
            if (space) text += ' ';
            space = false;
            text += c;
        }
    }
    if (text.size() > limit) {
        size_t cut = limit;
        while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) --cut;
        text.resize(cut);
        text += "...";
    }
    return text;
}

// ---- PausedImpl ------------------------------------------------------------

PausedImpl::PausedImpl(ThreadState& t, std::shared_ptr<RealmHelper> h) : thread(t), helper(std::move(h)) {
    const Value stack = helper->invoke("stack", {fromDouble(kMaxFrames)});
    if (!isArray(stack)) return;
    const auto length = static_cast<uint32_t>(toDouble(getProperty(stack, "length")));
    for (uint32_t i = 0; i + 2 < length; i += 3) {
        Entry e;
        e.frame.set(getElement(stack, i));
        const Value site = getElement(stack, i + 1);
        e.site = site.isNumber() ? static_cast<uint32_t>(site.asNumber()) : 0;
        Frame f;
        f.waiting = toBool(getElement(stack, i + 2));
        if (LoadedScript* script = scriptOf(e.site)) {
            f.script = script->base;
            f.function = script->data.functions[script->site(e.site).function].name;
            f.compiled = script->compiled(e.site);
            f.location = script->written(e.site);
        }
        entries.push_back(std::move(e));
        frames.push_back(std::move(f));
    }
}

bool PausedImpl::willBeCaught(bool escaped) const {
    for (size_t i = 0; i < entries.size(); ++i) {
        if (i == 0) {
            if (!escaped) return true;
            continue;
        }
        const LoadedScript* script = scriptOf(entries[i].site);
        if (script && script->site(entries[i].site).caught) return true;
    }
    return false;
}

Value PausedImpl::scopeOf(size_t frame) const {
    return frame < entries.size() ? getProperty(entries[frame].frame.get(), "scope") : undefined();
}

const DebugScript* PausedImpl::dataOf(size_t frame, uint32_t& scopeIndex) const {
    if (frame >= entries.size()) return nullptr;
    const LoadedScript* script = scriptOf(entries[frame].site);
    if (!script) return nullptr;
    scopeIndex = script->site(entries[frame].site).scope;
    return &script->data;
}

// ---- Paused ----------------------------------------------------------------

PauseReason Paused::reason() const { return impl_.reason; }
uint64_t Paused::thread() const { return impl_.thread.id; }
const std::vector<uint32_t>& Paused::breakpoints() const { return impl_.breakpoints; }
Value Paused::value() const { return impl_.value.get(); }
bool Paused::uncaught() const { return impl_.uncaught; }
const std::string& Paused::write() const { return impl_.write; }
const std::vector<Frame>& Paused::frames() const { return impl_.frames; }

std::vector<Scope> Paused::scopes(size_t frame) {
    std::vector<Scope> out;
    uint32_t index = 0;
    const DebugScript* data = impl_.dataOf(frame, index);
    if (!data) return out;
    for (uint32_t s = index; s < data->scopes.size(); s = data->scopes[s].parent) {
        Scope scope;
        scope.kind = data->scopes[s].kind;
        for (const DebugName& n : data->scopes[s].names) scope.names.push_back(n.name);
        if (scope.kind == DebugScope::Kind::With) {
            for (const Variable& v : variables(frame, out.size())) scope.names.push_back(v.name);
        }
        out.push_back(std::move(scope));
    }
    return out;
}

std::vector<Variable> Paused::variables(size_t frame, size_t scope) {
    std::vector<Variable> out;
    uint32_t index = 0;
    const DebugScript* data = impl_.dataOf(frame, index);
    if (!data) return out;
    for (size_t i = 0; i < scope && index < data->scopes.size(); ++i) index = data->scopes[index].parent;
    if (index >= data->scopes.size()) return out;
    const Value closure = outward(impl_.scopeOf(frame), scope);
    if (!isFunction(closure)) return out;
    if (data->scopes[index].kind == DebugScope::Kind::With) {
        out = properties(withObject(closure), kMaxWithNames);
        std::erase_if(out, [](const Variable& v) { return v.name == "[[Prototype]]"; });
        return out;
    }
    const std::vector<DebugName>& names = data->scopes[index].names;
    for (size_t i = 0; i < names.size(); ++i) {
        Variable v;
        v.name = names[i].name;
        v.constant = names[i].constant;
        const Value args[] = {fromDouble(static_cast<double>(i))};
        const CallResult r = call(closure, undefined(), args);
        v.uninitialized = r.thrown;
        if (!r.thrown) v.value.set(r.value);
        out.push_back(std::move(v));
    }
    return out;
}

Value Paused::thisValue(size_t frame) {
    const Value closure = impl_.scopeOf(frame);
    if (!isFunction(closure)) return undefined();
    const Value args[] = {fromDouble(kDebugScopeThis)};
    const CallResult r = call(closure, undefined(), args);
    return r.thrown ? undefined() : r.value;
}

CallResult Paused::setVariable(size_t frame, size_t scope, const std::string& name, Value value) {
    uint32_t index = 0;
    const DebugScript* data = impl_.dataOf(frame, index);
    for (size_t i = 0; data && i < scope && index < data->scopes.size(); ++i) index = data->scopes[index].parent;
    if (data && index < data->scopes.size() && data->scopes[index].kind == DebugScope::Kind::With) {
        return setProperty(withObject(outward(impl_.scopeOf(frame), scope)), name, value);
    }
    Binding b;
    if (!data || !resolve(*data, index, name, b)) return failure("no variable '" + name + "' here");
    if (b.constant) return failure("'" + name + "' cannot be written");
    const Value closure = outward(impl_.scopeOf(frame), scope + b.depth);
    if (!isFunction(closure)) return failure("no variable '" + name + "' here");
    const Value args[] = {fromDouble(b.index), fromBool(true), value};
    return call(closure, undefined(), args);
}

CallResult Paused::evaluate(std::string_view text, size_t frame) {
    const uint32_t site = frame < impl_.entries.size() ? impl_.entries[frame].site : 0;
    return evaluateAt(*impl_.helper, site, impl_.scopeOf(frame), std::string(text));
}

std::vector<Variable> Paused::properties(Value object, uint32_t limit) {
    std::vector<Variable> out;
    if (!object.isObject()) return out;
    const Value list = impl_.helper->invoke("properties", {object, fromDouble(limit)});
    if (!isArray(list)) return out;
    const auto length = static_cast<uint32_t>(toDouble(getProperty(list, "length")));
    for (uint32_t i = 0; i + 2 < length; i += 3) {
        Variable v;
        v.name = toUtf8(getElement(list, i));
        v.value.set(getElement(list, i + 1));
        const auto kind = static_cast<uint32_t>(toDouble(getElement(list, i + 2)));
        v.accessor = (kind & 1) != 0;
        v.enumerable = (kind & 2) == 0;
        out.push_back(std::move(v));
    }
    return out;
}

CallResult Paused::setProperty(Value object, const std::string& name, Value value) {
    if (!object.isObject()) return failure("not an object");
    Undebugged plain;
    const SnippetCompiler* compiler = snippetCompiler();
    if (!compiler) return failure("no evaluator is linked in");
    auto& entry = impl_.helper->snippets["set property"];
    if (!entry) {
        entry = std::make_unique<CompiledSnippet>();
        const CallResult made = compiler->run("(function (o, k, v) { 'use strict'; return o[k] = v; })", "<debugger>");
        if (made.thrown) entry->error = describe(made.value);
        else entry->function.set(made.value);
    }
    if (!entry->error.empty()) return failure(entry->error);
    const Value function = entry->function.get();
    const Value args[] = {object, fromUtf8(name), value};
    return call(function, undefined(), args);
}

uint32_t Paused::watchProperty(Value object, const std::string& name) {
    if (!object.isObject()) return 0;
    static std::atomic<uint32_t> next{1};
    Watch w;
    w.id = next.fetch_add(1);
    w.name = name;
    w.helper = impl_.helper;
    const Value restore = impl_.helper->invoke("watch", {object, fromUtf8(name), fromDouble(w.id)});
    if (!isFunction(restore)) return 0;
    w.restore.set(restore);
    const uint32_t id = w.id;
    impl_.thread.watches.push_back(std::move(w));
    return id;
}

void Paused::unwatchProperty(uint32_t watch) {
    auto& watches = impl_.thread.watches;
    const auto it = std::find_if(watches.begin(), watches.end(), [&](const Watch& w) { return w.id == watch; });
    if (it == watches.end()) return;
    const Value restore = it->restore.get();
    watches.erase(it);
    call(restore, undefined(), {});
}

}  // namespace bronze::embed::debug
