#include "check/js_export_compiled.h"

#include "check/js_comparison.h"

#include <bit>
#include <cstdint>
#include <cstdio>
#include <map>

namespace bronze::check::js_export {

bool isUnnamed(const ast::Expr& e) {
    if (const auto* f = dynamic_cast<const ast::FunctionExpr*>(&e)) return f->name.empty();
    const auto* c = dynamic_cast<const ast::ClassExpr*>(&e);
    return c && c->name.empty();
}

bool isNamedByKey(const ast::Expr& e) {
    if (!isUnnamed(e)) return false;
    if (const auto* c = dynamic_cast<const ast::ClassExpr*>(&e)) {
        for (const ast::ClassMethod& m : c->methods) {
            if (m.isStatic || m.isStaticBlock) throw NotWritten{"a class with something static that a computed key names"};
        }
    }
    return true;
}

std::optional<bool> classExtends(const ast::Node* node) {
    if (const auto* d = dynamic_cast<const ast::ClassDecl*>(node)) return d->superClass || !d->superName.empty();
    if (const auto* e = dynamic_cast<const ast::ClassExpr*>(node)) return e->superClass || !e->superName.empty();
    return std::nullopt;
}

// UTF-8, where a surrogate without its other half is written like any code
// point of three bytes.
std::string text(const std::string& s) {
    std::string out = "'";
    const auto unit = [&](uint32_t u) {
        char hex[5];
        std::snprintf(hex, sizeof hex, "%04x", u);
        out += hex;
    };
    for (size_t i = 0; i < s.size();) {
        const auto at = [&](size_t k) { return k < s.size() ? static_cast<uint32_t>(static_cast<unsigned char>(s[k])) : 0u; };
        const uint32_t b = at(i);
        uint32_t c = b;
        size_t n = 1;
        if (b >= 0xF0) {
            c = (b & 7) << 18 | (at(i + 1) & 63) << 12 | (at(i + 2) & 63) << 6 | (at(i + 3) & 63);
            n = 4;
        } else if (b >= 0xE0) {
            c = (b & 15) << 12 | (at(i + 1) & 63) << 6 | (at(i + 2) & 63);
            n = 3;
        } else if (b >= 0xC0) {
            c = (b & 31) << 6 | (at(i + 1) & 63);
            n = 2;
        }
        i += n;
        if (c >= 0x10000) {
            unit(0xD800 + ((c - 0x10000) >> 10));
            unit(0xDC00 + ((c - 0x10000) & 0x3FF));
        } else {
            unit(c);
        }
    }
    return out;
}

std::string bits(double d) { return "#" + std::to_string(std::bit_cast<uint64_t>(d)); }

namespace {

std::string target(const il::BlockTarget& t) {
    std::string out = "(" + std::to_string(t.block);
    for (il::ValueId v : t.args) out += " " + std::to_string(v);
    return out + ")";
}

// The text of an object literal is `object` and each of its keys after its length.
std::string instruction(const il::Module& module, const il::Instruction& i) {
    std::string op = il::opName(i.op);
    std::string says = i.keyIndex < module.keyConstants.size() ? text(module.keyConstants[i.keyIndex]) : "none";
    if (i.op == il::Op::Call) {
        const il::Function& callee = module.functions.at(i.calleeIndex);
        op = callee.isExternal ? "call.external" : "call.direct";
        says = text(callee.name);
    } else if (i.op == il::Op::ObjectLiteral) {
        std::string made = "object";
        for (const uint32_t k : module.objectLiterals.at(static_cast<size_t>(i.immI32)).keys) {
            const std::string& key = module.keyConstants.at(k);
            made += " " + std::to_string(key.size()) + ":" + key;
        }
        says = text(made);
    }
    // Of a function by its name, which it is, and which of its operands are no arguments (1 its scope, 2 its `this`, 4 its `arguments`), and
    // whether the last is an array of the rest (8).
    uint32_t depth = i.envDepth, slot = i.envIndex;
    if (op == "call.direct" || i.op == il::Op::FunctionRef || i.op == il::Op::CoroStart) {
        const il::Function& callee = module.functions.at(i.calleeIndex);
        depth = (callee.needsEnv ? 1u : 0u) + (callee.needsThis ? 2u : 0u) + (callee.needsArguments ? 4u : 0u) + (callee.hasRestParam ? 8u : 0u);
        slot = i.calleeIndex;
    } else if (i.op == il::Op::CreateFunction) {
        slot = i.calleeIndex;
    }
    // Of a call with a scope, how many records out from it the one is that the function has.
    const int64_t integer = op != "call.direct" ? int64_t{i.immI32} : i.callEnvHops == il::Instruction::kNoEnvHops ? 0 : int64_t{i.callEnvHops};
    std::string out = "(" + op + " " + il::typeName(i.type) + " " + il::typeName(i.boxType) + " " +
                      (i.result == il::kNoValue ? "none" : std::to_string(i.result)) + " " + bits(i.immF64) + " " +
                      std::to_string(integer) + " " + std::to_string(depth) + " " + std::to_string(slot) + " " + says + " (";
    for (il::ValueId v : i.operands) out += std::to_string(v) + " ";
    out += ")";
    if (i.op == il::Op::Jump) out += " " + target(i.target) + " none";
    else if (i.op == il::Op::Branch) out += " " + target(i.target) + " " + target(i.elseTarget);
    else out += " none none";
    return out + ")";
}

}  // namespace

std::string compiled(const il::Module& module, const il::Function& fn) {
    std::string out = std::string(fn.needsEnv ? "(scope " : "(none ") + (fn.needsThis ? "this " : "none ") + std::to_string(fn.params.size()) + " " + std::to_string(fn.valueCount) + " (";
    for (size_t b = 0; b < fn.blocks.size(); ++b) {
        const il::Block& block = fn.blocks[b];
        if (block.id != b) throw NotWritten{"blocks out of order"};
        out += "\n  (" + (block.handler == il::kNoBlock ? std::string("none") : std::to_string(block.handler)) + " (";
        for (const il::BlockParam& p : block.params) out += std::to_string(p.id) + " ";
        out += ") (";
        for (const il::Instruction& i : block.instructions) out += "\n    " + instruction(module, i);
        out += "))";
    }
    return out + "))";
}

uint32_t slotsOfModule(const il::Module& module) {
    for (const il::Function& fn : module.functions) {
        std::map<il::ValueId, uint32_t> records;
        for (const il::Block& b : fn.blocks) {
            for (const il::Instruction& i : b.instructions) {
                if (i.op == il::Op::EnvCreate) records[i.result] = static_cast<uint32_t>(i.immI32);
                if (i.op == il::Op::ModuleEnvSet) return records[i.operands.at(0)];
            }
        }
    }
    return 0;
}

std::optional<uint32_t> startedBy(const il::Function& fn) {
    for (const il::Block& b : fn.blocks) {
        for (const il::Instruction& i : b.instructions) {
            if (i.op == il::Op::CoroStart) return i.calleeIndex;
        }
    }
    return std::nullopt;
}

bool asksForFirst(const il::Module& module, const il::Function& fn) {
    for (const il::Block& b : fn.blocks) {
        for (const il::Instruction& i : b.instructions) {
            if (i.op != il::Op::Call) continue;
            const std::string& name = module.functions.at(i.calleeIndex).name;
            if (name == js_compare::kSuperAgain || name == "bronze_super_call_lexical") return true;
        }
    }
    return false;
}

}  // namespace bronze::check::js_export
