#pragma once

#include <set>
#include <string>
#include <vector>

#include "check/prove_equiv_sym.h"

namespace bronze::check::calls_detail {

using brass::verify::BVContext;
using brass::verify::BVNodeId;
using brass::verify::BVOp;

inline const std::string& fnDisplayName(const il::Function& f) {
    return !f.displayName.empty() ? f.displayName : f.name;
}

inline bool isFunctionToken(const BVContext& ctx, BVNodeId n, int depth = 0) {
    if (n >= ctx.nodes().size() || depth > 8) return false;
    const brass::verify::BVNode nd = ctx.nodes()[n];
    if (nd.op == BVOp::Const) return (nd.imm >> 48) == 0x00F0u;
    if (nd.op == BVOp::Ite) return isFunctionToken(ctx, nd.b, depth + 1) || isFunctionToken(ctx, nd.c, depth + 1);
    return false;
}

inline void collectObjectTokens(const BVContext& ctx, BVNodeId n, std::vector<BVNodeId>& out, int depth = 0) {
    if (n >= ctx.nodes().size() || depth > 8) return;
    const brass::verify::BVNode nd = ctx.nodes()[n];
    if (nd.op == BVOp::Const && (nd.imm >> 48) == 0x00B1u) out.push_back(n);
    if (nd.op == BVOp::Ite) {
        collectObjectTokens(ctx, nd.b, out, depth + 1);
        collectObjectTokens(ctx, nd.c, out, depth + 1);
    }
}

inline void collectFunctionTokens(const BVContext& ctx, BVNodeId n, std::vector<uint32_t>& out, int depth = 0) {
    if (n >= ctx.nodes().size() || depth > 8) return;
    const brass::verify::BVNode nd = ctx.nodes()[n];
    if (nd.op == BVOp::Const && (nd.imm >> 48) == 0x00F0u) out.push_back(static_cast<uint32_t>(nd.imm & 0xFFFFFFFFu));
    if (nd.op == BVOp::Ite) {
        collectFunctionTokens(ctx, nd.b, out, depth + 1);
        collectFunctionTokens(ctx, nd.c, out, depth + 1);
    }
}

inline bool isLocalRoot(const std::string& root) { return root.rfind("__local_", 0) == 0; }

inline bool isBuiltinRoot(const std::string& g) {
    static const std::set<std::string> kRoots = {
        "Math", "JSON", "Number", "String", "Object", "Array", "Reflect", "Date", "Promise", "Symbol", "BigInt",
        "Boolean", "Map", "Set", "WeakMap", "WeakSet", "WeakRef", "Proxy", "Atomics", "Intl", "Temporal", "WebAssembly", "RegExp", "Function",
        "Error", "TypeError", "RangeError", "SyntaxError", "ReferenceError", "EvalError", "URIError",
        "ArrayBuffer", "SharedArrayBuffer", "DataView", "Int8Array", "Uint8Array", "Uint8ClampedArray", "Int16Array",
        "Uint16Array", "Int32Array", "Uint32Array", "Float32Array", "Float64Array", "BigInt64Array",
        "BigUint64Array", "globalThis", "window", "self", "global", "parseInt", "parseFloat", "isNaN", "isFinite",
        "encodeURIComponent", "decodeURIComponent", "encodeURI", "decodeURI", "structuredClone", "eval"};
    return kRoots.count(g) > 0;
}

inline bool isReadingBuiltin(const std::string& g, const std::string& method) {
    if (g == "Math") return method != "random";
    static const std::set<std::string> kCalls = {
        "Number", "String", "Boolean", "BigInt", "parseInt", "parseFloat", "isNaN", "isFinite",
        "encodeURIComponent", "decodeURIComponent", "encodeURI", "decodeURI"};
    if (method.empty()) return kCalls.count(g) > 0;
    static const std::set<std::string> kMethods = {
        "JSON.stringify", "Number.isFinite", "Number.isInteger", "Number.isNaN", "Number.isSafeInteger",
        "Number.parseFloat", "Number.parseInt", "String.fromCharCode", "String.fromCodePoint", "Object.is"};
    return kMethods.count(g + "." + method) > 0;
}

inline int readingBuiltinKind(const std::string& g, const std::string& method) {
    const std::string n = method.empty() ? g : g + "." + method;
    if (g == "Math") return kKindNumber;
    static const std::set<std::string> kNumbers = {"Number", "parseInt", "parseFloat", "Number.parseFloat",
                                                   "Number.parseInt"};
    static const std::set<std::string> kBools = {"Boolean", "isNaN", "isFinite", "Number.isFinite",
                                                 "Number.isInteger", "Number.isNaN", "Number.isSafeInteger",
                                                 "Object.is"};
    if (kNumbers.count(n)) return kKindNumber;
    if (kBools.count(n)) return kKindBool;
    return -1;
}

inline bool makesFreshObject(const std::string& g, const std::string& method) {
    static const std::set<std::string> kMethods = {
        "Array.from", "Array.of", "JSON.parse", "Object.keys", "Object.values", "Object.entries",
        "Object.getOwnPropertyNames"};
    return kMethods.count(g + "." + method) > 0;
}

}  // namespace bronze::check::calls_detail
