#pragma once

// One list per key (a block, a value), all in a single array: what a snapshot
// of a function that is rebuilt many times a round keeps its lists in, where
// a vector of vectors makes an allocation for every key.
//
// Filled in two walks over the same items in the same order: `count` each
// one, `place`, then `add` each one. A list keeps the order of its adds.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace bronze::opt {

template <typename T>
class FlatLists {
public:
    // `keys` empty lists.
    void reset(size_t keys) {
        starts_.assign(keys + 2, 0);
        items_.clear();
    }
    void count(size_t key) { ++starts_[key + 2]; }
    // Between the walks: starts_[key + 1] is then where `key`'s next item
    // goes, and once all are in, where its list ends.
    void place() {
        for (size_t k = 2; k < starts_.size(); ++k) starts_[k] += starts_[k - 1];
        items_.resize(starts_.back());
    }
    void add(size_t key, const T& item) { items_[starts_[key + 1]++] = item; }

    std::span<const T> operator[](size_t key) const {
        return {items_.data() + starts_[key], items_.data() + starts_[key + 1]};
    }

private:
    std::vector<uint32_t> starts_;
    std::vector<T> items_;
};

}  // namespace bronze::opt
