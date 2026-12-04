#include "opt/spec/profile.h"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <fstream>
#include <limits>
#include <sstream>
#include <unordered_set>

#include "abi/bronze_abi.h"
#include "il/feedback_site.h"

namespace bronze::spec {

namespace {

std::vector<std::string_view> splitTabs(std::string_view line) {
    std::vector<std::string_view> out;
    size_t begin = 0;
    while (true) {
        const size_t tab = line.find('\t', begin);
        out.push_back(line.substr(begin, tab == std::string_view::npos ? std::string_view::npos : tab - begin));
        if (tab == std::string_view::npos) return out;
        begin = tab + 1;
    }
}

bool parseU64(std::string_view s, uint64_t& out) {
    if (s.empty()) return false;
    const auto res = std::from_chars(s.data(), s.data() + s.size(), out);
    return res.ec == std::errc() && res.ptr == s.data() + s.size();
}

std::string escapeName(std::string_view in) {
    std::string out;
    out.reserve(in.size());
    for (char c : in) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '\t': out += "\\t"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            default: out += c;
        }
    }
    return out;
}

bool unescapeName(std::string_view in, std::string& out) {
    out.clear();
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] != '\\') {
            out += in[i];
            continue;
        }
        if (++i == in.size()) return false;
        switch (in[i]) {
            case '\\': out += '\\'; break;
            case 't': out += '\t'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            default: return false;
        }
    }
    return true;
}

bool isPropertyForm(std::string_view form) {
    return form == "own" || form == "store" || form == "proto" || form == "absent" || form == "accessor" || form == "array";
}

bool isMethodForm(std::string_view form) { return form == "direct" || form == "slot" || form == "native"; }

// One row of a harvest section:
//   harvest <16 hex digits> <sites>
//   ic      <index> property|method <flags: -, or full / mega, comma-separated>
//   way     <index> <form> <receiver> [<callee>, method sites]
//                                     [<getter> <setter>, a property site's
//                                      `accessor` way, version 7 on]
//                                     [<depth> <slot>, a property site's
//                                      `proto` way, version 8 on]
//   other   <index> <times a receiver no way could hold reached the runtime>
//   slowsites <the build's slow-site count> <the sites it armed: per 64, a
//             word of 16 hex digits whose bit i is site 64 * word + i>
//   slow    <slow-site index> <times its generic code ran>
//   (`sample` rows of a version 8 or older file, the sampler's, are skipped)
//   doubles <receiver> <ascending key positions, comma-separated>
//   mixed   <key>
//   objects <receiver> <ascending key positions, comma-separated>
//   nonobject <key>
bool parseHarvestRow(const std::vector<std::string_view>& f, std::optional<Harvest>& harvest, std::string& why) {
    if (f[0] == "harvest") {
        Harvest h;
        uint64_t sites = 0;
        if (harvest || f.size() != 3 || f[1].size() != 16 || !parseU64(f[2], sites) || sites > UINT32_MAX) {
            why = "malformed harvest row";
            return false;
        }
        const auto res = std::from_chars(f[1].data(), f[1].data() + 16, h.digest, 16);
        if (res.ec != std::errc() || res.ptr != f[1].data() + 16) {
            why = "malformed harvest digest";
            return false;
        }
        h.sites = static_cast<uint32_t>(sites);
        harvest = std::move(h);
        return true;
    }
    if (!harvest) {
        why = "an '" + std::string(f[0]) + "' row before the harvest row";
        return false;
    }
    if (f[0] == "slowsites") {
        uint64_t n = 0;
        if (f.size() != 3 || !parseU64(f[1], n) || n == 0 || n > UINT32_MAX || harvest->slowSites != 0 ||
            f[2].size() != (n + 63) / 64 * 16) {
            why = "malformed slowsites row";
            return false;
        }
        std::vector<uint64_t> armed((n + 63) / 64);
        for (size_t w = 0; w < armed.size(); ++w) {
            const char* at = f[2].data() + w * 16;
            const auto res = std::from_chars(at, at + 16, armed[w], 16);
            if (res.ec != std::errc() || res.ptr != at + 16) {
                why = "malformed slowsites bitmap";
                return false;
            }
        }
        harvest->slowSites = static_cast<uint32_t>(n);
        harvest->slowArmed = std::move(armed);
        return true;
    }
    if (f[0] == "slow") {
        uint64_t index = 0, count = 0;
        if (f.size() != 3 || !parseU64(f[1], index) || index >= harvest->slowSites || !parseU64(f[2], count) ||
            count == 0 || !harvest->slow.emplace(static_cast<uint32_t>(index), count).second) {
            why = "malformed slow row";
            return false;
        }
        return true;
    }
    if (f[0] == "last") {
        uint64_t index = 0;
        std::string name;
        if (f.size() != 3 || !parseU64(f[1], index) || index >= harvest->slowSites || !unescapeName(f[2], name) ||
            name.empty() || !harvest->last.emplace(static_cast<uint32_t>(index), std::move(name)).second) {
            why = "malformed last row";
            return false;
        }
        return true;
    }
    if (f[0] == "callee") {
        uint64_t index = 0;
        std::string name;
        if (f.size() != 3 || !parseU64(f[1], index) || index >= harvest->slowSites || !unescapeName(f[2], name) ||
            name.empty() || !harvest->callees.emplace(static_cast<uint32_t>(index), std::move(name)).second) {
            why = "malformed callee row";
            return false;
        }
        return true;
    }
    if (f[0] == "doubles" || f[0] == "objects") {
        std::string receiver;
        std::vector<uint32_t> positions;
        bool ok = f.size() == 3 && unescapeName(f[1], receiver) && !receiver.empty() && !f[2].empty();
        for (size_t at = 0; ok && at <= f[2].size();) {
            const size_t comma = std::min(f[2].find(',', at), f[2].size());
            uint64_t n = 0;
            ok = parseU64(f[2].substr(at, comma - at), n) && n <= UINT32_MAX &&
                 (positions.empty() || n > positions.back());
            positions.push_back(static_cast<uint32_t>(n));
            at = comma + 1;
        }
        auto& rows = f[0] == "doubles" ? harvest->doubles : harvest->objects;
        if (!ok || !rows.emplace(std::move(receiver), std::move(positions)).second) {
            why = "malformed " + std::string(f[0]) + " row";
            return false;
        }
        return true;
    }
    if (f[0] == "mixed" || f[0] == "nonobject") {
        std::string key;
        auto& keys = f[0] == "mixed" ? harvest->mixed : harvest->nonObject;
        // The empty string is a key like any other (`o[""] = v`).
        if (f.size() != 2 || !unescapeName(f[1], key) || !keys.insert(key).second) {
            why = "malformed " + std::string(f[0]) + " row";
            return false;
        }
        return true;
    }
    uint64_t index = 0;
    if (f.size() < 2 || !parseU64(f[1], index) || index >= harvest->sites) {
        why = "malformed or out-of-range IC index";
        return false;
    }
    const auto ic = static_cast<uint32_t>(index);
    if (f[0] == "ic") {
        HarvestSite site;
        if (f.size() != 4 || (f[2] != "property" && f[2] != "method")) {
            why = "malformed ic row";
            return false;
        }
        site.method = f[2] == "method";
        for (std::string_view rest = f[3]; rest != "-" && !rest.empty();) {
            const size_t comma = std::min(rest.find(','), rest.size());
            const std::string_view flag = rest.substr(0, comma);
            if (flag == "full") site.full = true;
            else if (flag == "mega") site.mega = true;
            else {
                why = "unknown ic flag '" + std::string(flag) + "'";
                return false;
            }
            rest = rest.substr(std::min(comma + 1, rest.size()));
        }
        if (!harvest->ics.emplace(ic, std::move(site)).second) {
            why = "ic listed twice";
            return false;
        }
        return true;
    }
    auto it = harvest->ics.find(ic);
    if (it == harvest->ics.end()) {
        why = "a " + std::string(f[0]) + " row for an ic not yet listed";
        return false;
    }
    if (f[0] == "other") {
        uint64_t count = 0;
        if (f.size() != 3 || !parseU64(f[2], count) || count == 0 || it->second.uncached != 0) {
            why = "malformed other row";
            return false;
        }
        it->second.uncached = count;
        return true;
    }
    HarvestWay way;
    const bool method = it->second.method;
    // An accessor way names its getter and setter from version 7 on, a proto
    // way its holder's depth and slot from version 8 on; an older one names
    // neither.
    const bool halves = !method && f.size() == 6 && (f[2] == "accessor" || f[2] == "proto");
    uint64_t depth = 0;
    uint64_t slot = 0;
    if (f.size() != (method ? 5u : halves ? 6u : 4u) || !(method ? isMethodForm(f[2]) : isPropertyForm(f[2])) ||
        !unescapeName(f[3], way.receiver) || way.receiver.empty() ||
        (method && (!unescapeName(f[4], way.callee) || way.callee.empty())) ||
        (halves && (!unescapeName(f[4], way.callee) || way.callee.empty() || !unescapeName(f[5], way.setter) ||
                    way.setter.empty())) ||
        (halves && f[2] == "proto" &&
         (!parseU64(f[4], depth) || depth == 0 || !parseU64(f[5], slot) || slot > INT32_MAX))) {
        why = "malformed way row";
        return false;
    }
    way.form = std::string(f[2]);
    it->second.ways.push_back(std::move(way));
    return true;
}

}  // namespace

std::optional<TypeProfile> TypeProfile::parse(std::string_view text, std::string* error) {
    TypeProfile profile;
    std::optional<Harvest> harvest;
    size_t lineNo = 0;
    bool sawHeader = false;
    bool sampled = false;  // a version 8 or older file, whose `sample` rows are skipped
    auto fail = [&](const std::string& what) -> std::optional<TypeProfile> {
        if (error != nullptr) *error = "type feedback line " + std::to_string(lineNo) + ": " + what;
        return std::nullopt;
    };
    size_t pos = 0;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        if (nl == std::string_view::npos) nl = text.size();
        std::string_view line = text.substr(pos, nl - pos);
        pos = nl + 1;
        ++lineNo;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty() || line.front() == '#') continue;
        if (!sawHeader) {
            const std::string want =
                "bronze-type-feedback " + std::to_string(BRONZE_FEEDBACK_FORMAT_VERSION);
            if (line != want && line != "bronze-type-feedback 1" && line != "bronze-type-feedback 2" &&
                line != "bronze-type-feedback 3" && line != "bronze-type-feedback 4" &&
                line != "bronze-type-feedback 5" && line != "bronze-type-feedback 6" &&
                line != "bronze-type-feedback 7" && line != "bronze-type-feedback 8") {
                return fail("expected '" + want + "', got '" + std::string(line) + "'");
            }
            sawHeader = true;
            sampled = line != want;
            continue;
        }
        const std::vector<std::string_view> f = splitTabs(line);
        if (sampled && f[0] == "sample") continue;
        if (f[0] == "harvest" || f[0] == "ic" || f[0] == "way" || f[0] == "other" ||
            f[0] == "slowsites" || f[0] == "slow" || f[0] == "last" || f[0] == "callee" ||
            f[0] == "doubles" || f[0] == "mixed" || f[0] == "objects" || f[0] == "nonobject") {
            if (std::string why; !parseHarvestRow(f, harvest, why)) return fail(why);
            continue;
        }
        return fail("unknown row '" + std::string(f[0]) + "'");
    }
    if (!sawHeader) {
        lineNo = 0;
        return fail("empty profile (no 'bronze-type-feedback' header)");
    }
    if (harvest) profile.harvest_ = std::move(harvest);
    return profile;
}

std::optional<TypeProfile> TypeProfile::load(const std::string& path, std::string* error) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        if (error != nullptr) *error = "cannot read type feedback file '" + path + "'";
        return std::nullopt;
    }
    std::ostringstream buf;
    buf << in.rdbuf();
    std::string err;
    auto profile = parse(buf.str(), &err);
    if (!profile && error != nullptr) *error = path + ": " + err;
    return profile;
}

std::string TypeProfile::serialize() const {
    std::string out = "bronze-type-feedback " + std::to_string(BRONZE_FEEDBACK_FORMAT_VERSION) + "\n";
    if (harvest_) {
        char hex[17];
        std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(harvest_->digest));
        out += "harvest\t" + std::string(hex) + "\t" + std::to_string(harvest_->sites) + "\n";
        if (harvest_->slowSites != 0) {
            out += "slowsites\t" + std::to_string(harvest_->slowSites) + "\t";
            for (size_t w = 0; w < (harvest_->slowSites + 63) / 64; ++w) {
                char word[17];
                const uint64_t bits = w < harvest_->slowArmed.size() ? harvest_->slowArmed[w] : 0;
                std::snprintf(word, sizeof word, "%016llx", static_cast<unsigned long long>(bits));
                out += word;
            }
            out += "\n";
            for (const auto& [index, count] : harvest_->slow) {
                out += "slow\t" + std::to_string(index) + "\t" + std::to_string(count) + "\n";
            }
            for (const auto& [index, name] : harvest_->last) {
                out += "last\t" + std::to_string(index) + "\t" + name + "\n";
            }
            for (const auto& [index, name] : harvest_->callees) {
                out += "callee\t" + std::to_string(index) + "\t" + escapeName(name) + "\n";
            }
        }
        for (const auto& [index, site] : harvest_->ics) {
            std::string flags;
            if (site.full) flags = "full";
            if (site.mega) flags += flags.empty() ? "mega" : ",mega";
            out += "ic\t" + std::to_string(index) + "\t" + (site.method ? "method" : "property") + "\t" +
                   (flags.empty() ? "-" : flags) + "\n";
            for (const HarvestWay& way : site.ways) {
                out += "way\t" + std::to_string(index) + "\t" + way.form + "\t" + escapeName(way.receiver);
                if (site.method) out += "\t" + escapeName(way.callee);
                if (!site.method && !way.callee.empty()) {
                    out += "\t" + escapeName(way.callee) + "\t" + escapeName(way.setter);
                }
                out += "\n";
            }
            if (site.uncached != 0) {
                out += "other\t" + std::to_string(index) + "\t" + std::to_string(site.uncached) + "\n";
            }
        }
        const auto rows = [&](const std::map<std::string, std::vector<uint32_t>>& held, const char* heldRow,
                              const std::set<std::string>& other, const char* otherRow) {
            for (const auto& [receiver, positions] : held) {
                out += std::string(heldRow) + "\t" + escapeName(receiver) + "\t";
                for (size_t i = 0; i < positions.size(); ++i) {
                    if (i != 0) out += ",";
                    out += std::to_string(positions[i]);
                }
                out += "\n";
            }
            for (const std::string& key : other) out += std::string(otherRow) + "\t" + escapeName(key) + "\n";
        };
        rows(harvest_->doubles, "doubles", harvest_->mixed, "mixed");
        rows(harvest_->objects, "objects", harvest_->nonObject, "nonobject");
    }
    return out;
}

namespace {

uint64_t satAdd(uint64_t a, uint64_t b) {
    const uint64_t lim = std::numeric_limits<uint64_t>::max();
    return a > lim - b ? lim : a + b;
}

std::vector<std::string> extractShapeKeys(std::string_view receiver) {
    std::vector<std::string> keys;
    const size_t open = receiver.find('{');
    const size_t close = receiver.rfind('}');
    if (open == std::string_view::npos || close == std::string_view::npos || close <= open + 1) return keys;
    std::string_view body = receiver.substr(open + 1, close - open - 1);
    if (body == "dict") return keys;
    size_t pos = 0;
    while (pos < body.size()) {
        const size_t comma = body.find(',', pos);
        std::string_view item = body.substr(pos, comma == std::string_view::npos ? std::string_view::npos : comma - pos);
        while (!item.empty() && (item.front() == '%' || item.front() == '@' || item.front() == '~' || item.front() == '!')) {
            item.remove_prefix(1);
        }
        keys.emplace_back(item);
        if (comma == std::string_view::npos) break;
        pos = comma + 1;
    }
    return keys;
}

void mergeReprTable(std::map<std::string, std::vector<uint32_t>>& dst,
                    const std::map<std::string, std::vector<uint32_t>>& src,
                    std::set<std::string>& dstExcluded, const std::set<std::string>& srcExcluded,
                    const std::unordered_set<std::string>& recvA, const std::unordered_set<std::string>& recvB,
                    bool measuredA, bool measuredB) {
    dstExcluded.insert(srcExcluded.begin(), srcExcluded.end());
    if (measuredA && measuredB) {
        for (const std::string& r : recvA) {
            if (recvB.count(r) == 0) continue;
            auto itA = dst.find(r);
            auto itB = src.find(r);
            const std::vector<uint32_t> empty;
            const std::vector<uint32_t>& aPos = itA != dst.end() ? itA->second : empty;
            const std::vector<uint32_t>& bPos = itB != src.end() ? itB->second : empty;
            std::vector<uint32_t> inter;
            std::vector<uint32_t> diff;
            for (uint32_t p : aPos) {
                if (std::find(bPos.begin(), bPos.end(), p) != bPos.end()) inter.push_back(p);
                else diff.push_back(p);
            }
            for (uint32_t p : bPos) {
                if (std::find(aPos.begin(), aPos.end(), p) == aPos.end()) diff.push_back(p);
            }
            if (!diff.empty()) {
                const std::vector<std::string> keys = extractShapeKeys(r);
                for (uint32_t p : diff) {
                    if (p < keys.size() && !keys[p].empty()) dstExcluded.insert(keys[p]);
                }
            }
            if (inter.empty()) {
                if (itA != dst.end()) dst.erase(itA);
            } else {
                dst[r] = std::move(inter);
            }
        }
        for (const auto& [r, pos] : src) {
            if (recvA.count(r) == 0 && !pos.empty()) dst[r] = pos;
        }
    } else if (!measuredA && measuredB) {
        dst = src;
        for (const std::string& r : recvA) {
            const std::vector<std::string> keys = extractShapeKeys(r);
            const auto it = dst.find(r);
            for (size_t p = 0; p < keys.size(); ++p) {
                if (keys[p].empty()) continue;
                if (it == dst.end() || std::find(it->second.begin(), it->second.end(), p) == it->second.end()) {
                    dstExcluded.insert(keys[p]);
                }
            }
        }
    } else if (measuredA && !measuredB) {
        for (const std::string& r : recvB) {
            const std::vector<std::string> keys = extractShapeKeys(r);
            const auto it = dst.find(r);
            for (size_t p = 0; p < keys.size(); ++p) {
                if (keys[p].empty()) continue;
                if (it == dst.end() || std::find(it->second.begin(), it->second.end(), p) == it->second.end()) {
                    dstExcluded.insert(keys[p]);
                }
            }
        }
    }
}

}  // namespace

bool Harvest::merge(const Harvest& other) {
    if (digest != other.digest || sites != other.sites) return false;
    if (slowSites != 0 && other.slowSites != 0 && slowSites != other.slowSites) return false;

    if (slowSites == 0) slowSites = other.slowSites;
    if (slowArmed.size() < other.slowArmed.size()) slowArmed.resize(other.slowArmed.size(), 0);
    for (size_t i = 0; i < other.slowArmed.size(); ++i) slowArmed[i] |= other.slowArmed[i];

    // Track slow-site turn words paired with `last` or `callees` so identical
    // single-target observations across runs preserve `turns == 1`.
    std::unordered_set<uint32_t> handledTurnWords;
    auto mergeSingleTargetMap = [&](std::map<uint32_t, std::string>& dstMap,
                                    const std::map<uint32_t, std::string>& srcMap) {
        std::unordered_set<uint32_t> keys;
        for (const auto& [idx, _] : dstMap) keys.insert(idx);
        for (const auto& [idx, _] : srcMap) keys.insert(idx);
        for (uint32_t idx : keys) {
            if (idx % il::kSlowSiteArms != il::kLastShapeArm) continue;
            const uint32_t turnIdx = idx - il::kLastShapeArm + il::kShapeTurnArm;
            handledTurnWords.insert(turnIdx);
            const auto itA = dstMap.find(idx);
            const auto itB = srcMap.find(idx);
            const auto tA = slow.find(turnIdx);
            const auto tB = other.slow.find(turnIdx);
            const uint64_t aTurns = tA != slow.end() ? tA->second : 0;
            const uint64_t bTurns = tB != other.slow.end() ? tB->second : 0;
            if (itA == dstMap.end()) {
                dstMap[idx] = itB->second;
                if (bTurns != 0) slow[turnIdx] = bTurns;
            } else if (itB != srcMap.end()) {
                if (aTurns == 1 && bTurns == 1 && itA->second == itB->second && itA->second != "*other*") {
                    slow[turnIdx] = 1;
                } else {
                    dstMap[idx] = itB->second;
                    slow[turnIdx] = satAdd(aTurns, bTurns);
                }
            }
        }
    };
    mergeSingleTargetMap(last, other.last);
    mergeSingleTargetMap(callees, other.callees);
    for (const auto& [idx, count] : other.slow) {
        if (handledTurnWords.count(idx) != 0) continue;
        slow[idx] = satAdd(slow[idx], count);
    }

    std::unordered_set<std::string> recvA;
    std::unordered_set<std::string> recvB;
    for (const auto& [_, site] : ics) {
        for (const HarvestWay& w : site.ways) recvA.insert(w.receiver);
    }
    for (const auto& [_, site] : other.ics) {
        for (const HarvestWay& w : site.ways) recvB.insert(w.receiver);
    }
    const bool measuredA = !(doubles.empty() && mixed.empty() && objects.empty() && nonObject.empty());
    const bool measuredB =
        !(other.doubles.empty() && other.mixed.empty() && other.objects.empty() && other.nonObject.empty());

    for (const auto& [icIndex, oSite] : other.ics) {
        auto [it, fresh] = ics.emplace(icIndex, oSite);
        if (fresh) continue;
        HarvestSite& dSite = it->second;
        if (dSite.method != oSite.method) continue;
        dSite.mega = dSite.mega || oSite.mega;
        dSite.uncached = satAdd(dSite.uncached, oSite.uncached);
        for (const HarvestWay& ow : oSite.ways) {
            const bool dup = std::any_of(dSite.ways.begin(), dSite.ways.end(), [&](const HarvestWay& dw) {
                return dw.form == ow.form && dw.receiver == ow.receiver && dw.callee == ow.callee &&
                       dw.setter == ow.setter;
            });
            if (!dup) dSite.ways.push_back(ow);
        }
        if (!dSite.method) {
            const size_t storeCount = static_cast<size_t>(std::count_if(
                dSite.ways.begin(), dSite.ways.end(), [](const HarvestWay& w) { return w.form == "store"; }));
            dSite.full = dSite.full || oSite.full || dSite.ways.size() >= BRONZE_ABI_IC_WAYS ||
                         storeCount > BRONZE_ABI_IC_SET_WAYS;
        } else {
            dSite.full = dSite.full || oSite.full;
        }
    }

    mergeReprTable(doubles, other.doubles, mixed, other.mixed, recvA, recvB, measuredA, measuredB);
    mergeReprTable(objects, other.objects, nonObject, other.nonObject, recvA, recvB, measuredA, measuredB);
    return true;
}

}  // namespace bronze::spec
