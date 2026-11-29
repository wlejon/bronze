#pragma once

#include <cstdint>
#include <unordered_map>
#include <vector>

#include "runtime/shape.h"

namespace bronze::runtime {

// O(1) memoization index over g_userPrototypeShapes, invalidated whenever GC
// visits or sweeps user prototype slots.
struct UserProtoShapeCache {
    std::unordered_map<uint64_t, Shape*> defaultNonBare;
    std::unordered_map<uint64_t, Shape*> bareShapes;
    bool dirty{true};

    void invalidate() noexcept {
        dirty = true;
        defaultNonBare.clear();
        bareShapes.clear();
    }

    void rebuild(const std::vector<Shape*>& all) {
        defaultNonBare.clear();
        bareShapes.clear();
        for (Shape* root : all) {
            const uint64_t bits = root->prototype.rawBits();
            if (root->inline_slots == 0) {
                bareShapes.try_emplace(bits, root);
            } else {
                defaultNonBare.try_emplace(bits, root);
            }
        }
        dirty = false;
    }

    Shape* find(uint64_t protoBits, bool bare, uint32_t inlineSlots, bool exactInlineSlots,
                const std::vector<Shape*>& all) {
        if (dirty) rebuild(all);
        if (bare) {
            auto it = bareShapes.find(protoBits);
            return it != bareShapes.end() ? it->second : nullptr;
        }
        auto it = defaultNonBare.find(protoBits);
        if (it == defaultNonBare.end()) return nullptr;
        if (!exactInlineSlots || it->second->inline_slots == inlineSlots) return it->second;
        for (Shape* root : all) {
            if (root->prototype.rawBits() == protoBits && root->inline_slots == inlineSlots) return root;
        }
        return nullptr;
    }

    void insert(Shape* root, bool bare) {
        if (dirty) return;
        const uint64_t bits = root->prototype.rawBits();
        if (bare) bareShapes.try_emplace(bits, root);
        else defaultNonBare.try_emplace(bits, root);
    }
};

}  // namespace bronze::runtime
