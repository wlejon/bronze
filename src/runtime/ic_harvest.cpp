#include "runtime/ic_harvest.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include "abi/bronze_abi.h"
#include "abi/bronze_feedback_site.h"
#include "runtime/ic_hot.h"
#include "runtime/fn.h"
#include "runtime/heap.h"
#include "runtime/heap_trace.h"
#include "runtime/host_fast_registry.h"
#include "runtime/object.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/shape_cells.h"
#include "runtime/shape_naming.h"
#include "runtime/slot_repr.h"

namespace bronze::runtime {

namespace {

// One thing a cache held: how the site's key was found (a property way's
// form, or a method way's), the receiver it was latched for, and for a method
// site the callee (`*other*` when the entry does not name a source function,
// such as a native or a build without function source names). A property
// site's `accessor` way names the accessor's getter as its callee and its
// setter as `setter`; its `proto` way the holder's depth and slot there.
struct Fact {
    std::string form;
    std::string receiver;
    std::string callee;
    std::string setter;
    bool operator<(const Fact& o) const {
        return std::tie(form, receiver, callee, setter) < std::tie(o.form, o.receiver, o.callee, o.setter);
    }
    bool operator==(const Fact& o) const {
        return std::tie(form, receiver, callee, setter) == std::tie(o.form, o.receiver, o.callee, o.setter);
    }
};

struct Site {
    bool method = false;
    // A property read whose four ways were all in use: it met at least four
    // shapes, and the stub's table answered the rest.
    bool full = false;
    // The stub's table answered the site (a property write that overflowed
    // its BRONZE_ABI_IC_SET_WAYS ways): more shapes than its ways. Never a
    // method site, whose ways here are every latch it made
    // (rtIcHarvestNoteMethodLatch).
    bool mega = false;
    // rtIcHarvestNoteUncached: the times the site met a receiver no way of
    // it could hold, written as the site's `other` row.
    uint64_t uncached = 0;
    std::set<Fact> facts;
};

// Made by `measureRepresentation` at a write, once per representation
// (Numbers, plain objects): by receiver name, the key positions (root first)
// that were born of the kind and that every object of every shape of that name
// held one of the kind in; and every key some named shape was born or found
// holding anything else under.
struct Kept {
    std::map<std::string, std::vector<uint32_t>> held;
    std::set<std::string> other;
};

struct Module {
    uint64_t digest = 0;
    uint32_t sites = 0;
    std::string path;
    std::map<uint32_t, Site> ics;
    // The slow sites' counters (bronze_abi_layout.h, the identity's
    // `slowSites`): how many the module has, the ones its code counts (the
    // armed bitmap before the counters), and the counts of the ones that ran,
    // written as the `slowsites` and `slow` rows.
    uint32_t slowSites = 0;
    std::vector<uint64_t> slowArmed;
    std::map<uint32_t, uint64_t> slow;
    // The shape of a named site's last receiver (il/feedback_site.h
    // kLastShapeArm), by the slow-site index of the word that held it: the
    // `last` rows. `*other*` for a receiver that was no plain object.
    std::map<uint32_t, std::string> last;
    // A call's or a `new`'s last directly entered callee (il/feedback_site.h
    // kLastCalleeBit), by the same slow-site index: the `callee` rows.
    std::map<uint32_t, std::string> callees;
    // The representation rows, as the last live write measured them on the
    // thread that wrote this module.
    Kept doubles;
    Kept objects;
    // A live write (rtIcHarvestWriteAll) has written this module: the exit
    // write leaves it. What a module's teardown folds after it has no function
    // sources left to name callees by (rtDropModuleFnSources runs first) and
    // no heap to measure representation on, so writing again would replace
    // named ways and the `doubles`/`objects` rows with `*other*` and nothing.
    bool wroteLive = false;
};

struct State {
    std::vector<Module> modules;
    // The identity records of the modules being harvested, by address. A
    // registered table whose record is not one of these is never read: every
    // module registers its tables, a compiled-in-process one's memory goes
    // with its program, and a range it left behind names freed memory.
    std::unordered_set<const void*> records;
    bool atexitArmed = false;
    bool dirty = false;
};

// What is per thread: shapes, and with them everything keyed by one, belong to
// the thread whose heap made them (a worker's go with it), and the heap a
// write measures is the writing thread's. A module is written by the threads
// that ran it, so a write never measures one thread's heap for another's
// module, nor follows a shape a finished thread freed.
struct ThreadShapes {
    std::unordered_map<const Shape*, std::string> shapeNames;
    std::unordered_map<const Shape*, std::string> protoNames;
    std::string dictionaryName;  // the last dictionary's named, for as long as it takes to use it
    // The shapes named here that were not dictionaries when named: shape-tree
    // nodes, which live as long as the thread's arena, so the heap walk at the
    // write may follow them (a dictionary shape goes with its object).
    std::unordered_set<const Shape*> plainNamed;
    // rtIcHarvestNoteBirth: per node, the kinds (kHarvestBirth*) every add
    // through the runtime that made it held.
    std::unordered_map<const Shape*, uint8_t> births;
    // The harvested modules this thread armed or folded, by digest and sites:
    // the ones its live write writes.
    std::set<std::pair<uint64_t, uint32_t>> modules;
};
thread_local ThreadShapes t_shapes;

std::mutex g_mu;
State* g_state = nullptr;  // leaked on purpose: the atexit writer may run after statics die
std::atomic<bool> g_armed{false};
// rtIcHarvestNoteUncached's counts, by site address, until the thread's
// instance holding the site is folded (a table is per thread and realm, and
// folded on its thread).
thread_local std::unordered_map<const uint64_t*, uint64_t> t_uncached;
// rtIcHarvestNoteMethodLatch's ways: the site, then the shape, code and arity
// words latched. Bounded, so a site that never settles cannot grow it without
// limit; past the bound a site reads as the ways its table holds.
thread_local std::set<std::array<uint64_t, 4>> t_latched;
constexpr size_t kMaxLatched = 1u << 16;

struct Identity {
    uint32_t flags = 0;
    uint32_t sites = 0;
    uint64_t digest = 0;
    uint32_t slowSites = 0;
    std::string path;
};

bool readIdentity(const void* record, Identity& out) {
    if (record == nullptr) return false;
    const auto* bytes = static_cast<const uint8_t*>(record);
    uint32_t version = 0, pathLen = 0;
    std::memcpy(&version, bytes, 4);
    if (version != BRONZE_ABI_IC_IDENTITY_VERSION) return false;
    std::memcpy(&out.flags, bytes + BRONZE_ABI_IC_IDENTITY_FLAGS_OFFSET, 4);
    std::memcpy(&out.sites, bytes + BRONZE_ABI_IC_IDENTITY_SITES_OFFSET, 4);
    std::memcpy(&pathLen, bytes + BRONZE_ABI_IC_IDENTITY_PATHLEN_OFFSET, 4);
    std::memcpy(&out.digest, bytes + BRONZE_ABI_IC_IDENTITY_DIGEST_OFFSET, 8);
    std::memcpy(&out.slowSites, bytes + BRONZE_ABI_IC_IDENTITY_SLOW_SITES_OFFSET, 4);
    out.path.assign(reinterpret_cast<const char*>(bytes + BRONZE_ABI_IC_IDENTITY_PATH_OFFSET), pathLen);
    return true;
}

Module* moduleOf(State& s, uint64_t digest, uint32_t sites) {
    for (Module& m : s.modules) {
        if (m.digest == digest && m.sites == sites) return &m;
    }
    return nullptr;
}

const std::string& shapeName(const Shape* shape) {
    ThreadShapes& t = t_shapes;
    // Another object's dictionary may come to stand where this one is.
    if (shape != nullptr && shape->isDictionary()) return t.dictionaryName = typeFeedbackShapeName(shape, t.protoNames);
    auto it = t.shapeNames.find(shape);
    if (it == t.shapeNames.end()) {
        it = t.shapeNames.emplace(shape, typeFeedbackShapeName(shape, t.protoNames)).first;
        if (shape != nullptr) t.plainNamed.insert(shape);
    }
    return it->second;
}

// `shape`'s key nodes, root first, as its name lists the keys.
std::vector<const Shape*> keyNodes(const Shape* shape) {
    std::vector<const Shape*> chain;
    for (const Shape* n = shape; n != nullptr && n->parent != nullptr; n = n->parent) chain.push_back(n);
    std::reverse(chain.begin(), chain.end());
    return chain;
}

// The representation this thread's objects kept, into `doubles` and
// `objects`. A position is a double (an object) one when the runtime saw its
// node born holding a Number (a plain object) — rtIcHarvestNoteBirth, what a
// build that makes the key eligible gives a claimed node — and no object of the
// shape the heap holds now, live or dead and not yet collected, has anything
// else there. Both are samples: nothing rests on them but the build's choice
// of keys, since the runtime keeps a claimed slot's discipline whatever a
// store brings (slot_repr.h).
void measureRepresentation(Kept& doubles, Kept& objects) {
    const ThreadShapes& t = t_shapes;
    doubles = {};
    objects = {};
    // Per named shape, a position's marks: bit 0 set when an object held a
    // non-Number there, bit 1 when one held anything but a plain object.
    std::unordered_map<const Shape*, std::vector<uint8_t>> held;
    std::unordered_map<const Shape*, std::vector<const Shape*>> nodes;
    for (const Shape* shape : t.plainNamed) nodes.emplace(shape, keyNodes(shape));
    rtHeap().walk_objects([&](HeapObjectHeader* hdr) {
        if (hdr->flags != HeapKind::Plain) return;
        const auto* obj = reinterpret_cast<const ObjectHeader*>(hdr);
        const auto found = nodes.find(obj->shape);
        if (found == nodes.end()) return;
        std::vector<uint8_t>& marks = held[obj->shape];
        marks.resize(found->second.size(), 0);
        for (size_t i = 0; i < found->second.size(); ++i) {
            const Shape* node = found->second[i];
            if (node->accessor || marks[i] == 3) continue;
            const Value v = obj->getSlot(node->slot_index);
            if (!slotReprAcceptsValue(v)) marks[i] |= 1;
            if (!slotReprAcceptsObject(v)) marks[i] |= 2;
        }
    });
    for (const auto& [shape, chain] : nodes) {
        const auto marks = held.find(shape);
        for (const uint8_t kind : {kHarvestBirthNumber, kHarvestBirthObject}) {
            Kept& kept = kind == kHarvestBirthNumber ? doubles : objects;
            std::vector<uint32_t> mine;
            for (size_t i = 0; i < chain.size(); ++i) {
                const Shape* node = chain[i];
                const auto birth = t.births.find(node);
                const bool other = marks != held.end() && (marks->second[i] & kind) != 0;
                const bool bornOther = birth != t.births.end() && (birth->second & kind) == 0;
                // A key is `mixed` (`nonobject`) when some object holds
                // anything else at a position not born so (born a Number, or
                // its birth unseen): under eligibility that object's slot
                // would have been made a double one and then generalized. A
                // position born something else is no reason against the
                // key: the run with it eligible gives that add a boxed node.
                if (other && !bornOther) {
                    if (StringHeader* key = node->key.valid() && !node->key.isSymbol() ? node->key.string() : nullptr) {
                        kept.other.insert(rtUtf8Chars(key));
                    }
                }
                if (birth == t.births.end() || bornOther || other || node->accessor ||
                    node->slot_index >= BRONZE_ABI_SHAPE_DOUBLE_SLOT_LIMIT) {
                    continue;
                }
                mine.push_back(static_cast<uint32_t>(i));
            }
            auto [d, fresh] = kept.held.try_emplace(t.shapeNames.at(shape), mine);
            if (!fresh) {
                std::vector<uint32_t> both;
                std::set_intersection(d->second.begin(), d->second.end(), mine.begin(), mine.end(),
                                      std::back_inserter(both));
                d->second = std::move(both);
            }
        }
    }
}

// A source function by its text; a Math function as `intrinsic:Math.<name>`;
// a collection's `get` or `has` as `intrinsic:Map.get`, ... (rtCollectionNativeName).
std::string calleeOf(const void* code) {
    std::string name = typeFeedbackCodeName(code);
    if (!name.empty()) return name;
    if (const char* math = rtMathNativeName(code)) return std::string("intrinsic:Math.") + math;
    if (const char* num = rtNumberNativeName(code)) return std::string("intrinsic:") + num;
    if (const char* arr = rtArrayNativeName(code)) return std::string("intrinsic:") + arr;
    if (const char* coll = rtCollectionNativeName(code)) return std::string("intrinsic:") + coll;
    if (const char* host = rtLookupHostFastKey(code)) return std::string(host);
    return "*other*";
}

// An accessor way's getter and setter, by the names calleeOf gives: walked
// from the way's receiver shape to the holder its depth names, as the chain
// stands now. The run may have changed the chain since the way was filled
// (the epoch it was filled at is often gone by the end of a run, which bumps
// it for reasons of its own), so the holder's shape must still have an
// accessor at the way's slot; a name read off another one costs the build
// that reads it speed, never an answer (the member cell checks the function
// at run time). `*other*` for a half that is no function, an accessor own on
// the receiver (depth 0: no member above it), a function receiver's statics
// chain, or a holder with no accessor at the slot.
std::pair<std::string, std::string> accessorHalves(
    const InlineCache& way, const std::function<std::string(const void*)>& resolve = {}) {
    const std::pair<std::string, std::string> none{"*other*", "*other*"};
    const uint32_t depth = way.realDepth();
    if (depth == 0 || way.isStatics() || depth > ObjectHeader::kMaxPrototypeDepth) return none;
    const Shape* shape = way.cached_shape;
    const ObjectHeader* holder = nullptr;
    for (uint32_t d = 0; d < depth; ++d) {
        const Value proto = shape->prototypeValue();
        if (!proto.isObject() || proto.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return none;
        holder = proto.asObject<ObjectHeader>();
        shape = holder->shape;
        if (shape == nullptr || shape->isDictionary()) return none;
    }
    const Shape* node = shape;
    while (node != nullptr && node != node->root && !(node->accessor && node->slot_index == way.cached_slot)) {
        node = node->parent;
    }
    if (node == nullptr || node == node->root) return none;
    auto name = [&](Value half) -> std::string {
        if (!half.isObject() || half.asObject<HeapObjectHeader>()->flags != HeapKind::Function) return "*other*";
        const void* code = reinterpret_cast<const void*>(half.asObject<FunctionHeader>()->code);
        return resolve ? resolve(code) : calleeOf(code);
    };
    // The setter is the slot after the getter (accessor.cpp).
    return {name(holder->getSlot(way.cached_slot)), name(holder->getSlot(way.cached_slot + 1))};
}

// A property site: its ways, one fact each, in the forms the read and write
// paths fill (object.h InlineCache).
void foldProperty(Site& site, const uint64_t* words,
                  const std::function<std::string(const void*)>& resolve = {}) {
    uint32_t used = 0;
    std::pair<const Shape*, Fact> localFacts[BRONZE_ABI_IC_WAYS];
    uint32_t localCount = 0;
    auto addFact = [&](const Shape* sh, Fact f) {
        for (uint32_t k = 0; k < localCount; ++k) {
            if (localFacts[k].first != sh && localFacts[k].second == f) {
                site.full = true;
                break;
            }
        }
        localFacts[localCount++] = {sh, f};
        site.facts.insert(std::move(f));
    };
    for (uint32_t w = 0; w < BRONZE_ABI_IC_WAYS; ++w) {
        const auto* way = reinterpret_cast<const InlineCache*>(words + w * (BRONZE_ABI_IC_ENTRY_SIZE / 8));
        if (way->cached_shape == nullptr) continue;
        ++used;
        if (way->isArrayMethod()) {
            site.facts.insert(Fact{"array", "array", {}, {}});
            continue;
        }
        if (way->isAccessor() && !way->isAbsent()) {
            auto [getter, setter] = accessorHalves(*way, resolve);
            addFact(way->cached_shape, Fact{"accessor", shapeName(way->cached_shape), std::move(getter), std::move(setter)});
            continue;
        }
        // A data property above the receiver names where the way found it:
        // the links walked to the holder and the holder's slot (none for a
        // function receiver's statics chain, which no member cell reads).
        if (!way->isAbsent() && way->realDepth() != 0) {
            const bool place = !way->isStatics();
            addFact(way->cached_shape, Fact{"proto", shapeName(way->cached_shape),
                                            place ? std::to_string(way->realDepth()) : std::string(),
                                            place ? std::to_string(way->cached_slot) : std::string()});
            continue;
        }
        const char* form = way->isAbsent() ? "absent" : way->isStoreFilled() ? "store" : "own";
        // A `used_as_prototype` shape is private (`Shape::markObjectAsPrototype`),
        // so `shape_cells.cpp` never fills a cell for it; mark `store` ways as
        // `*proto*` and prefix `own` ways with `*proto*:` so read speculation can
        // still extract the slot index for `shape.has_own` without building a cell.
        std::string receiver;
        if (!way->isAbsent() && way->cached_shape->used_as_prototype) {
            receiver = way->isStoreFilled() ? std::string("*proto*")
                                            : std::string("*proto*:") + shapeName(way->cached_shape);
        } else {
            receiver = shapeName(way->cached_shape);
        }
        addFact(way->cached_shape, Fact{form, std::move(receiver), {}, {}});
    }
    if (used == BRONZE_ABI_IC_WAYS) site.full = true;
    // A write uses ways 0..2 (`BRONZE_ABI_IC_SET_WAYS`), leaving way 3's
    // cached_shape null and word 11 as its count of misses after all three
    // write ways filled; a read's word 11 is way 3's epoch, which a read whose
    // way 3 was never filled leaves zero.
    const auto* way3 = reinterpret_cast<const InlineCache*>(words + 3 * (BRONZE_ABI_IC_ENTRY_SIZE / 8));
    if (way3->cached_shape == nullptr && words[BRONZE_ABI_IC_SET_MEGA_COUNT_WORD] != 0) site.mega = true;
}

// One way of a method site (bronze_abi_layout.h, "the METHOD-CALL site"):
// `shapeWord`, `codeWord`, `arityWord` are its words 0, 1, 2 (or 6, 7, 8).
void foldMethodWay(Site& site, uint64_t shapeWord, uint64_t codeWord, uint64_t arityWord,
                   const std::function<std::string(const void*)>& resolve = {}) {
    if (shapeWord == 0) return;
    const bool slotForm = (arityWord >> BRONZE_ABI_METHOD_IC_SLOT_SHIFT) != 0;
    if (shapeWord & BRONZE_ABI_METHOD_IC_EXOTIC_BIT) {
        const uint32_t kind = static_cast<uint32_t>(shapeWord) >> BRONZE_ABI_METHOD_IC_KIND_SHIFT;
        // A kind in the tag space is a primitive receiver's: a string, whose
        // methods are String.prototype's, or the number word.
        if (kind >= BRONZE_ABI_METHOD_IC_KIND_NUMBER) {
            const char* prim = kind == BRONZE_ABI_METHOD_IC_KIND_NUMBER ? "number" : "string";
            site.facts.insert(Fact{"native", prim, std::string("native:") + prim, {}});
            return;
        }
        const std::string word = typeFeedbackKindWord(static_cast<uint16_t>(kind));
        if (kind == HeapKind::Function && codeWord != 0) {
            const void* code = reinterpret_cast<const void*>(codeWord);
            std::string named = resolve ? resolve(code) : calleeOf(code);
            if (named.rfind("intrinsic:", 0) == 0) {
                site.facts.insert(Fact{"native", word, std::move(named), {}});
                return;
            }
            if (!named.empty() && named != "*other*") {
                site.facts.insert(Fact{"direct", word, std::move(named), {}});
                return;
            }
        }
        site.facts.insert(Fact{"native", word, "native:" + word, {}});
        return;
    }
    const auto* sh = reinterpret_cast<const Shape*>(shapeWord);
    if (slotForm) {
        const std::string receiver = sh->used_as_prototype ? std::string("*proto*") : shapeName(sh);
        const void* code = reinterpret_cast<const void*>(codeWord);
        site.facts.insert(Fact{"slot", receiver,
                               codeWord != 0 ? (resolve ? resolve(code) : calleeOf(code))
                                             : std::string("*other*"),
                               {}});
        return;
    }
    const std::string& receiver = shapeName(sh);
    site.facts.insert(Fact{"direct", receiver, calleeOf(reinterpret_cast<const void*>(codeWord)), {}});
}

// Appends `in` to `out`, escaped. Most names need nothing escaped and are
// appended whole: a harvest of a large program is a megabyte of names.
void appendEscaped(std::string& out, const std::string& in) {
    if (in.find_first_of("\\\t\n\r") == std::string::npos) {
        out += in;
        return;
    }
    for (char c : in) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '\t': out += "\\t"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            default: out += c;
        }
    }
}

std::string textOf(const Module& m) {
    char hex[17];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(m.digest));
    std::string out = "bronze-type-feedback " + std::to_string(BRONZE_FEEDBACK_FORMAT_VERSION) + "\n";
    out += "harvest\t" + std::string(hex) + "\t" + std::to_string(m.sites) + "\n";
    if (m.slowSites != 0) {
        out += "slowsites\t" + std::to_string(m.slowSites) + "\t";
        for (size_t w = 0; w < (m.slowSites + 63) / 64; ++w) {
            const uint64_t bits = w < m.slowArmed.size() ? m.slowArmed[w] : 0;
            std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(bits));
            out += hex;
        }
        out += "\n";
        for (const auto& [index, count] : m.slow) {
            out += "slow\t" + std::to_string(index) + "\t" + std::to_string(count) + "\n";
        }
        for (const auto& [index, name] : m.last) {
            out += "last\t" + std::to_string(index) + "\t";
            appendEscaped(out, name);
            out += '\n';
        }
        for (const auto& [index, name] : m.callees) {
            out += "callee\t" + std::to_string(index) + "\t";
            appendEscaped(out, name);
            out += '\n';
        }
    }
    for (const auto& [index, site] : m.ics) {
        if (site.facts.empty()) continue;
        std::string flags;
        if (site.full) flags = "full";
        if (site.mega) flags += flags.empty() ? "mega" : ",mega";
        out += "ic\t" + std::to_string(index) + "\t" + (site.method ? "method" : "property") + "\t" +
               (flags.empty() ? "-" : flags) + "\n";
        for (const Fact& f : site.facts) {
            out += "way\t";
            out += std::to_string(index);
            out += '\t';
            out += f.form;
            out += '\t';
            appendEscaped(out, f.receiver);
            const bool pair = !site.method && (f.form == "accessor" || !f.callee.empty());
            if (site.method || pair) {
                out += '\t';
                appendEscaped(out, f.callee);
            }
            if (pair) {
                out += '\t';
                appendEscaped(out, f.setter);
            }
            out += '\n';
        }
        if (site.uncached != 0) {
            out += "other\t" + std::to_string(index) + "\t" + std::to_string(site.uncached) + "\n";
        }

    }
    // The representation the run kept (docs/type-feedback.md, "Harvest"):
    // per receiver its caches held, the key positions that stayed Numbers
    // (then plain objects), then every key something else was found under
    // (measureRepresentation).
    std::set<std::string> receivers;
    for (const auto& [index, site] : m.ics) {
        for (const Fact& f : site.facts) receivers.insert(f.receiver);
    }
    for (const auto& [index, receiver] : m.last) {
        if (!receiver.empty()) receivers.insert(receiver);
    }
    const auto rows = [&](const Kept& kept, const char* heldRow, const char* otherRow) {
        for (const std::string& receiver : receivers) {
            const auto it = kept.held.find(receiver);
            if (it == kept.held.end() || it->second.empty()) continue;
            out += heldRow;
            out += '\t';
            appendEscaped(out, receiver);
            out += '\t';
            for (size_t i = 0; i < it->second.size(); ++i) {
                if (i != 0) out += ',';
                out += std::to_string(it->second[i]);
            }
            out += '\n';
        }
        if (receivers.empty()) return;
        for (const std::string& key : kept.other) {
            out += otherRow;
            out += '\t';
            appendEscaped(out, key);
            out += '\n';
        }
    };
    rows(m.doubles, "doubles", "mixed");
    rows(m.objects, "objects", "nonobject");
    return out;
}

bool writeFile(const std::string& path, const std::string& text) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (f == nullptr) {
        std::fprintf(stderr, "bronze: inline-cache harvest: cannot write '%s'\n", path.c_str());
        return false;
    }
    const bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
    return std::fclose(f) == 0 && ok;
}

// What is already folded, as it stands: a program that ended without
// reaching rtIcHarvestWriteAll (a host's exit, a thrown top level) still
// leaves what its dropped instances held. Reads no heap.
void writeAtExit() {
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_state == nullptr || !g_state->dirty) return;
    for (const Module& m : g_state->modules) {
        if (!m.path.empty() && !m.wroteLive) writeFile(m.path, textOf(m));
    }
    g_state->dirty = false;
}

}  // namespace

bool rtIcHarvestArmed() noexcept { return g_armed.load(std::memory_order_relaxed); }

void rtIcHarvestNoteBirth(const Shape* node, uint8_t kinds) {
    if (node == nullptr) return;
    auto [it, fresh] = t_shapes.births.emplace(node, kinds);
    if (!fresh) it->second &= kinds;
}

void rtIcHarvestNoteUncached(const uint64_t* site) {
    if (site != nullptr && rtIcHotCovers(site)) ++t_uncached[site];
}

void rtIcHarvestNoteMethodLatch(const uint64_t* site) {
    if (site == nullptr || !rtIcHotCovers(site) || t_latched.size() >= kMaxLatched) return;
    t_latched.insert({reinterpret_cast<uint64_t>(site), site[0], site[BRONZE_ABI_METHOD_IC_CODE_WORD],
                      site[BRONZE_ABI_METHOD_IC_ARITY_WORD]});
}

bool rtIcHarvestConfigure(const void* identity, const std::string& path) {
    Identity id;
    if (!readIdentity(identity, id) || (id.flags & BRONZE_ABI_IC_IDENTITY_PROFILED) != 0) return false;
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_state == nullptr) g_state = new State();
    State& s = *g_state;
    Module* m = moduleOf(s, id.digest, id.sites);
    if (m == nullptr) {
        if (path.empty()) return true;
        s.modules.push_back(Module{id.digest, id.sites, path, {}});
        m = &s.modules.back();
    }
    m->slowSites = id.slowSites;
    m->path = path;
    if (path.empty()) {
        s.records.erase(identity);
    } else {
        s.records.insert(identity);
        t_shapes.modules.insert({id.digest, id.sites});
    }
    if (!path.empty() && !s.atexitArmed) {
        s.atexitArmed = true;
        std::atexit(writeAtExit);
    }
    bool any = false;
    for (const Module& each : s.modules) any = any || !each.path.empty();
    g_armed.store(any, std::memory_order_relaxed);
    // A build made to be harvested counts its allocation sites' promotions
    // through mementos (docs/type-feedback.md, "Pretenuring"), which the
    // collector reads from here on. Left on when the harvest stops: a
    // memento's counter is an image's own word, there as long as the image.
    if (any) brass::gc::set_memento_layout(gc_detail::layoutIds().memento);
    return true;
}

void rtIcHarvestNoteIdentity(const uint64_t* identity) {
    Identity id;
    if (!readIdentity(identity, id) || id.path.empty()) return;
    rtIcHarvestConfigure(identity, id.path);
}

void rtIcHarvestFold(const uint64_t* table, uint64_t siteCount, const uint64_t* identity,
                     const std::vector<uint64_t>* methodSites) {
    if (!rtIcHarvestArmed() || table == nullptr) return;
    constexpr uint64_t kWords = BRONZE_ABI_IC_SITE_SIZE / 8;
    // This table's uncached counts leave the thread's map whether or not the
    // module is harvested: the table's memory may be another module's next.
    std::vector<std::pair<uint64_t, uint64_t>> uncached;
    for (auto it = t_uncached.begin(); it != t_uncached.end();) {
        if (it->first < table || it->first >= table + siteCount * kWords) {
            ++it;
            continue;
        }
        uncached.emplace_back(static_cast<uint64_t>(it->first - table) / kWords, it->second);
        it = t_uncached.erase(it);
    }
    // The same for its remembered latches: the site's index and the way.
    std::vector<std::array<uint64_t, 4>> latched;
    {
        const auto lo = t_latched.lower_bound({reinterpret_cast<uint64_t>(table), 0, 0, 0});
        const auto hi = t_latched.lower_bound({reinterpret_cast<uint64_t>(table + siteCount * kWords), 0, 0, 0});
        for (auto it = lo; it != hi; ++it) {
            latched.push_back({((*it)[0] - reinterpret_cast<uint64_t>(table)) / (kWords * 8), (*it)[1], (*it)[2],
                               (*it)[3]});
        }
        t_latched.erase(lo, hi);
    }
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_state == nullptr) return;
    State& s = *g_state;
    // Before the record or the table is read (State::records).
    if (s.records.count(identity) == 0) return;
    Identity id;
    if (!readIdentity(identity, id) || id.sites != siteCount) return;
    Module* m = moduleOf(s, id.digest, id.sites);
    if (m == nullptr || m->path.empty()) return;
    t_shapes.modules.insert({id.digest, id.sites});
    const auto isMethod = [&](uint64_t i) {
        return methodSites != nullptr && std::binary_search(methodSites->begin(), methodSites->end(), i);
    };
    for (const auto& [i, count] : uncached) {
        Site& site = m->ics[static_cast<uint32_t>(i)];
        site.method = isMethod(i);
        site.uncached += count;
        s.dirty = true;
    }
    for (const auto& way : latched) {
        if (!isMethod(way[0])) continue;
        Site& site = m->ics[static_cast<uint32_t>(way[0])];
        site.method = true;
        foldMethodWay(site, way[1], way[2], way[3]);
        s.dirty = true;
    }
    // The slow counters end where the table starts. Taken, and cleared so a
    // later fold of the same instance adds only what ran since. The armed
    // bitmap ends where they start (brass_backend_sections.cpp).
    if (id.slowSites != 0) {
        auto* counts = const_cast<uint64_t*>(table) - id.slowSites;
        const size_t armedWords = (id.slowSites + 63) / 64;
        const uint64_t* armed = counts - armedWords;
        m->slowArmed.resize(armedWords, 0);
        for (size_t w = 0; w < armedWords; ++w) {
            if ((armed[w] & ~m->slowArmed[w]) == 0) continue;
            m->slowArmed[w] |= armed[w];
            s.dirty = true;
        }
        for (uint32_t i = 0; i < id.slowSites; ++i) {
            // A word with bit 63 is a site's last shape (il/feedback_site.h
            // kLastShapeArm), not a count: it stays, and is named. A shape
            // is never freed while a harvest is armed (a dictionary one is
            // kept: dictionary.cpp releaseDictionaryShape), so the word
            // names one whenever it is read.
            if ((counts[i] >> 62) == 3) {
                // A call's last callee: its code pointer, which names a
                // compiled function as long as its module is loaded, and a
                // module outlives the instances folded from it.
                std::string name = calleeOf(reinterpret_cast<const void*>(counts[i] & BRONZE_ABI_VALUE_PAYLOAD_MASK));
                std::string& held = m->callees[i];
                if (held != name) {
                    held = std::move(name);
                    s.dirty = true;
                }
                continue;
            }
            if ((counts[i] >> 63) != 0) {
                const auto* shape = reinterpret_cast<const Shape*>(counts[i] & ~(uint64_t{1} << 63));
                std::string name = shape != nullptr ? shapeName(shape) : std::string("*other*");
                std::string& held = m->last[i];
                if (held != name) {
                    held = std::move(name);
                    s.dirty = true;
                }
                continue;
            }
            if (counts[i] == 0) continue;
            m->slow[i] += counts[i];
            counts[i] = 0;
            s.dirty = true;
        }
    }
    for (uint64_t i = 0; i < siteCount; ++i) {
        const uint64_t* words = table + i * kWords;
        const bool method = isMethod(i);
        if (words[0] == 0 && (method || words[BRONZE_ABI_IC_SET_MEGA_COUNT_WORD] == 0)) {
            // Nothing latched at way 0; a read's later ways fill only after
            // way 0 (move to front), and a method's way 1 only by displacing
            // a way 0.
            continue;
        }
        Site& site = m->ics[static_cast<uint32_t>(i)];
        site.method = method;
        if (method) {
            foldMethodWay(site, words[0], words[BRONZE_ABI_METHOD_IC_CODE_WORD],
                          words[BRONZE_ABI_METHOD_IC_ARITY_WORD]);
            foldMethodWay(site, words[BRONZE_ABI_METHOD_IC_WAY1_SHAPE_WORD],
                          words[BRONZE_ABI_METHOD_IC_WAY1_CODE_WORD], words[BRONZE_ABI_METHOD_IC_WAY1_ARITY_WORD]);
        } else {
            foldProperty(site, words);
        }
        s.dirty = true;
    }
}

int rtIcHarvestWriteAll() {
    if (!rtIcHarvestArmed()) return 0;
    rtIcHotFoldLiveRanges();
    // This thread's heap and shapes: no lock needed for them.
    Kept doubles, objects;
    measureRepresentation(doubles, objects);
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_state == nullptr) return 0;
    int written = 0;
    for (Module& m : g_state->modules) {
        if (m.path.empty() || t_shapes.modules.count({m.digest, m.sites}) == 0) continue;
        m.doubles = doubles;
        m.objects = objects;
        m.wroteLive = true;
        if (writeFile(m.path, textOf(m))) ++written;
    }
    return written;
}

std::string rtIcHarvestText(const void* identity) {
    Identity id;
    if (!readIdentity(identity, id)) return {};
    rtIcHotFoldLiveRanges();
    Kept doubles, objects;
    measureRepresentation(doubles, objects);
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_state == nullptr) return {};
    const Module* m = moduleOf(*g_state, id.digest, id.sites);
    if (m == nullptr || m->path.empty()) return {};
    Module measured = *m;
    measured.doubles = std::move(doubles);
    measured.objects = std::move(objects);
    return textOf(measured);
}

LiveHarvestSnapshot rtIcHarvestSnapshotLive(
    const uint64_t* icTable, const uint64_t* imageIcTable, uint64_t moduleIcSites, uint32_t moduleSlowSites,
    uint64_t digest,
    const std::vector<uint64_t>& methodSites,
    const std::vector<std::pair<uint32_t, uint32_t>>& icRanges,
    const std::vector<std::pair<uint32_t, uint32_t>>& slowRanges,
    uint32_t forceHotEntrySlowSite,
    const std::function<std::string(const void*)>& extraCalleeName) {
    LiveHarvestSnapshot out;
    if (icTable == nullptr) return out;
    // Note: `icTable` is already the live source of truth (ic_hot.cpp copies
    // from `icTable` into hot rows, never the reverse), so no full-module
    // `rtIcHotFoldLiveRanges()` scan is needed for a targeted live snapshot.

    auto resolveCallee = [&](const void* code) -> std::string {
        if (code == nullptr) return "*other*";
        if (extraCalleeName) {
            std::string extra = extraCalleeName(code);
            if (!extra.empty()) return extra;
        }
        return calleeOf(code);
    };
    // A shape is looked at once, however many sites met it or one made from it:
    // where the walk comes to one seen before, its parents were too. (Asking
    // whether it is eligible and hashing its name each cost as much as it has
    // keys, on the thread that runs the program.)
    std::unordered_set<const Shape*> noted;
    auto noteShapeChain = [&](const Shape* sh) {
        for (const Shape* cur = sh; cur != nullptr && noted.insert(cur).second; cur = cur->parent) {
            if (!rtShapeCellEligible(cur)) continue;
            const std::string& nm = shapeName(cur);
            if (!nm.empty()) out.shapes.try_emplace(nm, cur);
        }
    };

    Module m;
    m.digest = digest;
    m.sites = static_cast<uint32_t>(moduleIcSites);
    // Keep `m.slowSites = 0` so `textOf(m)` does not hex-format the full
    // module's slow-armed bitmap on the mutator thread; store the sparse
    // slow-site evidence for `slowRanges` directly on `out`.
    m.slowSites = 0;
    if (moduleSlowSites != 0) {
        const uint64_t* counts = icTable - moduleSlowSites;
        const size_t armedWords = (moduleSlowSites + 63) / 64;
        const uint64_t* armed = imageIcTable - moduleSlowSites - armedWords;
        for (const auto& [lo, hi] : slowRanges) {
            const uint32_t end = std::min(hi, moduleSlowSites);
            for (uint32_t i = lo; i < end; ++i) {
                if ((armed[i / 64] & (uint64_t{1} << (i % 64))) != 0) {
                    out.armedSites.push_back(i);
                }
                const uint64_t word = counts[i];
                if ((word >> 62) == 3) {
                    out.slowCallees.emplace_back(
                        i, resolveCallee(reinterpret_cast<const void*>(word & BRONZE_ABI_VALUE_PAYLOAD_MASK)));
                    continue;
                }
                if ((word >> 63) != 0) {
                    const auto* sh = reinterpret_cast<const Shape*>(word & ~(uint64_t{1} << 63));
                    // A dictionary object's, dead since (dictionary.cpp
                    // retireDictionaryShape).
                    if (sh != nullptr && sh->root == nullptr) sh = nullptr;
                    if (sh != nullptr) noteShapeChain(sh);
                    out.slowLast.emplace_back(i, sh != nullptr ? shapeName(sh) : std::string("*other*"));
                    continue;
                }
                if (word != 0) out.slowCounts.emplace_back(i, word);
            }
        }
        if (forceHotEntrySlowSite < moduleSlowSites) {
            out.armedSites.push_back(forceHotEntrySlowSite);
            out.slowCounts.emplace_back(forceHotEntrySlowSite, uint64_t{1000});
        }
    }

    constexpr uint64_t kWords = BRONZE_ABI_IC_SITE_SIZE / 8;
    const auto isMethod = [&](uint64_t i) {
        return std::binary_search(methodSites.begin(), methodSites.end(), i);
    };
    const std::function<std::string(const void*)> resolveFn = resolveCallee;
    for (const auto& [lo, hi] : icRanges) {
        const uint64_t end = std::min<uint64_t>(hi, moduleIcSites);
        for (uint64_t i = lo; i < end; ++i) {
            const uint64_t* words = icTable + i * kWords;
            const bool method = isMethod(i);
            if (words[0] == 0 && (method || words[BRONZE_ABI_IC_SET_MEGA_COUNT_WORD] == 0)) continue;
            Site& site = m.ics[static_cast<uint32_t>(i)];
            site.method = method;
            if (method) {
                auto addMethod = [&](uint64_t shW, uint64_t codeW, uint64_t arW) {
                    if (shW == 0) return;
                    if (!(shW & BRONZE_ABI_METHOD_IC_EXOTIC_BIT)) {
                        const auto* sh = reinterpret_cast<const Shape*>(shW);
                        noteShapeChain(sh);
                        const bool slotForm = (arW >> BRONZE_ABI_METHOD_IC_SLOT_SHIFT) != 0;
                        const std::string receiver =
                            (slotForm && sh->used_as_prototype) ? std::string("*proto*") : shapeName(sh);
                        site.facts.insert(Fact{slotForm ? "slot" : "direct", receiver,
                                               resolveCallee(reinterpret_cast<const void*>(codeW)), {}});
                    } else {
                        foldMethodWay(site, shW, codeW, arW, resolveFn);
                    }
                };
                addMethod(words[0], words[BRONZE_ABI_METHOD_IC_CODE_WORD], words[BRONZE_ABI_METHOD_IC_ARITY_WORD]);
                addMethod(words[BRONZE_ABI_METHOD_IC_WAY1_SHAPE_WORD], words[BRONZE_ABI_METHOD_IC_WAY1_CODE_WORD],
                          words[BRONZE_ABI_METHOD_IC_WAY1_ARITY_WORD]);
            } else {
                for (uint32_t w = 0; w < BRONZE_ABI_IC_WAYS; ++w) {
                    const auto* way = reinterpret_cast<const InlineCache*>(words + w * (BRONZE_ABI_IC_ENTRY_SIZE / 8));
                    if (way->cached_shape != nullptr && !way->isArrayMethod()) {
                        noteShapeChain(way->cached_shape);
                    }
                }
                foldProperty(site, words, resolveFn);
            }
        }
    }
    out.text = textOf(m);
    return out;
}

}  // namespace bronze::runtime
