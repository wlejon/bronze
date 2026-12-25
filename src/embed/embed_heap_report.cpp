// Reports over a heap snapshot (embed_gc.h): totals by kind of object, retained
// sizes, and the path of named references that keeps an object.
//
// A snapshot's addresses are read again here to name the references, which is
// sound because nothing allocates on the JS heap between the walk and that.

#include "embed/embed_heap_report.h"

#include <algorithm>
#include <cstdio>
#include <optional>
#include <utility>

#include "embed/embed_gc.h"
#include "runtime/array.h"
#include "runtime/dictionary.h"
#include "runtime/fn.h"
#include "runtime/heap.h"
#include "runtime/object.h"
#include "runtime/rt_convert.h"
#include "runtime/shape.h"

namespace bronze::embed {

namespace {

constexpr uint32_t kNone = UINT32_MAX;
constexpr size_t kMaxPathSteps = 12;
constexpr int kMaxShapeWalk = 4096;
// The snapshot's synthetic nodes (embed_gc.cpp).
constexpr uint32_t kGlobalsNode = 1;
constexpr uint32_t kHostNode = 2;
constexpr uint32_t kStackNode = 3;
constexpr uint32_t kFirstObject = 4;

// Storage of the object that names it, which a report counts as part of that.
bool isStorage(const HeapSnapshotNode& n) {
    return n.kindName == "SlotBlock" || n.kindName == "ValueBlock" || n.kindName == "NumberBlock" ||
           n.kindName == "ClosureEnv";
}

std::string groupName(const HeapSnapshotNode& n) {
    if (n.kind == 2) return n.label;
    if (n.kindName == "Object" || n.kindName == "Module/Global") return n.label;
    return n.kindName;
}

// Edges by one of their ends.
struct Adjacency {
    std::vector<uint32_t> first;
    std::vector<uint32_t> to;

    Adjacency(const HeapSnapshot& s, bool reversed) : first(s.nodes.size() + 1, 0), to(s.edges.size()) {
        for (const HeapSnapshotEdge& e : s.edges) ++first[(reversed ? e.dst : e.src) + 1];
        for (size_t i = 1; i < first.size(); ++i) first[i] += first[i - 1];
        std::vector<uint32_t> next(first.begin(), first.end() - 1);
        for (const HeapSnapshotEdge& e : s.edges) {
            to[next[reversed ? e.dst : e.src]++] = reversed ? e.src : e.dst;
        }
    }
};

struct Graph {
    HeapSnapshot snapshot;
    std::optional<Adjacency> out;
    // The node before each on the shortest path from a root, and how far. What
    // the stack holds as well is reached without it.
    std::vector<uint32_t> parent;
    std::vector<uint32_t> depth;
    std::vector<uint64_t> bytes;

    Graph() {
        captureHeapSnapshot(snapshot, true);
        out.emplace(snapshot, false);
        const size_t n = snapshot.nodes.size();
        parent.assign(n, kNone);
        depth.assign(n, 0);
        bytes.assign(n, 0);
        std::vector<uint32_t> queue;
        queue.reserve(n);
        const auto walk = [&](size_t from) {
            for (size_t i = from; i < queue.size(); ++i) {
                const uint32_t at = queue[i];
                for (uint32_t e = out->first[at]; e < out->first[at + 1]; ++e) {
                    const uint32_t to = out->to[e];
                    if (to < kFirstObject || parent[to] != kNone) continue;
                    parent[to] = at;
                    depth[to] = depth[at] + 1;
                    queue.push_back(to);
                }
            }
        };
        queue.push_back(kGlobalsNode);
        walk(0);
        size_t from = queue.size();
        queue.push_back(kHostNode);
        walk(from);
        from = queue.size();
        queue.push_back(kStackNode);
        walk(from);
        for (uint32_t i = kFirstObject; i < n; ++i) bytes[i] = snapshot.nodes[i].selfBytes + snapshot.nodes[i].externalBytes;
    }

    // `node`, or the object whose storage it is.
    uint32_t owner(uint32_t node) const {
        while (node >= kFirstObject && isStorage(snapshot.nodes[node]) && parent[node] != kNone) node = parent[node];
        return node;
    }

    bool onlyOnStack(uint32_t node) const {
        while (node >= kFirstObject && parent[node] != kNone) node = parent[node];
        return node == kStackNode;
    }
};

// ---- naming references -----------------------------------------------------

const HeapObjectHeader* objectAt(const HeapSnapshotNode& n) {
    // Internal records and strings have no properties, and a layout of brass's
    // own has no bronze header to read.
    if (n.addr == 0 || n.kind == 5 || n.kind == 6) return nullptr;
    const auto* h = reinterpret_cast<const HeapObjectHeader*>(static_cast<uintptr_t>(n.addr));
    return h->tag == static_cast<uint16_t>(Tag::Object) ? h : nullptr;
}

bool isAt(Value v, uint64_t addr) { return v.isPointer() && v.payload() == (addr & kPayloadMask); }

std::string keyText(PropertyKey key) {
    if (!key.isString()) return "[symbol]";
    const std::string name = runtime::rtUtf8Chars(key.string());
    const bool word = !name.empty() && !(name[0] >= '0' && name[0] <= '9') &&
                      std::all_of(name.begin(), name.end(), [](char c) {
                          return c == '_' || c == '$' || c == '#' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                                 (c >= 'A' && c <= 'Z') || static_cast<unsigned char>(c) >= 0x80;
                      });
    return word ? "." + name : "[\"" + name + "\"]";
}

std::optional<Value> slotOf(const ObjectHeader* o, uint32_t slot) {
    if (slot < ObjectHeader::kOverflowSlot) {
        if (slot >= o->shape->inline_slots) return std::nullopt;
    } else if (slot - ObjectHeader::kOverflowSlot >= o->overflowCapacity()) {
        return std::nullopt;
    }
    return o->rawSlot(slot);
}

// The own property of `h` that holds the object at `addr`.
std::string propertyHolding(const HeapObjectHeader* h, uint64_t addr) {
    if (!HeapKind::holdsNamedProperties(h->flags)) return {};
    const auto* o = reinterpret_cast<const ObjectHeader*>(h);
    if (!o->shape) return {};
    const auto holds = [&](uint32_t slot, bool accessor) {
        for (uint32_t i = 0; i < (accessor ? 2u : 1u); ++i) {
            const std::optional<Value> v = slotOf(o, slot + i);
            if (v && isAt(*v, addr)) return true;
        }
        return false;
    };
    if (o->shape->dict) {
        for (const DictEntry& e : o->shape->dict->entries) {
            if (e.live() && holds(e.slot, e.accessor)) return keyText(e.key);
        }
    } else {
        int steps = 0;
        for (const Shape* s = o->shape; s && steps < kMaxShapeWalk; s = s->parent, ++steps) {
            if (s->key.valid() && holds(s->slot_index, s->accessor)) return keyText(s->key);
        }
    }
    if (o->shape->root && isAt(o->shape->root->prototype, addr)) return "[[Prototype]]";
    return {};
}

std::string elementHolding(const HeapObjectHeader* h, uint64_t addr) {
    const auto* a = reinterpret_cast<const ArrayHeader*>(h);
    if (!a->elements.isPointer()) return {};
    const auto* block = reinterpret_cast<const HeapObjectHeader*>(static_cast<uintptr_t>(a->elements.payload()));
    if (block->flags != HeapKind::ValueBlock) return {};
    const uint32_t room = static_cast<uint32_t>((block->size - sizeof(HeapObjectHeader)) / sizeof(Value));
    const Value* values = block->payload<Value>();
    for (uint32_t i = 0; i < a->length && a->head_offset + i < room; ++i) {
        if (isAt(values[a->head_offset + i], addr)) return "[" + std::to_string(i) + "]";
    }
    return {};
}

// How `from` holds `to`, storage of `from` in between left out.
std::string referenceName(const HeapSnapshotNode& from, const HeapSnapshotNode& to, bool throughEnvironment) {
    if (throughEnvironment) return "captured by " + (from.kind == 2 ? from.label : std::string("a closure"));
    const HeapObjectHeader* h = objectAt(from);
    if (!h) return {};
    if (h->flags == HeapKind::Array) {
        const std::string index = elementHolding(h, to.addr);
        if (!index.empty()) return index;
    }
    if (h->flags == HeapKind::Function) {
        const auto* fn = reinterpret_cast<const FunctionHeader*>(h);
        if (fn->prototype.isPointer() && fn->prototype.payload() == (to.addr & kPayloadMask)) return ".prototype";
        if (fn->parent.isPointer() && fn->parent.payload() == (to.addr & kPayloadMask)) return "[[Prototype]]";
    }
    return propertyHolding(h, to.addr);
}

std::vector<HeapPathStep> pathTo(const Graph& g, uint32_t node) {
    std::vector<uint32_t> nodes;
    for (uint32_t at = node; at != kNone; at = g.parent[at]) nodes.push_back(at);
    std::reverse(nodes.begin(), nodes.end());

    std::vector<HeapPathStep> path;
    uint32_t holder = kNone;
    bool environment = false;
    for (const uint32_t at : nodes) {
        const HeapSnapshotNode& n = g.snapshot.nodes[at];
        if (at == kGlobalsNode) continue;
        if (at == kHostNode || at == kStackNode) {
            path.push_back({"", at == kHostNode ? "the host" : "the stack"});
            continue;
        }
        if (at != node && isStorage(n)) {
            environment = environment || n.kindName == "ClosureEnv";
            continue;
        }
        path.push_back({holder == kNone ? std::string() : referenceName(g.snapshot.nodes[holder], n, environment),
                        groupName(n)});
        holder = at;
        environment = false;
    }
    if (path.size() > kMaxPathSteps) {
        const size_t head = kMaxPathSteps / 2;
        const size_t cut = path.size() - kMaxPathSteps;
        path.erase(path.begin() + static_cast<std::ptrdiff_t>(head), path.begin() + static_cast<std::ptrdiff_t>(head + cut));
        path.insert(path.begin() + static_cast<std::ptrdiff_t>(head),
                    HeapPathStep{std::string(), "(" + std::to_string(cut) + " more)"});
    }
    return path;
}

// ---- retained sizes --------------------------------------------------------

// The bytes freed with each node: its own and those of everything it dominates
// (Cooper, Harvey and Kennedy's iteration over reverse postorder).
std::vector<uint64_t> retainedBytes(const Graph& g) {
    const size_t n = g.snapshot.nodes.size();
    const Adjacency in(g.snapshot, true);
    std::vector<uint32_t> order;  // postorder from node 0
    std::vector<uint32_t> number(n, kNone);
    std::vector<std::pair<uint32_t, uint32_t>> stack{{0, g.out->first[0]}};
    std::vector<bool> seen(n);
    seen[0] = true;
    while (!stack.empty()) {
        auto& [at, edge] = stack.back();
        if (edge == g.out->first[at + 1]) {
            number[at] = static_cast<uint32_t>(order.size());
            order.push_back(at);
            stack.pop_back();
            continue;
        }
        const uint32_t to = g.out->to[edge++];
        if (seen[to]) continue;
        seen[to] = true;
        stack.emplace_back(to, g.out->first[to]);
    }
    std::vector<uint32_t> dominator(n, kNone);
    dominator[0] = 0;
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t i = order.size() - 1; i-- > 0;) {
            const uint32_t at = order[i];
            uint32_t best = kNone;
            for (uint32_t e = in.first[at]; e < in.first[at + 1]; ++e) {
                uint32_t p = in.to[e];
                if (dominator[p] == kNone) continue;
                if (best == kNone) {
                    best = p;
                    continue;
                }
                while (p != best) {
                    while (number[p] < number[best]) p = dominator[p];
                    while (number[best] < number[p]) best = dominator[best];
                }
            }
            if (best != dominator[at]) {
                dominator[at] = best;
                changed = true;
            }
        }
    }
    std::vector<uint64_t> retained = g.bytes;
    // A dominator comes after what it dominates in postorder.
    for (size_t i = 0; i + 1 < order.size(); ++i) retained[dominator[order[i]]] += retained[order[i]];
    return retained;
}

// ---- text ------------------------------------------------------------------

std::string sizeText(uint64_t bytes) {
    char text[32];
    if (bytes < 1024) std::snprintf(text, sizeof(text), "%llu B", static_cast<unsigned long long>(bytes));
    else if (bytes < 1024 * 1024) std::snprintf(text, sizeof(text), "%.1f KB", static_cast<double>(bytes) / 1024.0);
    else std::snprintf(text, sizeof(text), "%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    return text;
}

std::string signedSize(int64_t bytes) {
    return (bytes < 0 ? "-" : "+") + sizeText(static_cast<uint64_t>(bytes < 0 ? -bytes : bytes));
}

std::string signedCount(int64_t n) { return (n < 0 ? "" : "+") + std::to_string(n); }

std::string rightAligned(const std::string& text, size_t width) {
    return (text.size() < width ? std::string(width - text.size(), ' ') : std::string()) + text;
}

HeapCensus censusOf(const Graph& g) {
    HeapCensus c;
    for (uint32_t i = kFirstObject; i < g.snapshot.nodes.size(); ++i) {
        const HeapSnapshotNode& n = g.snapshot.nodes[i];
        if (g.parent[i] == kNone) continue;
        c.bytes += g.bytes[i];
        const uint32_t owner = g.owner(i);
        HeapCensus::Count& group = c.groups[owner < kFirstObject ? n.kindName : groupName(g.snapshot.nodes[owner])];
        group.bytes += g.bytes[i];
        if (owner != i) continue;
        ++group.count;
        ++c.objects;
        c.addresses.insert(n.addr);
    }
    return c;
}

}  // namespace

HeapCensus heapCensus() { return censusOf(Graph()); }

HeapReport heapReport(const HeapCensus* since, size_t limit) {
    const Graph g;
    const HeapCensus now = censusOf(g);
    HeapReport report;
    report.objects = now.objects;
    report.bytes = now.bytes;
    if (since) {
        report.addedObjects = static_cast<int64_t>(now.objects) - static_cast<int64_t>(since->objects);
        report.addedBytes = static_cast<int64_t>(now.bytes) - static_cast<int64_t>(since->bytes);
    }
    for (const auto& [name, count] : now.groups) {
        HeapGroup group;
        group.name = name;
        group.count = count.count;
        group.bytes = count.bytes;
        if (since) {
            const auto before = since->groups.find(name);
            const HeapCensus::Count was = before == since->groups.end() ? HeapCensus::Count{} : before->second;
            group.addedCount = static_cast<int64_t>(count.count) - static_cast<int64_t>(was.count);
            group.addedBytes = static_cast<int64_t>(count.bytes) - static_cast<int64_t>(was.bytes);
            if (group.addedCount <= 0 && group.addedBytes <= 0) continue;
        }
        report.groups.push_back(std::move(group));
    }
    std::stable_sort(report.groups.begin(), report.groups.end(), [&](const HeapGroup& a, const HeapGroup& b) {
        return since ? a.addedBytes > b.addedBytes : a.bytes > b.bytes;
    });
    if (report.groups.size() > limit) report.groups.resize(limit);

    // One object of each group shown: a new one before an old one, one held by
    // more than the stack before one that is not, then the nearest.
    std::map<std::string, std::pair<uint64_t, uint32_t>> samples;
    for (const HeapGroup& group : report.groups) samples[group.name] = {UINT64_MAX, kNone};
    for (uint32_t i = kFirstObject; i < g.snapshot.nodes.size(); ++i) {
        const HeapSnapshotNode& n = g.snapshot.nodes[i];
        if (g.parent[i] == kNone || g.owner(i) != i) continue;
        const auto it = samples.find(groupName(n));
        if (it == samples.end()) continue;
        const bool old = since && since->addresses.count(n.addr) != 0;
        const uint64_t rank = (uint64_t{old} << 41) | (uint64_t{g.onlyOnStack(i)} << 40) | g.depth[i];
        if (rank < it->second.first) it->second = {rank, i};
    }
    for (HeapGroup& group : report.groups) {
        if (const uint32_t node = samples[group.name].second; node != kNone) group.path = pathTo(g, node);
    }

    if (!since) {
        const std::vector<uint64_t> retained = retainedBytes(g);
        std::vector<uint32_t> nodes;
        for (uint32_t i = kFirstObject; i < g.snapshot.nodes.size(); ++i) {
            if (g.parent[i] != kNone && g.owner(i) == i) nodes.push_back(i);
        }
        const size_t count = std::min(limit, nodes.size());
        std::partial_sort(nodes.begin(), nodes.begin() + static_cast<std::ptrdiff_t>(count), nodes.end(),
                          [&](uint32_t a, uint32_t b) {
                              return retained[a] != retained[b] ? retained[a] > retained[b] : a < b;
                          });
        for (size_t i = 0; i < count; ++i) {
            report.largest.push_back({groupName(g.snapshot.nodes[nodes[i]]), retained[nodes[i]], pathTo(g, nodes[i])});
        }
    }
    return report;
}

std::string formatHeapPath(const std::vector<HeapPathStep>& path) {
    std::string out;
    for (const HeapPathStep& step : path) {
        if (out.empty()) {
            out = step.what;
        } else if (step.via.empty()) {
            out += " > " + step.what;
        } else {
            out += " > " + step.via + " (" + step.what + ")";
        }
    }
    return out;
}

std::string formatHeapReport(const HeapReport& report, bool compared) {
    std::string out = std::to_string(report.objects) + " objects, " + sizeText(report.bytes);
    if (compared) out += " (" + signedCount(report.addedObjects) + ", " + signedSize(report.addedBytes) + ")";
    out += "\n";
    if (compared && report.groups.empty()) out += "nothing grew\n";
    for (const HeapGroup& g : report.groups) {
        out += rightAligned(compared ? signedCount(g.addedCount) : std::to_string(g.count), 9) + "  " +
               rightAligned(compared ? signedSize(g.addedBytes) : sizeText(g.bytes), 10) + "  " + g.name + "\n";
        if (!g.path.empty()) out += "             kept by " + formatHeapPath(g.path) + "\n";
    }
    if (!report.largest.empty()) out += "what would free the most:\n";
    for (const HeapHolder& h : report.largest) {
        out += rightAligned(sizeText(h.retainedBytes), 21) + "  " + formatHeapPath(h.path) + "\n";
    }
    return out;
}

}  // namespace bronze::embed
