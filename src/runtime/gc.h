#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <utility>

#include "runtime/heap.h"
#include "runtime/root_slots.h"
#include "runtime/value.h"

namespace bronze {

// A frame is opened and closed once per host call and its slots are pushed and
// popped one at a time, so every member here is inline and the only calls that
// survive are the cold ones: the growth past kRootSlotsInline and the
// out-of-order pop. The chunk-4 sampler put `ShadowStackFrame::push` at 2.09 %
// of the `many_meshes` frame and `::pop` at 0.93 % — a call and a return
// around one store, at the rate a render loop roots things.
//
// Inlining is safe because the whole shadow stack is one image's business:
// runtime/gc.h is included only by src/runtime, src/embed and src/rt, and all
// three are compiled into the same static archive or the same shared runtime.
// A host reaches roots through embed's annotated surface, never through this.
class ShadowStackFrame {
public:
    ShadowStackFrame() noexcept {
        prev_ = top_frame_;
        top_frame_ = this;
    }

    ~ShadowStackFrame() noexcept { top_frame_ = prev_; }

    ShadowStackFrame(const ShadowStackFrame&) = delete;
    ShadowStackFrame& operator=(const ShadowStackFrame&) = delete;

    ShadowStackFrame* prev() const noexcept { return prev_; }
    Value** roots() const noexcept { return roots_.data(); }
    size_t count() const noexcept { return roots_.size(); }

    void push(Value* slot) { roots_.push(slot); }
    void pop(Value* slot) noexcept { roots_.pop(slot); }
    void pushBlock(Value* base, uint32_t n) { roots_.pushBlock(base, n); }
    void popBlock(Value* base, uint32_t n) noexcept { roots_.popBlock(base, n); }

    // One contiguous block of Values rooted for the frame's whole life, beside
    // the pushed slots. A host call is the shape: the trampoline
    // (embed/embed_function.cpp) roots its receiver and arguments, and
    // pushing them a slot at a time — a capacity test per push, an identity
    // compare per pop — was most of what the trampoline did. The block must
    // outlive the frame and is set at most once; the collector visits every
    // word of it.
    void rootSpan(Value* base, uint32_t count) noexcept {
        span_ = base;
        spanCount_ = count;
    }
    Value* span() const noexcept { return span_; }
    uint32_t spanCount() const noexcept { return spanCount_; }

    static ShadowStackFrame* current() noexcept { return top_frame_; }
    // The innermost frame, by reference: per STACK (runtime/stack_locals.h),
    // so a fiber's chain is its own and a switched-out one is walked from
    // what it saved (shadowStackLocalIndex).
    static ShadowStackFrame*& currentRef() noexcept { return top_frame_; }

private:
    ShadowStackFrame* prev_{nullptr};
    Value* span_{nullptr};
    uint32_t spanCount_{0};
    RootSlotList roots_;
    // constinit on the declaration, so no translation unit has to assume a
    // dynamic initializer: without it every frame open and every Rooted<>
    // tested (and could call) a TLS init wrapper before touching the slot.
    static constinit thread_local ShadowStackFrame* top_frame_;
};

// The brass stack-local index of ShadowStackFrame::current(): a collection
// walks each switched-out stack's chain from the frame it saved.
int shadowStackLocalIndex() noexcept;

// The shadow stack roots C++ frames only. Compiled code holds its Values as
// tagged MIR values, which brass's stack maps describe at every tier; a
// collection finds them by walking the thread's stack (heap.cpp,
// bronzeHeapConfig).

// The frame every root needs, or a named death.
//
// A Rooted<> registers its slot with ShadowStackFrame::current(). With no frame
// open there is nowhere to register, and a root that roots nothing is the worst
// shape a GC bug takes: it works until a collection happens to land inside the
// window, so it passes for months and then fails on one platform in one test
// order. Hard error rather than silent skip, per the project's rule.
//
// The contract it enforces is not "a frame per call" — it is that ONE frame is
// open for the whole program, and every entry already opens it: src/rt/rt.cpp's
// main, embed::runMain and embed::runEntry for a linked or loaded module, and
// each embed:: API function for a host that calls in piecemeal. That is why the
// runtime's builtins open none of their own and simply root into whichever
// frame is innermost.
//
// Generated code is not an exception. Its own Values are stack-map roots and
// need no help, but a runtime helper it calls roots into THIS chain, so the
// entry frame has to be there — which it is, because compiled code is only
// ever reached through one of the entries above.
//
// The death is out of line and the check is not: `requireFrameForRoot` runs on
// every Rooted<> and every argument slot of every builtin call, and the
// sampler charged it 0.93 % of the `many_meshes` frame for what is a TLS read
// and a null test.
[[noreturn]] void fatalNoRootFrame();
[[noreturn]] void fatalGcInsideNoGcScope();

// RAII guard asserting that no GC allocation or collection may occur while
// active. Used around raw-pointer critical sections and every C++ helper
// declared `SymbolRole::NoCollect` so the compiler's non-collecting contract
// is checked at runtime.
class NoGcScope {
public:
    NoGcScope() noexcept { ++depth_; }
    ~NoGcScope() noexcept { --depth_; }

    NoGcScope(const NoGcScope&) = delete;
    NoGcScope& operator=(const NoGcScope&) = delete;

    static bool active() noexcept { return depth_ != 0; }

private:
    static constinit thread_local uint32_t depth_;
};

template <typename T>
struct RootedTraits {
    static Value toValue(T val) noexcept {
        if constexpr (std::is_same_v<T, Value>) {
            return val;
        } else if constexpr (std::is_pointer_v<T>) {
            return Value::fromObject(reinterpret_cast<const void*>(val));
        } else {
            return Value::fromRawBits(static_cast<uint64_t>(val));
        }
    }

    static T fromValue(Value val) noexcept {
        if constexpr (std::is_same_v<T, Value>) {
            return val;
        } else if constexpr (std::is_pointer_v<T>) {
            return val.asObject<std::remove_pointer_t<T>>();
        } else {
            return static_cast<T>(val.rawBits());
        }
    }
};

inline ShadowStackFrame* requireFrameForRoot() {
    ShadowStackFrame* frame = ShadowStackFrame::current();
    if (!frame) fatalNoRootFrame();
    return frame;
}

template <typename T = Value>
class Rooted {
public:
    Rooted() : slot_() {
        register_slot();
    }

    explicit Rooted(T value) : slot_(to_value(value)) {
        register_slot();
    }

    Rooted(Heap& heap, T value) : slot_(to_value(value)) {
        (void)heap;
        register_slot();
    }

    explicit Rooted(Heap& heap) : slot_() {
        (void)heap;
        register_slot();
    }

    ~Rooted() {
        unregister_slot();
    }

    Rooted(const Rooted&) = delete;
    Rooted& operator=(const Rooted&) = delete;

    Rooted(Rooted&& other) noexcept : slot_(other.slot_) {
        register_slot();
    }

    Rooted& operator=(T value) {
        slot_ = to_value(value);
        return *this;
    }

    T get() const noexcept {
        return from_value(slot_);
    }

    void set(T value) noexcept {
        slot_ = to_value(value);
    }

    Value& slot() noexcept { return slot_; }
    const Value& slot() const noexcept { return slot_; }
    Value* slot_ptr() noexcept { return &slot_; }

    T operator*() const noexcept { return get(); }

    auto operator->() const noexcept {
        if constexpr (std::is_pointer_v<T>) {
            return get();
        } else {
            return &slot_;
        }
    }

private:
    static Value to_value(T val) noexcept { return RootedTraits<T>::toValue(val); }

    static T from_value(Value val) noexcept { return RootedTraits<T>::fromValue(val); }

    void register_slot() {
        frame_ = requireFrameForRoot();
        frame_->push(&slot_);
    }

    void unregister_slot() {
        if (frame_) {
            frame_->pop(&slot_);
            frame_ = nullptr;
        }
    }

    Value slot_;
    ShadowStackFrame* frame_{nullptr};
};

}  // namespace bronze
