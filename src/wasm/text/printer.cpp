#include "wasm/reader.h"
#include "wasm/text/type_printer.h"
#include "wasm/text/wat.h"
#include "wasm/type_registry.h"

#include <bit>
#include <cmath>
#include <cstdio>
#include <memory>
#include <stdexcept>

// A decoded module as text. Bodies are read from their bytes, so that code that
// cannot be reached, which the decoder leaves out, is printed too.

namespace bronze::wasm::wat {

namespace {

std::string quoted(std::span<const uint8_t> bytes) {
    std::string out = "\"";
    for (const uint8_t b : bytes) {
        if (b >= 0x20 && b < 0x7F && b != '"' && b != '\\') {
            out += static_cast<char>(b);
        } else {
            out += formatMessage("\\%02x", static_cast<unsigned>(b));
        }
    }
    return out + '"';
}

// Hexadecimal, so that reading it back gives the same bits.
std::string floatText(double value, uint64_t payload, bool negative) {
    const char* sign = negative ? "-" : "";
    if (std::isnan(value)) return formatMessage("%snan:0x%llx", sign, static_cast<unsigned long long>(payload));
    if (std::isinf(value)) return std::string(sign) + "inf";
    return formatMessage("%a", value);
}

std::string f32Text(uint32_t bits) {
    return floatText(static_cast<double>(std::bit_cast<float>(bits)), bits & 0x7FFFFFu, bits >> 31 != 0);
}

std::string f64Text(uint64_t bits) {
    return floatText(std::bit_cast<double>(bits), bits & 0xFFFFFFFFFFFFFull, bits >> 63 != 0);
}

std::string vectorText(const uint8_t* bytes) {
    std::string out = "i32x4";
    for (uint32_t lane = 0; lane < 4; ++lane) {
        uint32_t word = 0;
        for (uint32_t i = 0; i < 4; ++i) word |= static_cast<uint32_t>(bytes[lane * 4 + i]) << (8 * i);
        out += formatMessage(" 0x%08x", word);
    }
    return out;
}

class Printer {
public:
    explicit Printer(const Module& module) : m_(module) {}

    std::string run() {
        out_ = "(module";
        if (const std::string_view name = m_.text(m_.names.module); isPlainId(name)) out_ += " $" + std::string(name);
        for (const std::string& definition : types_.definitions) line(definition);
        for (const Import& import : m_.imports) {
            line("(import " + quoted(m_.range(import.module)) + " " + quoted(m_.range(import.name)) + " (" +
                 kindName(import.kind) + formatMessage(" (;%u;) ", import.index) + externType(import) + "))");
        }
        for (uint32_t i = m_.importedFunctions; i < m_.functions.size(); ++i) function(i);
        for (uint32_t i = m_.importedTables; i < m_.tables.size(); ++i) {
            const Table& table = m_.tables[i];
            line(formatMessage("(table (;%u;) ", i) + tableType(table) +
                 (table.hasInit ? constant(table.init) : std::string()) + ")");
        }
        for (uint32_t i = m_.importedMemories; i < m_.memories.size(); ++i) {
            line(formatMessage("(memory (;%u;) ", i) + limits(m_.memories[i].limits) + ")");
        }
        for (uint32_t i = m_.importedGlobals; i < m_.globals.size(); ++i) {
            line(formatMessage("(global (;%u;) ", i) + globalType(m_.globals[i]) + constant(m_.globals[i].init) + ")");
        }
        for (uint32_t i = m_.importedTags; i < m_.tags.size(); ++i) {
            line(formatMessage("(tag (;%u;) (type %u))", i, m_.tags[i].type));
        }
        for (const Export& item : m_.exports) {
            line("(export " + quoted(m_.range(item.name)) + " (" + kindName(item.kind) +
                 formatMessage(" %u))", item.index));
        }
        if (m_.startFunction != kNoIndex) line(formatMessage("(start %u)", m_.startFunction));
        for (uint32_t i = 0; i < m_.elements.size(); ++i) elements(i);
        for (uint32_t i = 0; i < m_.data.size(); ++i) {
            const DataSegment& segment = m_.data[i];
            std::string text = formatMessage("(data (;%u;) ", i);
            if (segment.memory != 0) text += formatMessage("(memory %u) ", segment.memory);
            if (segment.mode == SegmentMode::Active) text += "(offset" + constant(segment.offset) + ") ";
            line(text + quoted(m_.range(segment.bytes)) + ")");
        }
        out_ += ")\n";
        return std::move(out_);
    }

private:
    static bool isPlainId(std::string_view name) {
        if (name.empty()) return false;
        for (const char c : name) {
            const bool plain = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                               c == '_' || c == '.' || c == '-';
            if (!plain) return false;
        }
        return true;
    }

    void line(const std::string& text) {
        out_ += '\n';
        out_.append(2 * static_cast<size_t>(depth_), ' ');
        out_ += text;
    }

    static std::string kindName(ExternKind kind) {
        return kind == ExternKind::Function ? "func" : externKindName(kind);
    }

    const std::string& signature(uint32_t type) const { return types_.signatures[type]; }

    static std::string limits(const Limits& l) {
        std::string out = (l.is64 ? "i64 " : "") + std::to_string(l.min);
        if (l.hasMax) out += " " + std::to_string(l.max);
        return l.shared ? out + " shared" : out;
    }

    static std::string tableType(const Table& t) { return limits(t.limits) + " " + valTypeName(t.element); }

    static std::string globalType(const Global& g) {
        const std::string type = valTypeName(g.type);
        return g.isMutable ? "(mut " + type + ")" : type;
    }

    std::string externType(const Import& import) const {
        switch (import.kind) {
            case ExternKind::Function: return formatMessage("(type %u)", m_.functions[import.index].type);
            case ExternKind::Table: return tableType(m_.tables[import.index]);
            case ExternKind::Memory: return limits(m_.memories[import.index].limits);
            case ExternKind::Global: return globalType(m_.globals[import.index]);
            case ExternKind::Tag: break;
        }
        return formatMessage("(type %u)", m_.tags[import.index].type);
    }

    std::string constant(const ConstExpr& e) const {
        std::string out;
        for (const Instr& in : m_.code(e)) {
            if (in.op == Op::End) continue;
            out += std::string(" (") + opName(in.op);
            switch (in.op) {
                case Op::I32Const: out += formatMessage(" %d", static_cast<int32_t>(in.value)); break;
                case Op::I64Const: out += formatMessage(" %lld", static_cast<long long>(in.value)); break;
                case Op::F32Const: out += " " + f32Text(static_cast<uint32_t>(in.value)); break;
                case Op::F64Const: out += " " + f64Text(in.value); break;
                case Op::V128Const: out += " " + vectorText(m_.constV128s[in.index].data()); break;
                case Op::RefNull: out += " " + heapTypeText(in.type()); break;
                case Op::GlobalGet:
                case Op::RefFunc:
                case Op::StructNew:
                case Op::StructNewDefault:
                case Op::ArrayNew:
                case Op::ArrayNewDefault: out += formatMessage(" %u", in.index); break;
                case Op::ArrayNewFixed:
                    out += formatMessage(" %u %u", in.index, static_cast<uint32_t>(in.value));
                    break;
                default: break;
            }
            out += ')';
        }
        return out;
    }

    void elements(uint32_t index) {
        const ElementSegment& segment = m_.elements[index];
        std::string text = formatMessage("(elem (;%u;) ", index);
        if (segment.mode == SegmentMode::Declarative) text += "declare ";
        if (segment.mode == SegmentMode::Active) {
            text += formatMessage("(table %u) (offset", segment.table) + constant(segment.offset) + ") ";
        }
        text += segment.usesExprs ? valTypeName(segment.type) : "func";
        for (uint32_t i = segment.first; i < segment.first + segment.count; ++i) {
            if (segment.usesExprs) {
                text += " (item" + constant(m_.elementExprs[i]) + ")";
            } else {
                text += formatMessage(" %u", m_.elementFunctions[i]);
            }
        }
        line(text + ")");
    }

    // ------------------------------------------------------------ Bodies

    void function(uint32_t index) {
        const Function& f = m_.functions[index];
        std::string head = "(func ";
        const std::string_view name = m_.name(NameKind::Function, index);
        if (!name.empty()) {
            head += "(@name " + quoted({reinterpret_cast<const uint8_t*>(name.data()), name.size()}) + ") ";
        }
        line(head + formatMessage("(;%u;) (type %u)", index, f.type) + signature(f.type));
        ++depth_;
        CompileError error;
        Reader r(m_.bytes.data(), f.body.offset, f.body.offset + f.body.size, error);
        const uint32_t groups = r.u32("local count");
        for (uint32_t i = 0; i < groups && r.ok(); ++i) {
            const uint32_t count = r.u32("local count");
            const std::string type = " " + valTypeText(r);
            std::string text = "(local";
            for (uint32_t n = 0; n < count && r.ok(); ++n) text += type;
            line(text + ")");
        }
        const uint32_t outer = depth_;
        while (r.ok() && !r.atEnd()) instruction(r, outer);
        if (!r.ok()) throw std::runtime_error(error.format("wasm2wat"));
        depth_ = outer - 1;
        out_ += ')';
    }

    std::string blockType(Reader& r) const {
        const int next = r.peek();
        if (next == 0x40) {
            r.u8("block type");
            return {};
        }
        if (next >= 0 && isValTypeByte(static_cast<uint8_t>(next))) {
            return " (result " + valTypeText(r) + ")";
        }
        return formatMessage(" (type %u)", static_cast<uint32_t>(r.s33("block type")));
    }

    static std::string memoryOperand(Reader& r) {
        const uint32_t align = r.u32("alignment");
        const uint32_t memory = (align & 0x40) != 0 ? r.u32("memory index") : 0;
        std::string out = memory != 0 ? formatMessage(" %u", memory) : std::string();
        const uint64_t offset = r.u64("offset");
        if (offset != 0) out += " offset=" + std::to_string(offset);
        return out + formatMessage(" align=%u", 1u << (align & 0x1F));
    }

    static uint32_t opcode(Reader& r) {
        const uint32_t byte = r.u8("opcode");
        if (byte < 0xFB || byte > 0xFE) return byte;
        const uint32_t sub = r.u32("opcode");
        if (byte == 0xFB) return sub < 0x100 ? 0x400 + sub : kOpTableSize;
        if (byte == 0xFD && sub >= 0x100) return sub < 0x200 ? 0x400 + sub : kOpTableSize;
        return sub < 0x100 ? 0x100 * (byte - 0xFB) + sub : kOpTableSize;
    }

    // Appends as many indices as `count` says.
    static std::string indices(Reader& r, uint32_t count) {
        std::string out;
        for (uint32_t i = 0; i < count && r.ok(); ++i) out += formatMessage(" %u", r.u32("index"));
        return out;
    }

    void instruction(Reader& r, uint32_t outer) {
        const uint32_t start = r.pos();
        const uint32_t code = opcode(r);
        if (code >= kOpTableSize || !kOpTable[code].name) {
            r.fail(start, "invalid opcode");
            return;
        }
        const Op op = static_cast<Op>(code);
        const OpInfo& info = opInfo(op);
        if (op == Op::End && depth_ == outer) return;  // the function's own
        const bool isArm = op == Op::Else || op == Op::Catch || op == Op::CatchAll;
        if ((isArm || op == Op::End || op == Op::Delegate) && depth_ > outer) --depth_;
        std::string text = info.name;
        switch (info.imm) {
            case Imm::None: break;
            case Imm::Memory:
            case Imm::AtomicMemory: text += memoryOperand(r); break;
            case Imm::MemoryLane:
                text += memoryOperand(r);
                text += formatMessage(" %u", static_cast<unsigned>(r.u8("lane")));
                break;
            case Imm::Lane: text += formatMessage(" %u", static_cast<unsigned>(r.u8("lane"))); break;
            case Imm::Bytes16: {
                const ByteRange range = r.bytes(16, "bytes");
                if (!r.ok()) return;
                const uint8_t* bytes = m_.bytes.data() + range.offset;
                if (op == Op::V128Const) {
                    text += " " + vectorText(bytes);
                } else {
                    for (uint32_t i = 0; i < 16; ++i) text += formatMessage(" %u", static_cast<unsigned>(bytes[i]));
                }
                break;
            }
            case Imm::Special: text += special(op, r); break;
        }
        line(text);
        if (isArm || op == Op::Block || op == Op::Loop || op == Op::If || op == Op::TryTable || op == Op::Try) {
            ++depth_;
        }
    }

    std::string special(Op op, Reader& r) const {
        switch (op) {
            case Op::Block:
            case Op::Loop:
            case Op::Try:
            case Op::If: return blockType(r);
            case Op::CatchAll: return {};
            case Op::TryTable: {
                std::string out = blockType(r);
                static constexpr const char* kKinds[4] = {"catch", "catch_ref", "catch_all", "catch_all_ref"};
                const uint32_t count = r.u32("catch count");
                for (uint32_t i = 0; i < count && r.ok(); ++i) {
                    const uint32_t kind = r.u8("catch kind") & 3u;
                    out += std::string(" (") + kKinds[kind] + indices(r, kind < 2 ? 2 : 1) + ")";
                }
                return out;
            }
            case Op::BrTable: return indices(r, r.u32("target count") + 1);
            case Op::Br:
            case Op::BrIf:
            case Op::Call:
            case Op::ReturnCall:
            case Op::RefFunc:
            case Op::Throw:
            case Op::Catch:
            case Op::Rethrow:
            case Op::Delegate:
            case Op::LocalGet:
            case Op::LocalSet:
            case Op::LocalTee:
            case Op::GlobalGet:
            case Op::GlobalSet:
            case Op::TableGet:
            case Op::TableSet:
            case Op::TableSize:
            case Op::TableGrow:
            case Op::TableFill:
            case Op::ElemDrop:
            case Op::DataDrop:
            case Op::MemorySize:
            case Op::MemoryGrow:
            case Op::MemoryFill: return indices(r, 1);
            case Op::TableCopy:
            case Op::MemoryCopy: return indices(r, 2);
            case Op::TableInit:
            case Op::MemoryInit: {
                const std::string segment = indices(r, 1);
                return indices(r, 1) + segment;
            }
            case Op::CallIndirect:
            case Op::ReturnCallIndirect: {
                const uint32_t type = r.u32("type index");
                return indices(r, 1) + formatMessage(" (type %u)", type);
            }
            case Op::SelectTyped: {
                std::string out = " (result";
                const uint32_t count = r.u32("type count");
                for (uint32_t i = 0; i < count && r.ok(); ++i) out += " " + valTypeText(r);
                return out + ")";
            }
            case Op::AtomicFence: r.u8("fence"); return {};
            case Op::RefNull: return " " + heapTypeText(r);
            case Op::I32Const: return formatMessage(" %d", r.s32("constant"));
            case Op::I64Const: return formatMessage(" %lld", static_cast<long long>(r.s64("constant")));
            case Op::F32Const: return " " + f32Text(r.fixed32("constant"));
            case Op::F64Const: return " " + f64Text(r.fixed64("constant"));
            default: return gcImmediates(op, r);
        }
    }

    const Module& m_;
    const TypeNaming naming_{m_};
    const TypeText types_ = typeSectionText(m_);
    std::string out_;
    uint32_t depth_ = 1;
};

}  // namespace

std::string disassemble(std::vector<uint8_t> bytes) {
    CompileError error;
    const std::unique_ptr<Module> module = decodeModule(std::move(bytes), error);
    if (!module) throw std::runtime_error(error.format("wasm2wat"));
    return Printer(*module).run();
}

}  // namespace bronze::wasm::wat
