// A compiled write of a named property against the standard's:
// prove_property_write.h's second proof.

#include "check/property_mir_world.h"
#include "check/prove_property_write.h"

namespace bronze::check {

using namespace compiled_property;

namespace {

constexpr uint32_t kAccessor = BRONZE_ABI_IC_DEPTH_ACCESSOR_FLAG;
constexpr uint32_t kNumbers = BRONZE_ABI_IC_DEPTH_DOUBLE_FLAG;
constexpr uint32_t kPlainObjects = BRONZE_ABI_IC_DEPTH_OBJECT_FLAG;

std::vector<uint32_t> listedDepths() {
    std::vector<uint32_t> all = {0, kNumbers, kPlainObjects};
    for (uint32_t links = 0; links <= kWalk; ++links) all.push_back(links | kAccessor);
    return all;
}

// Beside what the caches say, whether the value is a Number, and whether an
// object given a property has a block for the slots past its own.
struct WriteCase : Case {
    bool number = false;
    bool block = true;
};

std::vector<WriteCase> casesOf(size_t shape) {
    std::vector<WriteCase> all;
    for (const bool number : {true, false}) {
        const auto add = [&](Case one, bool block = true) { all.push_back({one, number, block}); };
        if (shape != OperatorWorld::kObjectShape) {
            add({});
            continue;
        }
        add({.row = Case::kRowAnswers});
        if (number) add({.row = Case::kRowAnswersNumbers});
        for (const Case::Row row : {Case::kRowOfAnotherShape, Case::kRowOfAnotherKind, Case::kRowAnswersNumbers}) {
            if (number && row == Case::kRowAnswersNumbers) continue;
            for (const int none : {Case::kNothing, Case::kOtherKey}) {
                for (const bool block : {true, false}) add({.entry = none, .row = row}, block);
            }
            for (int entry = Case::kWay0; entry <= Case::kTable; ++entry) {
                if (entry >= BRONZE_ABI_IC_SET_WAYS && entry < Case::kTable) continue;
                for (const uint32_t depth : listedDepths()) {
                    const uint32_t links = depth & kAccessor ? depth & ~kAccessor : 0;
                    add({entry, depth, true, row});
                    for (const bool block : {true, false}) {
                        if (links > 0) add({entry, depth, false, row}, block);
                    }
                }
                for (const bool block : {true, false}) add({entry, std::nullopt, true, row}, block);
            }
        }
    }
    return all;
}

class CompiledWrite : CompiledAccess {
public:
    CompiledWrite(const brass::Function& fn, size_t first, size_t shape, const WriteCase& one, WriteMode mode, ReadProof& proof)
        : CompiledAccess(fn, first, shape, one, BRONZE_ABI_IC_SET_WAYS, BRONZE_ABI_MEGA_PROP_SET_KEY_BIT, proof),
          number_(one.number), block_(one.block), mode_(mode), write_proof_(proof) {}

    void run() {
        try {
            prove();
        } catch (const Failure& f) {
            proof_.failure = f.what + " (" + OperatorWorld::shapeName(shape_) + ", " + case_.name() +
                             (number_ ? ", a Number" : ", no Number") + (block_ ? ")" : ", no block)");
        }
    }

private:
    bool defines() const { return mode_ == WriteMode::Define; }
    // The object, the key, the value, the site and the mode.
    void asked(std::string_view, const std::vector<Node>& args, Node here) override {
        if (args.size() != 5) return;
        askedFor(args, here);
        wrong_ = any(wrong_, all(here, isnt(is(args[4], static_cast<uint64_t>(mode_)))));
    }
    void askedFor(const std::vector<Node>& args, Node here) {
        siteIs(args[3]);
        const Node right = all(all(same(args[0], receiver_), same(args[1], runtimeKey_)),
                               all(same(args[2], value_), same(args[3], site_)));
        wrong_ = any(wrong_, all(here, isnt(right)));
    }
    // The site of a definition has one entry, its first way, for the runtime's
    // definition fills no other.
    std::optional<bool> equal(Node a, Node b) override {
        if (defines() && site_ != 0) {
            for (int way = 1; way < BRONZE_ABI_IC_SET_WAYS; ++way) {
                const Node shape = field(site_, way * int64_t{BRONZE_ABI_IC_ENTRY_SIZE} + BRONZE_ABI_IC_SHAPE_OFFSET);
                if (a != shape && b != shape) continue;
                const auto other = constant(a == shape ? b : a);
                return other ? *other == 0 : false;
            }
        }
        return CompiledAccess::equal(a, b);
    }
    // The runtime's write, which is the standard's.
    bool helper(std::string_view name, const std::vector<Node>& args, Node here, Node&) override {
        if (name != (defines() ? "bronze_prop_define" : "bronze_prop_set") || args.size() != (defines() ? 4 : 5)) return false;
        defines() ? askedFor(args, here) : asked(name, args, here);
        wrong_ = any(wrong_, all(here, runtimes_));
        runtimes_ = any(runtimes_, here);
        return true;
    }
    // A setter entered with the receiver as `this` and the value.
    void entering(const std::vector<Node>& args, Node here, const std::vector<SymStore>&, Node& result) override {
        result = c_.make_var("set", 64);
        Node argument = c_.make_var("no_argument", 64);
        for (const Written& w : written_) {
            if (framed(w) && c_.width(w.value) == 64) argument = c_.make_ite(all(w.when, same(placeOf(w), args[4])), w.value, argument);
        }
        wrong_ = any(wrong_, all(here, any(setters_, isnt(all(same(args[2], receiver_), all(is(args[3], 1), same(argument, value_)))))));
        setters_ = any(setters_, here);
        code_ = args[0];
        env_ = args[1];
    }

    // Where slot `slot` of the receiver is, past its own slots in `block`.
    Node slotAt(Node slot, Node block) {
        static_assert(BRONZE_ABI_OBJ_SLOTS_OFFSET - (int{BRONZE_ABI_OBJ_OVERFLOW_SLOT} * 8 + 16) ==
                      BRONZE_ABI_HDR_BYTES - int{BRONZE_ABI_OBJ_OVERFLOW_SLOT} * 8);
        const Node base = c_.make_ite(below(slot, BRONZE_ABI_OBJ_OVERFLOW_SLOT), address_,
                                      plus(block, 0 - (uint64_t{BRONZE_ABI_OBJ_OVERFLOW_SLOT} * 8 + 16)));
        return plus(c_.make_binary(BVOp::Add, base, c_.make_binary(BVOp::Shl, slot, num(3), 64), 64), BRONZE_ABI_OBJ_SLOTS_OFFSET);
    }
    Node ownBlock() { return masked(overflow(), BRONZE_ABI_VALUE_PAYLOAD_MASK); }
    Node overflow() { return field(address_, BRONZE_ABI_OBJ_OVERFLOW_OFFSET); }
    Node plainObject(Node v) {
        const Node at = flipped(v, kObjectTag);
        return all(below(at, uint64_t{1} << kAddressBits),
                   is(field(at, 0, 32), (uint32_t{BRONZE_ABI_OBJ_FLAGS_PLAIN} << 16) | BRONZE_ABI_TAG_OBJECT));
    }

    Node site() { return site_ != 0 ? site_ : num(0); }
    // How often the site was answered from past its first way.
    Node counts(Node at) override {
        return any(same(at, plus(site(), BRONZE_ABI_IC_SET_PROMOTE_WORD * 8)), same(at, plus(site(), BRONZE_ABI_IC_SET_MEGA_COUNT_WORD * 8)));
    }

    void prove() {
        facts_ = bit(true);
        runtimes_ = setters_ = bit(false);
        receiver_ = OperatorWorld::ofShape(c_, shape_, "receiver", facts_);
        value_ = c_.make_var("value", 64);
        const Node numberBits = c_.make_binary(BVOp::Ule, value_, num(BRONZE_ABI_NUMBER_MAX_BITS), 1);
        facts_ = all(facts_, number_ ? numberBits : isnt(numberBits));
        runCode({value_}, listedDepths());
        const Node itself = isnt(any(runtimes_, setters_));
        never(all(runtimes_, setters_), "writes twice");
        if (!object_) {
            // Nothing else has a property to write.
            never(any(itself, setters_), "writes a value that is no object");
            return writes(bit(false), {});
        }
        if (case_.row == Case::kRowAnswers || (case_.row == Case::kRowAnswersNumbers && number_)) return stores(itself, rowWord());
        const bool setter = case_.depth && (*case_.depth & kAccessor) != 0;
        const bool stale = setter && *case_.depth != kAccessor && !case_.epochStands;
        if (case_.found() && case_.depth && !stale) {
            // The entry says what the write is, and so would the first way of
            // an add: the first proof has each do what the standard does, which
            // is one thing, so they do not both hold.
            Node holds = bit(true);
            for (const auto& [test, what] : addTests()) holds = all(holds, test);
            facts_ = all(facts_, isnt(holds));
            if (*case_.depth & kAccessor) return calls(itself, *case_.depth & ~kAccessor);
            if (*case_.depth == kNumbers) never(all(itself, bit(!number_)), "stores no Number where there are only Numbers");
            if (*case_.depth == kPlainObjects) never(all(itself, isnt(plainObject(value_))), "stores another value where there are only plain objects");
            return stores(itself, word_);
        }
        never(setters_, "calls a setter no cache names, or one that may be another by now");
        adds(itself);
    }

    void stores(Node itself, Node word) {
        never(setters_, "calls a setter where there is a value");
        const Node at = slotAt(masked(word, kSlotMask), ownBlock());
        writes(itself, {{at, value_, "the store"}});
        if (!number_) toldOf(itself, at, value_);
        // Asked of the runtime for no reason, no write would be its own.
        PathExplorer solver(c_, bit(true), 200000);
        if (!solver.impossible(all(facts_, itself))) ++write_proof_.answered;
        proof_.add(solver.stats());
    }

    // A setter `links` up, in the slot after its getter's.
    void calls(Node itself, uint32_t links) {
        never(itself, "stores where there is a setter");
        writes(bit(false), {});
        if (constant(setters_) == 0) throw Failure{"never calls the setter"};
        const Node setter = flipped(slotOf(holderOf(links), plus(masked(word_, kSlotMask), 1)), kObjectTag);
        const Node right = all(enterable(setter, 1), all(same(code_, field(setter, BRONZE_ABI_FN_CODE_OFFSET)),
                                                         same(env_, field(setter, BRONZE_ABI_FN_ENV_OFFSET))));
        never(all(setters_, isnt(right)), "calls something else than the setter");
        ++write_proof_.answered;
    }

    // No entry says what the write is: the first way's may be of the shape
    // it has once it is given the property (runtime/property_write.h
    // entryAdds), whose own node is then of this name, for the slot is.
    std::vector<std::pair<Node, const char*>> addTests() {
        const Node next = field(site(), BRONZE_ABI_IC_SHAPE_OFFSET);
        const Node slot = c_.make_zext(field(next, BRONZE_ABI_SHAPE_SLOTINDEX_OFFSET, 32), 32);
        const Node repr = field(next, BRONZE_ABI_SHAPE_REPR_OFFSET, 8);
        const Node takes = any(is(repr, BRONZE_ABI_SLOT_REPR_BOXED),
                               any(all(is(repr, BRONZE_ABI_SLOT_REPR_DOUBLE), bit(number_)),
                                   all(is(repr, BRONZE_ABI_SLOT_REPR_OBJECT), plainObject(value_))));
        return {
            {c_.make_binary(BVOp::Ugt, next, num(BRONZE_ABI_IC_SHAPE_ARRAY_METHOD), 1), "without a shape for it"},
            {same(field(next, BRONZE_ABI_SHAPE_PARENT_OFFSET), shapeWord_), "of a shape that is not the receiver's and one more"},
            {is(field(shapeWord_, BRONZE_ABI_SHAPE_DICT_OFFSET), 0), "to a dictionary"},
            {is(field(shapeWord_, BRONZE_ABI_SHAPE_USEDPROTO_OFFSET, 8), 0), "to a prototype, whose epoch has to move"},
            {is(field(next, BRONZE_ABI_SHAPE_ATTRS_OFFSET, 32), BRONZE_ABI_SHAPE_ATTRS_PLAIN_DATA), "of no plain property"},
            {is(field(next, BRONZE_ABI_SHAPE_REPR_GENERALIZED_OFFSET, 8), 0), "at a shape objects have left"},
            {takes, "of a value the slot does not take"},
            {same(field(site(), BRONZE_ABI_IC_EPOCH_OFFSET), tls(BRONZE_TLS_PROTO_EPOCH_OFF)), "a prototype may refuse by now"},
            {same(masked(field(site(), BRONZE_ABI_IC_SLOT_OFFSET), kSlotMask), slot), "of another name"},
        };
    }
    void adds(Node itself) {
        const Node next = field(site(), BRONZE_ABI_IC_SHAPE_OFFSET);
        const Node slot = c_.make_zext(field(next, BRONZE_ABI_SHAPE_SLOTINDEX_OFFSET, 32), 32);
        for (const auto& [test, what] : addTests()) never(all(itself, isnt(test)), std::string("adds ") + what);
        ++write_proof_.left;
        const Node inside = below(slot, BRONZE_ABI_OBJ_OVERFLOW_SLOT);
        const Node none = is(overflow(), BRONZE_ABI_UNDEFINED_BITS);
        facts_ = all(facts_, block_ ? isnt(none) : none);
        // Which is no object.
        static_assert((BRONZE_ABI_UNDEFINED_BITS ^ kObjectTag) >> kAddressBits != 0);
        if (!block_) facts_ = all(facts_, isnt(below(flipped(overflow(), kObjectTag), uint64_t{1} << kAddressBits)));
        const Expected shape{plus(address_, BRONZE_ABI_OBJ_SHAPE_OFFSET), next, "the shape"};
        if (block_) {
            // Past the object's own slots, the block it has holds the slot.
            const Node size = c_.make_zext(field(ownBlock(), BRONZE_ABI_HDR_SIZE_OFFSET, 32), 32);
            const Node end = plus(c_.make_binary(BVOp::Shl, slot, num(3), 64),
                                  uint64_t{BRONZE_ABI_HDR_BYTES} + 8 - uint64_t{BRONZE_ABI_OBJ_OVERFLOW_SLOT} * 8);
            const Node object = is(c_.make_extract(overflow(), 63, kAddressBits), BRONZE_ABI_TAG_OBJECT);
            never(all(itself, all(isnt(inside), isnt(all(object, c_.make_binary(BVOp::Ule, end, size, 1))))), "adds past the end of the slots");
            const Node at = slotAt(slot, ownBlock());
            writes(itself, {shape, {at, value_, "the value"}});
            if (!number_) toldOf(itself, at, value_);
            return;
        }
        // Or a new block of the thread's own memory is made for it, with
        // nothing in its other slots.
        constexpr uint64_t kSlots = 8, kBytes = BRONZE_ABI_HDR_BYTES + kSlots * 8;
        const Node cursor = tls(BRONZE_TLS_ALLOC_CURSOR_OFF);
        const Node block = plus(cursor, 8);
        const Node made = all(itself, isnt(inside));
        const Node after = plus(cursor, 8 + kBytes);
        never(all(made, isnt(below(slot, BRONZE_ABI_OBJ_OVERFLOW_SLOT + kSlots))), "adds past the end of a new block");
        never(all(made, isnt(c_.make_binary(BVOp::Ule, after, tls(BRONZE_TLS_ALLOC_LIMIT_OFF), 1))), "makes a block past the thread's memory");
        never(all(made, is(tls(BRONZE_TLS_GC_CELL_HEADER_OFF), 0)), "makes a block while the collector has none made here");
        // Addresses are below 2^48, where a tag begins.
        facts_ = all(facts_, below(cursor, (uint64_t{1} << kAddressBits) - 128));
        const Node boxed = c_.make_binary(BVOp::Or, block, num(kObjectTag), 64);
        const Node at = slotAt(slot, block);
        std::vector<Expected> fresh = {
            shape,
            {at, value_, "the value"},
            {num(kTlsBase + BRONZE_TLS_ALLOC_CURSOR_OFF), after, "the end of the block"},
            {cursor, c_.make_binary(BVOp::Or, tls(BRONZE_TLS_GC_CELL_HEADER_OFF), num(kBytes), 64), "the block's cell"},
            {block, num((kBytes << 32) | (uint64_t{BRONZE_ABI_OBJ_FLAGS_SLOT_BLOCK} << 16) | BRONZE_ABI_TAG_OBJECT), "the block's header"},
            {plus(address_, BRONZE_ABI_OBJ_OVERFLOW_OFFSET), boxed, "the block in the object"},
        };
        for (uint64_t k = 0; k < kSlots; ++k) {
            fresh.push_back({plus(block, BRONZE_ABI_HDR_BYTES + k * 8), num(BRONZE_ABI_UNDEFINED_BITS), "an empty slot"});
        }
        // One case at a time: in the object, and in a new block.
        const Node facts = facts_;
        facts_ = all(facts, inside);
        writes(itself, {shape, {at, value_, "the value"}});
        facts_ = all(facts, isnt(inside));
        writes(itself, fresh);
        toldOf(made, plus(address_, BRONZE_ABI_OBJ_OVERFLOW_OFFSET), boxed);
        facts_ = facts;
        if (!number_) toldOf(itself, at, value_);
    }

    bool number_;
    bool block_;
    WriteMode mode_;
    ReadProof& write_proof_;
    Node value_ = 0;
    Node runtimes_ = 0;  // when the runtime was asked to write
    Node setters_ = 0;   // when a setter was entered, and what code with what environment
    Node code_ = 0;
    Node env_ = 0;
};

}  // namespace

ReadProof proveCompiledWrite(const brass::Function& mir, size_t firstSourceParam, WriteMode mode) {
    ReadProof proof;
    std::vector<std::pair<size_t, WriteCase>> cases;
    for (size_t shape = 0; shape < OperatorWorld::kShapes; ++shape) {
        for (const WriteCase& one : casesOf(shape)) {
            // The one entry of a definition's site names a property that has its
            // value in the object: the first proof leaves no other.
            if (mode == WriteMode::Define && ((one.found() && one.entry != Case::kWay0) || one.entry == Case::kOtherKey ||
                                              (one.found() && (!one.depth || (*one.depth & kAccessor) != 0)))) {
                continue;
            }
            cases.emplace_back(shape, one);
        }
    }
    proveCases(cases.size(), proof, [&](size_t i, ReadProof& part) {
        CompiledWrite(mir, firstSourceParam, cases[i].first, cases[i].second, mode, part).run();
    });
    return proof;
}

}  // namespace bronze::check
