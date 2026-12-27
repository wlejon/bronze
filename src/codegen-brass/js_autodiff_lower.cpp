#include "codegen-brass/js_autodiff_internal.h"
#include "ast/ast.h"

#include <cmath>

namespace bronze::autodiff::detail {

namespace {

void scanReturnDims(const std::vector<StmtPtr>& stmts, bool& sawScalar, size_t& vecDim, std::string& errOut) {
    for (const auto& s : stmts) {
        if (!s || !errOut.empty()) return;
        if (auto* ret = ast::exactAs<const ReturnStmt*>(s.get())) {
            if (auto* arr = ast::exactAs<const ArrayLit*>(ret->value.get())) {
                if (arr->elements.empty()) {
                    errOut = "bro.ad: empty array return [] is not supported";
                    return;
                }
                if (vecDim == 0) vecDim = arr->elements.size();
                else if (vecDim != arr->elements.size()) {
                    errOut = "bro.ad: inconsistent vector return lengths across return statements";
                    return;
                }
            } else {
                sawScalar = true;
            }
        } else if (auto* blk = ast::exactAs<const BlockStmt*>(s.get())) {
            scanReturnDims(blk->stmts, sawScalar, vecDim, errOut);
        } else if (auto* ifs = ast::exactAs<const IfStmt*>(s.get())) {
            scanReturnDims(ifs->thenBody, sawScalar, vecDim, errOut);
            scanReturnDims(ifs->elseBody, sawScalar, vecDim, errOut);
        } else if (auto* ws = ast::exactAs<const WhileStmt*>(s.get())) {
            scanReturnDims(ws->body, sawScalar, vecDim, errOut);
        } else if (auto* fs = ast::exactAs<const ForStmt*>(s.get())) {
            scanReturnDims(fs->body, sawScalar, vecDim, errOut);
        }
    }
}

}  // namespace

size_t detectArrayLiteralReturnDim(const std::vector<StmtPtr>& stmts, std::string& errOut) {
    bool sawScalar = false;
    size_t vecDim = 0;
    scanReturnDims(stmts, sawScalar, vecDim, errOut);
    if (!errOut.empty()) return 0;
    if (vecDim > 0 && sawScalar) {
        errOut = "bro.ad: function mixes scalar and array-literal returns";
        return 0;
    }
    return vecDim;
}

void collectAssignedInExpr(const Expr* e, std::set<std::string>& out) {
    if (!e) return;
    if (auto* u = ast::exactAs<const Unary*>(e)) {
        if (u->op == UnaryOp::PreInc || u->op == UnaryOp::PreDec ||
            u->op == UnaryOp::PostInc || u->op == UnaryOp::PostDec) {
            if (auto* id = ast::exactAs<const Ident*>(u->operand.get())) out.insert(id->name);
        }
        collectAssignedInExpr(u->operand.get(), out);
    } else if (auto* b = ast::exactAs<const Binary*>(e)) {
        if (isAssignOp(b->op)) {
            if (auto* id = ast::exactAs<const Ident*>(b->lhs.get())) out.insert(id->name);
        }
        collectAssignedInExpr(b->lhs.get(), out);
        collectAssignedInExpr(b->rhs.get(), out);
    } else if (auto* t = ast::exactAs<const Ternary*>(e)) {
        collectAssignedInExpr(t->condition.get(), out);
        collectAssignedInExpr(t->thenExpr.get(), out);
        collectAssignedInExpr(t->elseExpr.get(), out);
    } else if (auto* c = ast::exactAs<const Call*>(e)) {
        for (const auto& a : c->args) collectAssignedInExpr(a.get(), out);
    } else if (auto* idx = ast::exactAs<const IndexAccess*>(e)) {
        collectAssignedInExpr(idx->object.get(), out);
        collectAssignedInExpr(idx->index.get(), out);
    } else if (auto* arr = ast::exactAs<const ArrayLit*>(e)) {
        for (const auto& el : arr->elements) collectAssignedInExpr(el.get(), out);
    }
}

void collectAssignedInStmts(const std::vector<StmtPtr>& stmts, std::set<std::string>& out) {
    for (const auto& s : stmts) {
        if (!s) continue;
        if (auto* es = ast::exactAs<const ExprStmt*>(s.get())) {
            collectAssignedInExpr(es->expr.get(), out);
        } else if (auto* vd = ast::exactAs<const VarDecl*>(s.get())) {
            collectAssignedInExpr(vd->init.get(), out);
        } else if (auto* bs = ast::exactAs<const BlockStmt*>(s.get())) {
            collectAssignedInStmts(bs->stmts, out);
        } else if (auto* ifs = ast::exactAs<const IfStmt*>(s.get())) {
            collectAssignedInExpr(ifs->condition.get(), out);
            collectAssignedInStmts(ifs->thenBody, out);
            collectAssignedInStmts(ifs->elseBody, out);
        } else if (auto* ws = ast::exactAs<const WhileStmt*>(s.get())) {
            collectAssignedInExpr(ws->condition.get(), out);
            collectAssignedInStmts(ws->body, out);
        } else if (auto* fs = ast::exactAs<const ForStmt*>(s.get())) {
            collectAssignedInStmts(fs->init, out);
            collectAssignedInExpr(fs->condition.get(), out);
            collectAssignedInExpr(fs->update.get(), out);
            collectAssignedInStmts(fs->body, out);
        } else if (auto* rs = ast::exactAs<const ReturnStmt*>(s.get())) {
            collectAssignedInExpr(rs->value.get(), out);
        }
    }
}

brass::BasicBlock* JsMirLowerer::makeBlock(std::string_view name) {
    brass::BasicBlock* prev = b.current_block();
    brass::BasicBlock* bb = b.append_block(name);
    if (prev) b.position_at_end(prev);
    return bb;
}

brass::Value* JsMirLowerer::ensureF64(brass::Value* v) {
    if (!v) return b.build_fconst_f64(0.0);
    if (v->type() == brass::Type::f64()) return v;
    if (v->type() == brass::Type::f32()) return b.build_fpext_f64_f32(v);
    if (v->type() == brass::Type::i32()) return b.build_sitofp_f64_i32(v);
    if (v->type() == brass::Type::i64()) return b.build_sitofp_f64_i64(v);
    return v;
}

brass::Value* JsMirLowerer::ensureI32(brass::Value* v) {
    if (!v) return b.build_iconst_i32(0);
    if (v->type() == brass::Type::i32()) return v;
    if (v->type() == brass::Type::f64()) return b.build_fptosi_i32(v);
    if (v->type() == brass::Type::f32()) return b.build_fptosi_i32_f32(v);
    return v;
}

brass::Value* JsMirLowerer::ensureBool(brass::Value* v) {
    if (!v) return b.build_eq(b.build_iconst_i32(0), b.build_iconst_i32(1));
    if (v->type() == brass::Type::f64()) return b.build_ne(v, b.build_fconst_f64(0.0));
    if (v->type() == brass::Type::i32()) return b.build_ne(v, b.build_iconst_i32(0));
    return b.build_ne(ensureF64(v), b.build_fconst_f64(0.0));
}

brass::Value* JsMirLowerer::callLibm(std::string_view sym, std::initializer_list<brass::Value*> args) {
    if (!mod.has_external_symbol(sym)) mod.add_external_symbol(sym);
    return b.build_call(sym, brass::Type::f64(), args);
}

brass::Value* JsMirLowerer::lowerExpr(const Expr* e) {
    if (!e || !error.empty()) return nullptr;
    if (auto* num = ast::exactAs<const NumberLit*>(e)) {
        return b.build_fconst_f64(num->value);
    }
    if (auto* bl = ast::exactAs<const BoolLit*>(e)) {
        return b.build_iconst_i32(bl->value ? 1 : 0);
    }
    if (auto* id = ast::exactAs<const Ident*>(e)) {
        auto it = env.find(id->name);
        if (it == env.end()) {
            error = "bro.ad: unknown identifier '" + id->name + "' (closed-over captures must be passed as parameters)";
            return nullptr;
        }
        return it->second;
    }
    if (auto* mem = ast::exactAs<const MemberAccess*>(e)) {
        if (auto* objId = ast::exactAs<const Ident*>(mem->object.get())) {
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
    if (auto* idx = ast::exactAs<const IndexAccess*>(e)) {
        auto* objId = ast::exactAs<const Ident*>(idx->object.get());
        if (!objId || !arrayKinds.count(objId->name)) {
            error = "bro.ad: index access only supported on TypedArray parameters";
            return nullptr;
        }
        brass::Value* ptr = env[objId->name];
        brass::Value* iv = ensureI32(lowerExpr(idx->index.get()));
        if (!error.empty()) return nullptr;
        const JsParamKind pk = arrayKinds[objId->name];
        if (pk == JsParamKind::Float64Array || pk == JsParamKind::OutFloat64Array) {
            return b.build_load_indexed(brass::Type::f64(), ptr, iv, 8, 0);
        }
        brass::Value* f32v = b.build_load_indexed(brass::Type::f32(), ptr, iv, 4, 0);
        return b.build_fpext_f64_f32(f32v);
    }
    if (auto* un = ast::exactAs<const Unary*>(e)) {
        if (un->op == UnaryOp::PreInc || un->op == UnaryOp::PostInc ||
            un->op == UnaryOp::PreDec || un->op == UnaryOp::PostDec) {
            auto* id = ast::exactAs<const Ident*>(un->operand.get());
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
    if (auto* bin = ast::exactAs<const Binary*>(e)) {
        if (isAssignOp(bin->op)) {
            // Support indexed store into OutFloat64Array: `out[i] = expr` / `out[i] += expr`
            if (auto* idx = ast::exactAs<const IndexAccess*>(bin->lhs.get())) {
                auto* objId = ast::exactAs<const Ident*>(idx->object.get());
                if (!objId || !arrayKinds.count(objId->name) ||
                    arrayKinds[objId->name] != JsParamKind::OutFloat64Array) {
                    error = "bro.ad: indexed assignment only supported on output Float64Array parameters ('out:f64[]')";
                    return nullptr;
                }
                brass::Value* ptr = env[objId->name];
                brass::Value* iv = ensureI32(lowerExpr(idx->index.get()));
                brass::Value* rhs = ensureF64(lowerExpr(bin->rhs.get()));
                if (!error.empty()) return nullptr;
                brass::Value* val = rhs;
                if (bin->op != BinaryOp::Assign) {
                    brass::Value* cur = b.build_load_indexed(brass::Type::f64(), ptr, iv, 8, 0);
                    if (bin->op == BinaryOp::PlusAssign) val = b.build_add(cur, rhs);
                    else if (bin->op == BinaryOp::MinusAssign) val = b.build_sub(cur, rhs);
                    else if (bin->op == BinaryOp::StarAssign) val = b.build_mul(cur, rhs);
                    else if (bin->op == BinaryOp::SlashAssign) val = b.build_sdiv(cur, rhs);
                    else { error = "bro.ad: unsupported compound indexed assignment"; return nullptr; }
                }
                b.build_store_indexed(brass::Type::f64(), ptr, iv, 8, 0, val);
                return val;
            }
            auto* id = ast::exactAs<const Ident*>(bin->lhs.get());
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
    if (auto* ter = ast::exactAs<const Ternary*>(e)) {
        brass::Value* c = ensureBool(lowerExpr(ter->condition.get()));
        brass::Value* tv = ensureF64(lowerExpr(ter->thenExpr.get()));
        brass::Value* fv = ensureF64(lowerExpr(ter->elseExpr.get()));
        if (!error.empty()) return nullptr;
        return b.build_select(c, tv, fv);
    }
    if (auto* call = ast::exactAs<const Call*>(e)) {
        if (auto* mem = ast::exactAs<const MemberAccess*>(call->callee.get())) {
            if (auto* objId = ast::exactAs<const Ident*>(mem->object.get()); objId && objId->name == "Math") {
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
        if (auto* cid = ast::exactAs<const Ident*>(call->callee.get())) {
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

void JsMirLowerer::lowerStmts(const std::vector<StmtPtr>& stmts) {
    for (const auto& s : stmts) {
        if (!s || terminated || !error.empty()) break;
        lowerStmt(s.get());
    }
}

void JsMirLowerer::lowerStmt(const Stmt* s) {
    if (!s || terminated || !error.empty()) return;
    if (auto* blk = ast::exactAs<const BlockStmt*>(s)) {
        lowerStmts(blk->stmts);
        return;
    }
    if (auto* vd = ast::exactAs<const VarDecl*>(s)) {
        if (vd->name.empty()) { error = "bro.ad: destructuring declarations not supported"; return; }
        brass::Value* init = vd->init ? lowerExpr(vd->init.get()) : b.build_fconst_f64(0.0);
        if (!error.empty()) return;
        env[vd->name] = init;
        return;
    }
    if (auto* es = ast::exactAs<const ExprStmt*>(s)) {
        lowerExpr(es->expr.get());
        return;
    }
    if (auto* ret = ast::exactAs<const ReturnStmt*>(s)) {
        if (hiddenOutPtr != nullptr) {
            auto* arr = ast::exactAs<const ArrayLit*>(ret->value.get());
            if (!arr || arr->elements.size() != expectedVecOutDim) {
                error = "bro.ad: expected array-literal return of length " + std::to_string(expectedVecOutDim);
                return;
            }
            for (size_t k = 0; k < arr->elements.size(); ++k) {
                brass::Value* ek = ensureF64(lowerExpr(arr->elements[k].get()));
                if (!error.empty()) return;
                b.build_store(brass::Type::f64(), hiddenOutPtr, static_cast<int32_t>(k * 8), ek);
            }
            b.build_ret_void();
            terminated = true;
            return;
        }
        if (b.current_function()->return_type() == brass::Type::void_type()) {
            if (ret->value) lowerExpr(ret->value.get());
            b.build_ret_void();
            terminated = true;
            return;
        }
        brass::Value* rv = ret->value ? ensureF64(lowerExpr(ret->value.get())) : b.build_fconst_f64(0.0);
        if (!error.empty()) return;
        b.build_ret(rv);
        terminated = true;
        return;
    }
    if (auto* fnDecl = ast::exactAs<const FunctionDecl*>(s)) {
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
    if (auto* ifs = ast::exactAs<const IfStmt*>(s)) {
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
    if (auto* fs = ast::exactAs<const ForStmt*>(s)) {
        for (const auto& initS : fs->init) {
            if (auto* vd = ast::exactAs<const VarDecl*>(initS.get())) {
                if (auto* nl = ast::exactAs<const NumberLit*>(vd->init.get());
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
    if (auto* ws = ast::exactAs<const WhileStmt*>(s)) {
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

}  // namespace bronze::autodiff::detail
