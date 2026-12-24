#include "wasm/module_decoder.h"

#include <algorithm>

namespace bronze::wasm {

namespace {

constexpr uint8_t kModuleName = 0;
constexpr uint8_t kLocalNames = 2;
constexpr uint8_t kLabelNames = 3;

bool isNameMap(uint8_t id) {
    switch (static_cast<NameKind>(id)) {
        case NameKind::Function:
        case NameKind::Type:
        case NameKind::Table:
        case NameKind::Memory:
        case NameKind::Global:
        case NameKind::Element:
        case NameKind::Data:
        case NameKind::Tag:
            return true;
    }
    return false;
}

// Entries come in ascending order of index, each once; one out of order ends
// the map there. `add` takes the index and the name.
template <typename Add>
void readNameMap(Reader& r, Add add) {
    const uint32_t n = r.u32("names count");
    uint32_t next = 0;
    for (uint32_t i = 0; i < n && r.ok(); ++i) {
        const uint32_t index = r.u32("index");
        const ByteRange text = r.name("name");
        if (!r.ok()) return;
        if (index < next || index == kNoIndex) {
            r.fail(r.pos(), "names out of order");
            return;
        }
        next = index + 1;
        add(index, text);
    }
}

void readIndirectNameMap(Reader& r, std::vector<FunctionNameEntry>& out) {
    const uint32_t n = r.u32("names count");
    uint32_t next = 0;
    for (uint32_t i = 0; i < n && r.ok(); ++i) {
        const uint32_t function = r.u32("function index");
        if (!r.ok()) return;
        if (function < next || function == kNoIndex) {
            r.fail(r.pos(), "names out of order");
            return;
        }
        next = function + 1;
        readNameMap(r, [&](uint32_t index, ByteRange text) {
            out.push_back({function, index, text});
        });
    }
}

}  // namespace

void decodeNames(Module& out, ByteRange payload) {
    CompileError ignored;
    Reader r(out.bytes.data(), payload.offset, payload.offset + payload.size, ignored);
    bool seen[256] = {};
    while (r.ok() && !r.atEnd()) {
        const uint8_t id = r.u8("name type");
        const uint32_t size = r.u32("name payload length");
        const ByteRange body = r.bytes(size, "name payload");
        if (!r.ok()) return;
        if (seen[id]) continue;
        seen[id] = true;
        // Its own reader, so a fault in one subsection leaves the next readable.
        CompileError fault;
        Reader sub(out.bytes.data(), body.offset, body.offset + body.size, fault);
        if (id == kModuleName) {
            out.names.module = sub.name("module name");
        } else if (id == kLocalNames) {
            readIndirectNameMap(sub, out.names.locals);
        } else if (id == kLabelNames) {
            readIndirectNameMap(sub, out.names.labels);
        } else if (isNameMap(id)) {
            std::vector<NameEntry>& entries = out.names.byKind[id];
            readNameMap(sub, [&](uint32_t index, ByteRange text) {
                entries.push_back({index, text});
            });
        }
    }
}

std::string_view Module::name(NameKind kind, uint32_t index) const {
    const std::vector<NameEntry>& entries = names.byKind[static_cast<size_t>(kind)];
    const auto it = std::lower_bound(entries.begin(), entries.end(), index,
                                     [](const NameEntry& e, uint32_t i) { return e.index < i; });
    if (it == entries.end() || it->index != index) return {};
    return text(it->text);
}

std::string_view Module::localName(uint32_t function, uint32_t local) const {
    const auto it = std::lower_bound(
        names.locals.begin(), names.locals.end(), FunctionNameEntry{function, local, {}},
        [](const FunctionNameEntry& a, const FunctionNameEntry& b) {
            return a.function != b.function ? a.function < b.function : a.index < b.index;
        });
    if (it == names.locals.end() || it->function != function || it->index != local) return {};
    return text(it->text);
}

}  // namespace bronze::wasm
