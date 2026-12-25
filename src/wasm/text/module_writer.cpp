#include "wasm/text/module_writer.h"

#include "wasm/reader.h"
#include "wasm/text/wat.h"

#include <algorithm>

// A module's fields. The identifiers of every space are gathered first, then
// each field is encoded into its section in the order of the text.

namespace bronze::wasm::wat {

namespace {

enum : uint32_t { kFunctionKind = 0, kTableKind = 1, kMemoryKind = 2, kGlobalKind = 3, kTagKind = 4 };

uint32_t externKindOf(const Node& at, std::string_view what) {
    static constexpr std::string_view kKinds[5] = {"func", "table", "memory", "global", "tag"};
    for (uint32_t kind = 0; kind < 5; ++kind) {
        if (kKinds[kind] == what) return kind;
    }
    fail(at, "unexpected token: expected func, table, memory, global or tag");
}

// The order sections stand in, by their ids.
constexpr uint32_t kOrder[13] = {1, 2, 3, 4, 5, 13, 6, 7, 8, 9, 12, 10, 11};
constexpr uint32_t kLastPlace = 2 * 13;

bool holds(const Node& list, std::string_view head) {
    return std::any_of(list.items.begin(), list.items.end(), [&](const Node& n) { return n.isList(head); });
}

void append(Bytes& out, std::string_view bytes) { out.data.insert(out.data.end(), bytes.begin(), bytes.end()); }

void appendSection(Bytes& out, uint32_t id, const Bytes& content) {
    out.u8(id);
    out.u32(content.data.size());
    out.append(content);
}

}  // namespace

uint32_t Space::add(const Node* id) {
    if (id && !names.emplace(id->text, count).second) fail(*id, std::string("duplicate ") + kind + " " + id->text);
    return count++;
}

uint32_t Space::find(const Node& index) const {
    if (!index.isId()) return static_cast<uint32_t>(parseUnsigned(index, 32));
    const auto found = names.find(index.text);
    if (found == names.end()) fail(index, std::string("unknown ") + kind + " " + index.text);
    return found->second;
}

// ---------------------------------------------------------------- Declaring

void ModuleWriter::declareInline(const Node& node, Space& space) {
    Cursor c(node);
    const Node* id = c.takeId();
    while (c.takeList("export")) {
    }
    if (!c.takeList("import")) {
        defined_ = true;
    } else if (defined_) {
        fail(node, std::string("import after ") + space.kind);
    }
    space.add(id);
}

void ModuleWriter::declare(const Node& field) {
    Space* const spaces[5] = {&functions_, &tables_, &memories_, &globals_, &tags_};
    const std::string_view head = field.head();
    if (head == "type" || head == "rec" || head == "export" || head == "start") return;
    if (head == "import") {
        if (defined_) fail(field, "import after a definition");
        Cursor c(field);
        c.string("a module name");
        c.string("an import name");
        const Node& what = c.next("an import description");
        Cursor inner(what);
        spaces[externKindOf(what, what.head())]->add(inner.takeId());
        return;
    }
    if (head == "elem" || head == "data") {
        Cursor c(field);
        (head == "elem" ? elements_ : datas_).add(c.takeId());
        return;
    }
    const uint32_t kind = externKindOf(field, head);
    declareInline(field, *spaces[kind]);
    if (kind == kTableKind && holds(field, "elem")) elements_.add(nullptr);
    if (kind == kMemoryKind && holds(field, "data")) datas_.add(nullptr);
}

// ---------------------------------------------------------------- Pieces

void ModuleWriter::name(Bytes& out, const Node& at, const std::string& text) {
    if (!isValidUtf8(reinterpret_cast<const uint8_t*>(text.data()), static_cast<uint32_t>(text.size()))) {
        fail(at, "malformed UTF-8 encoding");
    }
    out.text(text);
}

void ModuleWriter::addExport(const Node& at, const std::string& text, uint32_t externKind, uint32_t index) {
    SectionBytes& section = sections_[kExport];
    ++section.count;
    name(section.bytes, at, text);
    section.bytes.u8(externKind);
    section.bytes.u32(index);
}

bool ModuleWriter::inlineNames(Cursor& c, uint32_t externKind, uint32_t index) {
    while (const Node* node = c.takeList("export")) {
        Cursor items(*node);
        addExport(*node, items.string("an export name"), externKind, index);
        items.finish();
    }
    const Node* node = c.takeList("import");
    if (!node) return false;
    SectionBytes& section = sections_[kImport];
    ++section.count;
    Cursor items(*node);
    name(section.bytes, *node, items.string("a module name"));
    name(section.bytes, *node, items.string("an import name"));
    items.finish();
    section.bytes.u8(externKind);
    return true;
}

bool ModuleWriter::addressType(Cursor& c) {
    if (c.takeAtom("i64")) return true;
    c.takeAtom("i32");
    return false;
}

void ModuleWriter::limits(Cursor& c, Bytes& out, bool is64, bool isMemory) {
    const uint64_t least = parseUnsigned(c.next("a size"), 64);
    const Node* second = c.peek();
    const bool hasMost = second && isNumeric(*second);
    const uint64_t most = hasMost ? parseUnsigned(c.next("a size"), 64) : 0;
    const bool shared = isMemory && c.takeAtom("shared");
    out.u8((hasMost ? 1u : 0u) | (shared ? 2u : 0u) | (is64 ? 4u : 0u));
    out.u32(least);
    if (hasMost) out.u32(most);
}

void ModuleWriter::exactLimits(Bytes& out, bool is64, uint64_t count) {
    out.u8(is64 ? 5 : 1);
    out.u32(count);
    out.u32(count);
}

void ModuleWriter::tableType(Cursor& c, Bytes& out) {
    const bool is64 = addressType(c);
    Bytes size;
    limits(c, size, is64, false);
    referenceType(c.next("a reference type"), out);
    out.append(size);
}

void ModuleWriter::globalType(Cursor& c, Bytes& out) {
    const Node& node = c.next("a global type");
    if (!node.isList("mut")) {
        valueType(node, out);
        return out.u8(0);
    }
    Cursor items(node);
    valueType(items.next("a type"), out);
    items.finish();
    out.u8(1);
}

void ModuleWriter::externType(Cursor& c, uint32_t externKind, Bytes& out) {
    switch (externKind) {
        case kFunctionKind: out.u32(typeUse(c, true).type); break;
        case kTableKind: tableType(c, out); break;
        case kMemoryKind: {
            const bool is64 = addressType(c);
            limits(c, out, is64, true);
            break;
        }
        case kGlobalKind: globalType(c, out); break;
        default:
            out.u8(0);
            out.u32(typeUse(c, true).type);
            break;
    }
    c.finish();
}

void ModuleWriter::constExpr(Cursor& c, Bytes& out) {
    CodeWriter(*this, out).instructions(c);
    out.u8(0x0B);
}

bool ModuleWriter::offset(Cursor& c, Bytes& out) {
    if (const Node* node = c.takeList("offset")) {
        Cursor items(*node);
        constExpr(items, out);
        return true;
    }
    const Node* next = c.peek();
    if (!next || !next->isList() || isReferenceType(*next)) return false;
    CodeWriter(*this, out).folded(c.next("an offset"));
    out.u8(0x0B);
    return true;
}

void ModuleWriter::zeroOffset(Bytes& out, bool is64) {
    out.op(is64 ? Op::I64Const : Op::I32Const);
    out.u8(0);
    out.u8(0x0B);
}

std::string ModuleWriter::strings(Cursor& c) {
    std::string all;
    while (!c.done()) all += c.string("a string");
    return all;
}

// ---------------------------------------------------------------- Fields

void ModuleWriter::importField(const Node& node) {
    Cursor c(node);
    SectionBytes& section = sections_[kImport];
    ++section.count;
    name(section.bytes, node, c.string("a module name"));
    name(section.bytes, node, c.string("an import name"));
    const Node& what = c.next("an import description");
    c.finish();
    const uint32_t kind = externKindOf(what, what.head());
    uint32_t* const counters[5] = {&nextFunction_, &nextTable_, &nextMemory_, &nextGlobal_, &nextTag_};
    ++*counters[kind];
    section.bytes.u8(kind);
    Cursor items(what);
    items.takeId();
    externType(items, kind, section.bytes);
}

void ModuleWriter::functionField(const Node& node) {
    Cursor c(node);
    c.takeId();
    const uint32_t index = nextFunction_++;
    for (const Note& note : node.notes) {
        const std::vector<Node>& items = note.node.items;
        if (items[0].text == "name" && items.size() == 2 && items[1].isString()) functionNotes_[index] = items[1].text;
    }
    if (inlineNames(c, kFunctionKind, index)) return externType(c, kFunctionKind, sections_[kImport].bytes);

    const TypeUse use = typeUse(c, true);
    ++sections_[kFunction].count;
    sections_[kFunction].bytes.u32(use.type);

    Bytes code;
    CodeWriter writer(*this, code);
    for (uint32_t i = 0; i < use.paramCount; ++i) {
        writer.locals().add(i < use.paramIds.size() ? use.paramIds[i] : nullptr);
    }
    // Neighbours of one type are one entry.
    std::vector<std::pair<uint32_t, std::vector<uint8_t>>> groups;
    const auto addLocal = [&](const Node* id, const Node& type) {
        Bytes encoded;
        valueType(type, encoded);
        writer.locals().add(id);
        if (groups.empty() || groups.back().second != encoded.data) groups.emplace_back(0, std::move(encoded.data));
        ++groups.back().first;
    };
    while (const Node* list = c.takeList("local")) {
        Cursor items(*list);
        if (const Node* id = items.takeId()) {
            addLocal(id, items.next("a type"));
            items.finish();
            continue;
        }
        while (!items.done()) addLocal(nullptr, items.next("a type"));
    }
    code.u32(groups.size());
    for (const auto& [count, type] : groups) {
        code.u32(count);
        code.data.insert(code.data.end(), type.begin(), type.end());
    }
    writer.instructions(c);
    code.u8(0x0B);
    ++sections_[kCode].count;
    sections_[kCode].bytes.u32(code.data.size());
    sections_[kCode].bytes.append(code);

    if (localNames_.size() <= index) localNames_.resize(index + 1);
    for (const auto& [text, local] : writer.locals().names) localNames_[index].emplace_back(local, text.substr(1));
    std::sort(localNames_[index].begin(), localNames_[index].end());
}

void ModuleWriter::tableField(const Node& node) {
    Cursor c(node);
    c.takeId();
    const uint32_t index = nextTable_++;
    if (inlineNames(c, kTableKind, index)) return externType(c, kTableKind, sections_[kImport].bytes);
    SectionBytes& section = sections_[kTable];
    ++section.count;
    // `i64? reftype (elem ...)`: as large as its entries are many.
    const Node* first = c.peek();
    const bool hasAddress = first && (first->isAtom("i32") || first->isAtom("i64"));
    const Node* type = c.peek(hasAddress ? 1 : 0);
    if (type && isReferenceType(*type)) {
        const bool is64 = addressType(c);
        Elements items;
        referenceType(c.next("a reference type"), items.type);
        const Node* list = c.takeList("elem");
        if (!list) fail(node, "unexpected token: expected (elem");
        c.finish();
        Cursor entries(*list);
        elementItems(entries, items);
        section.bytes.append(items.type);
        exactLimits(section.bytes, is64, items.count());
        Bytes at;
        zeroOffset(at, is64);
        return writeElements(&at, index, false, items);
    }
    Bytes encoded;
    tableType(c, encoded);
    if (!c.done()) {
        section.bytes.u8(0x40);
        section.bytes.u8(0x00);
        constExpr(c, encoded);
    }
    section.bytes.append(encoded);
}

void ModuleWriter::memoryField(const Node& node) {
    Cursor c(node);
    c.takeId();
    const uint32_t index = nextMemory_++;
    if (inlineNames(c, kMemoryKind, index)) return externType(c, kMemoryKind, sections_[kImport].bytes);
    SectionBytes& section = sections_[kMemory];
    ++section.count;
    const bool is64 = addressType(c);
    if (const Node* list = c.takeList("data")) {
        Cursor items(*list);
        const std::string bytes = strings(items);
        exactLimits(section.bytes, is64, (bytes.size() + 0xFFFF) / 0x10000);
        Bytes at;
        zeroOffset(at, is64);
        writeData(&at, index, bytes);
    } else {
        limits(c, section.bytes, is64, true);
    }
    c.finish();
}

void ModuleWriter::globalField(const Node& node) {
    Cursor c(node);
    c.takeId();
    const uint32_t index = nextGlobal_++;
    if (inlineNames(c, kGlobalKind, index)) return externType(c, kGlobalKind, sections_[kImport].bytes);
    SectionBytes& section = sections_[kGlobal];
    ++section.count;
    globalType(c, section.bytes);
    constExpr(c, section.bytes);
}

void ModuleWriter::tagField(const Node& node) {
    Cursor c(node);
    c.takeId();
    const uint32_t index = nextTag_++;
    if (inlineNames(c, kTagKind, index)) return externType(c, kTagKind, sections_[kImport].bytes);
    ++sections_[kTag].count;
    externType(c, kTagKind, sections_[kTag].bytes);
}

void ModuleWriter::exportField(const Node& node) {
    Cursor c(node);
    const std::string& text = c.string("an export name");
    const Node& what = c.next("an export description");
    c.finish();
    const uint32_t kind = externKindOf(what, what.head());
    const Space* const spaces[5] = {&functions_, &tables_, &memories_, &globals_, &tags_};
    Cursor items(what);
    const uint32_t index = spaces[kind]->find(items.next("an index"));
    items.finish();
    addExport(node, text, kind, index);
}

void ModuleWriter::elementItems(Cursor& c, Elements& out) {
    const Node* first = c.peek();
    out.expressions = first && first->isList();
    while (!c.done()) {
        const Node& item = c.next("an element");
        if (!out.expressions) {
            out.functions.push_back(functions_.find(item));
            continue;
        }
        Bytes entry;
        if (item.isList("item")) {
            Cursor inner(item);
            constExpr(inner, entry);
        } else {
            CodeWriter(*this, entry).folded(item);
            entry.u8(0x0B);
        }
        out.entries.push_back(std::move(entry));
    }
}

void ModuleWriter::writeElements(const Bytes* at, uint32_t table, bool declarative, const Elements& items) {
    SectionBytes& section = sections_[kElement];
    ++section.count;
    // Function indices are written as such only for a plain function type.
    const bool expressions = items.expressions || !items.plainType();
    const bool shortForm = at && table == 0 && items.plainType();
    uint32_t flags = expressions ? 4 : 0;
    if (!at) {
        flags |= declarative ? 3 : 1;
    } else if (!shortForm) {
        flags |= 2;
    }
    section.bytes.u8(flags);
    if (at) {
        if (!shortForm) section.bytes.u32(table);
        section.bytes.append(*at);
    }
    if (!shortForm) {
        if (expressions) {
            section.bytes.append(items.type);
        } else {
            section.bytes.u8(0);
        }
    }
    section.bytes.u32(items.count());
    for (const Bytes& entry : items.entries) section.bytes.append(entry);
    for (const uint32_t function : items.functions) {
        if (expressions) section.bytes.op(Op::RefFunc);
        section.bytes.u32(function);
        if (expressions) section.bytes.u8(0x0B);
    }
}

void ModuleWriter::elementField(const Node& node) {
    Cursor c(node);
    c.takeId();
    const bool declarative = c.takeAtom("declare");
    uint32_t table = 0;
    bool active = false;
    Bytes at;
    const Node* reference = declarative ? nullptr : c.takeList("table");
    if (reference) {
        Cursor items(*reference);
        table = tables_.find(items.next("a table index"));
        items.finish();
    }
    if (!declarative) active = offset(c, at);
    if (reference && !active) fail(node, "unexpected token: expected an offset");

    Elements items;
    const Node* next = c.peek();
    if (next && isReferenceType(*next)) {
        referenceType(c.next("a reference type"), items.type);
        elementItems(c, items);
        if (!items.expressions && !items.functions.empty()) fail(*next, "unexpected token: expected an expression");
        items.expressions = true;
    } else {
        // Without `func`, only an active segment that names no table.
        if (!c.takeAtom("func") && (!active || reference)) fail(node, "unexpected token: expected func or a type");
        items.type.u8(0x70);
        while (!c.done()) items.functions.push_back(functions_.find(c.next("a function index")));
    }
    writeElements(active ? &at : nullptr, table, declarative, items);
}

void ModuleWriter::writeData(const Bytes* at, uint32_t memory, const std::string& bytes) {
    SectionBytes& section = sections_[kData];
    ++section.count;
    section.bytes.u8(!at ? 1 : memory != 0 ? 2 : 0);
    if (at && memory != 0) section.bytes.u32(memory);
    if (at) section.bytes.append(*at);
    section.bytes.text(bytes);
}

void ModuleWriter::dataField(const Node& node) {
    Cursor c(node);
    c.takeId();
    uint32_t memory = 0;
    const Node* reference = c.takeList("memory");
    if (reference) {
        Cursor items(*reference);
        memory = memories_.find(items.next("a memory index"));
        items.finish();
    }
    Bytes at;
    const bool active = offset(c, at);
    if (reference && !active) fail(node, "unexpected token: expected an offset");
    writeData(active ? &at : nullptr, memory, strings(c));
}

void ModuleWriter::encode(const Node& node) {
    const std::string_view head = node.head();
    if (head == "type" || head == "rec") return;
    if (head == "import") return importField(node);
    if (head == "func") return functionField(node);
    if (head == "table") return tableField(node);
    if (head == "memory") return memoryField(node);
    if (head == "global") return globalField(node);
    if (head == "tag") return tagField(node);
    if (head == "export") return exportField(node);
    if (head == "elem") return elementField(node);
    if (head == "data") return dataField(node);
    // `start`: declare() has refused the rest.
    if (started_) fail(node, "multiple start sections");
    started_ = true;
    Cursor c(node);
    sections_[kStart].bytes.u32(functions_.find(c.next("a function index")));
    c.finish();
}

// ---------------------------------------------------------------- Custom sections

// `(@custom "name" ((before|after) section)? "bytes"*)`
void ModuleWriter::custom(const Node& note) {
    static constexpr struct {
        std::string_view text;
        uint32_t id;
    } kNames[] = {{"type", kType},     {"import", kImport}, {"func", kFunction}, {"table", kTable},
                  {"memory", kMemory}, {"global", kGlobal}, {"export", kExport}, {"start", kStart},
                  {"elem", kElement},  {"code", kCode},     {"data", kData},     {"datacount", kDataCount},
                  {"tag", kTag}};
    Cursor c(note);
    Custom made;
    made.place = kLastPlace;
    made.name = c.string("a section name");
    if (!isValidUtf8(reinterpret_cast<const uint8_t*>(made.name.data()), static_cast<uint32_t>(made.name.size()))) {
        fail(note, "malformed UTF-8 encoding");
    }
    const Node* next = c.peek();
    if (next && next->isList()) {
        const Node& place = c.next("a place");
        const bool after = place.isList("after");
        if (!after && !place.isList("before")) fail(place, "malformed section placement");
        Cursor items(place);
        const Node& section = items.next("a section");
        items.finish();
        if (section.isAtom("first") && !after) {
            made.place = 0;
        } else if (!(section.isAtom("last") && after)) {
            const auto* const found = std::find_if(std::begin(kNames), std::end(kNames),
                                                   [&](const auto& entry) { return section.isAtom(entry.text); });
            if (found == std::end(kNames)) fail(section, "malformed section kind");
            const auto* const order = std::find(std::begin(kOrder), std::end(kOrder), found->id);
            made.place = 2 * static_cast<uint32_t>(order - std::begin(kOrder)) + (after ? 1 : 0);
        }
    }
    made.payload = strings(c);
    customs_.push_back(std::move(made));
}

void ModuleWriter::nameSection(Bytes& out) const {
    const auto subsection = [&](uint32_t id, const Bytes& content) { appendSection(out, id, content); };
    using Names = std::map<uint32_t, std::string>;
    const auto nameMap = [&](uint32_t id, const Names& names) {
        if (names.empty()) return;
        Bytes content;
        content.u32(names.size());
        for (const auto& [index, text] : names) {
            content.u32(index);
            content.text(text);
        }
        subsection(id, content);
    };
    const auto spaceNames = [](const Space& space) {
        Names names;
        for (const auto& [id, index] : space.names) names.emplace(index, id.substr(1));
        return names;
    };
    if (!moduleName_.empty()) {
        Bytes content;
        content.text(moduleName_);
        subsection(0, content);
    }
    Names functionNames = spaceNames(functions_);
    for (const auto& [index, text] : functionNotes_) functionNames[index] = text;
    nameMap(1, functionNames);
    Bytes locals;
    uint32_t named = 0;
    for (size_t f = 0; f < localNames_.size(); ++f) {
        if (localNames_[f].empty()) continue;
        ++named;
        locals.u32(f);
        locals.u32(localNames_[f].size());
        for (const auto& [index, text] : localNames_[f]) {
            locals.u32(index);
            locals.text(text);
        }
    }
    if (named != 0) {
        Bytes content;
        content.u32(named);
        content.append(locals);
        subsection(2, content);
    }
    nameMap(4, spaceNames(typeSpace_));
    nameMap(5, spaceNames(tables_));
    nameMap(6, spaceNames(memories_));
    nameMap(7, spaceNames(globals_));
    nameMap(8, spaceNames(elements_));
    nameMap(9, spaceNames(datas_));
    nameMap(11, spaceNames(tags_));
}

std::vector<uint8_t> ModuleWriter::finish() {
    Bytes out;
    append(out, std::string_view("\0asm\1\0\0\0", 8));
    const auto customsAt = [&](uint32_t place) {
        for (const Custom& entry : customs_) {
            if (entry.place != place) continue;
            Bytes content;
            content.text(entry.name);
            append(content, entry.payload);
            appendSection(out, kCustomSection, content);
        }
    };
    sections_[kType].count += implicitCount_;
    sections_[kType].bytes.append(implicitTypes_);
    if (datas_.count != 0) sections_[kDataCount].bytes.u32(datas_.count);
    for (uint32_t i = 0; i < std::size(kOrder); ++i) {
        customsAt(2 * i);
        const uint32_t id = kOrder[i];
        const SectionBytes& section = sections_[id];
        if (!section.bytes.data.empty()) {
            Bytes content;
            if (id != kStart && id != kDataCount) content.u32(section.count);
            content.append(section.bytes);
            appendSection(out, id, content);
        }
        customsAt(2 * i + 1);
    }
    customsAt(kLastPlace);
    Bytes names;
    nameSection(names);
    if (!names.data.empty()) {
        Bytes content;
        content.text("name");
        content.append(names);
        appendSection(out, kCustomSection, content);
    }
    return std::move(out.data);
}

std::vector<uint8_t> ModuleWriter::write(const Node& list, size_t first) {
    Cursor all(list, first);
    if (const Node* id = all.takeId()) moduleName_ = id->text.substr(1);
    std::vector<const Node*> fields;
    while (!all.done()) {
        const Node& node = all.next("a field");
        if (!node.isList()) fail(node, "unexpected token " + node.text);
        fields.push_back(&node);
    }
    // A type may name one that comes later, so all the names come first.
    for (const Node* node : fields) {
        if (node->isList("type")) {
            Cursor c(*node);
            typeSpace_.add(c.takeId());
        } else if (node->isList("rec")) {
            for (Cursor c(*node); !c.done();) {
                const Node& inner = c.next("a type");
                if (!inner.isList("type")) fail(inner, "unexpected token: expected (type");
                Cursor items(inner);
                typeSpace_.add(items.takeId());
            }
        }
    }
    for (const Node* node : fields) {
        if (node->isList("type") || node->isList("rec")) declareTypes(*node);
    }
    for (const Node* node : fields) declare(*node);
    for (const Node* node : fields) encode(*node);
    for (const Note& note : list.notes) {
        if (note.node.items[0].text == "custom") custom(note.node);
        if (note.node.items[0].text == "name" && note.node.items.size() == 2) moduleName_ = note.node.items[1].text;
    }
    return finish();
}

// ---------------------------------------------------------------- Entry points

std::vector<uint8_t> assembleModule(const Node& list, size_t first) {
    // `(module $id? binary "..."*)` and `(module $id? quote "..."*)`.
    Cursor c(list, first);
    c.takeId();
    const bool binary = c.takeAtom("binary");
    if (binary || c.takeAtom("quote")) {
        std::string text;
        while (!c.done()) {
            text += c.string("a string");
            if (!binary) text += ' ';
        }
        if (!binary) return assemble(text);
        return {text.begin(), text.end()};
    }
    return ModuleWriter().write(list, first);
}

std::vector<uint8_t> assemble(std::string_view source) {
    const Node root = parseSource(source);
    if (root.items.size() == 1 && root.items[0].isList("module")) return assembleModule(root.items[0], 1);
    return assembleModule(root, 0);
}

}  // namespace bronze::wasm::wat
