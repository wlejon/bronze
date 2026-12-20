#pragma once

#include "ast/ast.h"
#include "codegen-brass/js_autodiff.h"

#include <brass/mir/builder.hpp>

#include <cstddef>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace bronze::autodiff::detail {

using namespace bronze::ast;

/// Scans statements for array-literal returns (`return [e0, e1, ...]`) to infer
/// fixed vector output dimension before MIR lowering.
/// Returns 0 for scalar functions, or >0 for consistent fixed-length vector returns.
/// Sets `errOut` if return paths mix incompatible vector lengths.
size_t detectArrayLiteralReturnDim(const std::vector<StmtPtr>& stmts, std::string& errOut);

void collectAssignedInExpr(const Expr* e, std::set<std::string>& out);
void collectAssignedInStmts(const std::vector<StmtPtr>& stmts, std::set<std::string>& out);

struct JsMirLowerer {
    brass::Module& mod;
    brass::Builder b;
    std::unordered_map<std::string, brass::Value*> env;
    std::unordered_map<std::string, JsParamKind> arrayKinds;
    std::unordered_map<std::string, brass::Value*> arrayLens;
    brass::Value* hiddenOutPtr = nullptr;
    size_t expectedVecOutDim = 0;
    std::string error;
    bool terminated = false;

    explicit JsMirLowerer(brass::Module& m) : mod(m), b(m) {}

    brass::BasicBlock* makeBlock(std::string_view name);
    brass::Value* ensureF64(brass::Value* v);
    brass::Value* ensureI32(brass::Value* v);
    brass::Value* ensureBool(brass::Value* v);
    brass::Value* callLibm(std::string_view sym, std::initializer_list<brass::Value*> args);
    brass::Value* lowerExpr(const Expr* e);
    void lowerStmts(const std::vector<StmtPtr>& stmts);
    void lowerStmt(const Stmt* s);
};

}  // namespace bronze::autodiff::detail
