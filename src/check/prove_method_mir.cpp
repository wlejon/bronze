#include "check/prove_method_mir.h"

#include "check/compiled_code.h"

#include <string>
#include <vector>

namespace bronze::check {

using namespace compiled_property;

namespace {

constexpr uint32_t kWalk = 8;
constexpr uint32_t headerOf(uint32_t kind) { return (kind << 16) | BRONZE_ABI_TAG_OBJECT; }

struct MethodCase {
    size_t shape = OperatorWorld::kObjectShape;
    // Of an object: any kind but the three the code tells apart is `kOther`.
    enum Kind { kPlain, kFunction, kArray, kOther } kind = kOther;
    // Whether the thread's table has the entry of a plain object's shape and
    // the name, no way of the site being at that shape; and what it says.
    bool table = false;
    std::optional<uint32_t> depth = 0;  // none: any that is not listed
    bool stands = true;

    std::string name() const {
        if (shape != OperatorWorld::kObjectShape) return OperatorWorld::shapeName(shape);
        static constexpr const char* kKinds[] = {"a plain object", "a function", "an Array", "another object"};
        std::string s = kKinds[kind];
        if (!table) return s;
        return s + ", the table says " + (depth ? "depth " + std::to_string(*depth) : "something else") + (stands ? "" : ", of before");
    }
};

std::vector<uint32_t> listedDepths() {
    std::vector<uint32_t> all = {BRONZE_ABI_IC_DEPTH_ABSENT_FLAG};
    for (uint32_t links = 0; links <= kWalk; ++links) {
        all.push_back(links);
        all.push_back(links | BRONZE_ABI_IC_DEPTH_ACCESSOR_FLAG);
    }
    return all;
}

std::vector<MethodCase> methodCases() {
    std::vector<MethodCase> all;
    for (size_t shape = 0; shape < OperatorWorld::kShapes; ++shape) {
        if (shape != OperatorWorld::kObjectShape) all.push_back({.shape = shape});
    }
    for (const auto kind : {MethodCase::kPlain, MethodCase::kFunction, MethodCase::kArray, MethodCase::kOther}) all.push_back({.kind = kind});
    for (const bool stands : {true, false}) {
        for (const uint32_t depth : listedDepths()) all.push_back({.kind = MethodCase::kPlain, .table = true, .depth = depth, .stands = stands});
        all.push_back({.kind = MethodCase::kPlain, .table = true, .depth = std::nullopt, .stands = stands});
    }
    return all;
}

class CompiledMethodCall : CompiledCode {
public:
    CompiledMethodCall(const brass::Function& fn, size_t first, uint32_t argc, const MethodCase& one, ReadProof& proof)
        : CompiledCode(fn, first, proof), argc_(argc), case_(one), read_proof_(proof) {}

    void run() {
        try {
            prove();
        } catch (const Failure& f) {
            proof_.failure = f.what + " (" + case_.name() + ")";
        }
    }

private:
    bool object() const { return case_.shape == OperatorWorld::kObjectShape; }
    Node word(int32_t w) { return field(site_, w * 8); }
    Node now() { return tls(BRONZE_TLS_PROTO_EPOCH_OFF); }

    // -- where things are ------------------------------------------------------------
    std::optional<Node> loaded(Node base, int64_t offset, uint32_t bits) override {
        if (address_ != 0 && object() && base == address_ && offset == 0 && bits == 32) return header_;
        if (bits != 64 || !case_.table || row_ == 0 || base != row_) return std::nullopt;
        if (offset == BRONZE_ABI_IC_SHAPE_OFFSET) return shape_;
        if (offset == BRONZE_ABI_IC_SLOT_OFFSET) return word_;
        if (offset == BRONZE_ABI_MEGA_PROP_KEY_WORD * 8) return wide(name_);
        return std::nullopt;
    }
    std::optional<bool> equal(Node a, Node b) override {
        if (!case_.table || site_ == 0) return std::nullopt;
        for (int turn = 0; turn < 2; ++turn, std::swap(a, b)) {
            if (a == shape_ && (b == word(0) || b == word(BRONZE_ABI_METHOD_IC_WAY1_SHAPE_WORD))) return false;
            if (row_ != 0 && a == field(row_, BRONZE_ABI_IC_EPOCH_OFFSET) && b == now()) return case_.stands;
        }
        return std::nullopt;
    }
    // The site is where every road says it is; a code that read another's words
    // before would answer by what nothing is known of.
    void siteIs(Node site) {
        if (site_ != 0) return;
        site_ = site;
        siteSays();
    }
    void loadedAt(std::string_view symbol, int64_t, uint32_t, Node& value) override {
        if (symbol != "__bronze_key_map") return;
        name_ = value;
        if (case_.kind != MethodCase::kPlain || !object()) return;
        row_ = rowOfTable(shape_, wide(name_));
        if (case_.table) return;
        facts_ = all(facts_, isnt(all(same(field(row_, BRONZE_ABI_IC_SHAPE_OFFSET), shape_),
                                      same(field(row_, BRONZE_ABI_MEGA_PROP_KEY_WORD * 8), wide(name_)))));
    }

    // -- what is known ---------------------------------------------------------------
    // The arity word of a form that is entered: no slot, the direct bit, and
    // no more arguments wanted than there are.
    Node entersWith(Node arity) {
        return c_.make_binary(BVOp::Ule, c_.make_binary(BVOp::Xor, arity, num(BRONZE_ABI_METHOD_IC_DIRECT_ENTRY_BIT), 64), num(argc_), 1);
    }
    Node slotForm(Node arity) { return isnt(is(shifted(arity, BRONZE_ABI_METHOD_IC_SLOT_SHIFT), 0)); }
    Node slotHeld(Node holder, Node arity) {
        return slotOf(holder, plus(shifted(arity, BRONZE_ABI_METHOD_IC_SLOT_SHIFT), ~uint64_t{0}));
    }
    void callIs(Node when, int32_t code, int32_t env) { given(when, same(call_, entered(word(code), word(env), receiver_))); }

    // The site's contract, for the case's receiver.
    void siteSays() {
        const Node arity = word(BRONZE_ABI_METHOD_IC_ARITY_WORD);
        const Node exotic = isnt(is(masked(word(0), BRONZE_ABI_METHOD_IC_EXOTIC_BIT), 0));
        const Node kind = masked(shifted(word(0), BRONZE_ABI_METHOD_IC_KIND_SHIFT), 0xFFFFFFFFu >> BRONZE_ABI_METHOD_IC_KIND_SHIFT);
        const Node stands = same(word(BRONZE_ABI_METHOD_IC_EPOCH_WORD), now());
        if (!object()) {
            // PRIMITIVE: a slot of the intrinsic in the env word, at the shape
            // of the aux word.
            const Node ofKind = case_.shape == 0 ? num(BRONZE_ABI_METHOD_IC_KIND_NUMBER) : shifted(receiver_, kAddressBits);
            const Node holder = flipped(word(BRONZE_ABI_METHOD_IC_ENV_WORD), kObjectTag);
            const Node there = all(all(below(holder, uint64_t{1} << kAddressBits), is(field(holder, 0, 32), headerOf(BRONZE_ABI_OBJ_FLAGS_PLAIN))),
                                   same(field(holder, BRONZE_ABI_OBJ_SHAPE_OFFSET), word(BRONZE_ABI_METHOD_IC_AUX_WORD)));
            given(all(all(exotic, same(kind, ofKind)), all(slotForm(arity), there)), same(method_, slotHeld(holder, arity)));
            return;
        }
        // A shape is an address, never odd, and never 0.
        facts_ = all(facts_, all(is(masked(shape_, 7), 0), isnt(is(shape_, 0))));
        const Node here = same(word(0), shape_);
        if (case_.kind == MethodCase::kPlain) {
            const Node there = same(word(BRONZE_ABI_METHOD_IC_WAY1_SHAPE_WORD), shape_);
            if (case_.table) {
                facts_ = all(facts_, all(isnt(here), isnt(there)));
                return;
            }
            // DIRECT and SLOT, in either way.
            const Node arity1 = word(BRONZE_ABI_METHOD_IC_WAY1_ARITY_WORD);
            callIs(all(here, all(entersWith(arity), stands)), BRONZE_ABI_METHOD_IC_CODE_WORD, BRONZE_ABI_METHOD_IC_ENV_WORD);
            callIs(all(there, all(entersWith(arity1), same(word(BRONZE_ABI_METHOD_IC_WAY1_EPOCH_WORD), now()))),
                   BRONZE_ABI_METHOD_IC_WAY1_CODE_WORD, BRONZE_ABI_METHOD_IC_WAY1_ENV_WORD);
            given(all(here, slotForm(arity)), same(method_, slotHeld(address_, arity)));
            given(all(there, slotForm(arity1)), same(method_, slotHeld(address_, arity1)));
            return;
        }
        // SLOT, of a function's own properties.
        if (case_.kind == MethodCase::kFunction) given(all(here, slotForm(arity)), same(method_, slotHeld(address_, arity)));
        // EXOTIC: the kind, a word of the receiver, and but for an Array the
        // epoch; a function at the bare shape inherits from nothing else either.
        const Node flags = shifted(wide(header_), 16);
        const Node guard = c_.make_binary(BVOp::Add, address_, shifted(word(0), BRONZE_ABI_METHOD_IC_BOX_SHIFT), 64);
        const Node bareFunction = is(word(0), uint64_t{BRONZE_ABI_OBJ_SHAPE_OFFSET} << BRONZE_ABI_METHOD_IC_BOX_SHIFT |
                                              uint64_t{BRONZE_ABI_OBJ_FLAGS_FUNCTION} << BRONZE_ABI_METHOD_IC_KIND_SHIFT |
                                              BRONZE_ABI_METHOD_IC_EXOTIC_BIT);
        Node holds = all(all(exotic, same(kind, flags)), all(same(field(guard, 0), word(BRONZE_ABI_METHOD_IC_AUX_WORD)), entersWith(arity)));
        if (case_.kind != MethodCase::kArray) holds = all(holds, stands);
        holds = all(holds, any(isnt(bareFunction), is(field(address_, BRONZE_ABI_FN_PARENT_OFFSET), BRONZE_ABI_UNDEFINED_BITS)));
        callIs(holds, BRONZE_ABI_METHOD_IC_CODE_WORD, BRONZE_ABI_METHOD_IC_ENV_WORD);
    }

    // -- the calls ------------------------------------------------------------------
    void mustBe(Node here, Node a, Node b) { wrong_ = any(wrong_, all(here, isnt(same(a, coerce_width(c_, b, c_.width(a), false))))); }
    // `argc` arguments at `argv`: the source's, in order.
    void theArguments(Node argc, Node argv, Node here) {
        mustBe(here, argc, num(argc_));
        for (uint32_t k = 0; k < argc_; ++k) {
            Node held = c_.make_var("no_argument", 64);
            for (const Written& w : written_) {
                if (framed(w) && c_.width(w.value) == 64) held = c_.make_ite(all(w.when, same(placeOf(w), plus(argv, k * 8))), w.value, held);
            }
            mustBe(here, held, arguments_[k]);
        }
    }
    void called(Node here) {
        wrong_ = any(wrong_, all(here, calls_));
        calls_ = any(calls_, here);
    }
    // (receiver, name, argc, argv, site): of the stub and of the runtime.
    void asked(std::string_view, const std::vector<Node>& args, Node here) override {
        if (args.size() != 5) throw Failure{"calls a stub with something else than the call"};
        siteIs(args[4]);
        mustBe(here, args[0], receiver_);
        mustBe(here, args[1], name_);
        theArguments(args[2], args[3], here);
        mustBe(here, args[4], site_);
    }
    bool helper(std::string_view name, const std::vector<Node>& args, Node here, Node& result) override {
        if (name != "bronze_call_method") return false;
        asked(name, args, here);
        called(here);
        asks_ = any(asks_, here);
        result = call_;
        return true;
    }
    void entering(const std::vector<Node>& args, Node here, const std::vector<SymStore>&, Node& result) override {
        theArguments(args[3], args[4], here);
        called(here);
        result = entered(args[0], args[1], args[2]);
    }

    void prove() {
        calls_ = asks_ = bit(false);
        call_ = c_.make_var("call", 64);
        method_ = c_.make_var("method", 64);
        name_ = c_.make_var("no_name", 32);
        receiver_ = OperatorWorld::ofShape(c_, case_.shape, "receiver", facts_);
        if (object()) {
            address_ = flipped(receiver_, kObjectTag);
            shape_ = field(address_, BRONZE_ABI_OBJ_SHAPE_OFFSET);
            static constexpr uint32_t kKinds[] = {BRONZE_ABI_OBJ_FLAGS_PLAIN, BRONZE_ABI_OBJ_FLAGS_FUNCTION, BRONZE_ABI_OBJ_FLAGS_ARRAY};
            if (case_.kind != MethodCase::kOther) {
                header_ = num(headerOf(kKinds[case_.kind]), 32);
            } else {
                header_ = c_.make_concat(c_.make_var("kind", 16), num(BRONZE_ABI_TAG_OBJECT, 16));
                for (const uint32_t kind : kKinds) facts_ = all(facts_, isnt(is(header_, headerOf(kind))));
            }
            // However the code makes the address.
            facts_ = all(facts_, same(field(address_, 0, 32), header_));
        }
        // Call(F, V, args) of a function compiled code may enter is entering it.
        const Node fn = flipped(method_, kObjectTag);
        given(enterable(fn, argc_), same(call_, entered(field(fn, BRONZE_ABI_FN_CODE_OFFSET), field(fn, BRONZE_ABI_FN_ENV_OFFSET), receiver_)));
        if (case_.table) {
            const Node slot = c_.make_var("slot", 32);
            if (case_.depth) {
                word_ = c_.make_concat(num(*case_.depth, 32), slot);
                entryAnswers(receiver_, address_, shape_, word_, *case_.depth, case_.stands, method_);
            } else {
                const Node high = c_.make_var("depth", 32);
                word_ = c_.make_concat(high, slot);
                for (const uint32_t depth : listedDepths()) facts_ = all(facts_, isnt(is(high, depth)));
            }
        }
        std::vector<Node> args = {receiver_};
        for (uint32_t k = 0; k < argc_; ++k) {
            arguments_.push_back(c_.make_var("argument" + std::to_string(k), 64));
            args.push_back(arguments_.back());
        }
        const SymExecOutput out = execute(args);
        if (site_ == 0) throw Failure{"names no site"};
        never(isnt(calls_), "calls nothing");
        never(isnt(same(out.ret_val, call_)), "answers other than the standard");
        for (const Written& w : written_) {
            if (!framed(w)) never(all(w.when, isnt(countAt(placeOf(w)))), "writes something else than a count");
        }
        PathExplorer solver(c_, bit(true), 200000);
        if (!solver.impossible(all(facts_, isnt(asks_)))) ++read_proof_.answered;
        proof_.add(solver.stats());
    }
    // The site's count of the table's answers, and those the module keeps in
    // front of its sites.
    Node countAt(Node at) {
        if (at == plus(site_, BRONZE_ABI_METHOD_IC_MEGA_COUNT_WORD * 8)) return bit(true);
        const auto& n = c_.nodes()[at];
        const auto k = n.op == BVOp::Add ? constant(n.b) : std::nullopt;
        return bit(k && n.a == site_ && static_cast<int64_t>(*k) < 0);
    }

    uint32_t argc_;
    MethodCase case_;
    ReadProof& read_proof_;
    std::vector<Node> arguments_;
    Node receiver_ = 0;
    Node address_ = 0;  // of it, an object, with its header and shape
    Node header_ = 0;
    Node shape_ = 0;
    Node method_ = 0;  // what the standard's read of the name is
    Node call_ = 0;    // and what the call of that answers
    Node name_ = 0;    // the runtime's index of the name
    Node site_ = 0;    // the call's site
    Node row_ = 0;   // the table's row for the shape and the name
    Node word_ = 0;  // the slot word it has
    Node calls_ = 0;  // when something was called, and when it was the runtime
    Node asks_ = 0;
};

}  // namespace

ReadProof proveCompiledMethodCall(const brass::Function& mir, size_t firstSourceParam, uint32_t argc) {
    ReadProof proof;
    const std::vector<MethodCase> cases = methodCases();
    proveCases(cases.size(), proof, [&](size_t i, ReadProof& part) { CompiledMethodCall(mir, firstSourceParam, argc, cases[i], part).run(); });
    return proof;
}

}  // namespace bronze::check
