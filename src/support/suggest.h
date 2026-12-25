#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Which known name a misspelt one was meant to be.
namespace bronze {

// Letters to insert, drop, replace or swap with their neighbour to make `a`
// into `b`; more than `limit` is answered as limit + 1.
inline uint32_t editDistance(std::string_view a, std::string_view b, uint32_t limit) {
    if (a.size() > b.size()) std::swap(a, b);
    if (b.size() - a.size() > limit) return limit + 1;
    const size_t w = a.size() + 1;
    std::vector<uint32_t> before2(w), before(w), now(w);
    for (size_t i = 0; i < w; ++i) before[i] = static_cast<uint32_t>(i);
    for (size_t j = 1; j <= b.size(); ++j) {
        now[0] = static_cast<uint32_t>(j);
        uint32_t least = now[0];
        for (size_t i = 1; i < w; ++i) {
            const uint32_t replaced = before[i - 1] + (a[i - 1] == b[j - 1] ? 0u : 1u);
            now[i] = std::min({before[i] + 1, now[i - 1] + 1, replaced});
            if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1]) now[i] = std::min(now[i], before2[i - 2] + 1);
            least = std::min(least, now[i]);
        }
        if (least > limit) return limit + 1;
        std::swap(before2, before);
        std::swap(before, now);
    }
    return std::min(before[a.size()], limit + 1);
}

inline std::string lowerAscii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

// How far `name` may be from what it was meant to be: short names are near too
// many others.
inline uint32_t suggestionLimit(std::string_view name) { return name.size() < 4 ? 0 : name.size() < 8 ? 1 : 2; }

// Takes candidates one by one and keeps the nearest; none when two are as near.
class Suggestion {
public:
    explicit Suggestion(std::string_view name) : name_(lowerAscii(name)), written_(name), best_(suggestionLimit(name) + 1) {}

    void offer(std::string_view candidate) {
        if (candidate == written_ || candidate == found_) return;
        const std::string lower = lowerAscii(candidate);
        // A difference of case alone is nearer than any letter.
        const uint32_t d = lower == name_ ? 0 : editDistance(name_, lower, best_);
        if (d > best_ || (d == best_ && found_.empty())) return;
        ambiguous_ = d == best_;
        if (ambiguous_) return;
        best_ = d;
        found_ = std::string(candidate);
    }
    // "" for none.
    std::string found() const { return ambiguous_ ? std::string() : found_; }

private:
    std::string name_;
    std::string written_;
    std::string found_;
    uint32_t best_;
    bool ambiguous_ = false;
};

}  // namespace bronze
