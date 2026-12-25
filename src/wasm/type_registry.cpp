#include "wasm/type_registry.h"

#include "wasm/module.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

namespace bronze::wasm {

namespace {

constexpr uint32_t kChunkBits = 12;
constexpr uint32_t kChunkSize = 1u << kChunkBits;

using Chunk = std::array<const TypeInfo*, kChunkSize>;

struct TypeTable {
    std::mutex mu;
    std::unordered_map<std::string, uint32_t> groups;  // the first member's id
    uint32_t next = 1;                                 // 0 is no type
    // Read without the lock: an id is known only once its entry is written.
    std::array<std::atomic<Chunk*>, kMaxTypeIds / kChunkSize> chunks{};
};

TypeTable& typeTable() {
    // Never destroyed: compiled code and other threads may outlive static teardown.
    static auto* table = new TypeTable();
    return *table;
}

void appendWord(std::string& key, uint32_t word) {
    for (uint32_t i = 0; i < 4; ++i) key.push_back(static_cast<char>((word >> (8 * i)) & 0xFFu));
}

std::string keyOf(std::span<const TypeDefinition> group) {
    std::string key;
    for (const TypeDefinition& def : group) {
        appendWord(key, static_cast<uint32_t>(def.kind) | (def.isFinal ? 0x100u : 0u));
        appendWord(key, typeBits(def.super));
        appendWord(key, static_cast<uint32_t>(def.params.size()));
        for (const ValType t : def.params) appendWord(key, typeBits(t));
        appendWord(key, static_cast<uint32_t>(def.results.size()));
        for (const ValType t : def.results) appendWord(key, typeBits(t));
        appendWord(key, static_cast<uint32_t>(def.fields.size()));
        for (const FieldType& field : def.fields) {
            appendWord(key, typeBits(field.type));
            appendWord(key, field.packedBytes | (field.isMutable ? 0x100u : 0u));
        }
    }
    return key;
}

void layOut(TypeInfo& info) {
    info.traced = std::any_of(info.fields.begin(), info.fields.end(),
                              [](const FieldType& field) { return isRefType(field.type); });
    if (info.kind == TypeKind::Array) {
        info.stride = storageBytes(info.fields[0], info.traced);
        return;
    }
    uint32_t at = kCellDataOffset;
    info.offsets.reserve(info.fields.size());
    for (const FieldType& field : info.fields) {
        const uint32_t size = storageBytes(field, info.traced);
        const uint32_t align = std::min(size, 8u);
        at = (at + align - 1) & ~(align - 1);
        info.offsets.push_back(at);
        at += size;
    }
    info.cellBytes = ((at + 7) & ~7u) - kCellTypeOffset;
}

const char* abstractName(uint32_t kind) {
    switch (static_cast<ValType>(kind)) {
        case ValType::NoExnRef: return "noexn";
        case ValType::NoFuncRef: return "nofunc";
        case ValType::NoExternRef: return "noextern";
        case ValType::NullRef: return "none";
        case ValType::FuncRef: return "func";
        case ValType::ExternRef: return "extern";
        case ValType::AnyRef: return "any";
        case ValType::EqRef: return "eq";
        case ValType::I31Ref: return "i31";
        case ValType::StructRef: return "struct";
        case ValType::ArrayRef: return "array";
        case ValType::ExnRef: return "exn";
        default: return "?";
    }
}

thread_local const Module* t_naming = nullptr;

std::string declaredName(uint32_t id) {
    if (t_naming) {
        const std::vector<FuncType>& types = t_naming->types;
        const auto found = std::find_if(types.begin(), types.end(), [id](const FuncType& t) { return t.id == id; });
        if (found != types.end()) return std::to_string(found - types.begin());
    }
    return "type#" + std::to_string(id);
}

// `sub` and `super` without their nullability.
bool isHeapSubtype(ValType sub, ValType super) {
    const uint32_t from = kindOf(sub);
    const uint32_t to = kindOf(super);
    const bool toDeclared = isDeclaredRef(super);
    if (isDeclaredRef(sub)) {
        if (toDeclared) return isSubtypeId(typeIdOf(sub), typeIdOf(super));
        switch (static_cast<TypeKind>(from)) {
            case TypeKind::Func: return super == ValType::FuncRef;
            case TypeKind::Struct:
                return super == ValType::StructRef || super == ValType::EqRef || super == ValType::AnyRef;
            case TypeKind::Array:
                return super == ValType::ArrayRef || super == ValType::EqRef || super == ValType::AnyRef;
        }
        return false;
    }
    if (from == to) return true;
    switch (sub) {
        // The bottom of each hierarchy.
        case ValType::NoFuncRef:
        case ValType::NoExternRef:
        case ValType::NoExnRef:
        case ValType::NullRef: return familyOf(sub) == familyOf(super);
        case ValType::I31Ref:
        case ValType::StructRef:
        case ValType::ArrayRef: return super == ValType::EqRef || super == ValType::AnyRef;
        case ValType::EqRef: return super == ValType::AnyRef;
        default: return false;
    }
}

}  // namespace

uint32_t storageBytes(const FieldType& field, bool traced) {
    if (isRefType(field.type)) return isFuncFamily(field.type) ? 16 : 8;
    uint32_t bytes = 4;
    if (field.packedBytes != 0) {
        bytes = field.packedBytes;
    } else if (field.type == ValType::I64 || field.type == ValType::F64) {
        bytes = 8;
    } else if (field.type == ValType::V128) {
        bytes = 16;
    }
    // A word for each 32 bits.
    return traced ? (bytes + 3) / 4 * 8 : bytes;
}

uint32_t internTypes(std::span<const TypeDefinition> group) {
    std::string key = keyOf(group);
    TypeTable& table = typeTable();
    const std::lock_guard<std::mutex> lock(table.mu);
    const auto found = table.groups.find(key);
    if (found != table.groups.end()) return found->second;
    const auto count = static_cast<uint32_t>(group.size());
    if (count > kMaxTypeIds - table.next) return kNoIndex;

    const uint32_t first = table.next;
    // A reference to a member, by the member's id now that it has one.
    const auto settle = [&](ValType t) {
        if (kindOf(t) != 0x04) return t;
        const uint32_t member = typeIdOf(t);
        return refTo(group[member].kind, first + member, !isNonNull(t));
    };
    for (uint32_t i = 0; i < count; ++i) {
        const TypeDefinition& def = group[i];
        auto info = std::make_unique<TypeInfo>();
        info->id = first + i;
        info->kind = def.kind;
        info->isFinal = def.isFinal;
        for (const ValType t : def.params) info->params.push_back(settle(t));
        for (const ValType t : def.results) info->results.push_back(settle(t));
        for (FieldType field : def.fields) {
            field.type = settle(field.type);
            info->fields.push_back(field);
        }
        if (def.super != ValType::Bottom) {
            info->super = typeIdOf(settle(def.super));
            info->ancestors = typeInfo(info->super).ancestors;
        }
        info->ancestors.push_back(info->id);
        if (def.kind != TypeKind::Func) layOut(*info);

        std::atomic<Chunk*>& slot = table.chunks[info->id >> kChunkBits];
        Chunk* chunk = slot.load(std::memory_order_relaxed);
        if (!chunk) {
            chunk = new Chunk{};
            slot.store(chunk, std::memory_order_release);
        }
        // The index is taken first: an assignment's right side runs before its left.
        const uint32_t place = info->id & (kChunkSize - 1);
        (*chunk)[place] = info.release();
    }
    table.next += count;
    table.groups.emplace(std::move(key), first);
    return first;
}

uint32_t plainFunctionType(std::span<const ValType> params, std::span<const ValType> results) {
    TypeDefinition def;
    def.params.assign(params.begin(), params.end());
    def.results.assign(results.begin(), results.end());
    return internTypes({&def, 1});
}

const TypeInfo& typeInfo(uint32_t id) {
    const Chunk* chunk = typeTable().chunks[id >> kChunkBits].load(std::memory_order_acquire);
    return *(*chunk)[id & (kChunkSize - 1)];
}

bool isSubtypeId(uint32_t sub, uint32_t super) {
    if (sub == super) return true;
    const size_t depth = typeInfo(super).ancestors.size() - 1;
    const std::vector<uint32_t>& line = typeInfo(sub).ancestors;
    return depth < line.size() && line[depth] == super;
}

bool isSubtype(ValType sub, ValType super) {
    if (sub == super || sub == ValType::Bottom) return true;
    if (sub == kBottomRef) return isRefType(super);
    if (!isRefType(sub) || !isRefType(super)) return false;
    if (isNonNull(super) && !isNonNull(sub)) return false;
    return isHeapSubtype(asNullable(sub), asNullable(super));
}

const char* valTypeName(ValType t) {
    switch (t) {
        case ValType::I32: return "i32";
        case ValType::I64: return "i64";
        case ValType::F32: return "f32";
        case ValType::F64: return "f64";
        case ValType::V128: return "v128";
        case ValType::NoExnRef: return "nullexnref";
        case ValType::NoFuncRef: return "nullfuncref";
        case ValType::NoExternRef: return "nullexternref";
        case ValType::NullRef: return "nullref";
        case ValType::FuncRef: return "funcref";
        case ValType::ExternRef: return "externref";
        case ValType::AnyRef: return "anyref";
        case ValType::EqRef: return "eqref";
        case ValType::I31Ref: return "i31ref";
        case ValType::StructRef: return "structref";
        case ValType::ArrayRef: return "arrayref";
        case ValType::ExnRef: return "exnref";
        default: break;
    }
    if (!isRefType(t)) return "<bot>";
    thread_local std::array<std::string, 8> recent;
    thread_local size_t next = 0;
    std::string& out = recent[next];
    next = (next + 1) % recent.size();
    out = isNonNull(t) ? "(ref " : "(ref null ";
    out += isDeclaredRef(t) ? declaredName(typeIdOf(t)) : std::string(abstractName(kindOf(t)));
    out += ')';
    return out.c_str();
}

TypeNaming::TypeNaming(const Module& source) : previous_(t_naming) { t_naming = &source; }
TypeNaming::~TypeNaming() { t_naming = previous_; }

}  // namespace bronze::wasm
