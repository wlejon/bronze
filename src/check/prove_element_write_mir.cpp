// A compiled write by a computed key against the standard's:
// prove_element_mir.h's second proof.

#include "check/compiled_code.h"
#include "check/prove_element_mir.h"

#include <bit>
#include <string>
#include <vector>

namespace bronze::check {

using namespace compiled_property;

namespace {

constexpr uint32_t objectHeader(uint32_t kind) { return (kind << 16) | BRONZE_ABI_TAG_OBJECT; }

struct ElementWriteCase {
    enum Kind { kArray, kTypedArray, kOther, kNoObject } kind = kNoObject;
    size_t shape = OperatorWorld::kObjectShape;  // OperatorWorld's, of the receiver
    uint32_t view = 0;                           // a typed array's element kind
    size_t key = 0;                              // OperatorWorld's shape of it
    bool number = true;                          // the value is one

    std::string name() const {
        static constexpr const char* kKinds[] = {"an Array", "a typed array", "another object"};
        std::string s = kind == kNoObject ? OperatorWorld::shapeName(shape) : kKinds[kind];
        if (kind == kTypedArray) s += " of kind " + std::to_string(view);
        return s + " at " + OperatorWorld::shapeName(key) + (number ? ", a Number" : ", no Number");
    }
};

std::vector<ElementWriteCase> writeCases(bool fixed) {
    std::vector<ElementWriteCase> all;
    for (size_t key = 0; key < (fixed ? 1 : OperatorWorld::kShapes); ++key) {
        for (const bool number : {true, false}) {
            for (size_t shape = 0; shape < OperatorWorld::kObjectShape; ++shape) {
                all.push_back({.kind = ElementWriteCase::kNoObject, .shape = shape, .key = key, .number = number});
            }
            all.push_back({.kind = ElementWriteCase::kArray, .key = key, .number = number});
            all.push_back({.kind = ElementWriteCase::kOther, .key = key, .number = number});
            for (uint32_t view = 0; view < BRONZE_ABI_TA_KIND_COUNT; ++view) {
                all.push_back({.kind = ElementWriteCase::kTypedArray, .view = view, .key = key, .number = number});
            }
        }
    }
    return all;
}

class CompiledElementWrite : CompiledCode {
public:
    CompiledElementWrite(const brass::Function& fn, size_t first, const ElementWriteCase& one, bool strict,
                         std::optional<double> index, ReadProof& proof)
        : CompiledCode(fn, first, proof), case_(one), strict_(strict), index_(index), write_proof_(proof) {}

    void run() {
        try {
            prove();
        } catch (const Failure& f) {
            proof_.failure = f.what + " (" + case_.name() + ")";
        }
    }

private:
    std::optional<Node> loaded(Node base, int64_t offset, uint32_t bits) override {
        if (address_ == 0 || base != address_ || bits != 32) return std::nullopt;
        if (offset == 0) return header_;
        if (offset == BRONZE_ABI_TA_KIND_OFFSET && case_.kind == ElementWriteCase::kTypedArray) return num(case_.view, 32);
        return std::nullopt;
    }

    // -- the calls ------------------------------------------------------------------
    void mustBe(Node here, Node a, Node b) { wrong_ = any(wrong_, all(here, isnt(same(a, b)))); }
    // The object, the index for the view stub, the key, the value and the mode.
    void asked(std::string_view, const std::vector<Node>& args, Node here) override {
        if (args.size() != 4 && args.size() != 5) throw Failure{"calls a stub with something else than the write"};
        const size_t key = args.size() - 3;
        mustBe(here, args[0], receiver_);
        if (key == 2) mustBe(here, args[1], indexOf(key_));
        mustBe(here, args[key], key_);
        mustBe(here, args[key + 1], value_);
        mustBe(here, args[key + 2], num(strict_ ? 1 : 0, c_.width(args[key + 2])));
    }
    // The runtime's write, which is the standard's, or its append of a value to
    // an Array.
    bool helper(std::string_view name, const std::vector<Node>& args, Node here, Node& result) override {
        const bool append = name == "bronze_array_push1" && args.size() == 2;
        if (!append && (name != "bronze_elem_set" || args.size() != 4)) return false;
        if (append) {
            mustBe(here, args[0], receiver_);
            mustBe(here, args[1], value_);
            appends_ = any(appends_, here);
            result = c_.make_var("length_after", 64);
        } else {
            asked(name, args, here);
            wrong_ = any(wrong_, all(here, runtimes_));
            runtimes_ = any(runtimes_, here);
        }
        return true;
    }
    void entering(const std::vector<Node>&, Node here, const std::vector<SymStore>&, Node& result) override {
        stray_ = any(stray_, here);
        strayNames_ = "a function of the program's";
        result = num(0);
    }

    // -- what the standard's write is -------------------------------------------------

    // An Array of nothing but elements, where no prototype has an index (the
    // thread's mask says so): a write below the length is a store of the
    // element, there or a hole, and one at the length adds it.
    void array(Node itself) {
        const Node elems = field(address_, BRONZE_ABI_ARRAY_ELEMS_OFFSET);
        const Node mask = tls(BRONZE_TLS_BARE_ARRAY_ELEMS_TAG_MASK_OFF);
        const Node length = field(address_, BRONZE_ABI_ARRAY_LENGTH_OFFSET, 32);
        const Node bare = same(field(address_, BRONZE_ABI_OBJ_SHAPE_OFFSET), tls(BRONZE_TLS_ARRAY_SHAPE_OFF));
        const Node there = is(c_.make_binary(BVOp::And, elems, mask, 64), kObjectTag);
        const Node index = indexOf(key_);
        const Node numbered = case_.key == 0 ? isIndex(key_) : bit(false);
        const Node inside = c_.make_binary(BVOp::Ult, index, length, 1);
        // No Array has a length whose top bit is set and all its elements.
        const Node atEnd = all(same(index, length), isnt(is(c_.make_extract(index, 31, 31), 1)));
        never(all(appends_, isnt(all(all(bare, isnt(is(mask, 0))), all(numbered, atEnd)))), "appends where the standard does not");

        const Node at = c_.make_binary(BVOp::Add, wide(index), wide(field(address_, BRONZE_ABI_ARRAY_HEAD_OFFSET, 32)), 64);
        const Node room = c_.make_binary(BVOp::Ult, at, wide(field(address_, BRONZE_ABI_ARRAY_CAPACITY_OFFSET, 32)), 1);
        never(all(itself, isnt(all(all(bare, there), numbered))), "stores what is no element of an Array of elements only");
        never(all(itself, isnt(any(inside, all(atEnd, room)))), "stores past the end of an Array");

        const Node block = masked(elems, BRONZE_ABI_VALUE_PAYLOAD_MASK);
        const Node place = plus(c_.make_binary(BVOp::Add, block, c_.make_binary(BVOp::Shl, at, num(3), 64), 64), BRONZE_ABI_HDR_BYTES);
        std::vector<Expected> words = {
            {place, value_, "the element"},
            {plus(address_, BRONZE_ABI_ARRAY_LENGTH_OFFSET), c_.make_binary(BVOp::Add, index, num(1, 32), 32), "the length", isnt(inside)},
        };
        if (!case_.number) {
            // It holds Numbers only no more, and neither does its block.
            const Node bits = field(address_, BRONZE_ABI_ARRAY_BITS_OFFSET, 32);
            words.push_back({plus(address_, BRONZE_ABI_ARRAY_BITS_OFFSET),
                             c_.make_binary(BVOp::And, bits, num(~uint32_t{BRONZE_ABI_ARRAY_BIT_NUMBERS}, 32), 32), "that not all are Numbers"});
            words.push_back({block, num(objectHeader(BRONZE_ABI_OBJ_FLAGS_VALUE_BLOCK), 32), "that the block holds values"});
            toldOf(itself, place, value_);
        }
        writes(itself, words);
        answered(itself);
    }

    // A typed array's element below its length takes the bytes its kind makes of
    // the Number (25.1.3.17 NumericToRawBytes).
    void typedArray(Node itself) {
        const Node length = field(address_, BRONZE_ABI_TA_LENGTH_OFFSET, 32);
        const Node numbered = case_.key == 0 && case_.number ? within(key_, length) : bit(false);
        never(all(itself, isnt(numbered)), "stores what is no element of a typed array, or no Number");
        const auto put = [&](Node bytes) {
            const uint32_t size = c_.width(bytes) / 8;
            writes(itself, {{elementAt(field(address_, BRONZE_ABI_TA_DATAPTR_OFFSET), wide(indexOf(key_)), size), bytes, "the element"}});
            answered(itself);
        };
        switch (case_.view) {
            case BRONZE_ABI_TA_KIND_FLOAT64: return put(value_);
            case BRONZE_ABI_TA_KIND_FLOAT32: return put(c_.make_unary(BVOp::FpTrunc, value_, 32));
            case BRONZE_ABI_TA_KIND_UINT8CLAMPED: return put(clamped());
            case BRONZE_ABI_TA_KIND_INT8:
            case BRONZE_ABI_TA_KIND_UINT8: return put(modulo(itself, 8));
            case BRONZE_ABI_TA_KIND_INT16:
            case BRONZE_ABI_TA_KIND_UINT16: return put(modulo(itself, 16));
            case BRONZE_ABI_TA_KIND_INT32:
            case BRONZE_ABI_TA_KIND_UINT32: return put(modulo(itself, 32));
            default: never(itself, "stores what the runtime converts");
        }
    }
    // 7.1.8 to 7.1.10: truncated, modulo 2^bits. A truncation that an int64
    // holds has its low bits.
    Node modulo(Node itself, uint32_t bits) {
        const Node size = c_.make_binary(BVOp::And, value_, num(~uint64_t{0} >> 1), 64);
        never(all(itself, isnt(below(size, std::bit_cast<uint64_t>(0x1p63)))), "truncates a Number no int64 holds");
        return c_.make_extract(c_.make_unary(BVOp::FpToSi, value_, 64), bits - 1, 0);
    }
    // 7.1.12 ToUint8Clamp, step for step.
    Node clamped() {
        const auto real = [&](double d) { return num(std::bit_cast<uint64_t>(d)); };
        const auto less = [&](Node a, Node b) { return c_.make_binary(BVOp::FLt, a, b, 1); };
        // 4. Let clamped be the result of clamping mv between 0 and 255. 5. Let
        // f be floor(clamped).
        const Node most = c_.make_ite(less(value_, real(255)), value_, real(255));
        const Node floored = c_.make_unary(BVOp::FFloor, most, 64);
        const Node f = c_.make_unary(BVOp::FpToSi, floored, 32);
        // 6 and 7 compare clamped with f + 0.5. So does clamped - f with 0.5,
        // for from 0 to 255 no difference of a Number and its floor is rounded.
        const Node past = c_.make_binary(BVOp::FSub, most, floored, 64);
        const Node next = c_.make_binary(BVOp::Add, f, num(1, 32), 32);
        const Node odd = is(c_.make_extract(f, 0, 0), 1);
        // 6. If clamped < f + 0.5, return f. 7. If clamped > f + 0.5, return f + 1.
        // 8. If f is even, return f. 9. Return f + 1. Of two Numbers one is less, or
        // they are equal, so it is f + 1 where clamped is more, or equal and f odd.
        const Node up = any(less(real(0.5), past), all(c_.make_binary(BVOp::FEq, past, real(0.5), 1), odd));
        const Node rounded = c_.make_ite(up, next, f);
        // 2. If number is NaN, return +0; and what is clamped to 0 is 0.
        return c_.make_extract(c_.make_ite(less(real(0), value_), rounded, num(0, 32)), 7, 0);
    }

    void answered(Node itself) {
        PathExplorer solver(c_, bit(true), 200000);
        if (!solver.impossible(all(facts_, itself))) ++write_proof_.answered;
        proof_.add(solver.stats());
    }

    void prove() {
        runtimes_ = appends_ = bit(false);
        Node keyFacts = bit(true);
        receiver_ = OperatorWorld::ofShape(c_, case_.shape, "receiver", facts_);
        key_ = OperatorWorld::ofShape(c_, case_.key, "key", keyFacts);
        if (index_) key_ = num(std::bit_cast<uint64_t>(*index_));
        else facts_ = all(facts_, keyFacts);
        value_ = c_.make_var("value", 64);
        const Node numberBits = c_.make_binary(BVOp::Ule, value_, num(BRONZE_ABI_NUMBER_MAX_BITS), 1);
        facts_ = all(facts_, case_.number ? numberBits : isnt(numberBits));
        if (case_.kind != ElementWriteCase::kNoObject) address_ = flipped(receiver_, kObjectTag);
        if (case_.kind == ElementWriteCase::kArray) header_ = num(objectHeader(BRONZE_ABI_OBJ_FLAGS_ARRAY), 32);
        if (case_.kind == ElementWriteCase::kTypedArray) header_ = num(objectHeader(BRONZE_ABI_OBJ_FLAGS_TYPED_ARRAY), 32);
        if (case_.kind == ElementWriteCase::kOther) {
            header_ = c_.make_var("header", 32);
            for (const uint32_t kind : {BRONZE_ABI_OBJ_FLAGS_ARRAY, BRONZE_ABI_OBJ_FLAGS_TYPED_ARRAY}) {
                facts_ = all(facts_, isnt(is(header_, objectHeader(kind))));
            }
        }
        std::vector<Node> args = {receiver_};
        if (!index_) args.push_back(key_);
        args.push_back(value_);
        execute(args);
        never(all(runtimes_, appends_), "writes twice");
        const Node itself = isnt(any(runtimes_, appends_));
        if (case_.kind == ElementWriteCase::kArray) return array(itself);
        never(appends_, "appends to what is no Array");
        if (case_.kind == ElementWriteCase::kTypedArray) return typedArray(itself);
        never(itself, "writes itself what is the runtime's to write");
        writes(bit(false), {});
    }

    ElementWriteCase case_;
    bool strict_;
    std::optional<double> index_;
    ReadProof& write_proof_;
    Node receiver_ = 0;
    Node key_ = 0;
    Node value_ = 0;
    Node address_ = 0;
    Node header_ = 0;
    Node runtimes_ = 0;  // when the runtime was asked to write
    Node appends_ = 0;   // when it was asked to append the value
};

}  // namespace

ReadProof proveCompiledElementWrite(const brass::Function& mir, size_t firstSourceParam, bool strict, std::optional<double> index) {
    ReadProof proof;
    const std::vector<ElementWriteCase> cases = writeCases(index.has_value());
    proveCases(cases.size(), proof, [&](size_t i, ReadProof& part) {
        CompiledElementWrite(mir, firstSourceParam, cases[i], strict, index, part).run();
    });
    return proof;
}

}  // namespace bronze::check
