#include "parse/mapped_arguments.h"

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ast/mutate.h"
#include "ast/queries.h"

namespace bronze {

namespace {

using namespace ast;

constexpr const char* kValue = "*value*";

bool isName(const Expr* e, std::string_view name) {
    const auto* id = exactAs<const Ident*>(e);
    return id && id->name == name;
}

// The operand an expression writes, or null.
Expr* writtenOperand(Expr& e) {
    if (auto* binary = nodeAs<Binary*>(&e)) return isAssignOp(binary->op) ? binary->lhs.get() : nullptr;
    if (auto* unary = nodeAs<Unary*>(&e)) {
        const bool writes = unary->op == UnaryOp::PreInc || unary->op == UnaryOp::PreDec ||
                            unary->op == UnaryOp::PostInc || unary->op == UnaryOp::PostDec;
        return writes ? unary->operand.get() : nullptr;
    }
    return nullptr;
}

bool isArgumentsElement(const Expr* e) {
    const auto* at = exactAs<const IndexAccess*>(e);
    return at && isName(at->object.get(), "arguments");
}

bool deletesArgumentsElement(const Expr& e) {
    const auto* unary = exactAs<const Unary*>(&e);
    return unary && unary->op == UnaryOp::Delete && isArgumentsElement(unary->operand.get());
}

// The names a loop's head writes each turn, unless it declares fresh ones.
template <typename Loop>
std::vector<std::string> headWrites(const Loop& loop) {
    if (loop.isConst || loop.isLet) return {};
    if (loop.pattern) return patternBoundNames(*loop.pattern);
    return {loop.name};
}

// What one function does with `arguments` and with its parameters.
class Use final : public Mutator {
public:
    explicit Use(const std::vector<Param>& parameters) {
        for (const Param& p : parameters) names_.insert(p.name);
    }

    bool beyondLength = false;
    bool writesElement = false;
    bool deletesElement = false;
    bool writesParameter = false;

    void expr(ExprPtr& e) override {
        if (!e) return;
        if (functions_ == 0 && deletesArgumentsElement(*e)) deletesElement = true;
        if (const auto* member = nodeAs<MemberAccess*>(e.get());
            member && member->property == "length" && isName(member->object.get(), "arguments")) {
            return;
        }
        if (functions_ == 0 && isName(e.get(), "arguments")) beyondLength = true;
        if (const Expr* target = writtenOperand(*e)) {
            if (const auto* id = exactAs<const Ident*>(target)) writes(id->name);
            else if (functions_ == 0 && isArgumentsElement(target)) writesElement = true;
        } else if (const auto* destructure = nodeAs<DestructuringAssign*>(e.get())) {
            for (const std::string& name : patternBoundNames(*destructure->pattern)) writes(name);
        }
        Mutator::expr(e);
    }
    void stmt(StmtPtr& s) override {
        if (!s) return;
        if (const auto* decl = nodeAs<VarDecl*>(s.get())) {
            if (decl->isVar && decl->pattern) {
                for (const std::string& name : patternBoundNames(*decl->pattern)) writes(name);
            } else if (decl->isVar && decl->init) {
                writes(decl->name);
            }
        } else if (const auto* in = nodeAs<ForInStmt*>(s.get())) {
            for (const std::string& name : headWrites(*in)) writes(name);
        } else if (const auto* of = nodeAs<ForOfStmt*>(s.get())) {
            for (const std::string& name : headWrites(*of)) writes(name);
        } else if (const auto* fn = nodeAs<FunctionDecl*>(s.get())) {
            writes(fn->name);
        }
        Mutator::stmt(s);
    }
    void function(FunctionExpr& fn) override {
        functions_ += fn.isArrow ? 0 : 1;
        Mutator::function(fn);
        functions_ -= fn.isArrow ? 0 : 1;
    }
    void function(FunctionDecl& fn) override {
        ++functions_;
        Mutator::function(fn);
        --functions_;
    }

private:
    void writes(const std::string& name) { writesParameter = writesParameter || names_.contains(name); }

    std::unordered_set<std::string> names_;
    size_t functions_ = 0;  // with an `arguments` of their own, around the node
};

template <typename T>
std::unique_ptr<T> node(Span span) {
    auto n = std::make_unique<T>();
    n->span = span;
    return n;
}

ExprPtr nameOf(std::string name, Span span) {
    auto id = node<Ident>(span);
    id->name = std::move(name);
    return id;
}

ExprPtr number(size_t value, Span span) {
    auto n = node<NumberLit>(span);
    n->value = static_cast<double>(value);
    return n;
}

ExprPtr binary(BinaryOp op, ExprPtr lhs, ExprPtr rhs) {
    auto b = node<Binary>(lhs->span);
    b->op = op;
    b->lhs = std::move(lhs);
    b->rhs = std::move(rhs);
    return b;
}

StmtPtr statement(ExprPtr e) {
    auto s = node<ExprStmt>(e->span);
    s->expr = std::move(e);
    return s;
}

StmtPtr constant(std::string name, ExprPtr value) {
    auto decl = node<VarDecl>(value->span);
    decl->isConst = true;
    decl->name = std::move(name);
    decl->init = std::move(value);
    return decl;
}

class Linker final : public Mutator {
public:
    void function(FunctionExpr& fn) override { body(fn.params, fn.body, !fn.isArrow && !fn.strict, fn.isArrow); }
    void function(FunctionDecl& fn) override { body(fn.params, fn.body, !fn.strict, /*isArrow=*/false); }

    void expr(ExprPtr& e) override {
        if (!e) return;
        Mutator::expr(e);
        if (frames_.empty()) return;
        if (const Expr* target = writtenOperand(*e)) {
            if (const auto* id = exactAs<const Ident*>(target)) {
                copyOut(e, id->name);
            } else if (isArgumentsElement(target)) {
                if (Frame* frame = argumentsFrame(); frame && frame->writesElement) e = call(frame->copyIn(), std::move(e));
            }
        } else if (const auto* destructure = nodeAs<DestructuringAssign*>(e.get())) {
            for (const std::string& name : patternBoundNames(*destructure->pattern)) copyOut(e, name);
        } else if (deletesArgumentsElement(*e)) {
            if (Frame* frame = argumentsFrame(); frame && frame->deletesElement) e = call(frame->unlink(), std::move(e));
        }
    }

    void list(std::vector<StmtPtr>& stmts) override {
        std::vector<StmtPtr> out;
        out.reserve(stmts.size());
        for (StmtPtr& s : stmts) {
            stmt(s);
            const auto* decl = nodeAs<VarDecl*>(s.get());
            std::vector<std::string> written;
            if (decl && decl->isVar && decl->pattern) written = patternBoundNames(*decl->pattern);
            else if (decl && decl->isVar && decl->init) written.push_back(decl->name);
            const Span span = s ? s->span : Span{};
            out.push_back(std::move(s));
            for (const std::string& name : written) copyOutAfter(out, name, span);
        }
        stmts = std::move(out);
    }

    void stmt(StmtPtr& s) override {
        if (!s) return;
        Mutator::stmt(s);
        if (auto* in = nodeAs<ForInStmt*>(s.get())) headCopies(*in);
        else if (auto* of = nodeAs<ForOfStmt*>(s.get())) headCopies(*of);
    }

private:
    struct Frame {
        size_t id = 0;
        bool isArrow = false;
        bool writesElement = false;
        bool deletesElement = false;
        std::unordered_map<std::string, size_t> linked;  // parameter -> position
        std::unordered_set<std::string> bound;
        std::unordered_set<size_t> copied;  // positions whose copyOut is called

        std::string name(const char* what) const { return "*" + std::string(what) + std::to_string(id) + "*"; }
        std::string copyOut(size_t i) const { return "*argument" + std::to_string(id) + "." + std::to_string(i) + "*"; }
        std::string copyIn() const { return name("parameters"); }
        std::string unlink() const { return name("unlink"); }
        // The variable the position is linked while less than: the count of
        // the arguments passed, or one of its own where a `delete` may end the
        // link of one and not of the rest.
        std::string limit(size_t i) const {
            return deletesElement ? "*limit" + std::to_string(id) + "." + std::to_string(i) + "*" : name("count");
        }
    };

    static ExprPtr call(std::string callee, ExprPtr argument) {
        auto c = node<Call>(argument->span);
        c->callee = nameOf(std::move(callee), c->span);
        c->args.push_back(std::move(argument));
        return c;
    }

    // The copy of the linked parameter `name` means here, if it is one.
    std::optional<std::string> copyOutOf(const std::string& name) {
        for (size_t i = frames_.size(); i-- > 0;) {
            if (const auto at = frames_[i].linked.find(name); at != frames_[i].linked.end()) {
                frames_[i].copied.insert(at->second);
                return frames_[i].copyOut(at->second);
            }
            if (frames_[i].bound.contains(name)) return std::nullopt;
        }
        return std::nullopt;
    }
    void copyOut(ExprPtr& e, const std::string& name) {
        if (auto copy = copyOutOf(name)) e = call(std::move(*copy), std::move(e));
    }
    void copyOutAfter(std::vector<StmtPtr>& stmts, const std::string& name, Span span) {
        if (auto copy = copyOutOf(name)) stmts.push_back(statement(call(std::move(*copy), number(0, span))));
    }

    Frame* argumentsFrame() {
        for (size_t i = frames_.size(); i-- > 0;) {
            if (!frames_[i].isArrow) return &frames_[i];
        }
        return nullptr;
    }

    template <typename Loop>
    void headCopies(Loop& loop) {
        std::vector<StmtPtr> copies;
        for (const std::string& name : headWrites(loop)) copyOutAfter(copies, name, loop.span);
        loop.body.insert(loop.body.begin(), std::make_move_iterator(copies.begin()),
                         std::make_move_iterator(copies.end()));
    }

    static bool plain(const std::vector<Param>& parameters) {
        for (const Param& p : parameters) {
            if (p.pattern || p.defaultValue || p.isRest) return false;
        }
        return !parameters.empty();
    }

    void body(std::vector<Param>& parameters, std::vector<StmtPtr>& stmts, bool mayLink, bool isArrow) {
        Frame frame;
        frame.isArrow = isArrow;
        bool links = false;
        if (mayLink && plain(parameters) && usesArguments(parameters, stmts)) {
            Use use(parameters);
            use.list(stmts);
            links = use.writesElement || (use.beyondLength && use.writesParameter);
            frame.writesElement = use.writesElement;
            frame.deletesElement = links && use.deletesElement;
        }
        if (links) {
            frame.id = count_++;
            for (size_t i = 0; i < parameters.size(); ++i) frame.linked[parameters[i].name] = i;
        }
        // Names only matter where some function around could have linked them.
        const bool inside = links || !frames_.empty();
        if (inside) {
            for (const Param& p : parameters) {
                if (p.pattern) {
                    for (std::string& name : patternBoundNames(*p.pattern)) frame.bound.insert(std::move(name));
                } else {
                    frame.bound.insert(p.name);
                }
            }
            for (std::string& name : getHoistedVarDeclarations(stmts)) frame.bound.insert(std::move(name));
            for (std::string& name : getScopeDeclarations(stmts)) frame.bound.insert(std::move(name));
            frames_.push_back(std::move(frame));
        }
        params(parameters);
        list(stmts);
        if (!inside) return;
        if (links) addCopies(parameters, stmts);
        frames_.pop_back();
    }

    // `i < limit && i in arguments && (<write>)`. (`in`, for an element some
    // other code deleted.)
    static StmtPtr copyWhileLinked(size_t i, const std::string& limit, ExprPtr write, Span span) {
        auto passed = binary(BinaryOp::Less, number(i, span), nameOf(limit, span));
        auto there = binary(BinaryOp::In, number(i, span), nameOf("arguments", span));
        return statement(binary(BinaryOp::LogicalAnd,
                                binary(BinaryOp::LogicalAnd, std::move(passed), std::move(there)), std::move(write)));
    }
    static ExprPtr argument(size_t i, Span span) {
        auto at = node<IndexAccess>(span);
        at->object = nameOf("arguments", span);
        at->index = number(i, span);
        return at;
    }
    // `(value) => { <copies>; return value; }`
    static ExprPtr passing(std::vector<StmtPtr> copies, Span span) {
        auto arrow = node<FunctionExpr>(span);
        arrow->isArrow = true;
        arrow->kind = FunctionKind::Arrow;
        Param value;
        value.name = kValue;
        value.span = span;
        arrow->params.push_back(std::move(value));
        arrow->body = std::move(copies);
        auto ret = node<ReturnStmt>(span);
        ret->value = nameOf(kValue, span);
        arrow->body.push_back(std::move(ret));
        return arrow;
    }

    void addCopies(const std::vector<Param>& parameters, std::vector<StmtPtr>& stmts) {
        const Span span = parameters.front().span;
        // A function of a parameter's name is that parameter's first value.
        std::unordered_set<size_t> first;
        for (const StmtPtr& s : stmts) {
            const auto* fn = exactAs<const FunctionDecl*>(s.get());
            if (!fn) continue;
            if (const auto at = frames_.back().linked.find(fn->name); at != frames_.back().linked.end()) {
                first.insert(at->second);
                frames_.back().copied.insert(at->second);
            }
        }
        const Frame& frame = frames_.back();
        std::vector<StmtPtr> head;
        auto length = node<MemberAccess>(span);
        length->object = nameOf("arguments", span);
        length->property = "length";
        head.push_back(constant(frame.name("count"), std::move(length)));
        if (frame.deletesElement) {
            std::vector<StmtPtr> ends;
            for (size_t i = 0; i < parameters.size(); ++i) {
                auto limit = node<VarDecl>(span);
                limit->name = frame.limit(i);
                limit->init = nameOf(frame.name("count"), span);
                head.push_back(std::move(limit));
                ends.push_back(statement(
                    binary(BinaryOp::LogicalOr, binary(BinaryOp::In, number(i, span), nameOf("arguments", span)),
                           binary(BinaryOp::Assign, nameOf(frame.limit(i), span), number(0, span)))));
            }
            head.push_back(constant(frame.unlink(), passing(std::move(ends), span)));
        }
        for (size_t i = 0; i < parameters.size(); ++i) {
            if (!frame.copied.contains(i)) continue;
            std::vector<StmtPtr> copy;
            copy.push_back(copyWhileLinked(
                i, frame.limit(i), binary(BinaryOp::Assign, argument(i, span), nameOf(parameters[i].name, span)), span));
            head.push_back(constant(frame.copyOut(i), passing(std::move(copy), span)));
            if (first.contains(i)) head.push_back(statement(call(frame.copyOut(i), number(0, span))));
        }
        if (frame.writesElement) {
            std::vector<StmtPtr> copies;
            for (size_t i = 0; i < parameters.size(); ++i) {
                copies.push_back(copyWhileLinked(
                    i, frame.limit(i), binary(BinaryOp::Assign, nameOf(parameters[i].name, span), argument(i, span)), span));
            }
            head.push_back(constant(frame.copyIn(), passing(std::move(copies), span)));
        }
        stmts.insert(stmts.begin(), std::make_move_iterator(head.begin()), std::make_move_iterator(head.end()));
    }

    std::vector<Frame> frames_;
    size_t count_ = 0;
};

}  // namespace

void linkArgumentsToParameters(Module& module) {
    // Strict code has no such link, and holds no sloppy function. A unit of
    // joined scripts says it of each script.
    if (module.strict && module.scriptStrictness.empty()) return;
    Linker().list(module.body);
}

}  // namespace bronze
