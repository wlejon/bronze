#pragma once

// What the proofs of a compiled property read and write share: what a site's
// caches can say, case by case, and the running of the code in one case.
//
// The code is run once for each thing its caches can say: which entry is the
// first at the receiver's shape, how many links up that entry's holder is and
// what it holds there, whether the epoch stands. A case fixes those words and
// the tests of them, so each run is a short one; the cases together are every
// memory there is.

#include "check/compiled_code.h"
#include "check/operator_world.h"
#include "check/prove_cases.h"
#include "check/prove_property_read.h"

namespace bronze::check::compiled_property {

// As far up a chain as an entry is taken to be answered from.
constexpr uint32_t kWalk = 8;

// What the receiver's caches say.
struct Case {
    // The first entry at the receiver's shape: a way of the site, or the
    // thread's table's; or the table's row is of the shape but another key, or
    // nothing is of the shape, or a String has no shape to look up yet.
    enum Entry { kWay0, kTable = kWay0 + BRONZE_ABI_IC_WAYS, kOtherKey, kNothing, kNoShape };
    int entry = kNothing;
    // The high half of the entry's slot word: links up, with the flags of an
    // accessor or of a name found nowhere. None: any the proof does not list.
    std::optional<uint32_t> depth = 0;
    bool epochStands = true;
    // The packed copy of way 0: an own data property's, as it is, or of a
    // slot that holds Numbers (a write's); or anything else.
    enum Row { kRowAnswers, kRowAnswersNumbers, kRowOfAnotherShape, kRowOfAnotherKind };
    Row row = kRowOfAnotherShape;

    bool found() const { return entry <= kTable; }
    std::string name() const {
        if (row == kRowAnswers) return "the packed row answers";
        if (!found()) return "no entry";
        const std::string at = entry == kTable ? "the thread's table" : "way " + std::to_string(entry);
        const std::string says = !depth ? "says something else"
                                 : *depth == BRONZE_ABI_IC_DEPTH_ABSENT_FLAG ? "says found nowhere"
                                 : "says " + std::string(*depth & BRONZE_ABI_IC_DEPTH_ACCESSOR_FLAG ? "an accessor " : "a value ") +
                                       std::to_string(*depth & ~BRONZE_ABI_IC_DEPTH_ACCESSOR_FLAG) + " links up";
        return at + " " + says + (epochStands ? "" : ", of an older epoch");
    }
};

class CompiledAccess : protected CompiledCode {
protected:
    // `ways`: how many of the site's ways are read; `keyBits`: set in the key
    // the thread's table has the site's entries under.
    CompiledAccess(const brass::Function& fn, size_t first, size_t shape, const Case& one, int ways, uint32_t keyBits,
                   OperatorProof& proof)
        : CompiledCode(fn, first, proof), shape_(shape), object_(shape == OperatorWorld::kObjectShape), case_(one), ways_(ways),
          keyBits_(keyBits) {}

    // The object the case's entry says holds the property, if it speaks at all.
    Node holderOf(uint32_t links) { return holderUp(address_, shapeWord_, links); }
    Node tableKey() { return c_.make_binary(BVOp::Or, c_.make_zext(runtimeKey_, 32), num(keyBits_), 64); }
    // Where the thread's table keeps the entry of the receiver's shape and the key.
    Node tableRow() { return rowOfTable(shapeWord_, tableKey()); }

    // The packed copy's slot word.
    Node rowWord() {
        const Node slot = c_.make_uf("row_slot", {receiver_}, 32);
        if (case_.row == Case::kRowAnswers) return c_.make_concat(num(0, 32), slot);
        if (case_.row == Case::kRowAnswersNumbers) return c_.make_concat(num(BRONZE_ABI_IC_DEPTH_DOUBLE_FLAG, 32), slot);
        const Node high = c_.make_uf("row_depth", {receiver_}, 32);
        if (case_.row == Case::kRowOfAnotherKind && !rowKindSaid_) {
            rowKindSaid_ = true;
            facts_ = all(facts_, isnt(is(high, 0)));
            if (keyBits_ != 0) facts_ = all(facts_, isnt(is(high, BRONZE_ABI_IC_DEPTH_DOUBLE_FLAG)));
        }
        return c_.make_concat(high, slot);
    }
    // The word a load of `offset` past `base` finds, where the case says it.
    std::optional<Node> loaded(Node base, int64_t offset, uint32_t bits) override {
        if (bits != 64) return std::nullopt;
        if (!case_.found() || !entryAt_) return std::nullopt;
        if (base == *entryAt_ && offset == entryOffset_ + BRONZE_ABI_IC_SLOT_OFFSET) return word_;
        return std::nullopt;
    }
    // Whether two words are equal, where the case says it.
    std::optional<bool> equal(Node a, Node b) override {
        for (int turn = 0; turn < 2; ++turn, std::swap(a, b)) {
            if (a == shapeWord_) {
                if (constant(b) == 0) return case_.entry == Case::kNoShape;
                if (!row_.empty() && b == row_.begin()->second) return case_.row != Case::kRowOfAnotherShape;
                for (int way = 0; site_ != 0 && way < ways_; ++way) {
                    if (b != field(site_, way * int64_t{BRONZE_ABI_IC_ENTRY_SIZE} + BRONZE_ABI_IC_SHAPE_OFFSET)) continue;
                    // An empty way says 0, and so does a String's shape before there is one.
                    if (case_.entry == Case::kNoShape) return std::nullopt;
                    // Of a way behind the first at the shape, nothing is said.
                    if (way > case_.entry) return std::nullopt;
                    return way == case_.entry;
                }
                if (tableAt_ != 0 && b == field(tableAt_, BRONZE_ABI_IC_SHAPE_OFFSET)) {
                    if (case_.entry < Case::kTable || case_.entry == Case::kNoShape) return std::nullopt;
                    return case_.entry != Case::kNothing;
                }
            }
            if (tableAt_ != 0 && case_.entry >= Case::kTable && b == field(tableAt_, BRONZE_ABI_MEGA_PROP_KEY_WORD * 8) &&
                a == tableKey()) {
                if (case_.entry > Case::kOtherKey) return std::nullopt;
                return case_.entry == Case::kTable;
            }
            if (case_.found() && entryAt_ && a == field(*entryAt_, entryOffset_ + BRONZE_ABI_IC_EPOCH_OFFSET) &&
                b == tls(BRONZE_TLS_PROTO_EPOCH_OFF)) {
                return case_.epochStands;
            }
        }
        return std::nullopt;
    }

    std::optional<bool> under(Node a, uint64_t k) override {
        if (case_.row == Case::kRowOfAnotherKind && !row_.empty() && a == rowWord() && k == uint64_t{1} << 32) return false;
        return std::nullopt;
    }
    void loadedAt(std::string_view symbol, int64_t offset, uint32_t, Node& value) override {
        if (symbol == "__bronze_key_map") {
            runtimeKey_ = value;
            return;
        }
        if (!row_.empty() && offset == row_.begin()->first + BRONZE_ABI_IC_HOT_SLOT_OFFSET) value = rowWord();
        row_[offset] = value;
    }
    // The code finds the table's row before it reads it.
    void summed(Node sum) override {
        if (tableAt_ != 0 || site_ == 0 || sum != tableRow()) return;
        tableAt_ = sum;
        if (case_.entry == Case::kTable) entryAt_ = tableAt_;
    }

    // The first call that names the site says where it is.
    void siteIs(Node site) {
        if (site_ != 0) return;
        site_ = site;
        if (case_.entry < Case::kTable) entryAt_ = site_;
    }

    // Runs the function on a receiver of the case, and `more` arguments.
    SymExecOutput runCode(const std::vector<Node>& more, const std::vector<uint32_t>& depths) {
        runtimeKey_ = c_.make_var("no_key", 32);
        if (cached()) {
            address_ = flipped(receiver_, object_ ? kObjectTag : kStringTag);
            // A String is looked up at a shape of the thread's own.
            shapeWord_ = object_ ? field(address_, BRONZE_ABI_OBJ_SHAPE_OFFSET) : tls(BRONZE_TLS_STRING_IC_SHAPE_OFF);
            const Node slot = c_.make_var("slot", 32);
            if (case_.depth) {
                word_ = c_.make_concat(num(*case_.depth, 32), slot);
            } else {
                word_ = c_.make_concat(c_.make_var("depth", 32), slot);
                for (const uint32_t depth : depths) facts_ = all(facts_, isnt(is(c_.nodes()[word_].a, depth)));
            }
            entryOffset_ = case_.entry < Case::kTable ? case_.entry * int64_t{BRONZE_ABI_IC_ENTRY_SIZE} : 0;
        }
        std::vector<Node> args = {receiver_};
        args.insert(args.end(), more.begin(), more.end());
        SymExecOutput out = execute(args);
        if (object_ && (row_.size() != 2 || row_.rbegin()->first - row_.begin()->first != BRONZE_ABI_IC_HOT_SLOT_OFFSET)) {
            throw Failure{"reads something else than a site's packed row"};
        }
        return out;
    }
    bool cached() const { return object_ || shape_ == OperatorWorld::kStringShape; }

    size_t shape_;
    bool object_;
    Case case_;
    int ways_;
    uint32_t keyBits_;
    Node receiver_ = 0;
    Node address_ = 0;     // of the receiver, a heap value's
    Node shapeWord_ = 0;   // the shape it is looked up at
    Node runtimeKey_ = 0;
    Node site_ = 0;
    Node tableAt_ = 0;     // the thread's table's row for the receiver
    Node word_ = 0;        // the case's entry's slot word
    std::optional<Node> entryAt_;  // that entry's address is entryOffset_ past this
    int64_t entryOffset_ = 0;
    std::map<int64_t, Node> row_;  // the words read of the site's packed row
    bool rowKindSaid_ = false;
};

}  // namespace bronze::check::compiled_property
