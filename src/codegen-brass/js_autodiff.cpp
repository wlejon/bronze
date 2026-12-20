#include "codegen-brass/js_autodiff.h"

#include "ast/ast.h"
#include "lex/lexer.h"
#include "parse/parser.h"
#include "support/diagnostics.h"
#include "support/source.h"

#include <brass/mir/autodiff.hpp>
#include <brass/mir/builder.hpp>
#include <brass/mir/verifier.hpp>
#include <brass/verify/autodiff_verify.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <set>
#include <unordered_map>

namespace bronze::autodiff {

namespace {

using namespace bronze::ast;

// Collects variable names assigned inside a statement list (for SSA merge / loop header params).
void collectAssignedInExpr(const Expr* e, std::set<std::string>& out) {
    if (!e) return;
    if (auto* u = dynamic_cast<const Unary*>(e)) {
        if (u->op == UnaryOp::PreInc || u->op == UnaryOp::PreDec ||
            u->op == UnaryOp::PostInc || u->op == UnaryOp::PostDec) {
            if (auto* id = dynamic_cast<const Ident*>(u->operand.get())) out.insert(id->name);
        }
        collectAssignedInExpr(u->operand.get(), out);
    } else if (auto* b = dynamic_cast<const Binary*>(e)) {
        if (isAssignOp(b->op)) {
            if (auto* id = dynamic_cast<const Ident*>(b->lhs.get())) out.insert(id->name);
        }
        collectAssignedInExpr(b->lhs.get(), out);
        collectAssignedInExpr(b->rhs.get(), out);
    } else if (auto* t = dynamic_cast<const Ternary*>(e)) {
        collectAssignedInExpr(t->condition.get(), out);
        collectAssignedInExpr(t->thenExpr.get(), out);
        collectAssignedInExpr(t->elseExpr.get(), out);
    } else if (auto* c = dynamic_cast<const Call*>(e)) {
        for (const auto& a : c->args) collectAssignedInExpr(a.get(), out);
    } else if (auto* idx = dynamic_cast<const IndexAccess*>(e)) {
        collectAssignedInExpr(idx->object.get(), out);
        collectAssignedInExpr(idx->index.get(), out);
    }
}

void collectAssignedInStmts(const std::vector<StmtPtr>& stmts, std::set<std::string>& out) {
    for (const auto& s : stmts) {
        if (!s) continue;
        if (auto* es = dynamic_cast<const ExprStmt*>(s.get())) {
            collectAssignedInExpr(es->expr.get(), out);
        } else if (auto* vd = dynamic_cast<const VarDecl*>(s.get())) {
            collectAssignedInExpr(vd->init.get(), out);
        } else if (auto* bs = dynamic_cast<const BlockStmt*>(s.get())) {
            collectAssignedInStmts(bs->stmts, out);
        } else if (auto* ifs = dynamic_cast<const IfStmt*>(s.get())) {
            collectAssignedInExpr(ifs->condition.get(), out);
            collectAssignedInStmts(ifs->thenBody, out);
            collectAssignedInStmts(ifs->elseBody, out);
        } else if (auto* ws = dynamic_cast<const WhileStmt*>(s.get())) {
            collectAssignedInExpr(ws->condition.get(), out);
            collectAssignedInStmts(ws->body, out);
        } else if (auto* fs = dynamic_cast<const ForStmt*>(s.get())) {
            collectAssignedInStmts(fs->init, out);
            collectAssignedInExpr(fs->condition.get(), out);
            collectAssignedInExpr(fs->update.get(), out);
            collectAssignedInStmts(fs->body, out);
        } else if (auto* rs = dynamic_cast<const ReturnStmt*>(s.get())) {
            collectAssignedInExpr(rs->value.get(), out);
        }
    }
}

struct JsMirLowerer {
    brass::Module& mod;
    brass::Builder b;
    std::unordered_map<std::string, brass::Value*> env;
    std::unordered_map<std::string, JsParamKind> arrayKinds;
    std::unordered_map<std::string, brass::Value*> arrayLens;
    std::unordered_map<std::string, const FunctionDecl*> localHelpers;
    std::string error;
    bool terminated = false;

    explicit JsMirLowerer(brass::Module& m) : mod(m), b(m) {}

    brass::BasicBlock* makeBlock(std::string_view name) {
        brass::BasicBlock* prev = b.current_block();
        brass::BasicBlock* bb = b.append_block(name);
        if (prev) b.position_at_end(prev);
        return bb;
    }

    brass::Value* ensureF64(brass::Value* v) {
        if (!v) return b.build_fconst_f64(0.0);
        if (v->type() == brass::Type::f64()) return v;
        if (v->type() == brass::Type::f32()) return b.build_fpext_f64_f32(v);
        if (v->type() == brass::Type::i32()) return b.build_sitofp_f64_i32(v);
        if (v->type() == brass::Type::i64()) return b.build_sitofp_f64_i64(v);
        return v;
    }

    brass::Value* ensureI32(brass::Value* v) {
        if (!v) return b.build_iconst_i32(0);
        if (v->type() == brass::Type::i32()) return v;
        if (v->type() == brass::Type::f64()) return b.build_fptosi_i32(v);
        if (v->type() == brass::Type::f32()) return b.build_fptosi_i32_f32(v);
        return v;
    }

    brass::Value* ensureBool(brass::Value* v) {
        if (!v) return b.build_eq(b.build_iconst_i32(0), b.build_iconst_i32(1));
        if (v->type() == brass::Type::f64()) return b.build_ne(v, b.build_fconst_f64(0.0));
        if (v->type() == brass::Type::i32()) return b.build_ne(v, b.build_iconst_i32(0));
        return b.build_ne(ensureF64(v), b.build_fconst_f64(0.0));
    }

    brass::Value* callLibm(std::string_view sym, std::initializer_list<brass::Value*> args) {
        if (!mod.has_external_symbol(sym)) mod.add_external_symbol(sym);
        return b.build_call(sym, brass::Type::f64(), args);
    }

    brass::Value* lowerExpr(const Expr* e) {
        if (!e || !error.empty()) return nullptr;
        if (auto* num = dynamic_cast<const NumberLit*>(e)) {
            return b.build_fconst_f64(num->value);
        }
        if (auto* bl = dynamic_cast<const BoolLit*>(e)) {
            return b.build_iconst_i32(bl->value ? 1 : 0);
        }
        if (auto* id = dynamic_cast<const Ident*>(e)) {
            auto it = env.find(id->name);
            if (it == env.end()) {
                error = "bro.ad: unknown identifier '" + id->name + "' (closed-over captures must be passed as parameters)";
                return nullptr;
            }
            return it->second;
        }
        if (auto* mem = dynamic_cast<const MemberAccess*>(e)) {
            if (auto* objId = dynamic_cast<const Ident*>(mem->object.get())) {
                if (objId->name == "Math") {
                    if (mem->property == "PI") return b.build_fconst_f64(3.14159265358979323846);
                    if (mem->property == "E") return b.build_fconst_f64(2.71828182845904523536);
                    if (mem->property == "LN2") return b.build_fconst_f64(0.69314718055994530942);
                    if (mem->property == "SQRT2") return b.build_fconst_f64(1.41421356237309504880);
                }
                if (mem->property == "length") {
                    if (auto lit = arrayLens.find(objId->name); lit != arrayLens.end()) {
                        return lit->second;
                    }
                }
            }
            error = "bro.ad: unsupported member access '." + mem->property + "'";
            return nullptr;
        }
        if (auto* idx = dynamic_cast<const IndexAccess*>(e)) {
            auto* objId = dynamic_cast<const Ident*>(idx->object.get());
            if (!objId || !arrayKinds.count(objId->name)) {
                error = "bro.ad: index access only supported on TypedArray parameters";
                return nullptr;
            }
            brass::Value* ptr = env[objId->name];
            brass::Value* iv = ensureI32(lowerExpr(idx->index.get()));
            if (!error.empty()) return nullptr;
            if (arrayKinds[objId->name] == JsParamKind::Float64Array) {
                return b.build_load_indexed(brass::Type::f64(), ptr, iv, 8, 0);
            }
            brass::Value* f32v = b.build_load_indexed(brass::Type::f32(), ptr, iv, 4, 0);
            return b.build_fpext_f64_f32(f32v);
        }
        if (auto* un = dynamic_cast<const Unary*>(e)) {
            if (un->op == UnaryOp::PreInc || un->op == UnaryOp::PostInc ||
                un->op == UnaryOp::PreDec || un->op == UnaryOp::PostDec) {
                auto* id = dynamic_cast<const Ident*>(un->operand.get());
                if (!id || !env.count(id->name)) {
                    error = "bro.ad: ++/-- target must be a local variable";
                    return nullptr;
                }
                brass::Value* cur = env[id->name];
                const bool isInc = (un->op == UnaryOp::PreInc || un->op == UnaryOp::PostInc);
                const bool isPost = (un->op == UnaryOp::PostInc || un->op == UnaryOp::PostDec);
                brass::Value* next = nullptr;
                if (cur->type() == brass::Type::i32()) {
                    next = isInc ? b.build_add(cur, b.build_iconst_i32(1))
                                 : b.build_sub(cur, b.build_iconst_i32(1));
                } else {
                    brass::Value* fcur = ensureF64(cur);
                    next = isInc ? b.build_add(fcur, b.build_fconst_f64(1.0))
                                 : b.build_sub(fcur, b.build_fconst_f64(1.0));
                }
                env[id->name] = next;
                return isPost ? cur : next;
            }
            brass::Value* v = lowerExpr(un->operand.get());
            if (!error.empty()) return nullptr;
            if (un->op == UnaryOp::Negate) return b.build_neg(ensureF64(v));
            if (un->op == UnaryOp::Posate) return ensureF64(v);
            if (un->op == UnaryOp::Not) return b.build_eq(ensureBool(v), b.build_iconst_i32(0));
            error = "bro.ad: unsupported unary operator";
            return nullptr;
        }
        if (auto* bin = dynamic_cast<const Binary*>(e)) {
            if (isAssignOp(bin->op)) {
                auto* id = dynamic_cast<const Ident*>(bin->lhs.get());
                if (!id || !env.count(id->name)) {
                    error = "bro.ad: assignment target must be a declared local variable";
                    return nullptr;
                }
                brass::Value* rhs = lowerExpr(bin->rhs.get());
                if (!error.empty()) return nullptr;
                brass::Value* lhs = env[id->name];
                brass::Value* res = rhs;
                if (bin->op != BinaryOp::Assign) {
                    const bool bothI32 = (lhs->type() == brass::Type::i32() && rhs->type() == brass::Type::i32());
                    if (bothI32 && (bin->op == BinaryOp::PlusAssign || bin->op == BinaryOp::MinusAssign ||
                                    bin->op == BinaryOp::StarAssign)) {
                        res = (bin->op == BinaryOp::PlusAssign) ? b.build_add(lhs, rhs)
                            : (bin->op == BinaryOp::MinusAssign) ? b.build_sub(lhs, rhs)
                            : b.build_mul(lhs, rhs);
                    } else {
                        brass::Value* fl = ensureF64(lhs);
                        brass::Value* fr = ensureF64(rhs);
                        if (bin->op == BinaryOp::PlusAssign) res = b.build_add(fl, fr);
                        else if (bin->op == BinaryOp::MinusAssign) res = b.build_sub(fl, fr);
                        else if (bin->op == BinaryOp::StarAssign) res = b.build_mul(fl, fr);
                        else if (bin->op == BinaryOp::SlashAssign) res = b.build_sdiv(fl, fr);
                        else if (bin->op == BinaryOp::ExpAssign) res = callLibm("pow", {fl, fr});
                        else { error = "bro.ad: unsupported compound assignment"; return nullptr; }
                    }
                } else if (lhs->type() == brass::Type::i32() && res->type() == brass::Type::f64()) {
                    res = ensureF64(res);
                }
                env[id->name] = res;
                return res;
            }
            brass::Value* lv = lowerExpr(bin->lhs.get());
            brass::Value* rv = lowerExpr(bin->rhs.get());
            if (!error.empty()) return nullptr;

            // Keep integer loop induction comparisons/arithmetic in i32 when both operands are i32!
            const bool bothI32 = (lv->type() == brass::Type::i32() && rv->type() == brass::Type::i32());
            switch (bin->op) {
                case BinaryOp::Add: return bothI32 ? b.build_add(lv, rv) : b.build_add(ensureF64(lv), ensureF64(rv));
                case BinaryOp::Sub: return bothI32 ? b.build_sub(lv, rv) : b.build_sub(ensureF64(lv), ensureF64(rv));
                case BinaryOp::Mul: return bothI32 ? b.build_mul(lv, rv) : b.build_mul(ensureF64(lv), ensureF64(rv));
                case BinaryOp::Div: return b.build_sdiv(ensureF64(lv), ensureF64(rv));
                case BinaryOp::Exp: return callLibm("pow", {ensureF64(lv), ensureF64(rv)});
                case BinaryOp::Less: return bothI32 ? b.build_slt(lv, rv) : b.build_slt(ensureF64(lv), ensureF64(rv));
                case BinaryOp::LessEqual: return bothI32 ? b.build_sle(lv, rv) : b.build_sle(ensureF64(lv), ensureF64(rv));
                case BinaryOp::Greater: return bothI32 ? b.build_sgt(lv, rv) : b.build_sgt(ensureF64(lv), ensureF64(rv));
                case BinaryOp::GreaterEqual: return bothI32 ? b.build_sge(lv, rv) : b.build_sge(ensureF64(lv), ensureF64(rv));
                case BinaryOp::Eq: case BinaryOp::StrictEq:
                    return bothI32 ? b.build_eq(lv, rv) : b.build_eq(ensureF64(lv), ensureF64(rv));
                case BinaryOp::Ne: case BinaryOp::StrictNe:
                    return bothI32 ? b.build_ne(lv, rv) : b.build_ne(ensureF64(lv), ensureF64(rv));
                case BinaryOp::LogicalAnd: return b.build_and(ensureBool(lv), ensureBool(rv));
                case BinaryOp::LogicalOr: return b.build_or(ensureBool(lv), ensureBool(rv));
                default:
                    error = "bro.ad: unsupported binary operator";
                    return nullptr;
            }
        }
        if (auto* ter = dynamic_cast<const Ternary*>(e)) {
            brass::Value* c = ensureBool(lowerExpr(ter->condition.get()));
            brass::Value* tv = ensureF64(lowerExpr(ter->thenExpr.get()));
            brass::Value* fv = ensureF64(lowerExpr(ter->elseExpr.get()));
            if (!error.empty()) return nullptr;
            return b.build_select(c, tv, fv);
        }
        if (auto* call = dynamic_cast<const Call*>(e)) {
            if (auto* mem = dynamic_cast<const MemberAccess*>(call->callee.get())) {
                if (auto* objId = dynamic_cast<const Ident*>(mem->object.get()); objId && objId->name == "Math") {
                    std::vector<brass::Value*> a;
                    for (const auto& arg : call->args) {
                        a.push_back(ensureF64(lowerExpr(arg.get())));
                        if (!error.empty()) return nullptr;
                    }
                    const std::string& m = mem->property;
                    if (a.size() == 1) {
                        if (m == "sin" || m == "cos" || m == "tan" || m == "asin" || m == "acos" ||
                            m == "atan" || m == "sinh" || m == "cosh" || m == "tanh" ||
                            m == "exp" || m == "log" || m == "log2") {
                            return callLibm(m, {a[0]});
                        }
                        if (m == "sqrt") return b.build_sqrt(a[0]);
                        if (m == "abs") return b.build_fabs(a[0]);
                        if (m == "expm1") return b.build_sub(callLibm("exp", {a[0]}), b.build_fconst_f64(1.0));
                        if (m == "log1p") return callLibm("log", {b.build_add(b.build_fconst_f64(1.0), a[0])});
                    } else if (a.size() == 2) {
                        if (m == "pow" || m == "atan2") return callLibm(m, {a[0], a[1]});
                        if (m == "min") return b.build_fmin(a[0], a[1]);
                        if (m == "max") return b.build_fmax(a[0], a[1]);
                        if (m == "hypot") {
                            return b.build_sqrt(b.build_add(b.build_mul(a[0], a[0]), b.build_mul(a[1], a[1])));
                        }
                    }
                    error = "bro.ad: unsupported Math." + m + " call";
                    return nullptr;
                }
            }
            if (auto* cid = dynamic_cast<const Ident*>(call->callee.get())) {
                if (brass::Function* callee = mod.get_function(cid->name)) {
                    std::vector<brass::Value*> a;
                    for (const auto& arg : call->args) {
                        a.push_back(ensureF64(lowerExpr(arg.get())));
                        if (!error.empty()) return nullptr;
                    }
                    return b.build_call(callee->name(), brass::Type::f64(), a);
                }
            }
            error = "bro.ad: unsupported call expression";
            return nullptr;
        }
        error = "bro.ad: unsupported JS expression in differentiable function";
        return nullptr;
    }

    void lowerStmts(const std::vector<StmtPtr>& stmts) {
        for (const auto& s : stmts) {
            if (!s || terminated || !error.empty()) break;
            lowerStmt(s.get());
        }
    }

    void lowerStmt(const Stmt* s) {
        if (!s || terminated || !error.empty()) return;
        if (auto* blk = dynamic_cast<const BlockStmt*>(s)) {
            lowerStmts(blk->stmts);
            return;
        }
        if (auto* vd = dynamic_cast<const VarDecl*>(s)) {
            if (vd->name.empty()) { error = "bro.ad: destructuring declarations not supported"; return; }
            brass::Value* init = vd->init ? lowerExpr(vd->init.get()) : b.build_fconst_f64(0.0);
            if (!error.empty()) return;
            env[vd->name] = init;
            return;
        }
        if (auto* es = dynamic_cast<const ExprStmt*>(s)) {
            lowerExpr(es->expr.get());
            return;
        }
        if (auto* ret = dynamic_cast<const ReturnStmt*>(s)) {
            brass::Value* rv = ret->value ? ensureF64(lowerExpr(ret->value.get())) : b.build_fconst_f64(0.0);
            if (!error.empty()) return;
            b.build_ret(rv);
            terminated = true;
            return;
        }
        if (auto* fnDecl = dynamic_cast<const FunctionDecl*>(s)) {
            // Lower nested helper function directly into `mod` for interprocedural Brass MIR AD!
            brass::BasicBlock* savedBb = b.current_block();
            brass::Function* savedFn = b.current_function();
            std::vector<brass::Type> ptypes(fnDecl->params.size(), brass::Type::f64());
            brass::Function* hf = mod.create_function(fnDecl->name, brass::Type::f64(), ptypes);
            JsMirLowerer sub(mod);
            sub.b.set_function(hf);
            brass::BasicBlock* he = sub.b.append_block("entry");
            for (size_t i = 0; i < fnDecl->params.size(); ++i) {
                sub.env[fnDecl->params[i].name] = sub.b.add_block_param(he, brass::Type::f64());
            }
            sub.b.position_at_end(he);
            sub.lowerStmts(fnDecl->body);
            if (!sub.error.empty()) { error = sub.error; return; }
            if (!sub.terminated) sub.b.build_ret(sub.b.build_fconst_f64(0.0));
            hf->rebuild_cfg_predecessors();
            b.set_function(savedFn);
            b.position_at_end(savedBb);
            return;
        }
        if (auto* ifs = dynamic_cast<const IfStmt*>(s)) {
            brass::Value* cond = ensureBool(lowerExpr(ifs->condition.get()));
            if (!error.empty()) return;
            std::set<std::string> assigned;
            collectAssignedInStmts(ifs->thenBody, assigned);
            collectAssignedInStmts(ifs->elseBody, assigned);
            std::vector<std::string> mergeVars;
            for (const auto& name : assigned) {
                if (env.count(name)) mergeVars.push_back(name);
            }

            auto savedEnv = env;
            brass::BasicBlock* thenBb = makeBlock("if_then");
            brass::BasicBlock* elseBb = makeBlock("if_else");
            brass::BasicBlock* mergeBb = makeBlock("if_merge");
            b.build_br_if(cond, thenBb, elseBb);

            b.position_at_end(thenBb);
            terminated = false;
            lowerStmts(ifs->thenBody);
            if (!error.empty()) return;
            const bool thenTerm = terminated;
            auto thenEnv = env;

            env = savedEnv;
            b.position_at_end(elseBb);
            terminated = false;
            lowerStmts(ifs->elseBody);
            if (!error.empty()) return;
            const bool elseTerm = terminated;
            auto elseEnv = env;

            if (thenTerm && elseTerm) {
                terminated = true;
                return;
            }
            std::vector<brass::Type> mergeTypes;
            for (const auto& nm : mergeVars) {
                brass::Type t = savedEnv[nm]->type();
                if ((!thenTerm && thenEnv[nm]->type() == brass::Type::f64()) ||
                    (!elseTerm && elseEnv[nm]->type() == brass::Type::f64())) {
                    t = brass::Type::f64();
                }
                mergeTypes.push_back(t);
            }
            std::vector<brass::Value*> mergeParams;
            for (brass::Type t : mergeTypes) mergeParams.push_back(b.add_block_param(mergeBb, t));

            if (!thenTerm) {
                b.position_at_end(thenBb);
                std::vector<brass::Value*> args;
                for (size_t i = 0; i < mergeVars.size(); ++i) {
                    brass::Value* v = thenEnv[mergeVars[i]];
                    args.push_back(mergeTypes[i] == brass::Type::f64() ? ensureF64(v) : ensureI32(v));
                }
                b.build_br(mergeBb, args);
            }
            if (!elseTerm) {
                b.position_at_end(elseBb);
                std::vector<brass::Value*> args;
                for (size_t i = 0; i < mergeVars.size(); ++i) {
                    brass::Value* v = elseEnv[mergeVars[i]];
                    args.push_back(mergeTypes[i] == brass::Type::f64() ? ensureF64(v) : ensureI32(v));
                }
                b.build_br(mergeBb, args);
            }

            b.position_at_end(mergeBb);
            env = savedEnv;
            for (size_t i = 0; i < mergeVars.size(); ++i) env[mergeVars[i]] = mergeParams[i];
            terminated = false;
            return;
        }
        if (auto* fs = dynamic_cast<const ForStmt*>(s)) {
            // Lower `for (let i = 0; i < n; i++)` with integer loop counter optimization when init is integer literal!
            for (const auto& initS : fs->init) {
                if (auto* vd = dynamic_cast<const VarDecl*>(initS.get())) {
                    if (auto* nl = dynamic_cast<const NumberLit*>(vd->init.get());
                        nl && std::floor(nl->value) == nl->value && std::abs(nl->value) < 1e9) {
                        env[vd->name] = b.build_iconst_i32(static_cast<int32_t>(nl->value));
                        continue;
                    }
                }
                lowerStmt(initS.get());
                if (!error.empty()) return;
            }
            std::set<std::string> assigned;
            collectAssignedInStmts(fs->body, assigned);
            collectAssignedInExpr(fs->update.get(), assigned);
            std::vector<std::string> carried;
            for (const auto& nm : assigned) {
                if (env.count(nm)) carried.push_back(nm);
            }

            brass::BasicBlock* hdrBb = makeBlock("for_hdr");
            brass::BasicBlock* bodyBb = makeBlock("for_body");
            brass::BasicBlock* exitBb = makeBlock("for_exit");

            std::vector<brass::Value*> initArgs;
            std::vector<brass::Value*> hdrParams;
            for (const auto& nm : carried) {
                initArgs.push_back(env[nm]);
                hdrParams.push_back(b.add_block_param(hdrBb, env[nm]->type()));
            }
            b.build_br(hdrBb, initArgs);

            b.position_at_end(hdrBb);
            for (size_t i = 0; i < carried.size(); ++i) env[carried[i]] = hdrParams[i];
            auto hdrEnv = env;

            brass::Value* cond = fs->condition ? ensureBool(lowerExpr(fs->condition.get()))
                                               : b.build_eq(b.build_iconst_i32(1), b.build_iconst_i32(1));
            if (!error.empty()) return;
            b.build_br_if(cond, bodyBb, exitBb);

            b.position_at_end(bodyBb);
            terminated = false;
            lowerStmts(fs->body);
            if (!error.empty()) return;
            if (!terminated) {
                if (fs->update) {
                    lowerExpr(fs->update.get());
                    if (!error.empty()) return;
                }
                std::vector<brass::Value*> latchArgs;
                for (size_t i = 0; i < carried.size(); ++i) {
                    brass::Value* v = env[carried[i]];
                    brass::Type ht = hdrParams[i]->type();
                    latchArgs.push_back(ht == brass::Type::f64() ? ensureF64(v) : ensureI32(v));
                }
                b.build_br(hdrBb, latchArgs);
            }

            b.position_at_end(exitBb);
            env = hdrEnv;
            terminated = false;
            return;
        }
        if (auto* ws = dynamic_cast<const WhileStmt*>(s)) {
            std::set<std::string> assigned;
            collectAssignedInStmts(ws->body, assigned);
            std::vector<std::string> carried;
            for (const auto& nm : assigned) {
                if (env.count(nm)) carried.push_back(nm);
            }
            brass::BasicBlock* hdrBb = makeBlock("while_hdr");
            brass::BasicBlock* bodyBb = makeBlock("while_body");
            brass::BasicBlock* exitBb = makeBlock("while_exit");
            std::vector<brass::Value*> initArgs, hdrParams;
            for (const auto& nm : carried) {
                initArgs.push_back(env[nm]);
                hdrParams.push_back(b.add_block_param(hdrBb, env[nm]->type()));
            }
            b.build_br(hdrBb, initArgs);

            b.position_at_end(hdrBb);
            for (size_t i = 0; i < carried.size(); ++i) env[carried[i]] = hdrParams[i];
            auto hdrEnv = env;
            brass::Value* cond = ensureBool(lowerExpr(ws->condition.get()));
            if (!error.empty()) return;
            b.build_br_if(cond, bodyBb, exitBb);

            b.position_at_end(bodyBb);
            terminated = false;
            lowerStmts(ws->body);
            if (!error.empty()) return;
            if (!terminated) {
                std::vector<brass::Value*> latchArgs;
                for (size_t i = 0; i < carried.size(); ++i) {
                    brass::Value* v = env[carried[i]];
                    brass::Type ht = hdrParams[i]->type();
                    latchArgs.push_back(ht == brass::Type::f64() ? ensureF64(v) : ensureI32(v));
                }
                b.build_br(hdrBb, latchArgs);
            }

            b.position_at_end(exitBb);
            env = hdrEnv;
            terminated = false;
            return;
        }
        error = "bro.ad: unsupported JS statement in differentiable function";
    }
};

void registerLibmSymbols(brass::codegen::KernelJit& jit) {
    using F1 = double (*)(double);
    using F2 = double (*)(double, double);
    jit.register_external_symbol("sin", reinterpret_cast<void*>(static_cast<F1>(&std::sin)));
    jit.register_external_symbol("cos", reinterpret_cast<void*>(static_cast<F1>(&std::cos)));
    jit.register_external_symbol("tan", reinterpret_cast<void*>(static_cast<F1>(&std::tan)));
    jit.register_external_symbol("asin", reinterpret_cast<void*>(static_cast<F1>(&std::asin)));
    jit.register_external_symbol("acos", reinterpret_cast<void*>(static_cast<F1>(&std::acos)));
    jit.register_external_symbol("atan", reinterpret_cast<void*>(static_cast<F1>(&std::atan)));
    jit.register_external_symbol("atan2", reinterpret_cast<void*>(static_cast<F2>(&std::atan2)));
    jit.register_external_symbol("sinh", reinterpret_cast<void*>(static_cast<F1>(&std::sinh)));
    jit.register_external_symbol("cosh", reinterpret_cast<void*>(static_cast<F1>(&std::cosh)));
    jit.register_external_symbol("tanh", reinterpret_cast<void*>(static_cast<F1>(&std::tanh)));
    jit.register_external_symbol("exp", reinterpret_cast<void*>(static_cast<F1>(&std::exp)));
    jit.register_external_symbol("exp2", reinterpret_cast<void*>(static_cast<F1>(&std::exp2)));
    jit.register_external_symbol("log", reinterpret_cast<void*>(static_cast<F1>(&std::log)));
    jit.register_external_symbol("log2", reinterpret_cast<void*>(static_cast<F1>(&std::log2)));
    jit.register_external_symbol("pow", reinterpret_cast<void*>(static_cast<F2>(&std::pow)));
    jit.register_external_symbol("sqrt", reinterpret_cast<void*>(static_cast<F1>(&std::sqrt)));
    jit.register_external_symbol("fabs", reinterpret_cast<void*>(static_cast<F1>(&std::fabs)));
}

std::vector<brass::Value*> unpackCoreArgs(brass::Builder& b, brass::Value* argsPtr, brass::Value* lensPtr,
                                          const std::vector<JsParamKind>& kinds) {
    std::vector<brass::Value*> out;
    for (size_t i = 0; i < kinds.size(); ++i) {
        const int32_t off = static_cast<int32_t>(i * 8);
        if (kinds[i] == JsParamKind::ScalarF64) {
            out.push_back(b.build_load(brass::Type::f64(), argsPtr, off));
        } else if (kinds[i] == JsParamKind::Int32) {
            out.push_back(b.build_load(brass::Type::i32(), argsPtr, off));
        } else {
            out.push_back(b.build_load(brass::Type::ptr(), argsPtr, off));
            out.push_back(b.build_load(brass::Type::i32(), lensPtr, static_cast<int32_t>(i * 4)));
        }
    }
    return out;
}

}  // namespace

double CompiledJsAd::evalPrimal(const uint64_t* args, const int32_t* lens) const {
    return primalThunk.as<double (*)(const uint64_t*, const int32_t*)>()(args, lens);
}

double CompiledJsAd::evalJvp(const uint64_t* args, const int32_t* lens, const uint64_t* tangents) const {
    return jvpThunk.as<double (*)(const uint64_t*, const int32_t*, const uint64_t*)>()(args, lens, tangents);
}

void CompiledJsAd::evalVjp(const uint64_t* args, const int32_t* lens, double seed, void* const* gradPtrs) const {
    vjpThunk.as<void (*)(const uint64_t*, const int32_t*, double, void* const*)>()(args, lens, seed, gradPtrs);
}

void CompiledJsAd::evalHvp(const uint64_t* args, const int32_t* lens, const uint64_t* tangents,
                           void* const* gradPtrs, void* const* hvpPtrs) const {
    hvpThunk.as<void (*)(const uint64_t*, const int32_t*, const uint64_t*, void* const*, void* const*)>()(
        args, lens, tangents, gradPtrs, hvpPtrs);
}

std::shared_ptr<CompiledJsAd> compileJsAutodiff(std::string_view jsSource, const JsAdOptions& opts) {
    auto res = std::make_shared<CompiledJsAd>();

    // Parse JS function via Bronze's own Lexer + Parser.
    const std::string wrapped = "const __ad_fn = (" + std::string(jsSource) + ");";
    SourceBuffer buf("<bro.ad>", wrapped);
    DiagnosticSink diags;
    Lexer lexer(buf, diags);
    auto tokens = lexer.lex();
    if (diags.hasErrors()) {
        res->error = "bro.ad: lex error in JS function source";
        return res;
    }
    Parser parser(std::move(tokens), diags);
    auto astMod = parser.parseModule("<bro.ad>", true);
    if (!astMod || diags.hasErrors() || astMod->body.empty()) {
        res->error = "bro.ad: parse error in JS function source";
        return res;
    }

    const FunctionExpr* fnExpr = nullptr;
    if (auto* vd = dynamic_cast<const VarDecl*>(astMod->body[0].get())) {
        fnExpr = dynamic_cast<const FunctionExpr*>(vd->init.get());
    }
    if (!fnExpr) {
        res->error = "bro.ad: expected a JavaScript function or arrow function";
        return res;
    }

    const size_t nParams = fnExpr->params.size();
    res->paramNames.reserve(nParams);
    res->paramKinds.reserve(nParams);
    for (size_t i = 0; i < nParams; ++i) {
        if (fnExpr->params[i].name.empty()) {
            res->error = "bro.ad: destructuring parameters are not supported";
            return res;
        }
        res->paramNames.push_back(fnExpr->params[i].name);
        res->paramKinds.push_back(i < opts.paramKinds.size() ? opts.paramKinds[i] : JsParamKind::ScalarF64);
    }

    // Build unboxed Brass MIR module.
    res->module = std::make_unique<brass::Module>("bronze_js_ad");
    brass::Module& mod = *res->module;

    std::vector<brass::Type> coreParamTypes;
    std::vector<size_t> activeCoreIndices;
    for (size_t i = 0; i < nParams; ++i) {
        const size_t coreIdx = coreParamTypes.size();
        if (res->paramKinds[i] == JsParamKind::ScalarF64) {
            coreParamTypes.push_back(brass::Type::f64());
            activeCoreIndices.push_back(coreIdx);
            res->activeParamIndices.push_back(i);
        } else if (res->paramKinds[i] == JsParamKind::Int32) {
            coreParamTypes.push_back(brass::Type::i32());
        } else {
            coreParamTypes.push_back(brass::Type::ptr());
            coreParamTypes.push_back(brass::Type::i32()); // array length
            activeCoreIndices.push_back(coreIdx);
            res->activeParamIndices.push_back(i);
        }
    }

    brass::Function* primalFn = mod.create_function("js_primal", brass::Type::f64(), coreParamTypes);
    JsMirLowerer lowerer(mod);
    lowerer.b.set_function(primalFn);
    brass::BasicBlock* entry = lowerer.b.append_block("entry");
    for (size_t i = 0; i < nParams; ++i) {
        const std::string& nm = res->paramNames[i];
        if (res->paramKinds[i] == JsParamKind::ScalarF64) {
            lowerer.env[nm] = lowerer.b.add_block_param(entry, brass::Type::f64());
        } else if (res->paramKinds[i] == JsParamKind::Int32) {
            lowerer.env[nm] = lowerer.b.add_block_param(entry, brass::Type::i32());
        } else {
            lowerer.env[nm] = lowerer.b.add_block_param(entry, brass::Type::ptr());
            lowerer.arrayLens[nm] = lowerer.b.add_block_param(entry, brass::Type::i32());
            lowerer.arrayKinds[nm] = res->paramKinds[i];
        }
    }
    lowerer.b.position_at_end(entry);
    lowerer.lowerStmts(fnExpr->body);
    if (!lowerer.error.empty()) {
        res->error = lowerer.error;
        return res;
    }
    if (!lowerer.terminated) {
        lowerer.b.build_ret(lowerer.b.build_fconst_f64(0.0));
    }
    primalFn->rebuild_cfg_predecessors();

    // Synthesize JVP and VJP via Brass MIR AD.
    brass::AdConfig adCfg;
    adCfg.active_params = activeCoreIndices;
    adCfg.max_loop_tape_iters = std::max<uint32_t>(opts.maxLoopIters, 1u);
    adCfg.checkpoint_slots = opts.checkpointSlots;
    adCfg.checkpoint_segment_len = std::max<uint32_t>(opts.checkpointSegLen, 1u);
    adCfg.nan_safe_guards = opts.nanSafe;
    adCfg.return_single_grad = false; // uniform grad-pointer convention for all arities
    adCfg.prune_dead_primal = true;

    brass::AdResult jvpRes = brass::build_jvp(mod, *primalFn, adCfg);
    if (!jvpRes.ok) {
        res->error = "bro.ad JVP failed: " + jvpRes.diagnostic;
        return res;
    }
    brass::AdResult vjpRes = brass::build_vjp(mod, *primalFn, adCfg);
    if (!vjpRes.ok) {
        res->error = "bro.ad VJP failed: " + vjpRes.diagnostic;
        return res;
    }

    res->loopCount = vjpRes.loop_count;
    res->revolveLoopsCheckpointed = vjpRes.revolve_loops_checkpointed;
    res->tapeAllocaBytes = vjpRes.tape_alloca_bytes;
    res->prunedDeadInsts = vjpRes.pruned_dead_insts + jvpRes.pruned_dead_insts;

    if (opts.verify) {
        brass::verify::AdVerifyOptions vopts;
        vopts.export_smt2 = opts.exportSmt2;
        auto cert = brass::verify::verify_autodiff(*primalFn, jvpRes.diff_fn, vjpRes.diff_fn, adCfg, vopts);
        res->certificate.ok = cert.all_proven() && !cert.has_counterexample();
        res->certificate.dualityProven = (cert.duality == brass::verify::AdCheckStatus::Proven);
        res->certificate.nanSafe = (cert.nan_safe == brass::verify::AdCheckStatus::Proven);
        res->certificate.raceFree = (cert.race_free == brass::verify::AdCheckStatus::Proven);
        res->certificate.queriesProven = cert.queries_proven;
        res->certificate.dualityMethod = cert.duality_method;
        res->certificate.nanMethod = cert.nan_method;
        res->certificate.smt2 = cert.smt2_duality;
        if (!cert.counterexamples.empty()) {
            res->certificate.diagnostic = cert.counterexamples[0].property + ": " + cert.counterexamples[0].detail;
        }
    }

    brass::Function* hvpCore = nullptr;
    if (opts.compileHvp) {
        brass::AdConfig hvpCfg = adCfg;
        hvpCfg.return_single_grad = false;
        brass::AdResult hvpRes = brass::build_hvp(mod, *primalFn, hvpCfg);
        if (!hvpRes.ok) {
            res->error = "bro.ad HVP failed: " + hvpRes.diagnostic;
            return res;
        }
        hvpCore = hvpRes.diff_fn;
    }

    // Synthesize uniform C-ABI thunks so any arity/mix of scalar + TypedArray calls natively.
    brass::Builder tb(mod);

    // 1. primal_thunk(ptr args, ptr lens) -> f64
    brass::Function* pThunk = mod.create_function("__ad_primal_thunk", brass::Type::f64(), {brass::Type::ptr(), brass::Type::ptr()});
    tb.set_function(pThunk);
    {
        brass::BasicBlock* e = tb.append_block("entry");
        brass::Value* aPtr = tb.add_block_param(e, brass::Type::ptr());
        brass::Value* lPtr = tb.add_block_param(e, brass::Type::ptr());
        tb.position_at_end(e);
        auto cargs = unpackCoreArgs(tb, aPtr, lPtr, res->paramKinds);
        tb.build_ret(tb.build_call(primalFn->name(), brass::Type::f64(), cargs));
    }
    pThunk->rebuild_cfg_predecessors();

    // 2. jvp_thunk(ptr args, ptr lens, ptr tangents) -> f64
    brass::Function* jThunk = mod.create_function("__ad_jvp_thunk", brass::Type::f64(),
                                                  {brass::Type::ptr(), brass::Type::ptr(), brass::Type::ptr()});
    tb.set_function(jThunk);
    {
        brass::BasicBlock* e = tb.append_block("entry");
        brass::Value* aPtr = tb.add_block_param(e, brass::Type::ptr());
        brass::Value* lPtr = tb.add_block_param(e, brass::Type::ptr());
        brass::Value* tPtr = tb.add_block_param(e, brass::Type::ptr());
        tb.position_at_end(e);
        auto cargs = unpackCoreArgs(tb, aPtr, lPtr, res->paramKinds);
        for (size_t k = 0; k < res->activeParamIndices.size(); ++k) {
            const size_t pi = res->activeParamIndices[k];
            const int32_t off = static_cast<int32_t>(k * 8);
            if (res->paramKinds[pi] == JsParamKind::ScalarF64) {
                cargs.push_back(tb.build_load(brass::Type::f64(), tPtr, off));
            } else {
                cargs.push_back(tb.build_load(brass::Type::ptr(), tPtr, off));
            }
        }
        tb.build_ret(tb.build_call(jvpRes.diff_fn->name(), brass::Type::f64(), cargs));
    }
    jThunk->rebuild_cfg_predecessors();

    // 3. vjp_thunk(ptr args, ptr lens, f64 seed, ptr gradPtrs) -> void
    brass::Function* vThunk = mod.create_function(
        "__ad_vjp_thunk", brass::Type::void_type(),
        {brass::Type::ptr(), brass::Type::ptr(), brass::Type::f64(), brass::Type::ptr()});
    tb.set_function(vThunk);
    {
        brass::BasicBlock* e = tb.append_block("entry");
        brass::Value* aPtr = tb.add_block_param(e, brass::Type::ptr());
        brass::Value* lPtr = tb.add_block_param(e, brass::Type::ptr());
        brass::Value* seed = tb.add_block_param(e, brass::Type::f64());
        brass::Value* gPtrs = tb.add_block_param(e, brass::Type::ptr());
        tb.position_at_end(e);
        auto cargs = unpackCoreArgs(tb, aPtr, lPtr, res->paramKinds);
        cargs.push_back(seed);
        for (size_t k = 0; k < res->activeParamIndices.size(); ++k) {
            cargs.push_back(tb.build_load(brass::Type::ptr(), gPtrs, static_cast<int32_t>(k * 8)));
        }
        tb.build_call(vjpRes.diff_fn->name(), brass::Type::void_type(), cargs);
        tb.build_ret_void();
    }
    vThunk->rebuild_cfg_predecessors();

    // 4. Optional hvp_thunk(ptr args, ptr lens, ptr tangents, ptr gradPtrs, ptr hvpPtrs) -> void
    brass::Function* hThunk = nullptr;
    if (hvpCore) {
        hThunk = mod.create_function(
            "__ad_hvp_thunk", brass::Type::void_type(),
            {brass::Type::ptr(), brass::Type::ptr(), brass::Type::ptr(), brass::Type::ptr(), brass::Type::ptr()});
        tb.set_function(hThunk);
        brass::BasicBlock* e = tb.append_block("entry");
        brass::Value* aPtr = tb.add_block_param(e, brass::Type::ptr());
        brass::Value* lPtr = tb.add_block_param(e, brass::Type::ptr());
        brass::Value* tPtr = tb.add_block_param(e, brass::Type::ptr());
        brass::Value* gPtrs = tb.add_block_param(e, brass::Type::ptr());
        brass::Value* hPtrs = tb.add_block_param(e, brass::Type::ptr());
        tb.position_at_end(e);
        auto cargs = unpackCoreArgs(tb, aPtr, lPtr, res->paramKinds);
        cargs.push_back(tb.build_fconst_f64(1.0)); // adj_ret seed
        if (hvpCore->return_type() == brass::Type::f64()) {
            // Single scalar param: build_hvp returns d(df/dx) directly!
            cargs.push_back(tb.build_load(brass::Type::f64(), tPtr, 0));
            brass::Value* hv = tb.build_call(hvpCore->name(), brass::Type::f64(), cargs);
            brass::Value* hp0 = tb.build_load(brass::Type::ptr(), hPtrs, 0);
            tb.build_store(brass::Type::f64(), hp0, 0, hv);
        } else {
            for (size_t k = 0; k < res->activeParamIndices.size(); ++k) {
                cargs.push_back(tb.build_load(brass::Type::ptr(), gPtrs, static_cast<int32_t>(k * 8)));
            }
            for (size_t k = 0; k < res->activeParamIndices.size(); ++k) {
                const size_t pi = res->activeParamIndices[k];
                const int32_t off = static_cast<int32_t>(k * 8);
                cargs.push_back(res->paramKinds[pi] == JsParamKind::ScalarF64
                                    ? tb.build_load(brass::Type::f64(), tPtr, off)
                                    : tb.build_load(brass::Type::ptr(), tPtr, off));
            }
            for (size_t k = 0; k < res->activeParamIndices.size(); ++k) {
                cargs.push_back(tb.build_load(brass::Type::ptr(), hPtrs, static_cast<int32_t>(k * 8)));
            }
            tb.build_call(hvpCore->name(), brass::Type::void_type(), cargs);
        }
        tb.build_ret_void();
        hThunk->rebuild_cfg_predecessors();
    }

    // Compile all functions in the module via KernelJit (linking internal callees & helpers)!
    res->jit = std::make_unique<brass::codegen::KernelJit>();
    registerLibmSymbols(*res->jit);
    res->primalThunk = res->jit->compile(mod, "__ad_primal_thunk");
    res->jvpThunk = res->jit->compile(mod, "__ad_jvp_thunk");
    res->vjpThunk = res->jit->compile(mod, "__ad_vjp_thunk");
    if (hThunk) res->hvpThunk = res->jit->compile(mod, "__ad_hvp_thunk");

    if (!res->primalThunk.is_valid() || !res->jvpThunk.is_valid() || !res->vjpThunk.is_valid() ||
        (hThunk && !res->hvpThunk.is_valid())) {
        res->error = "bro.ad: KernelJit compilation failed";
        return res;
    }

    res->ok = true;
    return res;
}

}  // namespace bronze::autodiff
