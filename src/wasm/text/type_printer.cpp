#include "wasm/text/type_printer.h"

#include "wasm/type_registry.h"

#include <string_view>

namespace bronze::wasm::wat {

namespace {

// The name of an abstract heap type by the byte that is also its nullable
// reference's; "" for any other byte.
std::string_view abstractHeap(uint32_t byte) {
    switch (static_cast<ValType>(byte)) {
        case ValType::FuncRef: return "func";
        case ValType::NoFuncRef: return "nofunc";
        case ValType::ExternRef: return "extern";
        case ValType::NoExternRef: return "noextern";
        case ValType::AnyRef: return "any";
        case ValType::EqRef: return "eq";
        case ValType::I31Ref: return "i31";
        case ValType::StructRef: return "struct";
        case ValType::ArrayRef: return "array";
        case ValType::NullRef: return "none";
        case ValType::ExnRef: return "exn";
        case ValType::NoExnRef: return "noexn";
        default: return "";
    }
}

std::string referenceText(Reader& r, bool nullable) {
    return (nullable ? "(ref null " : "(ref ") + heapTypeText(r) + ")";
}

std::string indexText(Reader& r) { return " " + std::to_string(r.u32("index")); }

constexpr uint32_t kI8Storage = 0x78;
constexpr uint32_t kI16Storage = 0x77;

std::string fieldText(Reader& r) {
    std::string type;
    if (r.peek() == static_cast<int>(kI8Storage) || r.peek() == static_cast<int>(kI16Storage)) {
        type = r.u8("storage type") == kI8Storage ? "i8" : "i16";
    } else {
        type = valTypeText(r);
    }
    return r.u8("mutability") != 0 ? "(mut " + type + ")" : type;
}

// Reads the type section into a TypeText.
class SectionPrinter {
public:
    SectionPrinter(Reader& reader, TypeText& text) : r_(reader), out_(text) {}

    void run() {
        const uint32_t count = r_.u32("types count");
        for (uint32_t i = 0; i < count && r_.ok(); ++i) {
            if (r_.peek() != kGroup) {
                out_.definitions.push_back(definition());
                continue;
            }
            r_.u8("type form");
            const uint32_t members = r_.u32("group size");
            std::string text = "(rec";
            for (uint32_t n = 0; n < members && r_.ok(); ++n) text += " " + definition();
            out_.definitions.push_back(text + ")");
        }
    }

private:
    static constexpr int kGroup = 0x4E;
    static constexpr uint32_t kSubFinal = 0x4F;
    static constexpr uint32_t kSub = 0x50;

    std::string definition() {
        std::string text = "(type (;" + std::to_string(out_.signatures.size()) + ";) ";
        uint32_t form = r_.u8("type form");
        if (form != kSub && form != kSubFinal) return text + composite(form) + ")";
        text += form == kSubFinal ? "(sub final" : "(sub";
        const uint32_t supers = r_.u32("supertype count");
        for (uint32_t i = 0; i < supers && r_.ok(); ++i) text += indexText(r_);
        form = r_.u8("type form");
        return text + " " + composite(form) + "))";
    }

    std::string composite(uint32_t form) {
        std::string signature;
        std::string text;
        if (form == 0x60) {
            signature = types("param");
            signature += types("result");
            text = "(func" + signature + ")";
        } else if (form == 0x5F) {
            text = "(struct";
            const uint32_t fields = r_.u32("field count");
            for (uint32_t i = 0; i < fields && r_.ok(); ++i) text += " (field " + fieldText(r_) + ")";
            text += ")";
        } else {
            text = "(array " + fieldText(r_) + ")";
        }
        out_.signatures.push_back(std::move(signature));
        return text;
    }

    std::string types(const char* what) {
        const uint32_t count = r_.u32("type count");
        if (count == 0) return {};
        std::string text = std::string(" (") + what;
        for (uint32_t i = 0; i < count && r_.ok(); ++i) text += " " + valTypeText(r_);
        return text + ")";
    }

    Reader& r_;
    TypeText& out_;
};

}  // namespace

std::string heapTypeText(Reader& r) {
    const int64_t type = r.s33("heap type");
    if (type >= 0) return std::to_string(type);
    return std::string(abstractHeap(static_cast<uint32_t>(type & 0x7F)));
}

std::string heapTypeText(ValType type) {
    if (!isDeclaredRef(type)) return std::string(abstractHeap(kindOf(type)));
    constexpr std::string_view kBefore = "(ref null ";
    const std::string text = valTypeName(asNullable(type));
    return text.substr(kBefore.size(), text.size() - kBefore.size() - 1);
}

std::string valTypeText(Reader& r) {
    const uint32_t byte = r.u8("type");
    if (byte == kRefNullPrefix) return referenceText(r, true);
    if (byte == kRefPrefix) return referenceText(r, false);
    return valTypeName(static_cast<ValType>(byte));
}

TypeText typeSectionText(const Module& module) {
    TypeText out;
    constexpr uint32_t kHeaderSize = 8;
    constexpr uint8_t kTypeSection = 1;
    CompileError error;
    Reader r(module.bytes.data(), kHeaderSize, static_cast<uint32_t>(module.bytes.size()), error);
    while (r.ok() && !r.atEnd()) {
        const uint8_t id = r.u8("section");
        const uint32_t size = r.u32("section size");
        const ByteRange body = r.bytes(size, "section");
        if (!r.ok() || id != kTypeSection) continue;
        Reader section(module.bytes.data(), body.offset, body.offset + body.size, error);
        SectionPrinter(section, out).run();
        break;
    }
    return out;
}

std::string gcImmediates(Op op, Reader& r) {
    switch (op) {
        case Op::CallRef:
        case Op::ReturnCallRef:
        case Op::BrOnNull:
        case Op::BrOnNonNull:
        case Op::StructNew:
        case Op::StructNewDefault:
        case Op::ArrayNew:
        case Op::ArrayNewDefault:
        case Op::ArrayGet:
        case Op::ArrayGetS:
        case Op::ArrayGetU:
        case Op::ArraySet:
        case Op::ArrayFill: return indexText(r);
        case Op::StructGet:
        case Op::StructGetS:
        case Op::StructGetU:
        case Op::StructSet:
        case Op::ArrayNewFixed:
        case Op::ArrayNewData:
        case Op::ArrayNewElem:
        case Op::ArrayCopy:
        case Op::ArrayInitData:
        case Op::ArrayInitElem: {
            const std::string first = indexText(r);
            return first + indexText(r);
        }
        case Op::RefTest:
        case Op::RefCast: return " " + referenceText(r, false);
        case Op::RefTestNull:
        case Op::RefCastNull: return " " + referenceText(r, true);
        case Op::BrOnCast:
        case Op::BrOnCastFail: {
            const uint32_t flags = r.u8("cast flags");
            const std::string target = indexText(r);
            const std::string from = referenceText(r, (flags & 1) != 0);
            return target + " " + from + " " + referenceText(r, (flags & 2) != 0);
        }
        default: return {};
    }
}

}  // namespace bronze::wasm::wat
