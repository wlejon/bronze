#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

#include <verify/bv_solver.hpp>

#include "ast/ast.h"
#include "check/prove_js_il_find.h"
#include "check/prove_typed_array.h"

namespace bronze::check::js_il_detail {

struct JsSymVal {
    brass::verify::BVNodeId val = 0;   // 64-bit IEEE-754 double (floatMode) or signed i64; Bool uses 0/1
    brass::verify::BVNodeId kind = 0;  // kKindWidth-bit tag: kKindNumber / kKindBool / kKindNullish / kKindNull
    int taSlot = -1;                   // >= 0 iff this value is a certified TypedArray handle
};

struct BindingSlot {
    JsSymVal value;
    bool isConst = false;
    brass::verify::BVNodeId initialized = 0;  // 1-bit BV: path condition under which binding left TDZ
};

struct ScopeFrame {
    std::map<std::string, BindingSlot> bindings;
};

/// Independent direct-AST symbolic reference interpreter for ECMA-262 core
/// primitive coercions and structured control flow.
class JsAstSymExec {
public:
    JsAstSymExec(brass::verify::BVContext& ctx, bool floatMode, uint32_t loopBound);

    /// Register the enclosing AST module so pure top-level helper calls can be
    /// resolved and top-level shadowing/mutations of `Math` or helpers fail closed.
    void setTopLevelModule(const ast::Module* mod);

    /// Names a scope around the function may bind (innerBindings): none of them
    /// is taken for a global or for a top-level helper.
    void setInnerBindings(const InnerBindings& inner);

    /// Attach a certified TypedArray state so parameter TypedArrays support
    /// `.length`, indexed loads/stores, compound assignments, and `++`/`--`.
    void setTypedArrayState(CertifiedTaState* taState) noexcept { taState_ = taState; }

    bool executeFunction(const JsFunction& fn,
                         const std::vector<brass::verify::BVNodeId>& argNodes,
                         std::string& err);

    JsSymVal returnValue() const noexcept { return retVal_; }
    brass::verify::BVNodeId exceededBound() const noexcept { return exceeded_; }

private:
    brass::verify::BVContext& ctx_;
    bool floatMode_ = true;
    uint32_t loopBound_ = 8;
    brass::verify::BVNodeId zero1_ = 0, one1_ = 0, zero64_ = 0;
    brass::verify::BVNodeId kNum_ = 0, kBool_ = 0, kUndef_ = 0, kNull_ = 0;
    std::vector<ScopeFrame> scopes_;
    JsSymVal retVal_{};
    brass::verify::BVNodeId hasReturned_ = 0;
    brass::verify::BVNodeId exceeded_ = 0;

    static constexpr uint32_t kMaxCallDepth = 4;
    std::map<std::string, const ast::FunctionDecl*> topLevelFns_;
    std::set<std::string> ambiguousTopLevelFns_;
    std::set<std::string> shadowedTopLevel_;
    bool topLevelMayMutateGlobals_ = false;
    std::unordered_set<const ast::Node*> activeCalls_;
    uint32_t callDepth_ = 0;
    CertifiedTaState* taState_ = nullptr;
    bool taError_ = false;
    std::string taErrorMsg_;

    bool rejectIfTa(const JsSymVal& v, const char* ctxName, std::string& err) const {
        if (v.taSlot >= 0) {
            err = std::string("TypedArray handle cannot escape into ") + ctxName;
            return false;
        }
        return true;
    }

    JsSymVal makeNum(brass::verify::BVNodeId v) const;
    JsSymVal makeBool(brass::verify::BVNodeId b1) const;
    JsSymVal makeUndef() const;
    JsSymVal makeNull() const;
    JsSymVal makeF64Lit(double d) const;
    JsSymVal selectVal(brass::verify::BVNodeId cond, const JsSymVal& t, const JsSymVal& f) const;
    brass::verify::BVNodeId bAnd(brass::verify::BVNodeId a, brass::verify::BVNodeId b) const;
    brass::verify::BVNodeId bOr(brass::verify::BVNodeId a, brass::verify::BVNodeId b) const;
    brass::verify::BVNodeId bNot(brass::verify::BVNodeId a) const;

    brass::verify::BVNodeId toBoolean(const JsSymVal& v) const;
    brass::verify::BVNodeId toNumber(const JsSymVal& v) const;
    brass::verify::BVNodeId toInt32(const JsSymVal& v) const;
    JsSymVal fromInt32(brass::verify::BVNodeId v32) const;
    JsSymVal fromUint32(brass::verify::BVNodeId v32) const;
    brass::verify::BVNodeId strictEq(const JsSymVal& a, const JsSymVal& b) const;
    brass::verify::BVNodeId abstractEq(const JsSymVal& a, const JsSymVal& b) const;

    BindingSlot* lookupBinding(const std::string& name);
    bool checkInitialized(const std::string& name, const BindingSlot& slot,
                          brass::verify::BVNodeId guard, std::string& err) const;
    bool checkNoHoistedDecls(const std::vector<ast::StmtPtr>& stmts, std::string& err) const;
    bool preinstantiateStmts(const std::vector<ast::StmtPtr>& stmts, std::string& err);
    bool preinstantiateSwitch(const std::vector<ast::SwitchCase>& cases, std::string& err);
    std::vector<ScopeFrame> snapshotScopes() const;
    void mergeScopes(brass::verify::BVNodeId cond,
                     const std::vector<ScopeFrame>& thenScopes,
                     const std::vector<ScopeFrame>& elseScopes);

    bool evalBinaryOp(ast::BinaryOp op, const JsSymVal& lv, const JsSymVal& rv,
                      JsSymVal& out, std::string& err);
    bool evalMathIntrinsic(const std::string& method,
                           const std::vector<JsSymVal>& args,
                           JsSymVal& out,
                           std::string& err);
    bool evalHelperCall(const ast::FunctionDecl& callee,
                        const std::vector<JsSymVal>& args,
                        brass::verify::BVNodeId guard,
                        JsSymVal& out,
                        std::string& err);
    bool evalExpr(const ast::Expr& expr, brass::verify::BVNodeId guard,
                  JsSymVal& out, std::string& err);
    bool execStmtList(const std::vector<ast::StmtPtr>& stmts,
                      brass::verify::BVNodeId& alive,
                      brass::verify::BVNodeId* brokeFlag,
                      brass::verify::BVNodeId* contFlag,
                      std::string& err);
    bool execStmt(const ast::Stmt& stmt,
                  brass::verify::BVNodeId& alive,
                  brass::verify::BVNodeId* brokeFlag,
                  brass::verify::BVNodeId* contFlag,
                  std::string& err);
    bool execBoundedLoop(const std::vector<ast::StmtPtr>* initStmts,
                         const ast::Expr* condExpr,
                         const ast::Expr* updateExpr,
                         const std::vector<ast::StmtPtr>& body,
                         bool isDoWhile,
                         brass::verify::BVNodeId& alive,
                         std::string& err);
};

}  // namespace bronze::check::js_il_detail
