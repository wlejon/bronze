#include "wasm/module_decoder.h"

#include <cstring>
#include <set>
#include <string>
#include <string_view>

namespace bronze::wasm {

namespace {

enum SectionId : uint8_t {
    kCustom = 0,
    kType = 1,
    kImport = 2,
    kFunction = 3,
    kTable = 4,
    kMemory = 5,
    kGlobal = 6,
    kExport = 7,
    kStart = 8,
    kElement = 9,
    kCode = 10,
    kData = 11,
    kDataCount = 12,
    kTag = 13,
    kSectionCount = 14,
};

constexpr const char* kSectionNames[kSectionCount] = {
    "Custom", "Type",    "Import", "Function", "Table",     "Memory", "Global",
    "Export", "Start",   "Element", "Code",    "Data",      "DataCount", "Tag",
};

// Where each section stands in the module, by id: tags come after memories
// and the data count before the code.
constexpr uint32_t kSectionOrder[kSectionCount] = {0, 1, 2, 3, 4, 5, 7, 8, 9, 10, 12, 13, 11, 6};

}  // namespace

ModuleDecoder::ModuleDecoder(Module& out, CompileError& error)
    : m_(out), r_(out.bytes.data(), 0, static_cast<uint32_t>(out.bytes.size()), error) {}

bool ModuleDecoder::run() {
    if (!checkHeader()) return false;
    const uint32_t moduleEnd = r_.end();
    while (r_.ok() && !r_.atEnd()) {
        const uint32_t at = r_.pos();
        const uint8_t id = r_.u8("section code");
        if (id >= kSectionCount) {
            return r_.fail(at, formatMessage("unknown section code #0x%02x",
                                             static_cast<unsigned>(id)));
        }
        const uint32_t size = r_.u32("section length");
        if (!r_.ok()) return false;
        const uint32_t start = r_.pos();
        if (size > r_.remaining()) {
            return r_.fail(at, formatMessage("section (code %u, \"%s\") extends past end of the "
                                             "module (length %u, remaining bytes %u)",
                                             static_cast<unsigned>(id), kSectionNames[id], size,
                                             r_.remaining()));
        }
        if (!checkOrder(id, at)) return false;
        r_.setEnd(start + size);
        decodeSection(id);
        if (!r_.ok()) return false;
        if (!r_.atEnd()) {
            return r_.fail(r_.pos(), formatMessage("section was shorter than expected size "
                                                   "(%u bytes expected, %u decoded)",
                                                   size, r_.pos() - start));
        }
        r_.setEnd(moduleEnd);
    }
    if (!r_.ok()) return false;
    finish();
    if (!r_.ok()) return false;
    if (nameSection_.size != 0) decodeNames(m_, nameSection_);
    return true;
}

bool ModuleDecoder::checkHeader() {
    static constexpr uint8_t kMagic[4] = {0x00, 0x61, 0x73, 0x6D};
    static constexpr uint8_t kVersion[4] = {0x01, 0x00, 0x00, 0x00};
    if (r_.atEnd()) return r_.fail(0, "BufferSource argument is empty");
    const auto word = [&](const uint8_t (&want)[4], const char* what) {
        const uint32_t at = r_.pos();
        const ByteRange got = r_.bytes(4, what);
        if (!r_.ok()) return false;
        const uint8_t* b = m_.bytes.data() + got.offset;
        if (std::memcmp(b, want, 4) == 0) return true;
        return r_.fail(at, formatMessage("expected %s %02x %02x %02x %02x, "
                                         "found %02x %02x %02x %02x",
                                         what, static_cast<unsigned>(want[0]),
                                         static_cast<unsigned>(want[1]),
                                         static_cast<unsigned>(want[2]),
                                         static_cast<unsigned>(want[3]),
                                         static_cast<unsigned>(b[0]), static_cast<unsigned>(b[1]),
                                         static_cast<unsigned>(b[2]),
                                         static_cast<unsigned>(b[3])));
    };
    return word(kMagic, "magic word") && word(kVersion, "version");
}

bool ModuleDecoder::checkOrder(uint8_t id, uint32_t at) {
    if (id == kCustom) return true;
    const uint32_t order = kSectionOrder[id];
    if (order <= lastOrder_) {
        return r_.fail(at, formatMessage("unexpected section <%s>", kSectionNames[id]));
    }
    lastOrder_ = order;
    return true;
}

void ModuleDecoder::decodeSection(uint8_t id) {
    switch (id) {
        case kCustom: return customSection();
        case kType: return typeSection();
        case kImport: return importSection();
        case kFunction: return functionSection();
        case kTable: return tableSection();
        case kMemory: return memorySection();
        case kGlobal: return globalSection();
        case kExport: return exportSection();
        case kStart: return startSection();
        case kElement: return elementSection();
        case kCode: return codeSection();
        case kData: return dataSection();
        case kDataCount: return dataCountSection();
        case kTag: return tagSection();
        default: break;
    }
}

void ModuleDecoder::finish() {
    const size_t defined = m_.functions.size() - m_.importedFunctions;
    if (!sawCode_ && defined != 0) {
        r_.fail(r_.pos(), formatMessage("function count is %u, but code section is absent",
                                        static_cast<uint32_t>(defined)));
    } else if (m_.dataCount.has_value() && *m_.dataCount != m_.data.size()) {
        r_.fail(r_.pos(), formatMessage("data segments count %u mismatch (%u expected)",
                                        static_cast<uint32_t>(m_.data.size()), *m_.dataCount));
    }
}

uint32_t ModuleDecoder::count(const char* what, uint32_t limit) {
    const uint32_t at = r_.pos();
    const uint32_t n = r_.u32(what);
    if (!r_.ok()) return 0;
    if (n > limit) {
        r_.fail(at, formatMessage("%s of %u exceeds internal limit of %u", what, n, limit));
        return 0;
    }
    if (n > r_.remaining()) {
        r_.fail(at, formatMessage("%s of %u exceeds the %u bytes left in the section", what, n,
                                  r_.remaining()));
        return 0;
    }
    return n;
}

bool ModuleDecoder::room(size_t size, uint32_t limit, const char* what) {
    if (size < limit) return true;
    return r_.fail(r_.pos(), formatMessage("%s exceeds internal limit of %u", what, limit));
}

bool ModuleDecoder::index(uint32_t& out, size_t size, const char* what) {
    const uint32_t at = r_.pos();
    out = r_.u32(what);
    if (!r_.ok()) return false;
    if (out >= size) {
        return r_.fail(at, formatMessage("%s %u out of bounds (%u entries)", what, out,
                                         static_cast<uint32_t>(size)));
    }
    return true;
}

bool ModuleDecoder::funcTypeIndex(uint32_t& out) {
    return index(out, m_.types.size(), "type index");
}

void ModuleDecoder::customSection() {
    CustomSection section;
    section.name = r_.name("section name");
    if (!r_.ok()) return;
    section.payload = r_.bytes(r_.remaining(), "custom section");
    if (nameSection_.size == 0 && m_.text(section.name) == "name") nameSection_ = section.payload;
    m_.customSections.push_back(section);
}

void ModuleDecoder::typeSection() {
    const uint32_t n = count("types count", kMaxTypes);
    m_.types.reserve(n);
    for (uint32_t i = 0; i < n && r_.ok(); ++i) {
        const uint32_t at = r_.pos();
        const uint8_t form = r_.u8("type kind");
        if (!r_.ok()) return;
        if (form != 0x60) {
            r_.fail(at, formatMessage("unknown type form: 0x%02x, expected 0x60",
                                      static_cast<unsigned>(form)));
            return;
        }
        FuncType type;
        type.first = static_cast<uint32_t>(m_.typePool.size());
        type.paramCount = count("param count", kMaxParams);
        for (uint32_t k = 0; k < type.paramCount && r_.ok(); ++k) {
            m_.typePool.push_back(r_.valType());
        }
        type.resultCount = count("return count", kMaxResults);
        for (uint32_t k = 0; k < type.resultCount && r_.ok(); ++k) {
            m_.typePool.push_back(r_.valType());
        }
        if (r_.ok()) m_.types.push_back(type);
    }
    if (r_.ok()) assignCanonicalTypes();
}

void ModuleDecoder::assignCanonicalTypes() {
    const auto less = [this](uint32_t a, uint32_t b) {
        const FuncType& x = m_.types[a];
        const FuncType& y = m_.types[b];
        if (x.paramCount != y.paramCount) return x.paramCount < y.paramCount;
        if (x.resultCount != y.resultCount) return x.resultCount < y.resultCount;
        const uint32_t size = x.paramCount + x.resultCount;
        if (size == 0) return false;
        return std::memcmp(m_.typePool.data() + x.first, m_.typePool.data() + y.first, size) < 0;
    };
    std::set<uint32_t, decltype(less)> seen(less);
    for (uint32_t i = 0; i < m_.types.size(); ++i) {
        m_.types[i].canonical = *seen.insert(i).first;
    }
}

bool ModuleDecoder::limits(Limits& out, bool isMemory) {
    const char* what = isMemory ? "memory" : "table";
    const uint32_t at = r_.pos();
    const uint8_t flags = r_.u8(isMemory ? "memory limits flags" : "table limits flags");
    if (!r_.ok()) return false;
    out.hasMax = (flags & 1) != 0;
    out.shared = (flags & 2) != 0;
    out.is64 = (flags & 4) != 0;
    if (flags > 7 || (out.shared && !isMemory)) {
        return r_.fail(at, formatMessage("invalid %s limits flags 0x%x", what,
                                         static_cast<unsigned>(flags)));
    }
    if (out.shared && !out.hasMax) {
        return r_.fail(at, "shared memory must have a maximum defined");
    }

    const uint64_t cap = !isMemory  ? ~uint64_t{0}
                         : out.is64 ? kMaxMemory64Pages
                                    : kMaxMemory32Pages;
    const char* unit = isMemory ? "pages" : "elements";
    const auto bound = [&](const char* which) -> uint64_t {
        const uint32_t start = r_.pos();
        const uint64_t v = out.is64 ? r_.u64(which) : r_.u32(which);
        if (r_.ok() && v > cap) {
            r_.fail(start, formatMessage("%s (%llu %s) is larger than the limit (%llu %s)", which,
                                         static_cast<unsigned long long>(v), unit,
                                         static_cast<unsigned long long>(cap), unit));
        }
        return v;
    };
    out.min = bound(isMemory ? "initial memory size" : "initial table size");
    if (out.hasMax && r_.ok()) {
        const uint32_t start = r_.pos();
        out.max = bound(isMemory ? "maximum memory size" : "maximum table size");
        if (r_.ok() && out.max < out.min) {
            r_.fail(start, formatMessage("maximum %s size (%llu %s) is lower than the initial "
                                         "(%llu %s)",
                                         what, static_cast<unsigned long long>(out.max), unit,
                                         static_cast<unsigned long long>(out.min), unit));
        }
    }
    return r_.ok();
}

bool ModuleDecoder::tableType(Table& out) {
    out.element = r_.refType();
    return r_.ok() && limits(out.limits, false);
}

bool ModuleDecoder::memoryType(Memory& out) {
    if (!m_.memories.empty()) {
        return r_.fail(r_.pos(), "multiple memories are not allowed");
    }
    return limits(out.limits, true);
}

bool ModuleDecoder::globalType(Global& out) {
    out.type = r_.valType();
    const uint32_t at = r_.pos();
    const uint8_t mut = r_.u8("mutability");
    if (!r_.ok()) return false;
    if (mut > 1) return r_.fail(at, "invalid mutability bit, expected 0 (immutable) or 1 (mutable)");
    out.isMutable = mut == 1;
    return true;
}

bool ModuleDecoder::tagType(uint32_t& out) {
    const uint32_t at = r_.pos();
    const uint8_t attribute = r_.u8("tag attribute");
    if (!r_.ok()) return false;
    if (attribute != 0) {
        return r_.fail(at, formatMessage("tag attribute %u not supported",
                                         static_cast<unsigned>(attribute)));
    }
    const uint32_t typeAt = r_.pos();
    if (!funcTypeIndex(out)) return false;
    if (m_.types[out].resultCount != 0) {
        return r_.fail(typeAt, formatMessage("tag signature %u has non-void return", out));
    }
    return true;
}

void ModuleDecoder::importSection() {
    const uint32_t n = count("imports count", kMaxImports);
    m_.imports.reserve(n);
    for (uint32_t i = 0; i < n && r_.ok(); ++i) {
        Import entry;
        entry.module = r_.name("module name");
        entry.name = r_.name("field name");
        const uint32_t at = r_.pos();
        const uint8_t kind = r_.u8("import kind");
        if (!r_.ok()) return;
        if (kind > static_cast<uint8_t>(ExternKind::Tag)) {
            r_.fail(at, formatMessage("unknown import desc code 0x%02x",
                                      static_cast<unsigned>(kind)));
            return;
        }
        entry.kind = static_cast<ExternKind>(kind);
        switch (entry.kind) {
            case ExternKind::Function: {
                Function f;
                f.imported = true;
                if (!funcTypeIndex(f.type)) return;
                entry.index = m_.importedFunctions++;
                m_.functions.push_back(f);
                break;
            }
            case ExternKind::Table: {
                Table t;
                t.imported = true;
                if (!room(m_.tables.size(), kMaxTables, "tables count") || !tableType(t)) return;
                entry.index = m_.importedTables++;
                m_.tables.push_back(t);
                break;
            }
            case ExternKind::Memory: {
                Memory mem;
                mem.imported = true;
                if (!memoryType(mem)) return;
                entry.index = m_.importedMemories++;
                m_.memories.push_back(mem);
                break;
            }
            case ExternKind::Global: {
                Global g;
                g.imported = true;
                if (!globalType(g)) return;
                entry.index = m_.importedGlobals++;
                m_.globals.push_back(g);
                break;
            }
            case ExternKind::Tag: {
                Tag t;
                t.imported = true;
                if (!tagType(t.type)) return;
                entry.index = m_.importedTags++;
                m_.tags.push_back(t);
                break;
            }
        }
        m_.imports.push_back(entry);
    }
}

void ModuleDecoder::functionSection() {
    const uint32_t n = count("functions count", kMaxFunctions - m_.importedFunctions);
    m_.functions.reserve(m_.functions.size() + n);
    for (uint32_t i = 0; i < n && r_.ok(); ++i) {
        Function f;
        if (funcTypeIndex(f.type)) m_.functions.push_back(f);
    }
}

void ModuleDecoder::tableSection() {
    const uint32_t n = count("tables count", kMaxTables - m_.importedTables);
    for (uint32_t i = 0; i < n && r_.ok(); ++i) {
        Table t;
        if (tableType(t)) m_.tables.push_back(t);
    }
}

void ModuleDecoder::memorySection() {
    const uint32_t n = count("memories count", 1);
    for (uint32_t i = 0; i < n && r_.ok(); ++i) {
        Memory mem;
        if (memoryType(mem)) m_.memories.push_back(mem);
    }
}

void ModuleDecoder::tagSection() {
    const uint32_t n = count("tags count", kMaxTags - m_.importedTags);
    for (uint32_t i = 0; i < n && r_.ok(); ++i) {
        Tag t;
        if (tagType(t.type)) m_.tags.push_back(t);
    }
}

void ModuleDecoder::exportSection() {
    const uint32_t n = count("exports count", kMaxExports);
    m_.exports.reserve(n);
    std::set<std::string_view> seen;
    for (uint32_t i = 0; i < n && r_.ok(); ++i) {
        const uint32_t at = r_.pos();
        Export entry;
        entry.name = r_.name("field name");
        const uint32_t kindAt = r_.pos();
        const uint8_t kind = r_.u8("export kind");
        if (!r_.ok()) return;
        bool found = false;
        switch (kind) {
            case 0: found = index(entry.index, m_.functions.size(), "function index"); break;
            case 1: found = index(entry.index, m_.tables.size(), "table index"); break;
            case 2: found = index(entry.index, m_.memories.size(), "memory index"); break;
            case 3: found = index(entry.index, m_.globals.size(), "global index"); break;
            case 4: found = index(entry.index, m_.tags.size(), "tag index"); break;
            default:
                r_.fail(kindAt, formatMessage("invalid export kind 0x%02x",
                                              static_cast<unsigned>(kind)));
                break;
        }
        if (!found) return;
        entry.kind = static_cast<ExternKind>(kind);
        if (entry.kind == ExternKind::Function) m_.functions[entry.index].referenced = true;
        const std::string_view text = m_.text(entry.name);
        if (!seen.insert(text).second) {
            r_.fail(at, "Duplicate export name '" + std::string(text) + "' for " +
                            externKindName(entry.kind) + " " + std::to_string(entry.index));
            return;
        }
        m_.exports.push_back(entry);
    }
}

void ModuleDecoder::startSection() {
    const uint32_t at = r_.pos();
    uint32_t f = 0;
    if (!index(f, m_.functions.size(), "start function index")) return;
    const FuncType& type = m_.types[m_.functions[f].type];
    if (type.paramCount != 0 || type.resultCount != 0) {
        r_.fail(at, "invalid start function: non-zero parameter or return count");
        return;
    }
    m_.startFunction = f;
}

void ModuleDecoder::codeSection() {
    sawCode_ = true;
    const uint32_t at = r_.pos();
    const uint32_t n = r_.u32("body count");
    if (!r_.ok()) return;
    const uint32_t expected =
        static_cast<uint32_t>(m_.functions.size()) - m_.importedFunctions;
    if (n != expected) {
        r_.fail(at, formatMessage("function body count %u mismatch (%u expected)", n, expected));
        return;
    }
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t sizeAt = r_.pos();
        const uint32_t size = r_.u32("body size");
        if (!r_.ok()) return;
        if (size > kMaxFunctionSize) {
            r_.fail(sizeAt, formatMessage("size %u > maximum function size %u", size,
                                          kMaxFunctionSize));
            return;
        }
        m_.functions[m_.importedFunctions + i].body = r_.bytes(size, "function body");
        if (!r_.ok()) return;
    }
}

}  // namespace bronze::wasm
