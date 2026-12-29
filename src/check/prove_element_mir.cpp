#include "check/prove_element_mir.h"

#include "check/compiled_code.h"

#include <bit>
#include <string>
#include <vector>

namespace bronze::check {

using namespace compiled_property;

namespace {

// How far up a chain the table's entries are read by the stub.
constexpr uint32_t kTableWalk = 8;
constexpr uint32_t kDict = BRONZE_ABI_ELEM_CELL_DICT;
constexpr uint32_t kAccessor = BRONZE_ABI_IC_DEPTH_ACCESSOR_FLAG;
constexpr uint32_t kAbsent = BRONZE_ABI_IC_DEPTH_ABSENT_FLAG;
constexpr uint64_t kSymbolTag = uint64_t{BRONZE_ABI_TAG_SYMBOL} << kAddressBits;
constexpr uint32_t objectHeader(uint32_t kind) { return (kind << 16) | BRONZE_ABI_TAG_OBJECT; }

struct ElementCase {
    // The receiver: an object by its header's kind, or OperatorWorld's shape of
    // another value.
    enum Kind { kArray, kTypedArray, kPlain, kOther, kNoObject } kind = kNoObject;
    size_t shape = OperatorWorld::kObjectShape;
    uint32_t view = 0;  // a typed array's element kind
    size_t key = 0;     // OperatorWorld's shape of it
    // Who speaks of the receiver's shape and the key: the site's cell, the
    // table's entry in the pair's bucket or the one beside it, or nobody.
    enum Source { kCell, kHome, kBeside, kNobody } source = kNobody;
    // The high half of the slot word there; none: any that is not listed.
    std::optional<uint32_t> depth = 0;
    bool stands = true;       // the epoch, or the dictionary's generation
    bool dictionary = false;  // the receiver's shape is one
    // Of an entry beside: the first word by which the one in the bucket is of
    // another pair: its shape, what it knows the key by, or the key's kind.
    enum Other { kShape, kKey, kKind } other = kShape;

    std::string name() const {
        static constexpr const char* kKinds[] = {"an Array", "a typed array", "a plain object", "another object"};
        std::string s = kind == kNoObject ? OperatorWorld::shapeName(shape) : kKinds[kind];
        if (kind == kTypedArray) s += " of kind " + std::to_string(view);
        s += std::string(" at ") + OperatorWorld::shapeName(key);
        if (source == kNobody) return s;
        s += source == kCell ? ", the cell says " : source == kHome ? ", its entry says " : ", an entry beside says ";
        s += depth ? "depth " + std::to_string(*depth) : "something else";
        return s + (stands ? "" : ", of before") + (dictionary ? ", a dictionary" : "");
    }
};

std::vector<uint32_t> depthsOf(ElementCase::Source source) {
    std::vector<uint32_t> all = {0, kDict};
    const bool cell = source == ElementCase::kCell;
    for (uint32_t links = 1; links <= (cell ? BRONZE_ABI_ELEM_CELL_MAX_DEPTH : kTableWalk); ++links) all.push_back(links);
    if (cell) return all;
    for (uint32_t links = 0; links <= kTableWalk; ++links) all.push_back(kAccessor | links);
    all.push_back(kAbsent);
    return all;
}

std::vector<ElementCase> elementCases(std::optional<double> index) {
    std::vector<ElementCase> all;
    for (size_t key = 0; key < OperatorWorld::kShapes; ++key) {
        if (index && key != 0) break;
        for (size_t shape = 0; shape < OperatorWorld::kObjectShape; ++shape) {
            all.push_back({.kind = ElementCase::kNoObject, .shape = shape, .key = key});
        }
        all.push_back({.kind = ElementCase::kArray, .key = key});
        for (uint32_t view = 0; view < BRONZE_ABI_TA_KIND_COUNT; ++view) {
            all.push_back({.kind = ElementCase::kTypedArray, .view = view, .key = key});
        }
        for (const auto kind : {ElementCase::kPlain, ElementCase::kOther}) {
            for (const bool dictionary : {false, true}) all.push_back({.kind = kind, .key = key, .dictionary = dictionary});
            const bool string = key == OperatorWorld::kStringShape;
            for (const auto source : {ElementCase::kCell, ElementCase::kHome, ElementCase::kBeside}) {
                // A cell holds a Number or a String, an entry a boolean too, and
                // the stub looks for entries for plain objects only.
                if (key > (source == ElementCase::kCell ? 0u : 2u) && !string) continue;
                if (kind == ElementCase::kOther && source != ElementCase::kCell) continue;
                std::vector<std::optional<uint32_t>> depths = {std::nullopt};
                for (const uint32_t depth : depthsOf(source)) depths.push_back(depth);
                for (const auto depth : depths) {
                    for (const bool dictionary : {false, true}) {
                        if (depth == kDict && !dictionary) continue;
                        for (const bool stands : {true, false}) {
                            if (!stands && (!depth || *depth == 0 || *depth == kAccessor)) continue;
                            const int others = source != ElementCase::kBeside ? 1 : string ? 2 : 3;
                            for (int other = 0; other < others; ++other) {
                                all.push_back({.kind = kind, .key = key, .source = source, .depth = depth, .stands = stands,
                                               .dictionary = dictionary, .other = static_cast<ElementCase::Other>(other)});
                            }
                        }
                    }
                }
            }
        }
    }
    return all;
}

class CompiledElementRead : CompiledCode {
public:
    CompiledElementRead(const brass::Function& fn, size_t first, const ElementCase& one, std::optional<double> index, ReadProof& proof)
        : CompiledCode(fn, first, proof), case_(one), index_(index), read_proof_(proof) {}

    void run() {
        try {
            prove();
        } catch (const Failure& f) {
            proof_.failure = f.what + " (" + case_.name() + ")";
        }
    }

private:
    void readIs(Node when, Node value) { given(when, same(read_, value)); }

    Node boxed(Node number) {
        return c_.make_ite(c_.make_binary(BVOp::FNe, number, number, 1), num(BRONZE_ABI_CANONICAL_NAN_BITS), number);
    }

    // -- where things are -----------------------------------------------------------
    std::optional<Node> loaded(Node base, int64_t offset, uint32_t bits) override {
        findCell(base);
        if (base == address_ && bits == 32) {
            if (offset == 0 && header_ != 0) return header_;
            if (offset == BRONZE_ABI_TA_KIND_OFFSET && case_.kind == ElementCase::kTypedArray) return num(case_.view, 32);
        }
        if (address_ != 0 && base == shape_ && offset == BRONZE_ABI_SHAPE_DICT_OFFSET && bits == 64) return dictionary_;
        if (case_.source == ElementCase::kCell && cell_ != 0 && base == cell_ && bits == 64) {
            if (offset == 0) return shape_;
            if (offset == 8) return key_;
            if (offset == 16) return word_;
        }
        if (inTable() && base == speaks_) {
            if (offset == BRONZE_ABI_IC_SHAPE_OFFSET && bits == 64) return shape_;
            if (offset == BRONZE_ABI_IC_SLOT_OFFSET && bits == 64) return word_;
            if (offset == BRONZE_ABI_ELEM_IDENT_OFFSET && string()) return key_;
            if (offset == BRONZE_ABI_ELEM_WITNESS_OFFSET && !string()) return witness_;
            if (offset == BRONZE_ABI_ELEM_KIND_OFFSET && !string() && bits == 8) return num(kind_, 8);
        }
        return std::nullopt;
    }
    void addressed(std::string_view symbol, Node at) override {
        if (symbol == "__bronze_elem_cells") cells_ = at;
    }
    // The first word past them that is read is a word of the read's cell.
    void findCell(Node base) {
        if (cell_ != 0 || cells_ == 0) return;
        const BVNode n = c_.nodes()[base];
        const auto past = base == cells_ ? std::optional<uint64_t>(0) : n.op == BVOp::Add && n.a == cells_ ? constant(n.b) : std::nullopt;
        if (past && *past % (BRONZE_ABI_ELEM_CELL_WORDS * 8) == 0) cell_ = base;
    }
    std::optional<bool> equal(Node a, Node b) override {
        if (home_ != 0) {
            const auto asks = [&](Node x, Node y) { return (a == x && b == y) || (a == y && b == x); };
            const auto answer = [&](ElementCase::Other one) -> std::optional<bool> {
                return case_.other < one ? std::nullopt : std::optional<bool>(case_.other > one);
            };
            if (asks(field(home_, BRONZE_ABI_IC_SHAPE_OFFSET), shape_)) return answer(ElementCase::kShape);
            if (string() ? asks(field(home_, BRONZE_ABI_ELEM_IDENT_OFFSET), key_) : asks(field(home_, BRONZE_ABI_ELEM_WITNESS_OFFSET), witness_)) {
                return answer(ElementCase::kKey);
            }
            if (asks(wide(field(home_, BRONZE_ABI_ELEM_KIND_OFFSET, 8)), num(kind_))) return answer(ElementCase::kKind);
        }
        if (case_.source == ElementCase::kNobody || !case_.depth || (cell_ == 0 && !inTable())) return std::nullopt;
        const Node since = case_.source == ElementCase::kCell ? field(cell_, 32) : field(speaks_, BRONZE_ABI_IC_EPOCH_OFFSET);
        const Node now = *case_.depth == kDict ? field(dictionary_, BRONZE_ABI_DICT_GENERATION_OFFSET) : tls(BRONZE_TLS_PROTO_EPOCH_OFF);
        if ((a == since && b == now) || (a == now && b == since)) return case_.stands;
        return std::nullopt;
    }
    std::optional<bool> under(Node a, uint64_t k) override {
        for (const auto& [number, held] : {std::pair{key_, case_.key == 0 ? keyFacts_ : 0}, std::pair{receiver_, case_.shape == 0 ? receiverFacts_ : 0}}) {
            if (held == 0) continue;
            if (a == number && k == kPastNumbers) return true;
            // No Number is a heap value or a boolean, whose tests these are.
            for (const uint64_t bits : {kObjectTag, kStringTag, kSymbolTag, uint64_t{BRONZE_ABI_FALSE_BITS}}) {
                if (a != flipped(number, bits) || k > uint64_t{1} << kAddressBits) continue;
                never(all(held, below(a, k)), "a Number is something else");
                return false;
            }
        }
        return std::nullopt;
    }

    bool string() const { return case_.key == OperatorWorld::kStringShape; }
    bool inTable() const { return case_.source == ElementCase::kHome || case_.source == ElementCase::kBeside; }

    // -- what is known of the read --------------------------------------------------

    // An Array holds its elements in the block its header names, unless the
    // thread's mask says some Array may not; a hole is no element.
    void arraySays() {
        if (case_.key == 0) {
            const Node elems = field(address_, BRONZE_ABI_ARRAY_ELEMS_OFFSET);
            const Node mask = c_.make_ite(same(shape_, tls(BRONZE_TLS_ARRAY_SHAPE_OFF)), tls(BRONZE_TLS_BARE_ARRAY_ELEMS_TAG_MASK_OFF),
                                          tls(BRONZE_TLS_ARRAY_ELEMS_TAG_MASK_OFF));
            const Node there = is(c_.make_binary(BVOp::And, elems, mask, 64), kObjectTag);
            const Node at = c_.make_binary(BVOp::Add, wide(indexOf(key_)), wide(field(address_, BRONZE_ABI_ARRAY_HEAD_OFFSET, 32)), 64);
            const Node held = element(masked(elems, BRONZE_ABI_VALUE_PAYLOAD_MASK), at, BRONZE_ABI_HDR_BYTES, 8, 64);
            readIs(all(all(there, within(key_, field(address_, BRONZE_ABI_ARRAY_LENGTH_OFFSET, 32))), isnt(is(held, BRONZE_ABI_HOLE_BITS))),
                   held);
        }
        // `[Symbol.iterator]` of an Array with nothing of its own, whose
        // prototype is Array.prototype, which nothing writes.
        const Node iterator = tls(BRONZE_TLS_SYMBOL_ITERATOR_BITS_OFF);
        const Node values = tls(BRONZE_TLS_ARRAY_VALUES_FN_BITS_OFF);
        const Node custom = c_.make_binary(BVOp::And, field(address_, BRONZE_ABI_ARRAY_BITS_OFFSET, 32),
                                           num(BRONZE_ABI_ARRAY_BIT_CUSTOM_PROTO, 32), 32);
        const Node untouched = all(same(shape_, tls(BRONZE_TLS_ARRAY_SHAPE_OFF)), is(custom, 0));
        readIs(all(all(untouched, same(key_, iterator)), all(isnt(is(iterator, 0)), isnt(is(values, 0)))), values);
    }

    // A typed array's element below its length is the Number its kind makes of
    // the bytes (25.1.3.16 RawBytesToNumeric).
    void typedArraySays() {
        if (case_.key != 0) return;
        const Node data = field(address_, BRONZE_ABI_TA_DATAPTR_OFFSET);
        const Node at = wide(indexOf(key_));
        const auto bytes = [&](uint32_t n) { return element(data, at, 0, n, n * 8); };
        const auto number = [&](Node i) { return c_.make_unary(BVOp::SiToFp, i, 64); };
        const auto extended = [&](Node i) { return c_.make_sext(i, 32 - c_.width(i)); };
        Node value = 0;
        switch (case_.view) {
            case BRONZE_ABI_TA_KIND_INT8: value = number(extended(bytes(1))); break;
            case BRONZE_ABI_TA_KIND_UINT8:
            case BRONZE_ABI_TA_KIND_UINT8CLAMPED: value = number(c_.make_zext(bytes(1), 24)); break;
            case BRONZE_ABI_TA_KIND_INT16: value = number(extended(bytes(2))); break;
            case BRONZE_ABI_TA_KIND_UINT16: value = number(c_.make_zext(bytes(2), 16)); break;
            case BRONZE_ABI_TA_KIND_INT32: value = number(bytes(4)); break;
            case BRONZE_ABI_TA_KIND_UINT32: value = number(wide(bytes(4))); break;
            case BRONZE_ABI_TA_KIND_FLOAT32: value = boxed(c_.make_unary(BVOp::FpExt, bytes(4), 64)); break;
            case BRONZE_ABI_TA_KIND_FLOAT64: value = boxed(bytes(8)); break;
            default: return;  // the runtime's
        }
        readIs(within(key_, field(address_, BRONZE_ABI_TA_LENGTH_OFFSET, 32)), value);
    }

    // A String's unit at an index is the thread's string of that one unit,
    // where it has a table of them; a String that is part of another holds none
    // of its own.
    void stringSays() {
        if (case_.key != 0) return;
        const auto has = [&](Node word, uint32_t bits) { return isnt(is(c_.make_binary(BVOp::And, word, num(bits, 32), 32), 0)); };
        const Node view = has(field(address_, 0, 32), uint32_t{BRONZE_ABI_STRING_VIEW_BIT} << 16);
        const Node holder = c_.make_ite(view, flipped(field(address_, BRONZE_ABI_STRING_DATA_OFFSET), kStringTag), address_);
        const Node at = wide(indexOf(key_));
        const Node narrow = field(c_.make_binary(BVOp::Add, holder, at, 64), BRONZE_ABI_STRING_DATA_OFFSET, 8);
        const Node twice = c_.make_binary(BVOp::Shl, at, num(1), 64);
        const Node broad = field(c_.make_binary(BVOp::Add, holder, twice, 64), BRONZE_ABI_STRING_DATA_OFFSET, 16);
        const Node units = has(field(address_, BRONZE_ABI_STRING_FLAGS_OFFSET, 32), BRONZE_ABI_STRING_UTF16_BIT);
        const Node table = tls(BRONZE_TLS_LATIN1_CHAR_TABLE_OFF);
        const Node there = all(within(key_, field(address_, BRONZE_ABI_STRING_LENGTH_OFFSET, 32)), isnt(is(table, 0)));
        const auto of = [&](Node unit) {
            const Node row = c_.make_binary(BVOp::Add, table, c_.make_binary(BVOp::Shl, unit, num(3), 64), 64);
            return c_.make_binary(BVOp::Or, field(row, 0), num(kStringTag), 64);
        };
        readIs(all(there, isnt(units)), of(wide(narrow)));
        readIs(all(all(there, units), below(wide(broad), 256)), of(wide(broad)));
    }

    // The cell and the two entries the pair may be at, as the case has them.
    void cachesSay() {
        const Node table = tls(BRONZE_TLS_ELEM_CACHE_TBL_OFF);
        kind_ = case_.key == 0 ? BRONZE_ABI_ELEM_KIND_NUMBER : string() ? BRONZE_ABI_ELEM_KIND_STRING : BRONZE_ABI_ELEM_KIND_BOOL;
        witness_ = string() ? masked(wide(field(flipped(key_, kStringTag), BRONZE_ABI_STRING_FLAGS_OFFSET, 32)), BRONZE_ABI_STRING_HASH_MASK)
                   : case_.key == 0 ? key_
                                    : num(case_.key == 2 ? 1 : 0);
        const Node hash = c_.make_binary(BVOp::Add, product(shape_, num(BRONZE_ABI_ELEM_HASH_MUL_SHAPE)),
                                         product(witness_, num(BRONZE_ABI_ELEM_HASH_MUL_WITNESS)), 64);
        const Node bucket = shifted(hash, BRONZE_ABI_ELEM_BUCKET_SHIFT);
        const auto rowAt = [&](Node i) { return c_.make_binary(BVOp::Add, table, c_.make_binary(BVOp::Shl, i, num(6), 64), 64); };
        const Node home = rowAt(bucket), beside = rowAt(flipped(bucket, 1));
        const auto ofThePair = [&](Node row) {
            const Node keyed = string() ? same(field(row, BRONZE_ABI_ELEM_IDENT_OFFSET), key_)
                                        : all(same(field(row, BRONZE_ABI_ELEM_WITNESS_OFFSET), witness_),
                                              is(field(row, BRONZE_ABI_ELEM_KIND_OFFSET, 8), kind_));
            return all(same(field(row, BRONZE_ABI_IC_SHAPE_OFFSET), shape_), keyed);
        };
        if (case_.source == ElementCase::kHome) {
            speaks_ = home;
        } else if (string() || case_.key <= 2) {
            if (case_.source == ElementCase::kBeside) home_ = home;
            else facts_ = all(facts_, isnt(ofThePair(home)));
            if (case_.source == ElementCase::kBeside) speaks_ = beside;
            else facts_ = all(facts_, isnt(ofThePair(beside)));
        }
        if (case_.source == ElementCase::kNobody) return;

        const Node slot = c_.make_var("slot", 32);
        if (!case_.depth) {
            const Node high = c_.make_var("depth", 32);
            word_ = c_.make_concat(high, slot);
            for (const uint32_t depth : depthsOf(case_.source)) facts_ = all(facts_, isnt(is(high, depth)));
            return;
        }
        word_ = c_.make_concat(num(*case_.depth, 32), slot);
        if (*case_.depth == kDict) {
            if (case_.stands) readIs(bit(true), slotOf(address_, masked(word_, kSlotMask)));
        } else {
            entryAnswers(receiver_, address_, shape_, word_, *case_.depth, case_.stands, read_);
        }
    }
    // Known once the code has named its cell: a pair that is not this one. An
    // Array's, a typed array's and any other exotic object's shape is no plain
    // object's, and those are all a cell holds.
    void cellOfAnother() {
        if (case_.source == ElementCase::kCell || cell_ == 0 || address_ == 0) return;
        const Node sameShape = same(field(cell_, 0), shape_);
        const bool object = case_.kind == ElementCase::kPlain || case_.kind == ElementCase::kOther;
        facts_ = all(facts_, isnt(object ? all(sameShape, same(field(cell_, 8), key_)) : sameShape));
    }

    // -- the calls ------------------------------------------------------------------
    void mustBe(Node here, Node a, Node b) { wrong_ = any(wrong_, all(here, isnt(same(a, b)))); }
    void asked(std::string_view name, const std::vector<Node>& args, Node here) override {
        mustBe(here, args[0], receiver_);
        // The view stub takes the index as well.
        const size_t key = name.find("view_get") != std::string_view::npos ? 2 : 1;
        if (args.size() <= key) throw Failure{"calls a stub with something else than the read"};
        if (key == 2) mustBe(here, args[1], indexOf(key_));
        mustBe(here, args[key], key_);
        if (key == 1 && args.size() == 3) mustBe(here, args[2], cell_);
    }
    bool helper(std::string_view name, const std::vector<Node>& args, Node here, Node& result) override {
        if (name != "bronze_elem_get" && name != "bronze_elem_get_cell") return false;
        asked(name, args, here);
        result = read_;
        return true;
    }
    void entering(const std::vector<Node>& args, Node here, const std::vector<SymStore>&, Node& result) override {
        result = entered(args[0], args[1], args[2]);
        wrong_ = any(wrong_, all(here, isnt(all(is(args[3], 0), is(args[4], 0)))));
    }

    void prove() {
        if (type_bv_width(fn_.return_type()) != 64) throw Failure{"does not return a value"};

        receiver_ = OperatorWorld::ofShape(c_, case_.shape, "receiver", receiverFacts_);
        facts_ = receiverFacts_;
        key_ = OperatorWorld::ofShape(c_, case_.key, "key", keyFacts_);
        if (index_) key_ = num(std::bit_cast<uint64_t>(*index_));
        else facts_ = all(facts_, keyFacts_);
        read_ = c_.make_var("read", 64);
        if (case_.kind != ElementCase::kNoObject) {
            address_ = flipped(receiver_, kObjectTag);
            shape_ = field(address_, BRONZE_ABI_OBJ_SHAPE_OFFSET);
            dictionary_ = case_.dictionary ? c_.make_var("dictionary", 64) : num(0);
            if (case_.dictionary) facts_ = all(facts_, isnt(is(dictionary_, 0)));
        } else if (case_.shape == OperatorWorld::kStringShape) {
            address_ = flipped(receiver_, kStringTag);
        }
        switch (case_.kind) {
            case ElementCase::kArray:
                header_ = num(objectHeader(BRONZE_ABI_OBJ_FLAGS_ARRAY), 32);
                arraySays();
                break;
            case ElementCase::kTypedArray:
                header_ = num(objectHeader(BRONZE_ABI_OBJ_FLAGS_TYPED_ARRAY), 32);
                typedArraySays();
                break;
            case ElementCase::kPlain:
                header_ = num(objectHeader(BRONZE_ABI_OBJ_FLAGS_PLAIN), 32);
                cachesSay();
                break;
            case ElementCase::kOther:
                header_ = c_.make_var("header", 32);
                for (const uint32_t kind : {BRONZE_ABI_OBJ_FLAGS_ARRAY, BRONZE_ABI_OBJ_FLAGS_TYPED_ARRAY, BRONZE_ABI_OBJ_FLAGS_PLAIN}) {
                    facts_ = all(facts_, isnt(is(header_, objectHeader(kind))));
                }
                cachesSay();
                break;
            case ElementCase::kNoObject:
                if (address_ != 0) stringSays();
                break;
        }
        std::vector<Node> args = {receiver_};
        if (!index_) args.push_back(key_);
        const SymExecOutput out = execute(args);
        if (cells_ == 0 && case_.source == ElementCase::kCell) return;  // the read has none
        if (cell_ == 0 && cells_ != 0) throw Failure{"reads no cell of its own"};
        cellOfAnother();
        // Of the table it writes how often an entry was read from beside its bucket.
        for (const Written& w : written_) {
            if (framed(w)) continue;
            const bool counts = case_.source == ElementCase::kBeside && c_.width(w.value) == 32;
            never(counts ? all(w.when, isnt(same(placeOf(w), plus(speaks_, BRONZE_ABI_ELEM_BESIDE_HITS_OFFSET)))) : w.when, "writes memory");
        }
        never(isnt(same(out.ret_val, read_)), "answers other than the standard");
        if (out.ret_val != read_) ++read_proof_.answered;
    }

    static constexpr uint64_t kPastNumbers = uint64_t{0xFFF9} << 48;

    ElementCase case_;
    std::optional<double> index_;
    ReadProof& read_proof_;
    Node read_ = 0;  // what the standard's read is
    Node receiver_ = 0;
    Node key_ = 0;
    Node keyFacts_ = 0;  // of a key or a receiver that is a Number: that it is one
    Node receiverFacts_ = 0;
    Node address_ = 0;  // of the receiver, an object or a String
    Node header_ = 0;   // of an object: its tag and kind
    Node shape_ = 0;
    Node dictionary_ = 0;
    Node cells_ = 0;  // the module's cells, and the read's own
    Node cell_ = 0;
    Node speaks_ = 0;  // the table's entry of the pair
    Node home_ = 0;    // the entry in its bucket, where that is another
    Node word_ = 0;    // the slot word of who speaks
    Node witness_ = 0;
    uint32_t kind_ = 0;
};

}  // namespace

ReadProof proveCompiledElementRead(const brass::Function& mir, size_t firstSourceParam, std::optional<double> index) {
    ReadProof proof;
    const std::vector<ElementCase> cases = elementCases(index);
    proveCases(cases.size(), proof, [&](size_t i, ReadProof& part) {
        CompiledElementRead(mir, firstSourceParam, cases[i], index, part).run();
    });
    return proof;
}

}  // namespace bronze::check
