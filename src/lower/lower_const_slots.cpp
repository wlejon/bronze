// Constants of a scope that are numbers known here: `const N = 512`,
// `const HALF = N / 2`.
//
// A captured `const` lives in its scope's environment record, and what a
// closure loads from there could be anything: every use tests it for a number,
// and a `% N` divides. The language never lets the binding change, so a read
// that comes after the declaration can only see the number written there, and
// is lowered as that number. A read that could come before it keeps its check
// (env.get.tdz) for the error, and drops the value.

#include <cmath>
#include <optional>
#include <string>
#include <unordered_map>

#include "ast/queries.h"
#include "ast/ast.h"
#include "lower/lowerer.h"

namespace bronze::lower {

namespace {

using Known = std::unordered_map<std::string, double>;

// The number an initializer makes with no user code run: arithmetic on
// literals and on the scope's constants before it.
std::optional<double> numberOf(const ast::Expr& expr, const Known& known) {
    if (const auto* lit = ast::exactAs<const ast::NumberLit*>(&expr)) return lit->value;
    if (const auto* name = ast::exactAs<const ast::Ident*>(&expr)) {
        const auto it = known.find(name->name);
        return it == known.end() ? std::nullopt : std::optional<double>(it->second);
    }
    if (const auto* un = ast::exactAs<const ast::Unary*>(&expr)) {
        if (un->op != ast::UnaryOp::Negate) return std::nullopt;
        const auto v = numberOf(*un->operand, known);
        return v ? std::optional<double>(-*v) : std::nullopt;
    }
    const auto* bin = ast::exactAs<const ast::Binary*>(&expr);
    if (!bin) return std::nullopt;
    switch (bin->op) {
        case ast::BinaryOp::Add:
        case ast::BinaryOp::Sub:
        case ast::BinaryOp::Mul:
        case ast::BinaryOp::Div:
        case ast::BinaryOp::Mod:
            break;
        default:
            return std::nullopt;
    }
    const auto a = numberOf(*bin->lhs, known);
    const auto b = a ? numberOf(*bin->rhs, known) : std::nullopt;
    if (!b) return std::nullopt;
    double r = 0;
    switch (bin->op) {
        case ast::BinaryOp::Add: r = *a + *b; break;
        case ast::BinaryOp::Sub: r = *a - *b; break;
        case ast::BinaryOp::Mul: r = *a * *b; break;
        case ast::BinaryOp::Div: r = *a / *b; break;
        default: r = std::fmod(*a, *b); break;
    }
    return std::isnan(r) ? std::nullopt : std::optional<double>(r);
}

}  // namespace

void Lowerer::planEnvSlotNumbers(size_t scopeIndex, const std::vector<const ast::Stmt*>& stmts) {
    if (scopeIndex >= envScopes_.size()) return;
    EnvScopeInfo& info = envScopes_[scopeIndex];
    Known known;
    for (const ast::Stmt* s : stmts) {
        const auto* decl = ast::exactAs<const ast::VarDecl*>(s);
        if (!decl || !decl->isConst || decl->isUsing || decl->isAwaitUsing || decl->name.empty() || !decl->init) continue;
        const std::optional<double> number = numberOf(*decl->init, known);
        if (!number) continue;
        known.emplace(decl->name, *number);
        if (const auto slot = info.slotOf.find(decl->name); slot != info.slotOf.end()) {
            info.slotNumber[slot->second] = *number;
        }
    }
}

void Lowerer::planEnvSlotNumbers(size_t scopeIndex, const std::vector<ast::StmtPtr>& stmts) {
    std::vector<const ast::Stmt*> raw;
    raw.reserve(stmts.size());
    for (const auto& s : stmts) raw.push_back(s.get());
    planEnvSlotNumbers(scopeIndex, raw);
}

std::optional<Lowerer::Value> Lowerer::readNumberSlot(uint32_t depth, uint32_t index, il::Function& ilFn) {
    if (depth >= envScopes_.size()) return std::nullopt;
    const EnvScopeInfo& scope = envScopes_[envScopes_.size() - 1 - depth];
    const auto it = scope.slotNumber.find(index);
    if (it == scope.slotNumber.end()) return std::nullopt;
    const double number = it->second;
    if (envSlotIsLexical(depth, index) && !envSlotDefiniteInit(depth, index)) emitEnvGet(depth, index, ilFn);
    il::Instruction inst;
    inst.op = il::Op::ConstF64;
    inst.type = il::Type::F64;
    inst.result = ilFn.valueCount++;
    inst.immF64 = number;
    emitInst(ilFn, inst);
    return Value{inst.result, il::Type::F64};
}

}  // namespace bronze::lower
