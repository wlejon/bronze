#pragma once

#include <cstdint>
#include <type_traits>
#include <typeinfo>

// Included by ast/ast.h after all AST node types are declared.

namespace bronze::ast {

// ---- Visitor ----------------------------------------------------------------

class Visitor {
public:
    virtual ~Visitor() = default;
    virtual void visit(const NumberLit&) = 0;
    virtual void visit(const BigIntLit&) = 0;
    virtual void visit(const SpreadElement&) = 0;
    virtual void visit(const StringLit&) = 0;
    virtual void visit(const TemplateLit&) = 0;
    virtual void visit(const TaggedTemplate&) = 0;
    virtual void visit(const RegExpLit&) = 0;
    virtual void visit(const BoolLit&) = 0;
    virtual void visit(const NullLit&) = 0;
    virtual void visit(const UndefinedLit&) = 0;
    virtual void visit(const ThisExpr&) = 0;
    virtual void visit(const Ident&) = 0;
    virtual void visit(const Unary&) = 0;
    virtual void visit(const Binary&) = 0;
    virtual void visit(const Ternary&) = 0;
    virtual void visit(const MemberAccess&) = 0;
    virtual void visit(const IndexAccess&) = 0;
    virtual void visit(const Call&) = 0;
    // Not pure: the default walks the args (the only children), so traversal
    // visitors get the correct Call-style behavior without an override.
    // Visitors that render or transform the node must override it.
    virtual void visit(const NewExpr&) = 0;
    virtual void visit(const NewTargetExpr&) = 0;
    virtual void visit(const ImportMetaExpr&) = 0;
    virtual void visit(const SuperCall&) = 0;
    virtual void visit(const SuperMember&) = 0;
    virtual void visit(const YieldExpr&) = 0;
    virtual void visit(const DynamicImportExpr&) = 0;
    virtual void visit(const DestructuringAssign&) = 0;
    virtual void visit(const ObjectLit&) = 0;
    virtual void visit(const ArrayLit&) = 0;
    virtual void visit(const FunctionExpr&) = 0;
    virtual void visit(const ClassExpr&) = 0;
    virtual void visit(const BlockStmt&) = 0;
    virtual void visit(const VarDecl&) = 0;
    virtual void visit(const ReturnStmt&) = 0;
    virtual void visit(const ExprStmt&) = 0;
    virtual void visit(const IfStmt&) = 0;
    virtual void visit(const WhileStmt&) = 0;
    virtual void visit(const DoWhileStmt&) = 0;
    virtual void visit(const ForStmt&) = 0;
    virtual void visit(const BreakStmt&) = 0;
    virtual void visit(const ContinueStmt&) = 0;
    virtual void visit(const DebuggerStmt&) = 0;
    virtual void visit(const SwitchStmt&) = 0;
    virtual void visit(const ForInStmt&) = 0;
    virtual void visit(const LabeledStmt&) = 0;
    virtual void visit(const ForOfStmt&) = 0;
    virtual void visit(const TryStmt&) = 0;
    virtual void visit(const ThrowStmt&) = 0;
    virtual void visit(const ClassDecl&) = 0;
    virtual void visit(const FunctionDecl&) = 0;
    // Not pure, and deliberately empty. The linker erases both nodes before
    // inference or lowering runs, so a visitor written for a merged module can
    // never be handed one; requiring every existing visitor to write an
    // override for a node it cannot meet would be a lot of code saying nothing.
    // `ast::dump` overrides them, because `bronze parse` runs on ONE file and
    // must show what it parsed.
    virtual void visit(const ImportDecl&) {}
    virtual void visit(const ExportNamesDecl&) {}
    virtual void visit(const Module&) = 0;
};

// `dynamic_cast<const T*>(n)` for a node class T, which every concrete node
// class is: `final`, so the cast succeeds exactly when T is the node's own
// type. Asked as that — one type_info compare — instead of MSVC's
// general-purpose hierarchy walk, which in a chain of thirty casts per
// expression was a tenth of an embedded load's front end (FlowAnalyzer::
// exprKind). `P` is the pointer type, as a dynamic_cast spells it.
//
// The compare is of small numbers rather than of type_info objects: a node's
// class is looked up once (typeid, which on MSVC is an out-of-line call, and a
// by-name compare whenever two modules hold their own copy of a class's
// type_info) and remembered in the node, so a chain of thirty questions asked
// of it on every inference round is thirty integer compares.
namespace detail {
// The number naming the class `ti` describes: the same for every type_info of
// one class, whichever module it lives in; never 0.
uint16_t typeTagOf(const std::type_info& ti) noexcept;
template <typename T>
inline uint16_t typeTag() noexcept {
    static const uint16_t tag = typeTagOf(typeid(T));
    return tag;
}
inline uint16_t nodeTypeTag(const Node& n) noexcept {
    // A node may be asked about on two threads at once; both would write the
    // same number, so the plain store needs no ordering.
    uint16_t tag = n.typeTag_;
    if (tag == 0) {
        tag = typeTagOf(typeid(n));
        n.typeTag_ = tag;
    }
    return tag;
}
}  // namespace detail

template <typename P>
inline P exactAs(const Node* n) noexcept {
    using T = std::remove_const_t<std::remove_pointer_t<P>>;
    static_assert(std::is_final_v<T>, "exactAs names a final node class");
    if (n == nullptr) return nullptr;
    return detail::nodeTypeTag(*n) == detail::typeTag<T>() ? static_cast<P>(n) : nullptr;
}

}  // namespace bronze::ast
