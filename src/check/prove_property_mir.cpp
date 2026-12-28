// A compiled read of a named property against the standard's:
// prove_property_read.h's second proof.

#include "check/property_mir_world.h"
#include "check/prove_property_read.h"

namespace bronze::check {

using namespace compiled_property;

namespace {

std::vector<uint32_t> listedDepths() {
    std::vector<uint32_t> all = {BRONZE_ABI_IC_DEPTH_ABSENT_FLAG};
    for (uint32_t links = 0; links <= kWalk; ++links) {
        all.push_back(links);
        all.push_back(links | BRONZE_ABI_IC_DEPTH_ACCESSOR_FLAG);
    }
    return all;
}

std::vector<Case> casesOf(size_t shape) {
    if (shape != OperatorWorld::kObjectShape && shape != OperatorWorld::kStringShape) return {Case{}};
    const bool object = shape == OperatorWorld::kObjectShape;
    std::vector<Case> all;
    if (object) all.push_back({.row = Case::kRowAnswers});
    else all.push_back({.entry = Case::kNoShape});
    for (const Case::Row row : {Case::kRowOfAnotherShape, Case::kRowOfAnotherKind}) {
        // A String is no receiver of the packed row's.
        if (!object && row == Case::kRowOfAnotherKind) break;
        for (const int none : {Case::kNothing, Case::kOtherKey}) all.push_back({.entry = none, .row = row});
        for (int entry = Case::kWay0; entry <= Case::kTable; ++entry) {
            for (const bool stands : {true, false}) {
                for (const uint32_t depth : listedDepths()) {
                    // What a String has itself no entry says.
                    if (!object && (depth & ~BRONZE_ABI_IC_DEPTH_ACCESSOR_FLAG) == 0) continue;
                    all.push_back({entry, depth, stands, row});
                }
                all.push_back({entry, std::nullopt, stands, row});
            }
        }
    }
    return all;
}

class CompiledRead : CompiledAccess {
public:
    CompiledRead(const brass::Function& fn, size_t first, size_t shape, const Case& one, ReadKey key, ReadProof& proof)
        : CompiledAccess(fn, first, shape, one, BRONZE_ABI_IC_WAYS, 0, proof), key_(key), read_proof_(proof) {}

    void run() {
        try {
            prove();
        } catch (const Failure& f) {
            proof_.failure = f.what + " (" + OperatorWorld::shapeName(shape_) + ", " + case_.name() + ")";
        }
    }

private:
    void readIs(Node when, Node value) { given(when, same(read_, value)); }

    // What the first proof shows of the case's entry: the read answers as it says.
    void entrySays() {
        if (!case_.found() || !case_.depth) return;
        const uint32_t links = *case_.depth & ~BRONZE_ABI_IC_DEPTH_ACCESSOR_FLAG;
        const bool absent = *case_.depth == BRONZE_ABI_IC_DEPTH_ABSENT_FLAG;
        if ((absent || links > 0) && !case_.epochStands) return;
        if (absent) return readIs(bit(true), num(BRONZE_ABI_UNDEFINED_BITS));
        const Node held = slotOf(holderOf(links), masked(word_, kSlotMask));
        if (*case_.depth == links) return readIs(bit(true), held);
        readIs(is(held, BRONZE_ABI_UNDEFINED_BITS), num(BRONZE_ABI_UNDEFINED_BITS));
        // The read is a call of the getter on the receiver, which is entering
        // its code with its environment.
        const Node fn = flipped(held, kObjectTag);
        readIs(enterable(fn, 0), entered(field(fn, BRONZE_ABI_FN_CODE_OFFSET), field(fn, BRONZE_ABI_FN_ENV_OFFSET), receiver_));
    }

    // `length` of an Array, of a String and of a typed array whose prototypes
    // are as they were made is the count their headers hold.
    void lengthSays() {
        const auto number = [&](int64_t offset) {
            return c_.make_unary(BVOp::SiToFp, c_.make_zext(field(address_, offset, 32), 32), 64);
        };
        if (!object_) return readIs(bit(true), number(BRONZE_ABI_STRING_LENGTH_OFFSET));
        const Node header = field(address_, 0, 32);
        readIs(is(header, (uint32_t{BRONZE_ABI_OBJ_FLAGS_ARRAY} << 16) | BRONZE_ABI_TAG_OBJECT), number(BRONZE_ABI_ARRAY_LENGTH_OFFSET));
        const Node latch = tls(BRONZE_TLS_TA_LENGTH_TBL_OFF);
        const Node kind = c_.make_zext(field(address_, BRONZE_ABI_TA_KIND_OFFSET, 32), 32);
        const Node of = c_.make_binary(BVOp::Add, latch, c_.make_binary(BVOp::Shl, kind, num(3), 64), 64);
        const Node pristine = all(same(shapeWord_, field(of, BRONZE_ABI_TA_LENGTH_TBL_SHAPES_OFFSET)),
                                  same(field(latch, BRONZE_ABI_TA_LENGTH_TBL_EPOCH_OFFSET), tls(BRONZE_TLS_PROTO_EPOCH_OFF)));
        readIs(all(is(header, (uint32_t{BRONZE_ABI_OBJ_FLAGS_TYPED_ARRAY} << 16) | BRONZE_ABI_TAG_OBJECT), pristine),
               number(BRONZE_ABI_TA_LENGTH_OFFSET));
    }

    // The object, the key and the site, whichever answers.
    void asked(std::string_view, const std::vector<Node>& args, Node here) override {
        if (args.size() != 3) return;
        siteIs(args[2]);
        wrong_ = any(wrong_, all(here, isnt(all(same(args[0], receiver_), all(same(args[1], runtimeKey_), same(args[2], site_))))));
    }
    bool helper(std::string_view name, const std::vector<Node>& args, Node here, Node& result) override {
        if (name != "bronze_prop_get" || args.size() != 3) return false;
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
        facts_ = bit(true);
        receiver_ = OperatorWorld::ofShape(c_, shape_, "receiver", facts_);
        read_ = c_.make_var("read", 64);
        const SymExecOutput out = runCode({}, listedDepths());
        for (const Stored& s : stores_) never(s.when, "writes memory");
        if (cached()) {
            // `length` of an Array or a String is no entry's.
            if (key_ == ReadKey::Length) lengthSays();
            if (case_.row == Case::kRowAnswers) readIs(bit(true), slotOf(address_, masked(rowWord(), kSlotMask)));
            else entrySays();
        }
        never(isnt(same(out.ret_val, read_)), "answers other than the standard");
        if (out.ret_val != read_) ++read_proof_.answered;
    }

    ReadKey key_;
    ReadProof& read_proof_;
    Node read_ = 0;  // what the standard's read of the receiver is
};

}  // namespace

ReadProof proveCompiledRead(const brass::Function& mir, size_t firstSourceParam, ReadKey key) {
    ReadProof proof;
    std::vector<std::pair<size_t, Case>> cases;
    for (size_t shape = 0; shape < OperatorWorld::kShapes; ++shape) {
        for (const Case& one : casesOf(shape)) cases.emplace_back(shape, one);
    }
    proveCases(cases.size(), proof, [&](size_t i, ReadProof& part) {
        CompiledRead(mir, firstSourceParam, cases[i].first, cases[i].second, key, part).run();
    });
    return proof;
}

}  // namespace bronze::check
