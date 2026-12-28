#include "check/prove_super_mir.h"

#include "check/compiled_code.h"

#include <string>
#include <vector>

namespace bronze::check {

using namespace compiled_property;

namespace {

constexpr uint32_t kAccessor = BRONZE_ABI_IC_DEPTH_ACCESSOR_FLAG;
constexpr uint32_t kWalk = 8;

struct SuperCase {
    size_t shape = OperatorWorld::kObjectShape;  // of the home object's prototype
    bool plain = false;
    // Who speaks of its shape and the name.
    enum Source { kCell, kTable, kNobody } source = kNobody;
    std::optional<uint32_t> depth = 0;  // none: any that is not listed
    bool stands = true;

    std::string name() const {
        std::string s = plain ? "a plain object" : OperatorWorld::shapeName(shape);
        if (source == kNobody) return s;
        s += source == kCell ? ", the cell says " : ", the table says ";
        return s + (depth ? "depth " + std::to_string(*depth) : "something else") + (stands ? "" : ", of before");
    }
};

std::vector<uint32_t> listedDepths() {
    std::vector<uint32_t> all = {BRONZE_ABI_IC_DEPTH_ABSENT_FLAG};
    for (uint32_t links = 0; links <= kWalk; ++links) {
        all.push_back(links);
        all.push_back(links | kAccessor);
    }
    return all;
}

std::vector<SuperCase> superCases(SuperUse use) {
    std::vector<SuperCase> all;
    if (use != SuperUse::Read) return {SuperCase{}};
    for (size_t shape = 0; shape < OperatorWorld::kShapes; ++shape) all.push_back({.shape = shape});
    all.push_back({.plain = true});
    for (const auto source : {SuperCase::kCell, SuperCase::kTable}) {
        for (const bool stands : {true, false}) {
            for (const uint32_t depth : listedDepths()) all.push_back({.plain = true, .source = source, .depth = depth, .stands = stands});
            all.push_back({.plain = true, .source = source, .depth = std::nullopt, .stands = stands});
        }
    }
    return all;
}

class CompiledSuper : CompiledCode {
public:
    CompiledSuper(const brass::Function& fn, size_t first, SuperUse use, bool strict, const SuperCase& one, ReadProof& proof)
        : CompiledCode(fn, first, proof), use_(use), strict_(strict), case_(one), read_proof_(proof) {}

    void run() {
        try {
            prove();
        } catch (const Failure& f) {
            proof_.failure = f.what + " (" + case_.name() + ")";
        }
    }

private:
    bool speaks() const { return case_.source != SuperCase::kNobody; }

    std::optional<Node> loaded(Node base, int64_t offset, uint32_t bits) override {
        if (address_ == 0) return std::nullopt;
        if (base == address_ && offset == 0 && bits == 32) return header_;
        if (bits != 64) return std::nullopt;
        if (case_.source == SuperCase::kCell && cell_ != 0 && base == cell_) {
            if (offset == 0) return shape_;
            if (offset == 8) return word_;
        }
        if (case_.source == SuperCase::kTable && row_ != 0 && base == row_) {
            if (offset == BRONZE_ABI_IC_SHAPE_OFFSET) return shape_;
            if (offset == BRONZE_ABI_IC_SLOT_OFFSET) return word_;
            if (offset == BRONZE_ABI_MEGA_PROP_KEY_WORD * 8) return wide(name_);
        }
        return std::nullopt;
    }
    std::optional<bool> equal(Node a, Node b) override {
        // A cell is a word of the module's.
        if (cell_ != 0 && a == cell_ && constant(b) == 0) return false;
        if (cell_ != 0 && shape_ != 0 && case_.source != SuperCase::kCell) {
            const Node held = field(cell_, 0);
            if ((a == held && b == shape_) || (a == shape_ && b == held)) return false;
        }
        if (!speaks()) return std::nullopt;
        const Node now = tls(BRONZE_TLS_PROTO_EPOCH_OFF);
        const Node since = case_.source == SuperCase::kCell ? (cell_ != 0 ? field(cell_, 16) : 0)
                                                            : (row_ != 0 ? field(row_, BRONZE_ABI_IC_EPOCH_OFFSET) : 0);
        if (since != 0 && ((a == since && b == now) || (a == now && b == since))) return case_.stands;
        return std::nullopt;
    }
    // The name's key, by which the table's row is found.
    void loadedAt(std::string_view symbol, int64_t, uint32_t, Node& value) override {
        if (symbol != "__bronze_key_map") return;
        name_ = value;
        if (use_ != SuperUse::Read || !case_.plain) return;
        row_ = rowOfTable(shape_, wide(name_));
        if (speaks()) return;
        facts_ = all(facts_, isnt(all(same(field(row_, BRONZE_ABI_IC_SHAPE_OFFSET), shape_),
                                      same(field(row_, BRONZE_ABI_MEGA_PROP_KEY_WORD * 8), wide(name_)))));
    }

    // -- the calls ------------------------------------------------------------------
    void mustBe(Node here, Node a, Node b) { wrong_ = any(wrong_, all(here, isnt(same(a, coerce_width(c_, b, c_.width(a), false))))); }
    // The prototype, the name, `this` and the read's cell.
    void asked(std::string_view, const std::vector<Node>& args, Node here) override {
        if (args.size() != 4 || use_ != SuperUse::Read) throw Failure{"calls a stub with something else than the read"};
        mustBe(here, args[0], base_);
        mustBe(here, args[1], name_);
        mustBe(here, args[2], this_);
        if (cell_ != 0) throw Failure{"names two cells"};
        cell_ = args[3];
    }
    bool helper(std::string_view name, const std::vector<Node>& args, Node here, Node& result) override {
        // 13.3.7.3 MakeSuperPropertyReference: 3. Let baseValue be ?
        // env.GetSuperBase(), the home object's [[GetPrototypeOf]].
        if (name == "bronze_get_prototype_of" && args.size() == 1) {
            wrong_ = any(wrong_, all(here, any(based_, asks_)));
            based_ = any(based_, here);
            result = base_;
            return true;
        }
        static constexpr const char* kAsks[] = {"bronze_super_get", "bronze_super_set", "bronze_super_elem_get", "bronze_super_elem_set"};
        if (name != kAsks[static_cast<int>(use_)]) return false;
        std::vector<Node> want = {base_, use_ == SuperUse::Read || use_ == SuperUse::Write ? name_ : key_, this_};
        if (use_ == SuperUse::Write || use_ == SuperUse::ComputedWrite) {
            want.push_back(value_);
            want.push_back(num(strict_ ? 1 : 0));
        }
        if (args.size() != want.size()) return false;
        for (size_t i = 0; i < want.size(); ++i) mustBe(here, args[i], want[i]);
        // After the prototype, and once.
        wrong_ = any(wrong_, all(here, any(asks_, isnt(based_))));
        asks_ = any(asks_, here);
        result = read_;
        return true;
    }
    void entering(const std::vector<Node>&, Node here, const std::vector<SymStore>&, Node& result) override {
        stray_ = any(stray_, here);
        strayNames_ = "a function of the program's";
        result = num(0);
    }

    void prove() {
        based_ = asks_ = bit(false);
        this_ = c_.make_var("this", 64);
        key_ = c_.make_var("key", 64);
        value_ = c_.make_var("value", 64);
        read_ = c_.make_var("read", 64);
        name_ = c_.make_var("no_name", 32);
        base_ = OperatorWorld::ofShape(c_, case_.shape, "base", facts_);
        if (case_.shape == OperatorWorld::kObjectShape) {
            address_ = flipped(base_, kObjectTag);
            shape_ = field(address_, BRONZE_ABI_OBJ_SHAPE_OFFSET);
            constexpr uint32_t kPlainHeader = (uint32_t{BRONZE_ABI_OBJ_FLAGS_PLAIN} << 16) | BRONZE_ABI_TAG_OBJECT;
            header_ = case_.plain ? num(kPlainHeader, 32) : c_.make_var("header", 32);
            if (!case_.plain) facts_ = all(facts_, isnt(is(header_, kPlainHeader)));
        }
        if (speaks()) {
            const Node slot = c_.make_var("slot", 32);
            if (case_.depth) {
                word_ = c_.make_concat(num(*case_.depth, 32), slot);
                entryAnswers(this_, address_, shape_, word_, *case_.depth, case_.stands, read_);
            } else {
                const Node high = c_.make_var("depth", 32);
                word_ = c_.make_concat(high, slot);
                for (const uint32_t depth : listedDepths()) facts_ = all(facts_, isnt(is(high, depth)));
            }
        }
        std::vector<Node> args = {this_};
        if (use_ == SuperUse::ComputedRead || use_ == SuperUse::ComputedWrite) args.push_back(key_);
        if (use_ == SuperUse::Write || use_ == SuperUse::ComputedWrite) args.push_back(value_);
        const SymExecOutput out = execute(args);
        never(isnt(based_), "does not ask for the home object's prototype");
        writesOnlyItsCell();
        if (use_ == SuperUse::Read || use_ == SuperUse::ComputedRead) {
            never(isnt(same(out.ret_val, read_)), "answers other than the standard");
        } else {
            never(isnt(asks_), "does not write");
        }
        PathExplorer solver(c_, bit(true), 200000);
        if (!solver.impossible(all(facts_, isnt(asks_)))) ++read_proof_.answered;
        proof_.add(solver.stats());
    }

    // The table's entry, all three words of it, or a shape there is none of.
    void writesOnlyItsCell() {
        const Node entry[] = {shape_, word_, case_.source == SuperCase::kTable && row_ != 0 ? field(row_, BRONZE_ABI_IC_EPOCH_OFFSET) : 0};
        Node latched[3] = {bit(false), bit(false), bit(false)};
        for (const Written& w : written_) {
            if (framed(w)) continue;
            Node known = bit(false);
            if (cell_ != 0 && c_.width(w.value) == 64) {
                known = all(same(placeOf(w), cell_), is(w.value, 0));
                for (int k = 0; case_.source == SuperCase::kTable && k < 3; ++k) {
                    const Node one = all(same(placeOf(w), plus(cell_, k * 8)), same(w.value, entry[k]));
                    known = any(known, one);
                    latched[k] = any(latched[k], all(w.when, one));
                }
            }
            never(all(w.when, isnt(known)), "writes something else than its cell");
        }
        never(isnt(all(same(latched[0], latched[1]), same(latched[0], latched[2]))), "leaves a cell of two entries");
    }

    SuperUse use_;
    bool strict_;
    SuperCase case_;
    ReadProof& read_proof_;
    Node this_ = 0;
    Node key_ = 0;
    Node value_ = 0;
    Node read_ = 0;     // what the standard's read is
    Node base_ = 0;     // the home object's prototype
    Node address_ = 0;  // of it, an object, with its header and shape
    Node header_ = 0;
    Node shape_ = 0;
    Node name_ = 0;  // the runtime's index of the name
    Node cell_ = 0;
    Node row_ = 0;   // the table's row for the shape and the name
    Node word_ = 0;  // the slot word of who speaks
    Node based_ = 0;  // when the prototype was asked for, and the runtime
    Node asks_ = 0;
};

}  // namespace

ReadProof proveCompiledSuper(const brass::Function& mir, size_t firstSourceParam, SuperUse use, bool strict) {
    ReadProof proof;
    if (firstSourceParam == 0) {
        proof.failure = "the method has no `this`";
        return proof;
    }
    const std::vector<SuperCase> cases = superCases(use);
    proveCases(cases.size(), proof, [&](size_t i, ReadProof& part) {
        CompiledSuper(mir, firstSourceParam - 1, use, strict, cases[i], part).run();
    });
    return proof;
}

}  // namespace bronze::check
