// The marking cycle on the host surface (embed_gc.h) plus live GC heap snapshot
// graph capture built directly on brass::gc::walk_heap_graph.

#include "embed/embed_gc.h"

#include <brass/gc/heap_snapshot.hpp>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "embed/embed_fast_call.h"  // enterNoGcScope, exported as declared
#include "embed/embed_heap_names.h"
#include "runtime/array.h"
#include "runtime/dictionary.h"
#include "runtime/external_store.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/heap.h"
#include "runtime/heap_trace.h"
#include "runtime/object.h"
#include "runtime/realm.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/string.h"
#include "runtime/typed_array.h"

namespace bronze::embed {

bool startGcCycle() {
    if (NoGcScope::active()) [[unlikely]] fatalGcInsideNoGcScope();
    return runtime::rtHeap().gc().start_marking();
}

bool gcMarkSlice(uint64_t budgetNs) {
    if (NoGcScope::active()) [[unlikely]] fatalGcInsideNoGcScope();
    return runtime::rtHeap().gc().mark_slice(budgetNs);
}

void finishGcCycle() {
    if (NoGcScope::active()) [[unlikely]] fatalGcInsideNoGcScope();
    runtime::rtHeap().gc().finish_marking();
}

bool gcSweepSlice(uint64_t budgetNs) {
    if (NoGcScope::active()) [[unlikely]] fatalGcInsideNoGcScope();
    return runtime::rtHeap().gc().sweep_slice(budgetNs);
}

unsigned startGcHelperThreads() { return runtime::rtHeap().gc().start_helper_threads(); }

void deferExternalPressure(bool defer) { runtime::rtDeferExternalPressure(defer); }

bool takeExternalPressure() { return runtime::rtTakeExternalPressure(); }

void enterNoGcScope() noexcept { NoGcScope::enter(); }

void leaveNoGcScope() noexcept { NoGcScope::leave(); }

namespace {

std::string stringHeaderSnippet(const StringHeader* s, size_t maxChars = 28) {
    if (!s || s->length == 0) return {};
    const uint32_t n = std::min<uint32_t>(s->length, static_cast<uint32_t>(maxChars));
    std::string out;
    out.reserve(n);
    if (s->isLatin1()) {
        const char* p = s->latin1Data();
        for (uint32_t i = 0; i < n; ++i) {
            const unsigned char ch = static_cast<unsigned char>(p[i]);
            out.push_back((ch >= 32 && ch < 127) ? static_cast<char>(ch) : ' ');
        }
    } else {
        const uint16_t* u = s->utf16Data();
        for (uint32_t i = 0; i < n; ++i) {
            out.push_back((u[i] >= 32 && u[i] < 127) ? static_cast<char>(u[i]) : ' ');
        }
    }
    return out;
}

std::string shortenModulePath(const std::string& p) {
    size_t pos = p.rfind("/broworkshop/");
    if (pos != std::string::npos) return p.substr(pos + 13);
    pos = p.rfind('/');
    if (pos != std::string::npos) {
        size_t prev = p.rfind('/', pos - 1);
        if (prev != std::string::npos) return p.substr(prev + 1);
        return p.substr(pos + 1);
    }
    return p;
}

bool readSlotSafe(const ObjectHeader* obj, uint32_t slot, Value& out) {
    if (!obj) return false;
    if (slot < ObjectHeader::kOverflowSlot) {
        if (!obj->shape || slot >= obj->shape->inline_slots) return false;
        out = obj->rawSlot(slot);
        return true;
    }
    const uint32_t oi = slot - ObjectHeader::kOverflowSlot;
    if (oi >= obj->overflowCapacity()) return false;
    out = obj->rawSlot(slot);
    return true;
}

std::string findConstructorName(const brass::gc::Heap& gc, const Shape* rootShape) {
    if (!rootShape || !rootShape->prototype.isObject()) return {};
    const uintptr_t protoAddr = reinterpret_cast<uintptr_t>(rootShape->prototype.asObject<void>());
    if (!protoAddr || !gc.is_valid_object(protoAddr)) return {};
    const auto* ph = reinterpret_cast<const HeapObjectHeader*>(protoAddr);
    if (!gc_detail::isBronzeLayout(brass::gc::header_of(protoAddr)->layout) ||
        ph->tag != static_cast<uint16_t>(Tag::Object)) {
        return {};
    }
    const auto* protoObj = reinterpret_cast<const ObjectHeader*>(protoAddr);
    const Shape* ps = protoObj->shape;
    if (!ps) return {};

    Value ctorVal = Value::fromUndefined();
    bool found = false;
    if (ps->dict) {
        for (const DictEntry& e : ps->dict->entries) {
            if (!e.live() || e.accessor || !e.key.isString()) continue;
            if (e.key.string()->equalsASCII("constructor")) {
                found = readSlotSafe(protoObj, e.slot, ctorVal);
                break;
            }
        }
    } else {
        int steps = 0;
        for (const Shape* cur = ps; cur && steps < 64; cur = cur->parent, ++steps) {
            if (cur->key.isString() && !cur->accessor && cur->key.string()->equalsASCII("constructor")) {
                found = readSlotSafe(protoObj, cur->slot_index, ctorVal);
                break;
            }
        }
    }
    if (!found || !ctorVal.isObject()) return {};
    const uintptr_t ca = reinterpret_cast<uintptr_t>(ctorVal.asObject<void>());
    if (!ca || !gc.is_valid_object(ca)) return {};
    const auto* ch = reinterpret_cast<const HeapObjectHeader*>(ca);
    if (ch->tag == static_cast<uint16_t>(Tag::Object) && ch->flags == HeapKind::Function) {
        const auto* fn = reinterpret_cast<const FunctionHeader*>(ca);
        if (fn->name) return stringHeaderSnippet(fn->name, 32);
    }
    return {};
}

std::string extractOwnKeyPreview(const ObjectHeader* obj) {
    const Shape* s = obj ? obj->shape : nullptr;
    if (!s) return {};
    std::vector<std::string> keys;
    keys.reserve(3);
    if (s->dict) {
        for (const DictEntry& e : s->dict->entries) {
            if (!e.live() || !e.enumerable || !e.key.isString()) continue;
            keys.push_back(stringHeaderSnippet(e.key.string(), 14));
            if (keys.size() >= 3) break;
        }
    } else {
        int steps = 0;
        for (const Shape* cur = s; cur && steps < 32 && keys.size() < 3; cur = cur->parent, ++steps) {
            if (cur->key.isString() && cur->enumerable) {
                keys.push_back(stringHeaderSnippet(cur->key.string(), 14));
            }
        }
        std::reverse(keys.begin(), keys.end());
    }
    if (keys.empty()) return {};
    std::string res = "{";
    for (size_t i = 0; i < keys.size(); ++i) {
        if (i > 0) res += ",";
        res += keys[i];
    }
    res += "}";
    return res;
}

void classifyHeapObject(const brass::gc::Heap& gc,
                        uintptr_t addr,
                        size_t totalBytes,
                        const std::unordered_map<uintptr_t, std::string>& knownLabels,
                        HeapSnapshotNode& node) {
    node.addr = static_cast<uint64_t>(addr);
    node.selfBytes = static_cast<uint32_t>(std::min<size_t>(totalBytes, UINT32_MAX));
    node.gen = gc.is_young(addr) ? 0 : 1;

    if (auto it = knownLabels.find(addr); it != knownLabels.end()) {
        node.kind = 1;
        node.kindName = "Module/Global";
        node.label = it->second;
        return;
    }

    if (!gc_detail::isBronzeLayout(brass::gc::header_of(addr)->layout)) {
        node.kind = 6;
        node.kindName = brass::gc::layout_descriptor(brass::gc::header_of(addr)->layout).name;
        node.label = node.kindName;
        return;
    }

    const auto* hdr = reinterpret_cast<const HeapObjectHeader*>(addr);
    const uint16_t tag = hdr->tag;
    const uint16_t flags = hdr->flags;

    if (tag == static_cast<uint16_t>(Tag::String)) {
        const auto* sh = reinterpret_cast<const StringHeader*>(addr);
        node.kind = 5;
        node.kindName = "String";
        std::string snip = stringHeaderSnippet(sh, 24);
        node.label = "\"" + snip + (sh->length > 24 ? "..." : "\"");
        if (sh->length <= 24) {
            // ensure closing quote when full snippet shown
        } else {
            node.label += "\"[" + std::to_string(sh->length) + "]";
        }
        return;
    }

    if (tag == static_cast<uint16_t>(Tag::Symbol)) {
        node.kind = 6;
        node.kindName = "Symbol";
        node.label = "Symbol";
        return;
    }

    if (tag == static_cast<uint16_t>(Tag::BigInt)) {
        node.kind = 6;
        node.kindName = "BigInt";
        node.label = "BigInt";
        return;
    }

    if (tag == static_cast<uint16_t>(Tag::RawBytes)) {
        if (flags == HeapKind::ArrayBuffer) {
            const auto* ab = reinterpret_cast<const ArrayBufferHeader*>(addr);
            node.kind = 4;
            node.kindName = ab->isShared() ? "SharedArrayBuffer" : "ArrayBuffer";
            if (ab->isExternal() && !ab->isDetached()) {
                node.externalBytes = ab->byteLength;
            }
            node.label = std::string(ab->isExternal() ? "ExtBuf[" : "ArrayBuf[") +
                         std::to_string(ab->byteLength) + "B]";
            return;
        }
        node.kind = 4;
        node.kindName = "RawBytes";
        node.label = "RawBytes[" + std::to_string(node.selfBytes) + "B]";
        return;
    }

    if (tag != static_cast<uint16_t>(Tag::Object)) {
        node.kind = 6;
        node.kindName = "Cell";
        node.label = "Cell";
        return;
    }

    switch (flags) {
    case HeapKind::Function: {
        const auto* fn = reinterpret_cast<const FunctionHeader*>(addr);
        node.kind = 2;
        const bool isClosure = fn->env_record.isObject();
        node.kindName = isClosure ? "Closure" : "Function";
        std::string fnName = fn->name ? stringHeaderSnippet(fn->name, 28) : "";
        if (fnName.empty()) fnName = isClosure ? "<closure>" : "<fn>";
        node.label = (isClosure ? "closure " : "fn ") + fnName;
        break;
    }
    case HeapKind::Array: {
        const auto* arr = reinterpret_cast<const ArrayHeader*>(addr);
        node.kind = 3;
        node.kindName = "Array";
        node.label = "Array[" + std::to_string(arr->length) + "]";
        break;
    }
    case HeapKind::TypedArray: {
        const auto* ta = reinterpret_cast<const TypedArrayHeader*>(addr);
        node.kind = 4;
        const ElementKind ek = static_cast<ElementKind>(std::min<uint32_t>(
            ta->kind, static_cast<uint32_t>(ElementKind::Count) - 1));
        node.kindName = elementKindInfo(ek).name;
        node.label = node.kindName + "[" + std::to_string(ta->length) + "]";
        break;
    }
    case HeapKind::Env:
        node.kind = 6;
        node.kindName = "ClosureEnv";
        node.label = "ClosureEnv[" + std::to_string((node.selfBytes - sizeof(HeapObjectHeader)) / 8) + "]";
        break;
    case HeapKind::SlotBlock:
        node.kind = 6;
        node.kindName = "SlotBlock";
        node.label = "SlotBlock[" + std::to_string(node.selfBytes / 8) + "]";
        break;
    case HeapKind::ValueBlock:
        node.kind = 3;
        node.kindName = "ValueBlock";
        node.label = "Elements[" + std::to_string(node.selfBytes / 8) + "]";
        break;
    case HeapKind::NumberBlock:
        node.kind = 3;
        node.kindName = "NumberBlock";
        node.label = "NumElements[" + std::to_string(node.selfBytes / 8) + "]";
        break;
    case HeapKind::ModuleNamespace:
        node.kind = 1;
        node.kindName = "ModuleNamespace";
        node.label = "ModuleNamespace";
        break;
    case HeapKind::Proxy:
        node.kind = 1;
        node.kindName = "Proxy";
        node.label = "Proxy";
        break;
    case HeapKind::DataView:
        node.kind = 4;
        node.kindName = "DataView";
        node.label = "DataView";
        break;
    case HeapKind::RegExp:
        node.kind = 1;
        node.kindName = "RegExp";
        node.label = "RegExp";
        break;
    case HeapKind::Iterator:
        node.kind = 6;
        node.kindName = "Iterator";
        node.label = "Iterator";
        break;
    case HeapKind::Plain:
    default: {
        const auto* obj = reinterpret_cast<const ObjectHeader*>(addr);
        std::string ctor = (obj->shape && obj->shape->root)
                               ? findConstructorName(gc, obj->shape->root)
                               : std::string{};
        node.kind = 1;
        if (!ctor.empty() && ctor != "Object") {
            node.kindName = ctor;
            std::string preview = extractOwnKeyPreview(obj);
            node.label = preview.empty() ? ctor : (ctor + preview);
        } else {
            node.kindName = "Object";
            std::string preview = extractOwnKeyPreview(obj);
            node.label = preview.empty() ? "Object" : ("Obj" + preview);
        }
        break;
    }
    }
}

}  // namespace

bool captureHeapSnapshot(HeapSnapshot& out, bool collectFirst) {
    Heap& rt = runtime::rtHeap();
    brass::gc::Heap& gc = rt.gc();

    if (collectFirst) {
        rt.collect();
    }

    out = HeapSnapshot{};

    // Pre-resolve globalThis and loaded ES module namespaces from the realm off the walk path.
    std::unordered_map<uintptr_t, std::string> knownLabels;
    uintptr_t globalObjAddr = 0;
    std::vector<uintptr_t> moduleAddrs;
    if (Realm* realm = rtHostGlobalRealm()) {
        if (realm->globalObject().isObject()) {
            globalObjAddr = reinterpret_cast<uintptr_t>(realm->globalObject().asObject<void>());
            if (gc.is_valid_object(globalObjAddr)) {
                knownLabels[globalObjAddr] = "globalThis";
            } else {
                globalObjAddr = 0;
            }
        }
        if (realm->globalEnv().isObject()) {
            const uintptr_t ge = reinterpret_cast<uintptr_t>(realm->globalEnv().asObject<void>());
            if (gc.is_valid_object(ge)) knownLabels[ge] = "GlobalEnv";
        }
        for (const auto& entry : realm->moduleRegistry()) {
            if (entry.second.isObject()) {
                const uintptr_t ma = reinterpret_cast<uintptr_t>(entry.second.asObject<void>());
                if (gc.is_valid_object(ma)) {
                    knownLabels[ma] = "Module:" + shortenModulePath(entry.first);
                    moduleAddrs.push_back(ma);
                }
            }
        }
    }

    struct RawObj {
        uintptr_t addr = 0;
        size_t bytes = 0;
    };
    struct RawEdge {
        uintptr_t src = 0;
        uintptr_t dst = 0;
    };
    struct RawRoot {
        uintptr_t dst = 0;
        brass::gc::HeapRootKind kind = brass::gc::HeapRootKind::Permanent;
    };

    std::vector<RawObj> rawObjs;
    std::vector<RawEdge> rawEdges;
    std::vector<RawRoot> rawRoots;
    rawObjs.reserve(4096);
    rawEdges.reserve(16384);
    rawRoots.reserve(512);

    // Zero GC allocations inside walk_heap_graph callbacks.
    brass::gc::walk_heap_graph(
        gc,
        [&](uintptr_t obj, size_t bytes, bool /*young*/) {
            rawObjs.push_back(RawObj{obj, bytes});
        },
        [&](uintptr_t src, uintptr_t dst) {
            if (src != dst) rawEdges.push_back(RawEdge{src, dst});
        },
        [&](uintptr_t target, brass::gc::HeapRootKind rk) {
            rawRoots.push_back(RawRoot{target, rk});
        });

    // Reserve synthetic root hierarchy:
    //   0 = GC Root
    //   1 = Global & Modules
    //   2 = Host & Runtime Roots
    //   3 = Call Stack & Fibers
    constexpr uint32_t kIdGcRoot = 0;
    constexpr uint32_t kIdGlobals = 1;
    constexpr uint32_t kIdHostRoots = 2;
    constexpr uint32_t kIdStack = 3;

    out.nodes.reserve(rawObjs.size() + 4);
    out.nodes.push_back(HeapSnapshotNode{kIdGcRoot, 0, 0, 2, 0, 0, "Root", "GC Root"});
    out.nodes.push_back(HeapSnapshotNode{kIdGlobals, 0, 0, 2, 0, 0, "Root", "Global & Modules"});
    out.nodes.push_back(HeapSnapshotNode{kIdHostRoots, 0, 0, 2, 0, 0, "Root", "Host & Runtime Roots"});
    out.nodes.push_back(HeapSnapshotNode{kIdStack, 0, 0, 2, 0, 0, "Root", "Call Stack & Fibers"});

    std::unordered_map<uintptr_t, uint32_t> addrToId;
    addrToId.reserve(rawObjs.size() * 2 + 16);

    uint64_t totalExtBytes = 0;
    for (const RawObj& ro : rawObjs) {
        if (addrToId.find(ro.addr) != addrToId.end()) continue;
        const uint32_t id = static_cast<uint32_t>(out.nodes.size());
        addrToId.emplace(ro.addr, id);
        HeapSnapshotNode node;
        node.id = id;
        classifyHeapObject(gc, ro.addr, ro.bytes, knownLabels, node);
        totalExtBytes += node.externalBytes;
        out.nodes.push_back(std::move(node));
    }

    // One edge for each pair of ends.
    HeapEdgePlaces edgeAt;
    edgeAt.reserve(rawEdges.size() * 2 + rawRoots.size() + 16);
    auto pushEdge = [&](uint32_t src, uint32_t dst, uint8_t kind) {
        if (src == dst) return;
        if (edgeAt.emplace(heapEdgeKey(src, dst), static_cast<uint32_t>(out.edges.size())).second) {
            out.edges.push_back(HeapSnapshotEdge{src, dst, kind});
        }
    };

    pushEdge(kIdGcRoot, kIdGlobals, 1);
    pushEdge(kIdGcRoot, kIdHostRoots, 1);
    pushEdge(kIdGcRoot, kIdStack, 1);

    if (globalObjAddr != 0) {
        if (auto it = addrToId.find(globalObjAddr); it != addrToId.end()) {
            pushEdge(kIdGlobals, it->second, 1);
        }
    }
    for (uintptr_t ma : moduleAddrs) {
        if (auto it = addrToId.find(ma); it != addrToId.end()) {
            pushEdge(kIdGlobals, it->second, 1);
        }
    }

    for (const RawRoot& rr : rawRoots) {
        auto it = addrToId.find(rr.dst);
        if (it == addrToId.end()) continue;
        // If object is already known global/module, keep it anchored under Global & Modules rather than
        // giving Stack/Host duplicate shortcuts around Global & Modules!
        if (knownLabels.find(rr.dst) != knownLabels.end()) {
            pushEdge(kIdGlobals, it->second, 1);
            continue;
        }
        uint32_t src = kIdHostRoots;
        if (rr.kind == brass::gc::HeapRootKind::Stack) src = kIdStack;
        pushEdge(src, it->second, 1);
    }

    for (const RawEdge& re : rawEdges) {
        auto sit = addrToId.find(re.src);
        auto dit = addrToId.find(re.dst);
        if (sit == addrToId.end() || dit == addrToId.end()) continue;
        const uint8_t ek = (out.nodes[sit->second].kind == 2 && out.nodes[dit->second].kind == 6) ? 2 : 0;
        pushEdge(sit->second, dit->second, ek);
    }
    nameHeapReferences(out, addrToId, edgeAt);

    out.youngUsedBytes = gc.young_used_bytes();
    out.oldUsedBytes = gc.old_used_bytes();
    out.committedBytes = gc.committed_bytes();
    out.externalBytes = totalExtBytes;
    out.collectionCount = gc.collection_count();
    return true;
}

}  // namespace bronze::embed
