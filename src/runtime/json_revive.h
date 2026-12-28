#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "runtime/rt_roots.h"
#include "runtime/value.h"

namespace bronze::runtime {

// What JSON.parse remembers of its text for a reviver: for every value it made,
// the span it was read from and which records its elements and members have
// (ECMA-262 25.5.1's JSON Parse Record). Only a parse with a reviver keeps one.
class JsonParseRecord {
public:
    static constexpr uint32_t kNone = UINT32_MAX;

    // An object's member: its name, as a span of the text or, if that has an
    // escape in it, as the number of a decoded name, and the record of its value.
    struct Member {
        size_t start;
        size_t end;
        uint32_t record;
        bool decoded;
    };
    struct Members {
        std::vector<Member> list;
        // Whether every name is known to be written once.
        bool distinct = true;
    };

    JsonParseRecord();

    // The record of `value`, which may move while it is kept.
    uint32_t add(size_t start, size_t end, Rooted<Value>& value, std::vector<uint32_t> elements,
                 Members members);
    size_t addName(std::u16string name);

    // `record` if it is still the one of `value`: a reviver may have put
    // something else where the parse left it, and that has no source.
    uint32_t matching(uint32_t record, Value value);

    uint32_t element(uint32_t record, uint64_t index) const;
    // The record of the member called `key`, tried first where it is likely to
    // be: as the `at`th one.
    uint32_t entry(uint32_t record, Value key, uint32_t at, const std::vector<uint16_t>& text);
    std::pair<size_t, size_t> span(uint32_t record) const;

private:
    using Index = std::unordered_map<std::u16string, uint32_t>;
    struct Node {
        size_t start;
        size_t end;
        std::vector<uint32_t> elements;
        Members members;
        // By name, the last of a name winning; made when it is first needed.
        std::unique_ptr<Index> index;
    };
    std::vector<Node> nodes_;
    std::vector<std::u16string> names_;
    // An array holding each record's value at the record's own index.
    Rooted<Value> values_;
};

// 25.5.1 steps 7 to 11: the reviver walk over what `text` parsed to.
Value rtJsonRevive(Rooted<Value>& text, Rooted<Value>& parsed, Rooted<Value>& reviver,
                   JsonParseRecord& records, uint32_t root);

// 25.5.4 JSON.rawJSON and 25.5.2 JSON.isRawJSON.
uint64_t rtJsonRawJSON(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv);
uint64_t rtJsonIsRawJSON(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv);

// Whether `v` has the [[IsRawJSON]] internal slot.
bool rtIsRawJson(Value v);

}  // namespace bronze::runtime
