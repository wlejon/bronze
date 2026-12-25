#include "wasm/text/module_writer.h"

#include <iterator>

// Types and type uses.

namespace bronze::wasm::wat {

namespace {

struct TypeByte {
    std::string_view text;
    uint8_t byte;
};

constexpr TypeByte kNumeric[] = {{"i32", 0x7F}, {"i64", 0x7E}, {"f32", 0x7D}, {"f64", 0x7C}, {"v128", 0x7B}};

constexpr TypeByte kHeap[] = {
    {"any", 0x6E},      {"eq", 0x6D},     {"i31", 0x6C},  {"struct", 0x6B}, {"array", 0x6A}, {"none", 0x71},
    {"func", 0x70},     {"nofunc", 0x73}, {"extern", 0x6F}, {"noextern", 0x72}, {"exn", 0x69}, {"noexn", 0x74},
};

constexpr TypeByte kReference[] = {
    {"anyref", 0x6E},       {"eqref", 0x6D},       {"i31ref", 0x6C},  {"structref", 0x6B},
    {"arrayref", 0x6A},     {"nullref", 0x71},     {"funcref", 0x70}, {"nullfuncref", 0x73},
    {"externref", 0x6F},    {"nullexternref", 0x72}, {"exnref", 0x69}, {"nullexnref", 0x74},
};

template <size_t N>
uint32_t lookUp(const TypeByte (&table)[N], const Node& node) {
    if (!node.isAtom()) return 0;
    for (const TypeByte& entry : table) {
        if (entry.text == node.text) return entry.byte;
    }
    return 0;
}

}  // namespace

std::string ModuleWriter::Signature::encoding() const {
    Bytes all;
    all.u32(paramCount);
    all.append(params);
    all.u32(resultCount);
    all.append(results);
    return {all.data.begin(), all.data.end()};
}

bool ModuleWriter::isReferenceType(const Node& node) { return node.isList("ref") || lookUp(kReference, node) != 0; }

void ModuleWriter::heapType(const Node& node, Bytes& out) {
    if (const uint32_t byte = lookUp(kHeap, node)) return out.u8(byte);
    out.signedLeb(typeSpace_.find(node));
}

void ModuleWriter::referenceType(const Node& node, Bytes& out) {
    if (const uint32_t byte = lookUp(kReference, node)) return out.u8(byte);
    if (!node.isList("ref")) fail(node, "unexpected token: expected a reference type");
    Cursor c(node);
    const bool nullable = c.takeAtom("null");
    const Node& heap = c.next("a heap type");
    const uint32_t abstract = lookUp(kHeap, heap);
    if (nullable && abstract != 0) {
        out.u8(abstract);
    } else {
        out.u8(nullable ? 0x63 : 0x64);
        heapType(heap, out);
    }
    c.finish();
}

void ModuleWriter::valueType(const Node& node, Bytes& out) {
    if (const uint32_t byte = lookUp(kNumeric, node)) return out.u8(byte);
    if (node.isAtom() && lookUp(kReference, node) == 0) fail(node, "unknown type " + node.text);
    referenceType(node, out);
}

void ModuleWriter::fieldType(const Node& node, Bytes& out) {
    const Node* storage = &node;
    const bool isMutable = node.isList("mut");
    if (isMutable) {
        Cursor c(node);
        storage = &c.next("a type");
        c.finish();
    }
    if (storage->isAtom("i8")) {
        out.u8(0x78);
    } else if (storage->isAtom("i16")) {
        out.u8(0x77);
    } else {
        valueType(*storage, out);
    }
    out.u8(isMutable ? 1 : 0);
}

void ModuleWriter::signature(Cursor& c, Signature& out, bool named) {
    while (const Node* list = c.takeList("param")) {
        Cursor items(*list);
        if (const Node* id = items.takeId()) {
            if (!named) fail(*id, "unexpected token " + id->text);
            valueType(items.next("a type"), out.params);
            items.finish();
            out.ids.push_back(id);
            ++out.paramCount;
            continue;
        }
        while (!items.done()) {
            valueType(items.next("a type"), out.params);
            out.ids.push_back(nullptr);
            ++out.paramCount;
        }
    }
    while (const Node* list = c.takeList("result")) {
        Cursor items(*list);
        while (!items.done()) {
            valueType(items.next("a type"), out.results);
            ++out.resultCount;
        }
    }
}

uint32_t ModuleWriter::internFunction(const Signature& s) {
    const std::string key = s.encoding();
    const auto found = plainFunctions_.find(key);
    if (found != plainFunctions_.end()) return found->second;
    const auto index = static_cast<uint32_t>(types_.size());
    plainFunctions_.emplace(key, index);
    TypeInfo info;
    info.function = key;
    info.isFunction = true;
    info.paramCount = s.paramCount;
    types_.push_back(std::move(info));
    ++typeSpace_.count;
    implicitTypes_.u8(0x60);
    implicitTypes_.data.insert(implicitTypes_.data.end(), key.begin(), key.end());
    ++implicitCount_;
    return index;
}

TypeUse ModuleWriter::typeUse(Cursor& c, bool named) {
    TypeUse use;
    const Node* reference = c.takeList("type");
    if (reference) {
        Cursor items(*reference);
        use.type = typeSpace_.find(items.next("a type index"));
        items.finish();
    }
    const size_t before = c.position();
    Signature s;
    signature(c, s, named);
    if (!reference) {
        use.type = internFunction(s);
        use.paramIds = std::move(s.ids);
        use.paramCount = s.paramCount;
        return use;
    }
    const TypeInfo* info = use.type < types_.size() ? &types_[use.type] : nullptr;
    if (c.position() != before) {
        if (!info) fail(*reference, "unknown type");
        if (info->function != s.encoding()) fail(*reference, "inline function type");
        use.paramIds = std::move(s.ids);
    }
    use.paramCount = info ? info->paramCount : 0;
    return use;
}

void ModuleWriter::compositeType(const Node& node, Bytes& out, TypeInfo& info) {
    if (node.isList("func")) {
        Cursor c(node);
        Signature s;
        signature(c, s, true);
        c.finish();
        info.function = s.encoding();
        info.isFunction = true;
        info.paramCount = s.paramCount;
        out.u8(0x60);
        out.data.insert(out.data.end(), info.function.begin(), info.function.end());
    } else if (node.isList("struct")) {
        Bytes fieldBytes;
        for (Cursor c(node); !c.done();) {
            const Node& item = c.next("a field");
            if (!item.isList("field")) fail(item, "unexpected token: expected (field");
            Cursor types(item);
            if (const Node* id = types.takeId()) {
                if (!info.fields.emplace(id->text, info.fieldCount).second) fail(*id, "duplicate field " + id->text);
                fieldType(types.next("a type"), fieldBytes);
                ++info.fieldCount;
                types.finish();
                continue;
            }
            while (!types.done()) {
                fieldType(types.next("a type"), fieldBytes);
                ++info.fieldCount;
            }
        }
        out.u8(0x5F);
        out.u32(info.fieldCount);
        out.append(fieldBytes);
    } else if (node.isList("array")) {
        Cursor c(node);
        out.u8(0x5E);
        fieldType(c.next("a type"), out);
        c.finish();
    } else {
        fail(node, "unexpected token: expected a type definition");
    }
}

void ModuleWriter::typeDefinition(const Node& node, Bytes& out) {
    Cursor c(node);
    c.takeId();
    const Node& body = c.next("a type definition");
    c.finish();
    TypeInfo info;
    if (body.isList("sub")) {
        Cursor parts(body);
        out.u8(parts.takeAtom("final") ? 0x4F : 0x50);
        Bytes supers;
        uint32_t count = 0;
        while (const Node* super = parts.peek()) {
            if (!super->isId() && !isNumeric(*super)) break;
            supers.u32(typeSpace_.find(*super));
            parts.next("a type index");
            ++count;
        }
        out.u32(count);
        out.append(supers);
        compositeType(parts.next("a type definition"), out, info);
        parts.finish();
    } else {
        compositeType(body, out, info);
    }
    types_.push_back(std::move(info));
}

void ModuleWriter::declareTypes(const Node& node) {
    SectionBytes& section = sections_[kType];
    ++section.count;
    const bool group = node.isList("rec");
    const auto first = static_cast<uint32_t>(types_.size());
    if (group) {
        section.bytes.u8(0x4E);
        section.bytes.u32(node.items.size() - 1);
        for (Cursor c(node); !c.done();) typeDefinition(c.next("a type"), section.bytes);
    } else {
        typeDefinition(node, section.bytes);
    }
    // Only a type alone in its group and without `sub` is what a signature
    // written out in place means.
    if (types_.size() == first + 1 && types_[first].isFunction) {
        const Node& only = group ? node.items[1] : node;
        if (!only.items.back().isList("sub")) plainFunctions_.emplace(types_[first].function, first);
    }
}

}  // namespace bronze::wasm::wat
