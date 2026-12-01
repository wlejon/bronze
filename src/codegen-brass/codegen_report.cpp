#include "codegen-brass/codegen_report.h"

#include <algorithm>
#include <map>
#include <string_view>
#include <unordered_map>

#if !defined(_WIN32)
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace bronze::codegen {

namespace {

std::string classifyCopy(const il::Module& module, const std::unordered_map<std::string, size_t>& fnOfName,
                         const std::string& symName, il::Function::Heat& outHeat, uint64_t& outEntries) {
    static constexpr std::string_view kTwinSuffix = "__twin";
    std::string base = symName;
    const bool twin = base.size() > kTwinSuffix.size() && base.ends_with(kTwinSuffix);
    if (twin) base.resize(base.size() - kTwinSuffix.size());
    auto it = fnOfName.find(base);
    if (it == fnOfName.end()) return "thunk";
    const il::Function& fn = module.functions[it->second];
    outHeat = fn.heat;
    outEntries = fn.harvestEntries;
    if (twin) return "twin";
    if (fn.isOptimistic()) return "$opt";
    if (fn.isSpeculated()) return "$spec";
    if (fn.isEntryPoint || base.starts_with("main")) return "main";
    return "G";
}

}  // namespace

void printBronzeCodegenStats(const brass::object::ObjectFile& obj, const il::Module& ilMod,
                             const std::vector<std::string>& uniqueNames, FILE* out) {
    if (!out) out = stderr;
    std::unordered_map<std::string, size_t> fnOfName;
    fnOfName.reserve(uniqueNames.size());
    for (size_t i = 0; i < uniqueNames.size() && i < ilMod.functions.size(); ++i) {
        fnOfName.emplace(uniqueNames[i], i);
    }

    struct Entry {
        std::string name;
        std::string kind;
        uint64_t heatEntries = 0;
        const brass::object::CompiledFunctionInfo* cfi = nullptr;
    };
    struct Totals {
        size_t fns = 0;
        uint64_t insts = 0;
        uint64_t spillLoads = 0;
        uint64_t spillStores = 0;
        uint64_t foldedSpills = 0;
        uint64_t regMoves = 0;
        uint64_t movabs = 0;
        uint64_t ripPool = 0;
        uint64_t pinned = 0;
        uint64_t hotBytes = 0;
        uint64_t coldBytes = 0;
        uint64_t poolBytes = 0;
        uint64_t padBytes = 0;
        uint64_t prologueBytes = 0;
    };

    Totals specTot, coldTot;
    std::vector<Entry> specEntries;
    for (const auto& cfi : obj.functions) {
        if (!cfi.cold_parent.empty()) continue;
        il::Function::Heat heat = il::Function::Heat::Unknown;
        uint64_t entries = 0;
        std::string kind = classifyCopy(ilMod, fnOfName, cfi.name, heat, entries);
        const auto& s = cfi.codegen_stats;
        const bool isSpecHot = (kind == "$opt" || kind == "$spec");
        Totals& t = isSpecHot ? specTot : coldTot;
        t.fns++;
        t.insts += s.hot_insts;
        t.spillLoads += s.hot_spill_loads;
        t.spillStores += s.hot_spill_stores;
        t.foldedSpills += s.hot_folded_spills;
        t.regMoves += s.hot_reg_moves;
        t.movabs += s.hot_movabs;
        t.ripPool += s.hot_rip_pool_loads;
        t.pinned += s.hot_pinned_loads;
        t.hotBytes += s.hot_bytes;
        t.coldBytes += s.cold_bytes;
        t.poolBytes += s.const_pool_bytes;
        t.padBytes += s.align_pad_bytes;
        t.prologueBytes += s.prologue_bytes;
        if (isSpecHot || entries > 0) {
            specEntries.push_back({cfi.name, kind, entries, &cfi});
        }
    }

    auto printSummaryRow = [&](const char* label, const Totals& t) {
        const uint64_t sp = t.spillLoads + t.spillStores + t.foldedSpills;
        const double sp100 = t.insts ? 100.0 * static_cast<double>(sp) / static_cast<double>(t.insts) : 0.0;
        const double mv100 = t.insts ? 100.0 * static_cast<double>(t.regMoves) / static_cast<double>(t.insts) : 0.0;
        std::fprintf(out,
                     "  %-12s fns=%4zu insts=%8llu spills/100=%.2f (%lluL/%lluS/%lluF) "
                     "mv/100=%.2f movabs=%llu pool=%llu pinned=%llu bytes(hot=%.2fMB cold=%.2fMB cpool=%.2fMB)\n",
                     label, t.fns, static_cast<unsigned long long>(t.insts), sp100,
                     static_cast<unsigned long long>(t.spillLoads),
                     static_cast<unsigned long long>(t.spillStores),
                     static_cast<unsigned long long>(t.foldedSpills), mv100,
                     static_cast<unsigned long long>(t.movabs), static_cast<unsigned long long>(t.ripPool),
                     static_cast<unsigned long long>(t.pinned),
                     static_cast<double>(t.hotBytes) / 1e6, static_cast<double>(t.coldBytes) / 1e6,
                     static_cast<double>(t.poolBytes) / 1e6);
    };

    std::fprintf(out, "\n=== Bronze/Brass Codegen Quality Summary ===\n");
    printSummaryRow("spec($opt/S)", specTot);
    printSummaryRow("other(G/etc)", coldTot);

    std::sort(specEntries.begin(), specEntries.end(), [](const Entry& a, const Entry& b) {
        const auto& sa = a.cfi->codegen_stats;
        const auto& sb = b.cfi->codegen_stats;
        const uint64_t wa = (a.heatEntries ? a.heatEntries : 1ULL) *
                            (sa.hot_spill_loads + sa.hot_spill_stores + sa.hot_folded_spills);
        const uint64_t wb = (b.heatEntries ? b.heatEntries : 1ULL) *
                            (sb.hot_spill_loads + sb.hot_spill_stores + sb.hot_folded_spills);
        if (wa != wb) return wa > wb;
        return a.cfi->text_size > b.cfi->text_size;
    });

    const size_t topSpill = std::min<size_t>(25, specEntries.size());
    std::fprintf(out, "\n  top %zu hot/speculated functions by heat * hot_spills:\n", topSpill);
    std::fprintf(out, "    %-38s %-5s %9s %6s %6s %6s %10s %5s %6s %5s\n", "function", "kind", "entries",
                 "textB", "hotB", "coldB", "spills", "mv", "movabs", "pool");
    for (size_t i = 0; i < topSpill; ++i) {
        const Entry& e = specEntries[i];
        const auto& s = e.cfi->codegen_stats;
        std::fprintf(out, "    %-38s %-5s %9llu %6zu %6llu %6llu %4lluL/%3lluS/%2lluF %5llu %6llu %5llu\n",
                     e.name.c_str(), e.kind.c_str(), static_cast<unsigned long long>(e.heatEntries),
                     e.cfi->text_size, static_cast<unsigned long long>(s.hot_bytes),
                     static_cast<unsigned long long>(s.cold_bytes),
                     static_cast<unsigned long long>(s.hot_spill_loads),
                     static_cast<unsigned long long>(s.hot_spill_stores),
                     static_cast<unsigned long long>(s.hot_folded_spills),
                     static_cast<unsigned long long>(s.hot_reg_moves),
                     static_cast<unsigned long long>(s.hot_movabs),
                     static_cast<unsigned long long>(s.hot_rip_pool_loads));
    }

    std::sort(specEntries.begin(), specEntries.end(), [](const Entry& a, const Entry& b) {
        return a.cfi->codegen_stats.cold_bytes > b.cfi->codegen_stats.cold_bytes;
    });
    const size_t topCold = std::min<size_t>(15, specEntries.size());
    std::fprintf(out, "\n  top %zu functions by inline cold_bytes:\n", topCold);
    for (size_t i = 0; i < topCold; ++i) {
        const Entry& e = specEntries[i];
        const auto& s = e.cfi->codegen_stats;
        if (s.cold_bytes == 0) break;
        std::fprintf(out, "    %-38s %-5s coldB=%6llu hotB=%6llu textB=%6zu entries=%llu\n",
                     e.name.c_str(), e.kind.c_str(), static_cast<unsigned long long>(s.cold_bytes),
                     static_cast<unsigned long long>(s.hot_bytes), e.cfi->text_size,
                     static_cast<unsigned long long>(e.heatEntries));
    }
    std::fflush(out);
}

void dumpMatchedAsm(const std::string& elfOrObjPath, const std::vector<std::string>& matchedSymbols,
                    FILE* out, size_t maxSymbols) {
    if (!out) out = stderr;
    const size_t limit = std::min(maxSymbols, matchedSymbols.size());
#if defined(_WIN32)
    (void)elfOrObjPath;
    (void)limit;
    std::fprintf(out, "dumpMatchedAsm: not supported on Windows\n");
#else
    for (size_t i = 0; i < limit; ++i) {
        const std::string& sym = matchedSymbols[i];
        std::string arg = "--disassemble=" + sym;
        std::fprintf(out, "\n=== ASM: %s ===\n", sym.c_str());
        std::fflush(out);
        const char* argv[] = {"/usr/bin/objdump", "-d", arg.c_str(), elfOrObjPath.c_str(), nullptr};
        int pfd[2];
        if (::pipe(pfd) != 0) continue;
        pid_t pid = ::fork();
        if (pid == 0) {
            ::close(pfd[0]);
            ::dup2(pfd[1], STDOUT_FILENO);
            ::dup2(pfd[1], STDERR_FILENO);
            ::close(pfd[1]);
            ::execv("/usr/bin/objdump", const_cast<char* const*>(argv));
            ::_exit(127);
        }
        ::close(pfd[1]);
        char buf[4096];
        ssize_t n;
        while ((n = ::read(pfd[0], buf, sizeof(buf))) > 0) {
            std::fwrite(buf, 1, static_cast<size_t>(n), out);
        }
        ::close(pfd[0]);
        int status = 0;
        if (pid > 0) ::waitpid(pid, &status, 0);
    }
    if (matchedSymbols.size() > limit) {
        std::fprintf(out, "\n... (%zu more matched symbols omitted; refine --fn filter)\n",
                     matchedSymbols.size() - limit);
    }
    std::fflush(out);
#endif
}

}  // namespace bronze::codegen
