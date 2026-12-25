#include "cli/tiers_reduce.h"

#include <algorithm>
#include <optional>
#include <sstream>
#include <utility>

namespace bronze::cli {

namespace {

using Lines = std::vector<std::string>;

std::string joined(const Lines& lines) {
    std::string out;
    for (const std::string& l : lines) out += l + "\n";
    return out;
}

// How many brackets a line opens more than it closes; the lowest it gets on
// the way is in `lowest`. Quoted text and a `//` comment do not count. A
// wrong guess costs a try that fails.
int depthChange(const std::string& line, int& lowest) {
    int depth = 0;
    lowest = 0;
    char quote = 0;
    for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (quote != 0) {
            if (c == '\\') ++i;
            else if (c == quote) quote = 0;
            continue;
        }
        if (c == '/' && i + 1 < line.size() && line[i + 1] == '/') break;
        if (c == '"' || c == '\'' || c == '`') quote = c;
        else if (c == '(' || c == '[' || c == '{') ++depth;
        else if (c == ')' || c == ']' || c == '}') lowest = std::min(lowest, --depth);
    }
    return depth;
}

// The line that closes what line `first` leaves open.
std::optional<size_t> endOfBlock(const Lines& lines, size_t first) {
    int lowest = 0;
    int depth = depthChange(lines[first], lowest);
    if (depth <= 0) return std::nullopt;
    for (size_t i = first + 1; i < lines.size(); ++i) {
        const int change = depthChange(lines[i], lowest);
        if (depth + lowest <= 0) return i;
        depth += change;
    }
    return std::nullopt;
}

}  // namespace

std::vector<size_t> reduceList(size_t count, const std::function<bool(const std::vector<size_t>&)>& holds) {
    std::vector<size_t> kept(count);
    for (size_t i = 0; i < count; ++i) kept[i] = i;
    size_t chunk = std::max<size_t>(1, (count + 1) / 2);
    for (;;) {
        bool changed = false;
        for (size_t at = 0; at < kept.size();) {
            const size_t end = std::min(kept.size(), at + chunk);
            std::vector<size_t> tried(kept.begin(), kept.begin() + static_cast<std::ptrdiff_t>(at));
            tried.insert(tried.end(), kept.begin() + static_cast<std::ptrdiff_t>(end), kept.end());
            if (holds(tried)) {
                kept = std::move(tried);
                changed = true;
            } else {
                at = end;
            }
        }
        if (chunk > 1) chunk = std::min((chunk + 1) / 2, std::max<size_t>(1, (kept.size() + 1) / 2));
        else if (!changed) return kept;
    }
}

std::string reduceLines(const std::string& text, const std::function<bool(const std::string&)>& holds) {
    Lines lines;
    std::istringstream in(text);
    for (std::string l; std::getline(in, l);) {
        if (!l.empty() && l.back() == '\r') l.pop_back();
        lines.push_back(std::move(l));
    }
    const auto attempt = [&](Lines tried) {
        if (!holds(joined(tried))) return false;
        lines = std::move(tried);
        return true;
    };
    for (;;) {
        const size_t before = lines.size();

        const Lines whole = lines;
        const std::vector<size_t> kept = reduceList(whole.size(), [&](const std::vector<size_t>& some) {
            Lines tried;
            for (const size_t i : some) tried.push_back(whole[i]);
            return holds(joined(tried));
        });
        lines.clear();
        for (const size_t i : kept) lines.push_back(whole[i]);

        for (size_t i = 0; i < lines.size(); ++i) {
            const std::optional<size_t> end = endOfBlock(lines, i);
            if (!end) continue;
            const auto first = static_cast<std::ptrdiff_t>(i);
            const auto last = static_cast<std::ptrdiff_t>(*end);
            Lines without = lines;
            without.erase(without.begin() + first, without.begin() + last + 1);
            if (attempt(std::move(without))) {
                --i;  // what came after stands here now
                continue;
            }
            Lines inside = lines;
            inside.erase(inside.begin() + last);
            inside.erase(inside.begin() + first);
            if (attempt(std::move(inside))) --i;
        }
        if (lines.size() == before) return joined(lines);
    }
}

}  // namespace bronze::cli
