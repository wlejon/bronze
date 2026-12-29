#include "check/prove_literal_mir.h"

#include "check/compiled_code.h"

namespace bronze::check {

using namespace compiled_property;

namespace {

class CompiledLiteral : CompiledCode {
public:
    CompiledLiteral(const brass::Function& fn, size_t first, const std::vector<uint32_t>& keys, uint32_t inlineSlots, uint32_t literal,
                    const std::vector<uint32_t>& numberKeys, LiteralProof& proof)
        : CompiledCode(fn, first, proof), keys_(keys), inlineSlots_(inlineSlots), literal_(literal), numberKeys_(numberKeys), made_(proof) {}

    void run() {
        try {
            prove();
        } catch (const Failure& f) {
            proof_.failure = f.what;
        }
    }

private:
    void addressed(std::string_view symbol, Node at) override {
        if (symbol == "__bronze_literal_shapes") literals_ = at;
    }
    void loadedAt(std::string_view symbol, int64_t offset, uint32_t bits, Node& value) override {
        if (symbol == "__bronze_key_map" && bits == 32) names_[offset] = value;
    }
    void asked(std::string_view, const std::vector<Node>&, Node) override {}
    void entering(const std::vector<Node>&, Node here, const std::vector<SymStore>&, Node& result) override {
        stray_ = any(stray_, here);
        strayNames_ = "a function of the program's";
        result = num(0);
    }

    // Which positions have a key whose slot may take Numbers only.
    uint64_t numbers() const {
        uint64_t all = 0;
        for (size_t i = 0; i < keys_.size(); ++i) {
            if (std::find(numberKeys_.begin(), numberKeys_.end(), keys_[i]) != numberKeys_.end()) all |= uint64_t{1} << i;
        }
        return all;
    }
    Node cache() { return plus(literals_, uint64_t{literal_} * 16); }

    // (cache, inline slots, count, argv, numbers), `argv` the values and then the names.
    bool helper(std::string_view name, const std::vector<Node>& args, Node here, Node& result) override {
        if (name != "bronze_object_literal" || args.size() != 5) return false;
        const auto argv = constant(args[3]);
        if (!argv || literals_ == 0) return false;
        Node right = all(all(same(args[0], cache()), is(args[1], inlineSlots_)), all(is(args[2], keys_.size()), is(args[4], numbers())));
        for (size_t i = 0; i < 2 * keys_.size(); ++i) {
            const auto name_at = i < keys_.size() ? names_.end() : names_.find(int64_t{keys_[i - keys_.size()]} * 4);
            if (i >= keys_.size() && name_at == names_.end()) return false;
            const Node want = i < keys_.size() ? values_[i] : wide(name_at->second);
            Node held = c_.make_var("nothing", 64);
            for (const Written& w : written_) {
                if (framed(w) && c_.width(w.value) == 64 && constant(placeOf(w)) == *argv + i * 8) held = c_.make_ite(w.when, w.value, held);
            }
            right = all(right, same(held, want));
        }
        wrong_ = any(wrong_, all(here, any(asks_, isnt(right))));
        asks_ = any(asks_, here);
        result = c_.make_var("runtimes", 64);
        answer_ = result;
        return true;
    }

    void prove() {
        asks_ = bit(false);
        std::vector<Node> args;
        for (size_t i = 0; i < keys_.size(); ++i) args.push_back(values_.emplace_back(c_.make_var("value" + std::to_string(i), 64)));
        // Addresses are below 2^48, where a tag begins.
        const Node cursor = tls(BRONZE_TLS_ALLOC_CURSOR_OFF);
        facts_ = below(cursor, (uint64_t{1} << kAddressBits) - 4096);
        const SymExecOutput out = execute(args);
        if (literals_ == 0) throw Failure{"never looks for the literal's shape"};
        const Node made = isnt(asks_);
        if (answer_ != 0) never(all(asks_, isnt(same(out.ret_val, answer_))), "answers other than the runtime");

        const uint32_t slots = inlineSlots_ == 0 ? BRONZE_ABI_OBJ_INLINE_SLOTS : inlineSlots_;
        const uint64_t bytes = BRONZE_ABI_OBJ_SLOTS_OFFSET + uint64_t{slots} * 8;
        const Node object = plus(cursor, 8), after = plus(cursor, 8 + bytes);
        const Node root = field(cache(), 0), shape = field(cache(), 8);
        const Node roots = tls(inlineSlots_ == 0 ? BRONZE_TLS_PLAIN_SHAPE_OFF : BRONZE_TLS_PLAIN_SHAPES_OFF + 8 * int64_t{inlineSlots_});
        never(all(made, is(root, 0)), "makes an object before there is a shape for it");
        never(all(made, isnt(same(root, roots))), "makes an object of another realm's shape");
        never(all(made, isnt(c_.make_binary(BVOp::Ule, after, tls(BRONZE_TLS_ALLOC_LIMIT_OFF), 1))), "makes an object past the thread's memory");
        for (size_t i = 0; i < keys_.size(); ++i) {
            if ((numbers() >> i & 1) == 0) continue;
            const Node only = isnt(is(masked(field(shape, BRONZE_ABI_SHAPE_DOUBLESLOTS_OFFSET), uint64_t{1} << i), 0));
            const Node number = c_.make_binary(BVOp::Ule, values_[i], num(BRONZE_ABI_NUMBER_MAX_BITS), 1);
            never(all(made, all(only, isnt(number))), "stores no Number where there are only Numbers");
        }

        std::vector<Expected> words = {
            {num(kTlsBase + BRONZE_TLS_ALLOC_CURSOR_OFF), after, "the end of the object"},
            {cursor, c_.make_binary(BVOp::Or, tls(BRONZE_TLS_GC_CELL_HEADER_OFF), num(bytes), 64), "the object's cell"},
            {object, num((bytes << 32) | (uint64_t{BRONZE_ABI_OBJ_FLAGS_PLAIN} << 16) | BRONZE_ABI_TAG_OBJECT), "the object's header"},
            {plus(object, BRONZE_ABI_OBJ_SHAPE_OFFSET), shape, "the shape"},
            {plus(object, BRONZE_ABI_OBJ_OVERFLOW_OFFSET), num(BRONZE_ABI_UNDEFINED_BITS), "the empty block of slots"},
        };
        for (uint32_t i = 0; i < slots; ++i) {
            words.push_back({plus(object, BRONZE_ABI_OBJ_SLOTS_OFFSET + uint64_t{i} * 8),
                             i < values_.size() ? values_[i] : num(BRONZE_ABI_UNDEFINED_BITS), i < values_.size() ? "a value" : "an empty slot"});
        }
        // What each word is in the end: a slot is made empty first.
        std::vector<Node> held(words.size()), written(words.size(), bit(false));
        for (Node& h : held) h = c_.make_var("before", 64);
        for (const Written& w : written_) {
            if (framed(w)) continue;
            never(all(w.when, asks_), "writes before it asks the runtime");
            const size_t k = wordAt(words, placeOf(w));
            if (k == words.size() || c_.width(w.value) != 64) throw Failure{"writes something that is not the object's"};
            held[k] = c_.make_ite(w.when, w.value, held[k]);
            written[k] = any(written[k], w.when);
        }
        for (size_t k = 0; k < words.size(); ++k) {
            never(all(made, isnt(all(written[k], same(held[k], words[k].value)))), std::string("leaves something else as ") + words[k].what);
        }
        never(all(made, isnt(same(out.ret_val, c_.make_binary(BVOp::Or, object, num(kObjectTag), 64)))), "answers something else than the object");
        PathExplorer solver(c_, bit(true), 200000);
        made_.makes = !solver.impossible(all(facts_, made));
        proof_.add(solver.stats());
    }

    size_t wordAt(const std::vector<Expected>& words, Node at) {
        for (size_t k = 0; k < words.size(); ++k) {
            if (words[k].at == at) return k;
        }
        for (size_t k = 0; k < words.size(); ++k) {
            PathExplorer solver(c_, bit(true), 200000);
            const bool same_ = solver.impossible(all(facts_, isnt(same(words[k].at, at))));
            proof_.add(solver.stats());
            if (same_) return k;
        }
        return words.size();
    }

    const std::vector<uint32_t>& keys_;
    uint32_t inlineSlots_;
    uint32_t literal_;
    const std::vector<uint32_t>& numberKeys_;
    LiteralProof& made_;
    std::vector<Node> values_;
    std::map<int64_t, Node> names_;  // the module's names, by where they are kept
    Node literals_ = 0;
    Node asks_ = 0;
    Node answer_ = 0;
};

}  // namespace

LiteralProof proveCompiledLiteral(const brass::Function& mir, size_t firstSourceParam, const std::vector<uint32_t>& keys,
                                  uint32_t inlineSlots, uint32_t literal, const std::vector<uint32_t>& numberKeys) {
    LiteralProof proof;
    CompiledLiteral(mir, firstSourceParam, keys, inlineSlots, literal, numberKeys, proof).run();
    proof.proven = proof.failure.empty();
    return proof;
}

}  // namespace bronze::check
