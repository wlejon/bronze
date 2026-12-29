#pragma once

// What a translation into steps (js_steps.cpp) is written with: one step after
// another, places several ways lead to, and the ways out of a statement through
// everything that stands around it.

#include "check/js_steps.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace bronze::check::js_steps {

struct Unsupported {
    std::string what;
};

// How many steps one function may come to: a `finally` in a `finally` in a
// `finally` is written out many times over.
constexpr size_t kMostSteps = 200000;

class Building {
protected:
    explicit Building(Steps& out) : out_(out) {}
    ~Building() = default;

    bool strict_ = false;  // the code being translated

    // The statements of a block, in a scope of its own.
    virtual void block(const std::vector<ast::StmtPtr>& list) = 0;
    virtual void closeAsync(Reg iterator, bool quietly) = 0;

    Reg reg() { return out_.registers++; }
    bool open() const { return open_; }

    // The next step, after the one before it.
    At add(Step s) {
        if (out_.steps.size() >= kMostSteps) throw Unsupported{"a function of too many steps"};
        const At at = static_cast<At>(out_.steps.size());
        s.handler = handler_;
        s.thrown = thrown_;
        s.span = span_;
        s.strict = strict_;
        if (open_) {
            for (const auto& [from, second] : loose_) (second ? out_.steps[from].other : out_.steps[from].next) = at;
        }
        loose_.clear();
        if (at == 0) out_.entry = at;
        open_ = s.what != Do::Return && s.what != Do::Throw && s.what != Do::Jump;
        if (open_ && s.what != Do::Test) loose_.push_back({at, false});
        out_.steps.push_back(std::move(s));
        return at;
    }
    Reg give(Do what, std::vector<Reg> in, std::string text = {}) {
        Step s;
        s.what = what;
        s.in = std::move(in);
        s.text = std::move(text);
        const bool gives = what == Do::Move || what == Do::NewRecord || what == Do::CopyRecord || what == Do::Closure ||
                           what == Do::IsUndefined || what == Do::IsNullish || what == Do::Read || what == Do::Perform || what == Do::Template;
        if (gives) s.out = reg();
        const Reg out = s.out;
        add(std::move(s));
        return out;
    }
    Reg perform(std::string what, std::vector<Reg> in) { return give(Do::Perform, std::move(in), std::move(what)); }
    void moveTo(Reg to, Reg from) {
        Step s;
        s.what = Do::Move;
        s.in = {from};
        s.out = to;
        add(std::move(s));
    }
    Reg literal(Literal kind, std::string text = {}, double number = 0) {
        Step s;
        s.what = Do::Const;
        s.kind = kind;
        s.text = std::move(text);
        s.number = number;
        s.out = reg();
        const Reg out = s.out;
        add(std::move(s));
        return out;
    }
    Reg string(const std::string& text) { return literal(Literal::String, text); }

    // A place several ways lead to: a step of its own, which goes on to the next.
    struct Place {
        At at = kNone;
        std::vector<At> from;
    };
    void go(Place& to) {
        if (!open_) return;
        Step s;
        s.what = Do::Jump;
        const At at = add(std::move(s));
        if (to.at != kNone) out_.steps[at].next = to.at;
        else to.from.push_back(at);
    }
    // Goes on here, from every way that leads here.
    void here(Place& place, bool loops = false) {
        go(place);
        open_ = true;
        loose_.clear();
        Step s;
        s.what = Do::Move;
        s.in = {out_.self};
        s.out = reg();
        s.loops = loops;
        place.at = add(std::move(s));
        for (const At from : place.from) out_.steps[from].next = place.at;
        place.from.clear();
    }
    // The way on when `condition` holds; `other` is the way when it does not.
    At test(Reg condition) {
        const At at = give2(Do::Test, {condition});
        open_ = true;
        loose_ = {{at, false}};
        return at;
    }
    At give2(Do what, std::vector<Reg> in) {
        Step s;
        s.what = what;
        s.in = std::move(in);
        return add(std::move(s));
    }
    void otherwise(At at) {
        open_ = true;
        loose_ = {{at, true}};
    }

    // -- ways out ---------------------------------------------------------------
    // What stands around the code: a statement a jump may leave by, a `finally`
    // that every way out goes through, or an iterator that all but a step of its
    // own closes.
    struct Around {
        enum { Target, Finally, Close } kind = Target;
        std::vector<std::string> labels;
        bool isLoop = false;
        bool closes = false;  // a loop with an iterator, which stands right inside it: going on leaves that open
        bool breaks = false;  // a `break` without a label leaves it
        Place* after = nullptr;
        Place* again = nullptr;
        const std::vector<ast::StmtPtr>* body = nullptr;  // of the `finally`
        Reg iterator = kNone;
        bool isAsync = false;  // the iterator, which is waited for
        Reg unless = kNone;    // a Boolean: there is no iterator if it holds
        // What stood around the statement itself.
        Reg scope = kNone;
        At handler = kNone;
        Reg thrown = kNone;
    };
    struct Context {
        Reg scope;
        At handler;
        Reg thrown;
        size_t around;
    };
    Context context() const { return {scope_, handler_, thrown_, around_}; }
    void restore(const Context& c) {
        scope_ = c.scope;
        handler_ = c.handler;
        thrown_ = c.thrown;
        around_ = c.around;
    }
    // 7.4.11 IteratorClose, unless `unless` holds, a Boolean, if there is such.
    // Quietly: a throw is on its way, and what closing it throws is nothing.
    void closeIterator(Reg iterator, Reg unless, bool quietly) {
        Place on;
        if (unless != kNone) {
            const At is = test(unless);
            go(on);
            otherwise(is);
        }
        perform(quietly ? "iterator close quietly" : "iterator close", {iterator});
        here(on);
    }
    // Everything between here and `down` runs, innermost first, each as if it
    // stood where its statement did.
    void leave(size_t down) {
        while (around_ > down && open_) {
            const Around a = stack_[--around_];
            if (a.kind == Around::Target) continue;
            scope_ = a.scope;
            handler_ = a.handler;
            thrown_ = a.thrown;
            if (a.kind == Around::Close) {
                if (a.isAsync) closeAsync(a.iterator, false);
                else closeIterator(a.iterator, a.unless, false);
                continue;
            }
            // What is written after it at this height stays as it is.
            std::vector<Around> above(stack_.begin() + static_cast<std::ptrdiff_t>(around_), stack_.end());
            stack_.resize(around_);
            block(*a.body);
            stack_.insert(stack_.end(), above.begin(), above.end());
        }
    }
    void jump(const std::string& label, bool again) {
        for (size_t i = around_; i-- > 0;) {
            const Around a = stack_[i];
            if (a.kind != Around::Target) continue;
            const bool named = std::find(a.labels.begin(), a.labels.end(), label) != a.labels.end();
            if (again ? !a.isLoop || (!label.empty() && !named) : (label.empty() ? !a.breaks : !named)) continue;
            Place* const to = again ? a.again : a.after;
            const Context was = context();
            leave(again && a.closes ? i + 2 : i + 1);
            go(*to);
            restore(was);
            return;
        }
        throw Unsupported{"a jump to no statement around it"};
    }
    void push(Around a) {
        a.scope = scope_;
        a.handler = handler_;
        a.thrown = thrown_;
        stack_.resize(around_);
        stack_.push_back(std::move(a));
        ++around_;
    }
    void pop() {
        --around_;
        stack_.resize(around_);
    }

    Steps& out_;
    Reg scope_ = kNone;
    At handler_ = kNone;
    Reg thrown_ = kNone;
    bool open_ = true;
    std::vector<std::pair<At, bool>> loose_;  // the ways that go on at the next step; true: its `other`
    std::vector<Around> stack_;
    size_t around_ = 0;
    Span span_{};
};

}  // namespace bronze::check::js_steps
