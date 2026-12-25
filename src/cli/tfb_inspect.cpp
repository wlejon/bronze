#include "cli/tfb_inspect.h"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "cli/driver_helpers.h"
#include "il/feedback_site.h"
#include "il/il.h"
#include "il/il_op.h"
#include "lower/lower.h"
#include "modules/modules.h"
#include "opt/spec/profile.h"
#include "selfhost/selfhost_library.h"
#include "support/diagnostics.h"
#include "support/source.h"
#include "types/infer.h"

namespace bronze::cli {

namespace {

struct SiteInfo {
    std::string fn;
    std::string op;
    std::string key;
    std::string loc;
};

std::string basenameOf(const std::string& p) {
    const size_t s = p.find_last_of("/\\");
    return s == std::string::npos ? p : p.substr(s + 1);
}

std::string formatSpanLoc(const il::Module& mod, Span sp) {
    if (sp.file < mod.lineTables.size() && mod.lineTables[sp.file].size() > 0) {
        const auto lc = mod.lineTables[sp.file].lineCol(sp.begin);
        const std::string f = sp.file < mod.sourceFiles.size() ? basenameOf(mod.sourceFiles[sp.file]) : "?";
        return f + ":" + std::to_string(lc.line);
    }
    return {};
}

std::string jsonEscape(const std::string& s) {
    std::string out = "\"";
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    out.push_back('"');
    return out;
}

bool hasIcSite(il::Op op) {
    return op == il::Op::PropGet || op == il::Op::PropSet || op == il::Op::MethodCall ||
           op == il::Op::MethodCallSpread || op == il::Op::ApplyArgs;
}

bool hasNamedKey(il::Op op) {
    return op == il::Op::PropGet || op == il::Op::PropSet || op == il::Op::MethodCall;
}

std::string formatSiteTag(const std::unordered_map<uint32_t, SiteInfo>& map, uint32_t idx) {
    auto it = map.find(idx);
    if (it == map.end()) return {};
    const SiteInfo& si = it->second;
    std::string s = si.fn + " " + si.op;
    if (!si.key.empty()) s += " ." + si.key;
    if (!si.loc.empty()) s += " (" + si.loc + ")";
    return s;
}

}  // namespace

int dispatchTfbInspectArgs(int argc, char** argv) {
    std::string tfbPath;
    std::string sourcePath;
    std::string topText;
    bool jsonOutput = false;
    std::string flagErr;

    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--json") {
            jsonOutput = true;
        } else if (takeFlagValue(arg, "--source", i, argc, argv, sourcePath, flagErr) ||
                   takeFlagValue(arg, "--top", i, argc, argv, topText, flagErr)) {
            if (!flagErr.empty()) return fail(flagErr);
        } else if (tfbPath.empty() && !arg.starts_with("-")) {
            tfbPath = arg;
        } else {
            return fail("error: unexpected argument '" + arg + "' for tfb-inspect\n");
        }
    }
    if (tfbPath.empty()) {
        return fail("usage: bronze tfb-inspect <file.tfb> [--source <file.js>] [--top <N>] [--json]\n");
    }

    size_t topN = 25;
    if (!topText.empty()) {
        char* end = nullptr;
        unsigned long n = std::strtoul(topText.c_str(), &end, 10);
        if (!end || *end != '\0' || n == 0) return fail("error: invalid --top value '" + topText + "'\n");
        topN = static_cast<size_t>(n);
    }

    std::string loadErr;
    std::optional<spec::TypeProfile> prof = spec::TypeProfile::load(tfbPath, &loadErr);
    if (!prof || !prof->harvest()) {
        return fail("error: tfb-inspect: " + (loadErr.empty() ? "no harvest section" : loadErr) + "\n");
    }
    const spec::Harvest& h = *prof->harvest();

    std::optional<il::Module> ilMod;
    std::unordered_map<uint32_t, SiteInfo> fnSites;
    std::unordered_map<uint32_t, SiteInfo> slowMap;
    std::unordered_map<uint32_t, SiteInfo> icMap;
    uint64_t digest = 0;

    if (!sourcePath.empty()) {
        SourceSet sources;
        DiagnosticSink diags;
        modules::ModuleOptions moduleOptions;
        moduleOptions.settings = commandLineSettings();
        auto astMod = modules::loadProgram(sourcePath, sources, diags, moduleOptions);
        if (!astMod) return fail(diags.render(sources));
        auto inferred = types::inferModule(*astMod, diags, nullptr);
        if (diags.hasErrors() || !inferred) return fail(diags.render(sources));
        lower::AheadOfTimeOptions aot;
        aot.selfHostLibrary = selfhost::library();
        ilMod = lower::lowerAheadOfTime(*astMod, diags, &*inferred, &sources, aot);
        if (diags.hasErrors() || !ilMod) return fail(diags.render(sources));
        digest = il::icLayoutDigest(*ilMod);

        for (const il::Function& fn : ilMod->functions) {
            if (fn.isExternal || fn.blocks.empty()) continue;
            if (fn.entrySlowSite != il::Instruction::kNoSlowSite) {
                fnSites[fn.entrySlowSite] = SiteInfo{fn.name, "entry", "", formatSpanLoc(*ilMod, Span{fn.sourceBegin, fn.sourceEnd, fn.sourceFile})};
            }
            for (const il::Block& blk : fn.blocks) {
                for (const il::Instruction& inst : blk.instructions) {
                    std::string key;
                    if (hasNamedKey(inst.op) && inst.keyIndex < ilMod->keyConstants.size()) {
                        key = ilMod->keyConstants[inst.keyIndex];
                    }
                    SiteInfo si{fn.name, il::opName(inst.op), key, formatSpanLoc(*ilMod, inst.span)};
                    if (hasIcSite(inst.op) && !icMap.count(inst.icIndex)) icMap[inst.icIndex] = si;
                    if (inst.slowSite != il::Instruction::kNoSlowSite && !slowMap.count(inst.slowSite)) {
                        slowMap[inst.slowSite] = std::move(si);
                    }
                }
            }
        }
    }

    size_t monoIc = 0, polyIc = 0, megaIc = 0, uncachedOnly = 0;
    struct IcRow {
        uint32_t id = 0;
        const spec::HarvestSite* site = nullptr;
        uint64_t score = 0;
    };
    std::vector<IcRow> polyRows;
    for (const auto& [id, site] : h.ics) {
        if (site.mega) megaIc++;
        else if (site.ways.size() >= 2) polyIc++;
        else if (site.ways.size() == 1) monoIc++;
        else if (site.uncached > 0) uncachedOnly++;
        if (site.mega || site.full || site.ways.size() >= 2 || site.uncached > 0) {
            const uint64_t sc = (site.mega ? 100000ULL : 0ULL) + (site.full ? 10000ULL : 0ULL) +
                                static_cast<uint64_t>(site.ways.size()) * 100ULL + site.uncached;
            polyRows.push_back({id, &site, sc});
        }
    }
    std::sort(polyRows.begin(), polyRows.end(), [](const IcRow& a, const IcRow& b) {
        return a.score != b.score ? a.score > b.score : a.id < b.id;
    });

    size_t armedCount = 0;
    for (uint64_t w : h.slowArmed) armedCount += static_cast<size_t>(std::popcount(w));

    struct HotFnRow {
        uint32_t base = 0;
        std::string name;
        uint64_t entries = 0;
        uint64_t loops = 0;
    };
    struct SlowSiteRow {
        uint32_t base = 0;
        uint64_t slowCount = 0;
        uint64_t callCount = 0;
        uint64_t turns = 0;
        uint64_t allocs = 0;
        uint64_t tenured = 0;
        std::string lastShape;
        std::string lastCallee;
    };

    auto slowAt = [&](uint32_t idx) -> uint64_t {
        auto it = h.slow.find(idx);
        return it == h.slow.end() ? 0ULL : it->second;
    };

    std::vector<HotFnRow> hotFns;
    std::vector<SlowSiteRow> slowSites;
    std::vector<SlowSiteRow> allocSites;

    uint64_t totalEntries = 0, totalLoops = 0, totalCalls = 0, totalAllocs = 0, totalTenured = 0;
    if (!fnSites.empty()) {
        for (const auto& [base, info] : fnSites) {
            const uint64_t ent = slowAt(base);
            const uint64_t lp = slowAt(base + il::kLoopCountOffset);
            totalEntries += ent;
            totalLoops += lp;
            if (ent > 0 || lp > 0) hotFns.push_back({base, info.fn, ent, lp});
        }
        for (const auto& [base, info] : slowMap) {
            SlowSiteRow r;
            r.base = base;
            r.slowCount = slowAt(base);
            r.callCount = slowAt(base + il::kCallCountArm);
            r.allocs = slowAt(base + il::kAllocCountArm);
            r.tenured = slowAt(base + il::kAllocTenuredArm);
            r.turns = slowAt(base + il::kShapeTurnArm);
            if (auto it = h.last.find(base + il::kLastShapeArm); it != h.last.end()) r.lastShape = it->second;
            if (auto it = h.callees.find(base + il::kLastShapeArm); it != h.callees.end()) r.lastCallee = it->second;
            totalCalls += r.callCount;
            totalAllocs += r.allocs;
            totalTenured += r.tenured;
            if (r.slowCount > 0 || r.turns > 0 || r.callCount > 0) slowSites.push_back(r);
            if (r.allocs > 0 || r.tenured > 0) allocSites.push_back(r);
        }
    } else {
        std::unordered_map<uint32_t, SlowSiteRow> grouped;
        for (const auto& [idx, cnt] : h.slow) {
            const uint32_t base = (idx / il::kSlowSiteArms) * il::kSlowSiteArms;
            const uint32_t arm = idx % il::kSlowSiteArms;
            auto& r = grouped[base];
            r.base = base;
            if (arm == 0) r.slowCount = cnt;
            else if (arm == il::kCallCountArm) { r.callCount = cnt; totalCalls += cnt; }
            else if (arm == il::kAllocCountArm) { r.allocs = cnt; totalAllocs += cnt; }
            else if (arm == il::kAllocTenuredArm) { r.tenured = cnt; totalTenured += cnt; }
            else if (arm == il::kShapeTurnArm) r.turns = cnt;
        }
        for (const auto& [idx, sh] : h.last) grouped[(idx / il::kSlowSiteArms) * il::kSlowSiteArms].lastShape = sh;
        for (const auto& [idx, c] : h.callees) grouped[(idx / il::kSlowSiteArms) * il::kSlowSiteArms].lastCallee = c;
        for (auto& [b, r] : grouped) {
            if (r.slowCount > 0 || r.turns > 0 || r.callCount > 0) slowSites.push_back(r);
            if (r.allocs > 0 || r.tenured > 0) allocSites.push_back(r);
        }
    }

    std::sort(hotFns.begin(), hotFns.end(), [](const HotFnRow& a, const HotFnRow& b) {
        const uint64_t wa = a.entries + a.loops, wb = b.entries + b.loops;
        return wa != wb ? wa > wb : a.base < b.base;
    });
    std::sort(slowSites.begin(), slowSites.end(), [](const SlowSiteRow& a, const SlowSiteRow& b) {
        const uint64_t wa = a.slowCount + a.turns * 10, wb = b.slowCount + b.turns * 10;
        return wa != wb ? wa > wb : a.base < b.base;
    });
    std::sort(allocSites.begin(), allocSites.end(), [](const SlowSiteRow& a, const SlowSiteRow& b) {
        return a.allocs != b.allocs ? a.allocs > b.allocs : a.tenured > b.tenured;
    });

    if (jsonOutput) {
        std::ostringstream os;
        os << "{\n";
        os << "  \"digest\": \"" << std::hex << h.digest << std::dec << "\",\n";
        if (ilMod) os << "  \"sourceDigestMatch\": " << (digest == h.digest ? "true" : "false") << ",\n";
        os << "  \"icSitesDeclared\": " << h.sites << ",\n";
        os << "  \"icSitesObserved\": " << h.ics.size() << ",\n";
        os << "  \"icMono\": " << monoIc << ", \"icPoly\": " << polyIc << ", \"icMega\": " << megaIc
           << ", \"icUncachedOnly\": " << uncachedOnly << ",\n";
        os << "  \"slowSitesDeclared\": " << h.slowSites << ", \"slowSitesArmed\": " << armedCount
           << ", \"slowEntriesNonzero\": " << h.slow.size() << ",\n";
        os << "  \"totalCalls\": " << totalCalls << ", \"totalAllocs\": " << totalAllocs
           << ", \"totalTenured\": " << totalTenured << ",\n";
        os << "  \"hotFunctions\": [";
        for (size_t i = 0; i < std::min(topN, hotFns.size()); ++i) {
            if (i) os << ", ";
            os << "{\"base\": " << hotFns[i].base << ", \"name\": " << jsonEscape(hotFns[i].name)
               << ", \"entries\": " << hotFns[i].entries << ", \"loops\": " << hotFns[i].loops << "}";
        }
        os << "],\n  \"polyMegaIcs\": [";
        for (size_t i = 0; i < std::min(topN, polyRows.size()); ++i) {
            if (i) os << ", ";
            const auto& r = polyRows[i];
            os << "{\"ic\": " << r.id << ", \"site\": " << jsonEscape(formatSiteTag(icMap, r.id))
               << ", \"ways\": " << r.site->ways.size() << ", \"mega\": " << (r.site->mega ? "true" : "false")
               << ", \"full\": " << (r.site->full ? "true" : "false") << ", \"uncached\": " << r.site->uncached << "}";
        }
        os << "]\n}\n";
        std::fputs(os.str().c_str(), stdout);
        return 0;
    }

    std::printf("=== Bronze TFB Inspection: %s ===\n", tfbPath.c_str());
    std::printf("  digest     : 0x%016llx", static_cast<unsigned long long>(h.digest));
    if (ilMod) std::printf(" (source match: %s)", digest == h.digest ? "YES" : "NO");
    std::printf("\n");
    std::printf("  IC sites   : %zu observed / %u declared (mono=%zu, poly=%zu, mega=%zu, uncached-only=%zu)\n",
                h.ics.size(), h.sites, monoIc, polyIc, megaIc, uncachedOnly);
    std::printf("  slow sites : %u declared, %zu armed, %zu nonzero counters | calls=%llu allocs=%llu tenured=%llu\n",
                h.slowSites, armedCount, h.slow.size(), static_cast<unsigned long long>(totalCalls),
                static_cast<unsigned long long>(totalAllocs), static_cast<unsigned long long>(totalTenured));
    std::printf("  slot reprs : doubles=%zu receivers, mixed=%zu keys, objects=%zu receivers, nonobject=%zu keys\n",
                h.doubles.size(), h.mixed.size(), h.objects.size(), h.nonObject.size());

    if (!hotFns.empty()) {
        std::printf("\n--- Top %zu Hot Functions (entries + loops) ---\n", std::min(topN, hotFns.size()));
        for (size_t i = 0; i < std::min(topN, hotFns.size()); ++i) {
            const auto& f = hotFns[i];
            std::printf("  #%4u  entries=%9llu  loops=%10llu  %s\n", f.base,
                        static_cast<unsigned long long>(f.entries), static_cast<unsigned long long>(f.loops),
                        f.name.c_str());
        }
    }

    if (!polyRows.empty()) {
        std::printf("\n--- Top %zu Polymorphic / Megamorphic / Uncached IC Sites ---\n",
                    std::min(topN, polyRows.size()));
        for (size_t i = 0; i < std::min(topN, polyRows.size()); ++i) {
            const auto& r = polyRows[i];
            const std::string tag = formatSiteTag(icMap, r.id);
            std::printf("  ic#%4u (%s) ways=%zu%s%s uncached=%llu  %s\n", r.id, r.site->method ? "method" : "prop",
                        r.site->ways.size(), r.site->mega ? " MEGA" : "", r.site->full ? " FULL" : "",
                        static_cast<unsigned long long>(r.site->uncached), tag.c_str());
            for (const auto& w : r.site->ways) {
                std::printf("         way %s recv=%s", w.form.c_str(), w.receiver.c_str());
                if (!w.callee.empty()) std::printf(" arg=%s", w.callee.c_str());
                if (!w.setter.empty()) std::printf(",%s", w.setter.c_str());
                std::printf("\n");
            }
        }
    }

    if (!slowSites.empty()) {
        std::printf("\n--- Top %zu Slow-Arm / Callee-or-Shape Turn Sites ---\n",
                    std::min(topN, slowSites.size()));
        for (size_t i = 0; i < std::min(topN, slowSites.size()); ++i) {
            const auto& s = slowSites[i];
            const std::string tag = formatSiteTag(slowMap, s.base);
            std::printf("  slow#%5u  slow=%9llu  turns=%8llu  calls=%9llu", s.base,
                        static_cast<unsigned long long>(s.slowCount), static_cast<unsigned long long>(s.turns),
                        static_cast<unsigned long long>(s.callCount));
            if (!s.lastShape.empty()) std::printf("  lastShape=%s", s.lastShape.c_str());
            if (!s.lastCallee.empty()) std::printf("  lastCallee=%s", s.lastCallee.c_str());
            if (!tag.empty()) std::printf("  [%s]", tag.c_str());
            std::printf("\n");
        }
    }

    if (!allocSites.empty()) {
        std::printf("\n--- Top %zu Allocation Sites ---\n", std::min(topN, allocSites.size()));
        for (size_t i = 0; i < std::min(topN, allocSites.size()); ++i) {
            const auto& a = allocSites[i];
            const double pct = a.allocs ? 100.0 * static_cast<double>(a.tenured) / static_cast<double>(a.allocs) : 0.0;
            const std::string tag = formatSiteTag(slowMap, a.base);
            std::printf("  alloc#%5u  count=%9llu  tenured=%9llu (%5.1f%%)  %s\n", a.base,
                        static_cast<unsigned long long>(a.allocs), static_cast<unsigned long long>(a.tenured), pct,
                        tag.c_str());
        }
    }

    return 0;
}

}  // namespace bronze::cli
