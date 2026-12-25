// The module tables' remembered sets (rt_module_state.h, root_remset.h): what
// a minor collection visits of every module's root spans and of the function
// singletons, and the bookkeeping that keeps the sets exact as spans come and
// go.

#include <algorithm>
#include <string>

#include "runtime/fatal.h"
#include "runtime/rt_module_state.h"

namespace bronze::runtime {

namespace {

uint64_t* cellWord(Value* cell) noexcept { return reinterpret_cast<uint64_t*>(cell); }

// Takes the ranges added since the last ask in among the sorted ones, and the
// dropped ones, left empty, out. A program has tens of thousands of ranges and
// a realm registers some fifty modules, each asked about before the next: only
// what is new is sorted.
void settleRanges(ThreadModuleState& s) {
    if (s.addedRanges.empty()) return;
    auto& ranges = s.rememberedRanges;
    std::erase_if(ranges, [](const ModuleCellRange& r) { return r.first == r.second; });
    std::sort(s.addedRanges.begin(), s.addedRanges.end());
    const auto old = static_cast<std::ptrdiff_t>(ranges.size());
    ranges.insert(ranges.end(), s.addedRanges.begin(), s.addedRanges.end());
    std::inplace_merge(ranges.begin(), ranges.begin() + old, ranges.end());
    s.addedRanges.clear();
}

// Whether `cell` lies in one of `ranges` (sorted). The one to look at is the last
// that starts at or below the cell, since spans never overlap.
bool inRanges(const std::vector<ModuleCellRange>& ranges, const uint64_t* cell) {
    const auto a = reinterpret_cast<uintptr_t>(cell);
    auto it = std::upper_bound(ranges.begin(), ranges.end(), std::make_pair(a, UINTPTR_MAX));
    if (it == ranges.begin()) return false;
    --it;
    return a >= it->first && a < it->second;
}

bool inRememberedSpan(ThreadModuleState& s, const uint64_t* cell) {
    settleRanges(s);
    return inRanges(s.rememberedRanges, cell);
}

}  // namespace

void moduleTablesVisitMinor(ThreadModuleState& s, brass::gc::Tracer& t) {
    if (rtRootRemsetVerifying(t)) {
        const std::string miss = moduleTablesRemsetCheck(s, t.heap());
        if (!miss.empty()) fatal(miss.c_str());
    }
    for (const auto& span : s.moduleValueCells) {
        for (uint64_t i = 0; i < span.count; ++i) t.visit(cellWord(&span.cells[i]));
    }
    s.youngCells.visitMinor(t);
    s.youngSingletons.visitMinor(
        t, [&s](uint32_t i) { return cellWord(&s.functionSingletons[i].value); });
}

void moduleRemsetSpanAdded(ThreadModuleState& s, const ModuleSpan<Value>& span) {
    s.addedRanges.push_back(moduleSpanRange(span));
    for (uint64_t i = 0; i < span.count; ++i) {
        if (gcHoldsYoung(span.cells[i])) s.youngCells.add(cellWord(&span.cells[i]));
    }
}

void moduleRemsetFnSlotsAdded(ThreadModuleState& s, const ModuleSpan<FnSingletonSlot>& span) {
    s.addedRanges.push_back(moduleSpanRange(span));
    for (uint64_t i = 0; i < span.count; ++i) {
        if (span.cells[i].code && gcHoldsYoung(span.cells[i].value)) {
            s.youngCells.add(cellWord(&span.cells[i].value));
        }
    }
}

void moduleRemsetSpansDropped(ThreadModuleState& s, std::vector<ModuleCellRange> dropped) {
    if (dropped.empty()) return;
    settleRanges(s);
    std::sort(dropped.begin(), dropped.end());
    // Emptied where they stand, which keeps the order; the next ranges added
    // take them out, before their memory can be another span's.
    for (const ModuleCellRange& r : dropped) {
        auto it = std::lower_bound(s.rememberedRanges.begin(), s.rememberedRanges.end(), r);
        if (it != s.rememberedRanges.end() && *it == r) it->second = it->first;
    }
    s.youngCells.retainIf([&dropped](uint64_t* cell) { return !inRanges(dropped, cell); });
}

void moduleRemsetSingletonsChanged(ThreadModuleState& s) {
    s.youngSingletons.rebuild(s.functionSingletons.size(), [&s](size_t i) {
        return gcHoldsYoung(s.functionSingletons[i].value);
    });
}

void moduleRemsetNoteCell(ThreadModuleState& s, uint64_t* cell) noexcept {
    if (!gcHoldsYoung(Value(*cell))) return;
    if (inRememberedSpan(s, cell)) s.youngCells.add(cell);
}

std::string moduleTablesRemsetCheck(ThreadModuleState& s, const brass::gc::Heap& heap) {
    RootRemsetStats& stats = rtRootRemsetStats();
    const std::vector<uint64_t*> remembered = s.youngCells.sorted();
    std::string miss;
    // False (and `miss` set) at the first young cell on no set.
    auto check = [&](const char* table, size_t index, uint64_t* cell) {
        ++stats.verifiedCells;
        if (!heap.holds_young(*cell)) return true;
        if (std::binary_search(remembered.begin(), remembered.end(), cell)) return true;
        miss = rtRootRemsetMissText(table, index, *cell);
        return false;
    };
    for (const auto& span : s.moduleRememberedCells) {
        for (uint64_t i = 0; i < span.count; ++i) {
            if (!check("a module's template or method-site env", i, cellWord(&span.cells[i]))) {
                return miss;
            }
        }
    }
    for (const auto& span : s.globalCacheSpans) {
        for (uint64_t i = 0; i < span.count; ++i) {
            if (!check("a module's global cache", i, cellWord(&span.cells[i]))) return miss;
        }
    }
    for (const auto& span : s.moduleFnSlots) {
        for (uint64_t i = 0; i < span.count; ++i) {
            if (span.cells[i].code && !check("a module's fn slot", i, cellWord(&span.cells[i].value))) {
                return miss;
            }
        }
    }
    s.youngSingletons.normalize();
    for (size_t i = 0; i < s.functionSingletons.size(); ++i) {
        const uint64_t bits = s.functionSingletons[i].value.rawBits();
        ++stats.verifiedCells;
        if (heap.holds_young(bits) && !s.youngSingletons.contains(static_cast<uint32_t>(i))) {
            return rtRootRemsetMissText("the function singletons", i, bits);
        }
    }
    return miss;
}

}  // namespace bronze::runtime
