// Small shared helpers every other lowering unit leans on: the interned key
// table, block creation and instruction emission, the box/unbox coercions, and
// JS truthiness.

#include <string>
#include <unordered_set>
#include <vector>

#include "lower/lowerer.h"
#include "ast/ast.h"
#include "types/walk.h"

namespace bronze::lower {

std::string Lowerer::sourceSpelling(const std::string& bindingName) {
    // `mod<digits>.<name>`: a `.` cannot occur in an identifier, so a binding
    // name holding one is a linker rename and never a name the source wrote.
    if (bindingName.size() < 5 || bindingName.compare(0, 3, "mod") != 0) return bindingName;
    size_t i = 3;
    while (i < bindingName.size() && bindingName[i] >= '0' && bindingName[i] <= '9') ++i;
    if (i == 3 || i >= bindingName.size() || bindingName[i] != '.') return bindingName;
    return bindingName.substr(i + 1);
}

// 10.2.2 CreateDynamicFunction's table, read the other way round: which of the
// forms gets [[Construct]], and which gets an own `prototype`.
//
// The two answers are NOT the same question, and the generator forms are why.
// `function* g() {}` has a `prototype` — the object every generator it makes
// inherits from (27.5.1) — and is not a constructor: `new g()` is a TypeError.
// An ASYNC function has neither, and an async GENERATOR has the prototype
// again. A method, an accessor and an arrow have neither whatever else is true
// of them, because 15.4.4 and 15.3.4 build them with no `prototype` step at
// all.
uint32_t functionObjectFlags(ast::FunctionKind kind, bool isGenerator, bool isAsync) {
    uint32_t flags = 0;
    if (isGenerator) flags |= BRONZE_ABI_FN_FLAG_GENERATOR;
    if (isAsync) flags |= BRONZE_ABI_FN_FLAG_ASYNC;
    const bool ordinaryForm =
        kind == ast::FunctionKind::Normal || kind == ast::FunctionKind::ClassConstructor;
    if (kind == ast::FunctionKind::ClassConstructor) flags |= BRONZE_ABI_FN_FLAG_CLASS_CTOR;
    // A generator's prototype is not the constructor's: it is the object its
    // generator instances inherit from, which is why the two bits part company
    // here and nowhere else.
    if (isGenerator || (ordinaryForm && !isAsync)) flags |= BRONZE_ABI_FN_FLAG_PROTOTYPE;
    if (ordinaryForm && !isGenerator && !isAsync) flags |= BRONZE_ABI_FN_FLAG_CONSTRUCT;
    return flags;
}

namespace {

class ThisPropNameCollector final : public types::Walker {
public:
    explicit ThisPropNameCollector(std::unordered_set<std::string>& out) : out_(out) {}

    void visit(const ast::FunctionExpr& n) override {
        if (n.isArrow) Walker::visit(n);
    }
    void visit(const ast::FunctionDecl&) override {}
    void visit(const ast::ClassDecl&) override {}
    void visit(const ast::ClassExpr&) override {}

    void visit(const ast::Binary& n) override {
        if (ast::isAssignOp(n.op)) recordMember(n.lhs.get());
        Walker::visit(n);
    }

    void visit(const ast::Unary& n) override {
        if (n.op == ast::UnaryOp::PreInc || n.op == ast::UnaryOp::PreDec ||
            n.op == ast::UnaryOp::PostInc || n.op == ast::UnaryOp::PostDec) {
            recordMember(n.operand.get());
        }
        Walker::visit(n);
    }

private:
    void recordMember(const ast::Expr* expr) {
        const auto* m = ast::exactAs<const ast::MemberAccess*>(expr);
        if (m == nullptr || m->isPrivate || m->property.empty()) return;
        if (ast::exactAs<const ast::ThisExpr*>(m->object.get()) != nullptr) {
            out_.insert(m->property);
        }
    }

    std::unordered_set<std::string>& out_;
};

}  // namespace

void collectThisPropNames(const std::vector<ast::StmtPtr>& body,
                          std::unordered_set<std::string>& out) {
    ThisPropNameCollector collector(out);
    collector.walkList(body);
}

// The globals bronze provides, resolved by name because there is no global
// object to look them up in. The builtin list is closed: a free identifier
// that is not on it stays a compile error, so adding a builtin is a
// deliberate act here and never a program silently reading `undefined` at
// runtime. `hostGlobals_` is the one sanctioned opening in that fence — names
// a `--host-globals` manifest admitted, still a deliberate act, just the
// host's rather than this file's: the manifest is the host PROMISING the
// runtime registry will hold the value (host_globals.h), so the name resolves
// to the same `global.get` a builtin does.
bool Lowerer::isProvidedGlobal(const std::string& name) const {
    if (hostGlobals_.contains(name)) return true;
    // The Error constructors are globals for the same reason `Math` is: a free
    // identifier lowering can resolve, rather than a diagnosed unknown name.
    // They are also what the runtime raises its own spec'd TypeErrors with, so
    // a `catch` cannot tell a bronze-raised error from a hand-written one.
    // `Object` joined the list once it had more than one member: `Object.keys`
    // was recognized at the CALL, which is an answer that does not survive a
    // second member — `assign`, `defineProperty` and the rest would each need
    // their own IL op and arity check here. The `Object.keys` recognition stays
    // as a fast path over the same runtime function. `ReferenceError` is on the
    // list because bronze RAISES one: a program that catches what an
    // unresolvable name throws must be able to name its class, exactly as it
    // can for the TypeErrors the runtime raises.
    //
    // The four global function properties of 19.2 are here rather than
    // recognized at the call, for the reason `Math` was: `arr.map(parseFloat)`
    // is ordinary JS and a call-site recognition cannot express it. Each is
    // interned by code pointer, so `parseInt === Number.parseInt` — which is
    // what 21.1.2.13's "same function object" says.
    //
    // `ArrayBuffer` and the nine views joined when typed arrays landed. They
    // were reachable before only through a `new` that lowering recognised by
    // name, which is not the same thing as a value: `switch
    // (array.constructor)` and `{ Float32Array: Float32Array }` both need the
    // constructor OBJECT, and `new source.array.constructor(...)` needs it
    // reached through a member expression that no name recognition can see.
    // Putting them here deletes the special case rather than adding to it.
    //
    // `Array`, `String` and `Boolean` joined later, through exactly the
    // mechanism the line above describes — the list, an interned function
    // object, and no special case anywhere — and `WeakMap` / `WeakSet` joined
    // beside `Map` and `Set` the same way. `Function` joined as the global
    // constructor and namespace holding `Function.prototype` (dynamic compilation
    // from string source remains diagnosed by name at run time).
    // `Promise` joined with async/await: an async function RETURNS one, so a
    // program must be able to name the class it is handed — `Promise.all`,
    // `p instanceof Promise` — the same obligation the Error classes state.
    // `AggregateError` rides beside the Error constructors because
    // `Promise.any` raises one, and what bronze raises a program can catch by
    // name.
    return name == "Math" || name == "Object" || name == "Number" || name == "JSON" ||
           name == "Array" || name == "String" || name == "Boolean" ||
           name == "Symbol" || name == "BigInt" || name == "RegExp" || name == "Promise" ||
           name == "Map" || name == "Set" || name == "WeakMap" || name == "WeakSet" ||
           // `WeakRef` and `FinalizationRegistry` (26.1, 26.2). Both are
           // FEATURE-DETECTED far more often than they are used — a library
           // writes `typeof WeakRef === 'function' ? cacheWeakly() :
           // cacheStrongly()` — so the NAME has to resolve to a value even in a
           // program that never constructs one.
           name == "WeakRef" || name == "FinalizationRegistry" ||
           name == "Error" || name == "TypeError" || name == "AggregateError" ||
           name == "RangeError" || name == "SyntaxError" || name == "ReferenceError" ||
           name == "isNaN" || name == "isFinite" || name == "parseInt" || name == "parseFloat" ||
           name == "ArrayBuffer" || name == "Int8Array" || name == "Uint8Array" ||
           name == "Uint8ClampedArray" || name == "Int16Array" || name == "Uint16Array" ||
           name == "Int32Array" || name == "Uint32Array" || name == "Float32Array" ||
           name == "Float64Array" || name == "DataView" || name == "Function" ||
           // The three views 23.2 has that bronze had not built: half-precision
           // floats, and the two whose elements are BigInts rather than Numbers.
           name == "Float16Array" || name == "BigInt64Array" ||
           name == "BigUint64Array" ||
           // 25.2 and 25.4. bronze runs one agent, so the memory a
           // SharedArrayBuffer names is shared with nobody and every `Atomics`
           // operation is an ordinary access — the surface is real, the three
           // operations that need a second agent are named refusals.
           name == "SharedArrayBuffer" || name == "Atomics" ||
           name == "globalThis" || name == "Proxy" || name == "URIError" || name == "EvalError" ||
           name == "Reflect" || name == "Date" || name == "Intl" || name == "Temporal" ||
           name == "WebAssembly" || name == "encodeURI" ||
           name == "encodeURIComponent" || name == "decodeURI" ||
           name == "decodeURIComponent" ||
           // Annex B B.2.1. Normative for a web browser, and bronze's target is
           // browser code, so a program that escapes a string the old way
           // compiles rather than warning about a missing global.
           name == "escape" || name == "unescape" ||
           // %Iterator% (27.1.3). A program reaches the helper methods through
           // any iterator it holds, but the CONSTRUCTOR is what
           // `Iterator.from(x)` and `x instanceof Iterator` need to name.
           name == "Iterator" ||
           // 19.2.1. A real global function object whose body delegates to the
           // host's DynamicEvalHost, or refuses with a catchable TypeError
           // without one — `Function`'s arrangement exactly
           // (builtin_function.cpp). Providing the NAME is what makes
           // `typeof eval` truthful and the indirect spelling
           // (`const e = eval; e(src)`) a call on the same object; both
           // spellings get the indirect (global-environment) semantics, which
           // is why lowerCall warns on a syntactically direct use.
           name == "eval" ||
           // W3C hr-time-3. Not ECMA-262, but normative for a browser and
           // therefore for browser code: three.js picks its clock with
           // `typeof performance === 'undefined' ? Date : performance`, and
           // pixi calls `performance.now()` with no fallback at all.
           name == "performance" || name == "console" || name == "Blob" || name == "File" ||
           name == "FormData" || name == "Request" || name == "Response" ||
           name == "TextEncoder" || name == "TextDecoder" || name == "TextEncoderStream" ||
           name == "TextDecoderStream" || name == "btoa" || name == "atob" ||
           name == "queueMicrotask" || name == "setTimeout" || name == "clearTimeout" ||
           name == "setInterval" || name == "clearInterval" || name == "DOMException" ||
           name == "AbortController" || name == "AbortSignal" || name == "structuredClone" ||
           name == "ReadableStream" || name == "ReadableStreamDefaultReader" ||
           name == "ReadableStreamDefaultController" || name == "WritableStream" ||
           name == "WritableStreamDefaultWriter" || name == "WritableStreamDefaultController" ||
           name == "TransformStream" || name == "TransformStreamDefaultController" ||
           name == "CompressionStream" || name == "DecompressionStream" || name == "URL" ||
           name == "URLSearchParams" || name == "Event" || name == "CustomEvent" ||
           name == "EventTarget" || name == "MessageEvent" || name == "MessagePort" ||
           name == "MessageChannel" || name == "BroadcastChannel" || name == "Headers" ||
           name == "Crypto" || name == "CryptoKey" || name == "SubtleCrypto" || name == "crypto" ||
           // The linker's two module-registry intrinsics
           // (runtime/module_registry.h). No program writes either name — the
           // `__bronze_` prefix is the compiler's, like the synthetic entry
           // symbols — and they are on the list rather than recognized at the
           // call because the generated source calls them as ordinary
           // functions, which is what keeps `modules/link.cpp` generating
           // SOURCE rather than hand-built AST.
           name == "__bronze_module_publish" || name == "__bronze_module_ran" || name == "__bronze_module_lookup" ||
           name == "__bronze_module_ready" ||
           // What a `with` statement's names ask of its object
           // (runtime/with_scope.h), called the same way.
           name == "__bronze_with_object" || name == "__bronze_with_has" ||
           name == "__bronze_with_find" || name == "__bronze_with_bind" || name == "__bronze_with_kept" ||
           // And a direct eval's (runtime/eval_scope.h).
           name == "__bronze_direct_eval" || name == "__bronze_eval_caller" || name == "__bronze_eval_key" ||
           name == "__bronze_eval_declare" ||
           // Names a function by a computed key (runtime/function_naming.h).
           name == "__bronze_name_function" ||
           // A classic script's calls to the realm's script scope
           // (runtime/script_scope.h).
           name == "__bronze_script_declare" || name == "__bronze_script_const" ||
           name == "__bronze_script_let";
}

// The `file:` URL of one module of the graph, for `import.meta.url`
// (16.2.1.10). The SourceSet holds each module's path as its generic (forward
// slash) form, so the only work here is the scheme and the leading slash a
// Windows drive letter needs: "file:///D:/x/main.js" against
// "file:///home/x/main.js".
//
// A build with no SourceSet has no path to name — `bronze il` used to be such
// a build and an embedder could be — so the fallback is the bare scheme rather
// than a fabricated path: "file:///" is honestly empty where a made-up file
// name would be a lie a program could read. The rule is spelled here so the
// callers of `lowerModule` cannot answer differently.
std::string Lowerer::moduleUrl(uint16_t fileId) const {
    if (!sources_ || fileId >= sources_->size()) return "file:///";
    std::string path(sources_->at(fileId).name());
    if (path.empty()) return "file:///";
    return path.front() == '/' ? "file://" + path : "file:///" + path;
}

uint32_t Lowerer::getKeyConstantIndex(const std::string& key) {
    auto it = keyConstants_.find(key);
    if (it != keyConstants_.end()) return it->second;
    uint32_t idx = static_cast<uint32_t>(keyConstants_.size());
    keyConstants_[key] = idx;
    // The index -> string direction, kept as it is handed out rather than
    // rebuilt from the map at the end of lowering. Something DURING lowering
    // needs it — the static-slot decision has to ask the class layout where a
    // key sits, and it holds an index — and the module's own vector is not
    // filled until every body is done.
    keyStrings_.push_back(key);
    return idx;
}

il::BlockId Lowerer::createBlock(il::Function& ilFn) {
    il::BlockId id = static_cast<il::BlockId>(ilFn.blocks.size());
    // Every block made inside a `try` names that try's handler, and the backend
    // points the block's unwind edges at it. It is stamped here, at creation, rather
    // than set by each construct: a handler that had to be assigned by hand
    // would be forgotten by exactly the construct that most needs it.
    ilFn.blocks.push_back(il::Block{.id = id, .handler = currentHandler_});
    return id;
}

void Lowerer::setCurrentBlock(size_t blockIdx) {
    currentBlockIdx_ = blockIdx;
}

Span Lowerer::nameSpan(const ast::Expr& e) {
    if (const auto* call = ast::exactAs<const ast::Call*>(&e); call && call->callee) return nameSpan(*call->callee);
    const auto* member = ast::exactAs<const ast::MemberAccess*>(&e);
    if (!member || e.span.end < member->property.length()) return e.span;
    return Span{static_cast<uint32_t>(e.span.end - member->property.length()), e.span.end, e.span.file};
}

void Lowerer::emitInst(il::Function& ilFn, const il::Instruction& inst) {
    if (currentBlockIdx_ >= ilFn.blocks.size()) {
        ilFn.blocks.push_back(il::Block{.id = static_cast<il::BlockId>(currentBlockIdx_)});
    }
    auto& placed = ilFn.blocks[currentBlockIdx_].instructions.emplace_back(inst);
    if (placed.span.begin == 0 && placed.span.end == 0) placed.span = currentStmtSpan_;
}

bool Lowerer::currentBlockIsTerminated(const il::Function& ilFn) const {
    if (currentBlockIdx_ >= ilFn.blocks.size()) return false;
    const auto& insts = ilFn.blocks[currentBlockIdx_].instructions;
    return !insts.empty() && il::isTerminator(insts.back().op);
}

Lowerer::Value Lowerer::boxValueIfNeeded(Value val, il::Function& ilFn) {
    if (val.type == il::Type::Dynamic) return val;
    il::ValueId res = ilFn.valueCount++;
    il::Instruction inst;
    inst.op = il::Op::Box;
    inst.type = il::Type::Dynamic;
    inst.boxType = val.type;
    inst.result = res;
    inst.operands = {val.id};
    emitInst(ilFn, inst);
    return Value{res, il::Type::Dynamic};
}

Lowerer::Value Lowerer::unboxValueIfNeeded(Value val, il::Type targetType, il::Function& ilFn) {
    if (val.type == targetType) return val;
    if (val.type == il::Type::I32 && targetType == il::Type::F64) {
        il::ValueId zeroRes = ilFn.valueCount++;
        il::Instruction zeroInst;
        zeroInst.op = il::Op::ConstI32;
        zeroInst.type = il::Type::I32;
        zeroInst.result = zeroRes;
        zeroInst.immI32 = 0;
        emitInst(ilFn, zeroInst);

        il::ValueId res = ilFn.valueCount++;
        il::Instruction inst;
        inst.op = il::Op::BitOr;
        inst.type = il::Type::F64;
        inst.result = res;
        inst.operands = {val.id, zeroRes};
        emitInst(ilFn, inst);
        return Value{res, il::Type::F64};
    }
    if (val.type == il::Type::Bool && targetType == il::Type::F64) {
        // ToNumber(bool) — route through the boxed form.
        val = boxValueIfNeeded(val, ilFn);
    }
    if (val.type == il::Type::Dynamic) {
        il::ValueId res = ilFn.valueCount++;
        il::Instruction inst;
        inst.op = il::Op::Unbox;
        inst.type = targetType;
        inst.result = res;
        inst.operands = {val.id};
        emitInst(ilFn, inst);
        return Value{res, targetType};
    }
    diags_.error(Span{}, std::string("cannot convert ") + il::typeName(val.type) + " to " +
                             il::typeName(targetType));
    return val;
}

// Combine the pre-read target value with the rhs of a compound assignment.
//
// `x op= y` is `x op y` (13.15.2), so every operator here has to reach the
// SAME instruction its plain binary form reaches — that identity is the whole
// contract of this function, and it is the one that broke: `-=`, `*=`, `/=`
// and `%=` were unboxed to f64 unconditionally on the belief that they are
// "ToNumber on both operands whatever came in". They are ToNumERIC, and a
// BigInt operand takes the other branch, so `x -= 2n` threw out of the unbox
// while `x - 2n` next to it was exact.
//
// `+=` always routes through the dynamic add: JS `+` concatenates as soon as
// either side is a string, and unboxing a string pointer as a double is a
// miscompile, not a pessimisation.
Lowerer::Value Lowerer::emitCompoundCombine(Value cur, Value rhs, ast::BinaryOp binOp,
                                            il::Function& ilFn) {
    if (binOp == ast::BinaryOp::PlusAssign) {
        Value l = boxValueIfNeeded(cur, ilFn);
        Value r = boxValueIfNeeded(rhs, ilFn);
        il::ValueId res = ilFn.valueCount++;
        il::Instruction inst;
        inst.op = il::Op::Add;
        inst.type = il::Type::Dynamic;
        inst.result = res;
        inst.operands = {l.id, r.id};
        emitInst(ilFn, inst);
        return Value{res, il::Type::Dynamic};
    }
    // `&=`, `|=`, `^=`, `<<=`, `>>=`, `>>>=` and `**=` need no proof of
    // NUMBER-ness at all: unlike `+=` above, there is no reading of them under
    // which a string operand concatenates. They still need the boxed/unboxed
    // fork, and they get it inside `emitBitwise` and `emitPow`, which are the
    // same two functions the plain binary forms call.
    const ast::BinaryOp plain = ast::compoundAssignBase(binOp);
    if (const auto bitOp = bitwiseOpFor(plain)) {
        return emitBitwise(*bitOp, cur, rhs, ilFn);
    }
    if (plain == ast::BinaryOp::Exp) {
        return emitPow(cur, rhs, ilFn);
    }
    il::Op op = il::Op::Sub;
    switch (binOp) {
        case ast::BinaryOp::MinusAssign: op = il::Op::Sub; break;
        case ast::BinaryOp::StarAssign: op = il::Op::Mul; break;
        case ast::BinaryOp::SlashAssign: op = il::Op::Div; break;
        case ast::BinaryOp::PercentAssign: op = il::Op::Mod; break;
        default:
            diags_.error(Span{}, "unsupported compound assignment operator");
            return cur;
    }
    // The same fork `lowerBinary` makes, and stated the same way round: a
    // BOXED operand keeps its box and the instruction becomes the dynamic
    // form, whose helper owns ToNumeric, the BigInt algorithm and the mixing
    // TypeError. Only two numeric operands are combined unboxed.
    if (cur.type == il::Type::Dynamic || rhs.type == il::Type::Dynamic) {
        Value l = boxValueIfNeeded(cur, ilFn);
        Value r = boxValueIfNeeded(rhs, ilFn);
        il::ValueId res = ilFn.valueCount++;
        il::Instruction inst;
        inst.op = op;
        inst.type = il::Type::Dynamic;
        inst.result = res;
        inst.operands = {l.id, r.id};
        emitInst(ilFn, inst);
        return Value{res, il::Type::Dynamic};
    }
    Value l = unboxValueIfNeeded(cur, il::Type::F64, ilFn);
    Value r = unboxValueIfNeeded(rhs, il::Type::F64, ilFn);
    il::ValueId res = ilFn.valueCount++;
    il::Instruction inst;
    inst.op = op;
    inst.type = il::Type::F64;
    inst.result = res;
    inst.operands = {l.id, r.id};
    emitInst(ilFn, inst);
    return Value{res, il::Type::F64};
}

// Conform a value flowing along a branch edge to the target block
// parameter's type. Box into dynamic params; unbox out of dynamic
// values (runtime-checked); anything else is a type conflict.
Lowerer::Value Lowerer::coerceToType(Value val, il::Type target, il::Function& ilFn) {
    if (val.type == target) return val;
    if (target == il::Type::Dynamic) return boxValueIfNeeded(val, ilFn);
    return unboxValueIfNeeded(val, target, ilFn);
}

Lowerer::Value Lowerer::lowerCondition(const ast::Expr& expr, il::Function& ilFn) {
    auto valOpt = lowerExpr(expr, ilFn);
    if (!valOpt) return Value{il::kNoValue, il::Type::Bool};
    return lowerConditionFromVal(*valOpt, ilFn);
}

Lowerer::Value Lowerer::lowerConditionFromVal(Value val, il::Function& ilFn) {
    if (val.type == il::Type::Bool) return val;
    if (val.type == il::Type::F64) {
        // Its own op rather than `cmp.ne %val, 0`: ToBoolean of a number is
        // false for NaN, while `!==` must answer true for `NaN !== NaN`. The
        // two questions have the same shape and opposite answers at NaN.
        il::ValueId truthyRes = ilFn.valueCount++;
        il::Instruction truthyInst;
        truthyInst.op = il::Op::NumTruthy;
        truthyInst.type = il::Type::Bool;
        truthyInst.result = truthyRes;
        truthyInst.operands = {val.id};
        emitInst(ilFn, truthyInst);
        return Value{truthyRes, il::Type::Bool};
    }
    if (val.type == il::Type::I32) {
        il::ValueId zeroRes = ilFn.valueCount++;
        il::Instruction zeroInst;
        zeroInst.op = il::Op::ConstI32;
        zeroInst.type = il::Type::I32;
        zeroInst.result = zeroRes;
        zeroInst.immI32 = 0;
        emitInst(ilFn, zeroInst);

        il::ValueId cmpRes = ilFn.valueCount++;
        il::Instruction cmpInst;
        cmpInst.op = il::Op::CmpNe;
        cmpInst.type = il::Type::Bool;
        cmpInst.result = cmpRes;
        cmpInst.operands = {val.id, zeroRes};
        emitInst(ilFn, cmpInst);
        return Value{cmpRes, il::Type::Bool};
    }
    // Dynamic
    return unboxValueIfNeeded(val, il::Type::Bool, ilFn);
}

}  // namespace bronze::lower
