#include "wasm/module_decoder.h"

#include <algorithm>
#include <cstring>
#include <set>

// The type section: recursion groups of function, struct and array types.

namespace bronze::wasm {

namespace {

constexpr uint8_t kGroupForm = 0x4E;
constexpr uint8_t kSubFinalForm = 0x4F;
constexpr uint8_t kSubForm = 0x50;
constexpr uint8_t kArrayForm = 0x5E;
constexpr uint8_t kStructForm = 0x5F;
constexpr uint8_t kFuncForm = 0x60;
constexpr uint8_t kPacked16 = 0x77;
constexpr uint8_t kPacked8 = 0x78;

// Whether a field declared `sub` serves where `super` is declared: as itself
// when it can be written, else as a subtype.
bool fieldMatches(const FieldType& sub, const FieldType& super) {
    if (sub.isMutable != super.isMutable || sub.packedBytes != super.packedBytes) return false;
    return sub.isMutable ? sub.type == super.type : isSubtype(sub.type, super.type);
}

bool typeMatches(const TypeInfo& sub, const TypeInfo& super) {
    if (sub.kind != super.kind) return false;
    if (sub.kind == TypeKind::Func) {
        return sub.params.size() == super.params.size() && sub.results.size() == super.results.size() &&
               std::equal(sub.params.begin(), sub.params.end(), super.params.begin(),
                          [](ValType a, ValType b) { return isSubtype(b, a); }) &&
               std::equal(sub.results.begin(), sub.results.end(), super.results.begin(),
                          [](ValType a, ValType b) { return isSubtype(a, b); });
    }
    return sub.fields.size() >= super.fields.size() &&
           std::equal(super.fields.begin(), super.fields.end(), sub.fields.begin(),
                      [](const FieldType& b, const FieldType& a) { return fieldMatches(a, b); });
}

}  // namespace

FieldType ModuleDecoder::fieldType() {
    FieldType field;
    const int form = r_.peek();
    if (form == kPacked8 || form == kPacked16) {
        r_.u8("field type");
        field.packedBytes = form == kPacked8 ? 1 : 2;
    } else {
        field.type = r_.valType();
    }
    const uint32_t at = r_.pos();
    const uint8_t mut = r_.u8("mutability");
    if (r_.ok() && mut > 1) {
        r_.fail(at, "invalid mutability bit, expected 0 (immutable) or 1 (mutable)");
    }
    field.isMutable = mut == 1;
    return field;
}

void ModuleDecoder::compositeType(uint8_t form, uint32_t at, TypeDefinition& out) {
    switch (form) {
        case kFuncForm: {
            out.kind = TypeKind::Func;
            const uint32_t params = count("param count", kMaxParams);
            for (uint32_t k = 0; k < params && r_.ok(); ++k) out.params.push_back(r_.valType());
            const uint32_t results = count("return count", kMaxResults);
            for (uint32_t k = 0; k < results && r_.ok(); ++k) out.results.push_back(r_.valType());
            return;
        }
        case kStructForm: {
            out.kind = TypeKind::Struct;
            const uint32_t fields = count("field count", kMaxFields);
            for (uint32_t k = 0; k < fields && r_.ok(); ++k) out.fields.push_back(fieldType());
            return;
        }
        case kArrayForm:
            out.kind = TypeKind::Array;
            out.fields.push_back(fieldType());
            return;
        default:
            r_.fail(at, formatMessage("unknown type form: 0x%02x, expected 0x60, 0x5f or 0x5e",
                                      static_cast<unsigned>(form)));
    }
}

void ModuleDecoder::typeDefinition(TypeDefinition& out, uint32_t self, uint32_t& super) {
    uint32_t at = r_.pos();
    uint8_t form = r_.u8("type kind");
    if (!r_.ok()) return;
    if (form == kSubForm || form == kSubFinalForm) {
        out.isFinal = form == kSubFinalForm;
        const uint32_t countAt = r_.pos();
        const uint32_t supers = r_.u32("supertype count");
        if (r_.ok() && supers > 1) {
            r_.fail(countAt, formatMessage("%u supertypes, expected at most 1", supers));
        }
        if (supers == 1 && r_.ok()) {
            const uint32_t superAt = r_.pos();
            super = r_.u32("supertype");
            if (r_.ok() && super >= self) {
                r_.fail(superAt, formatMessage("type %u: supertype %u is not declared before it", self, super));
            }
            if (r_.ok()) out.super = r_.declaredType(super, superAt, true);
        }
        at = r_.pos();
        form = r_.u8("type kind");
        if (!r_.ok()) return;
    }
    compositeType(form, at, out);
}

void ModuleDecoder::typeGroup() {
    const uint32_t at = r_.pos();
    uint32_t members = 1;
    if (r_.peek() == kGroupForm) {
        r_.u8("type kind");
        members = count("recursive group size", kMaxTypes);
        if (!r_.ok() || members == 0) return;
    }
    const auto first = static_cast<uint32_t>(m_.types.size());
    if (members > kMaxTypes - first) {
        r_.fail(at, formatMessage("types count exceeds internal limit of %u", kMaxTypes));
        return;
    }

    r_.setTypes(&m_, first, members);
    std::vector<TypeDefinition> group(members);
    std::vector<uint32_t> supers(members, kNoIndex);
    for (uint32_t i = 0; i < members && r_.ok(); ++i) typeDefinition(group[i], first + i, supers[i]);
    r_.setTypes(&m_);
    if (!r_.ok()) return;

    const uint32_t firstId = internTypes(group);
    if (firstId == kNoIndex) {
        r_.fail(at, "too many types in the process");
        return;
    }
    for (uint32_t i = 0; i < members; ++i) {
        const TypeInfo& info = typeInfo(firstId + i);
        FuncType type;
        type.first = static_cast<uint32_t>(m_.typePool.size());
        type.paramCount = static_cast<uint32_t>(info.params.size());
        type.resultCount = static_cast<uint32_t>(info.results.size());
        type.id = info.id;
        type.kind = info.kind;
        m_.typePool.insert(m_.typePool.end(), info.params.begin(), info.params.end());
        m_.typePool.insert(m_.typePool.end(), info.results.begin(), info.results.end());
        m_.types.push_back(type);
    }
    for (uint32_t i = 0; i < members; ++i) {
        if (supers[i] == kNoIndex) continue;
        const TypeInfo& info = typeInfo(firstId + i);
        const TypeInfo& super = typeInfo(info.super);
        const char* why = super.isFinal                                    ? "is final"
                          : !typeMatches(info, super)                      ? "does not match"
                          : info.ancestors.size() > kMaxSubtypingDepth + 1 ? "is too deep"
                                                                           : nullptr;
        if (why) {
            r_.fail(at, formatMessage("type %u: supertype %u %s", first + i, supers[i], why));
            return;
        }
    }
}

void ModuleDecoder::typeSection() {
    const uint32_t groups = count("types count", kMaxTypes);
    m_.types.reserve(groups);
    for (uint32_t i = 0; i < groups && r_.ok(); ++i) typeGroup();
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
        return std::memcmp(m_.typePool.data() + x.first, m_.typePool.data() + y.first,
                           size * sizeof(ValType)) < 0;
    };
    std::set<uint32_t, decltype(less)> seen(less);
    for (uint32_t i = 0; i < m_.types.size(); ++i) {
        FuncType& type = m_.types[i];
        type.canonical = type.kind == TypeKind::Func ? *seen.insert(i).first : i;
    }
}

}  // namespace bronze::wasm
