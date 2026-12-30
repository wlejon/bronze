#include "check/js_import.h"

#include "il/feedback_site.h"

#include <bit>
#include <charconv>
#include <cstdint>
#include <set>
#include <unordered_map>
#include <utility>

namespace bronze::check {

namespace {

struct NotRead {
    std::string why;
};

struct Form {
    std::string_view atom;
    std::vector<Form> items;

    const Form& at(size_t i) const {
        if (i >= items.size()) throw NotRead{"a form that is too short"};
        return items[i];
    }
};

class Reader {
public:
    explicit Reader(std::string_view text) : text_(text) {}
    bool atEnd() {
        while (i_ < text_.size() && (text_[i_] == ' ' || text_[i_] == '\n' || text_[i_] == '\r')) ++i_;
        return i_ >= text_.size();
    }
    Form form() {
        if (atEnd()) throw NotRead{"the text ends too soon"};
        Form f;
        if (text_[i_] != '(') {
            const size_t from = i_;
            while (i_ < text_.size() && std::string_view(" \n\r()").find(text_[i_]) == std::string_view::npos) ++i_;
            f.atom = text_.substr(from, i_ - from);
            if (f.atom.empty()) throw NotRead{"a list that ends without a beginning"};
            return f;
        }
        ++i_;
        while (!atEnd() && text_[i_] != ')') f.items.push_back(form());
        if (atEnd()) throw NotRead{"the text ends too soon"};
        ++i_;
        return f;
    }

private:
    std::string_view text_;
    size_t i_ = 0;
};

template <class T>
T number(std::string_view s) {
    T n{};
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), n);
    if (ec != std::errc{} || end != s.data() + s.size()) throw NotRead{"no number: " + std::string(s)};
    return n;
}

// As js_export.cpp writes text: UTF-16 to the compiler's UTF-8.
std::string text(std::string_view s) {
    if (s.empty() || s[0] != '\'' || s.size() % 4 != 1) throw NotRead{"no text: " + std::string(s)};
    std::vector<uint32_t> units;
    for (size_t i = 1; i < s.size(); i += 4) {
        uint32_t u = 0;
        const auto [end, ec] = std::from_chars(s.data() + i, s.data() + i + 4, u, 16);
        if (ec != std::errc{} || end != s.data() + i + 4) throw NotRead{"no text: " + std::string(s)};
        units.push_back(u);
    }
    std::string out;
    for (size_t i = 0; i < units.size(); ++i) {
        uint32_t c = units[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < units.size() && units[i + 1] >= 0xDC00 && units[i + 1] < 0xE000) {
            c = 0x10000 + ((c - 0xD800) << 10) + (units[++i] - 0xDC00);
        }
        const auto rest = [&](int shift) { out += static_cast<char>(0x80 | ((c >> shift) & 63)); };
        if (c < 0x80) {
            out += static_cast<char>(c);
        } else if (c < 0x800) {
            out += static_cast<char>(0xC0 | (c >> 6));
            rest(0);
        } else if (c < 0x10000) {
            out += static_cast<char>(0xE0 | (c >> 12));
            rest(6), rest(0);
        } else {
            out += static_cast<char>(0xF0 | (c >> 18));
            rest(12), rest(6), rest(0);
        }
    }
    return out;
}

il::Type typeNamed(std::string_view s) {
    for (const il::Type t : {il::Type::Void, il::Type::Bool, il::Type::I32, il::Type::F64, il::Type::Str, il::Type::Dynamic}) {
        if (s == il::typeName(t)) return t;
    }
    throw NotRead{"no type: " + std::string(s)};
}

il::Op opNamed(std::string_view s) {
    static const std::unordered_map<std::string_view, il::Op> all = [] {
        std::unordered_map<std::string_view, il::Op> m;
        for (int i = 0; i <= static_cast<int>(il::Op::ArrayPop); ++i) m.emplace(il::opName(static_cast<il::Op>(i)), static_cast<il::Op>(i));
        return m;
    }();
    const auto found = all.find(s);
    if (found == all.end()) throw NotRead{"no instruction: " + std::string(s)};
    return found->second;
}

class Import {
public:
    explicit Import(il::Module& module) : module_(module) {
        for (uint32_t i = 0; i < module.keyConstants.size(); ++i) keys_.emplace(module.keyConstants[i], i);
        for (uint32_t i = 0; i < module.functions.size(); ++i) {
            if (module.functions[i].isExternal) externals_.emplace(module.functions[i].name, i);
            for (const il::Block& b : module.functions[i].blocks) {
                for (const il::Instruction& in : b.instructions) {
                    if (in.op == il::Op::TemplateCached) templates_.emplace(in.immI32, in.span);
                }
            }
        }
    }

    void function(const Form& f) {
        if (f.at(0).atom != "lowered") throw NotRead{"a form that is none"};
        const auto index = number<uint32_t>(f.at(1).atom);
        if (index >= module_.functions.size() || module_.functions[index].isExternal) throw NotRead{"no function " + std::to_string(index)};
        il::Function& fn = module_.functions[index];
        const Form& c = f.at(2);
        // Its parameters are those of the source after these two.
        std::vector<il::Param> params;
        const bool scope = c.at(0).atom == "scope", receiver = c.at(1).atom == "this";
        if (scope) params.push_back({"__env", il::Type::Dynamic});
        if (receiver) params.push_back({"__this", il::Type::Dynamic});
        for (size_t i = size_t{fn.needsEnv} + size_t{fn.needsThis}; i < fn.params.size(); ++i) params.push_back({fn.params[i].name, il::Type::Dynamic});
        if (params.size() != number<size_t>(c.at(2).atom)) throw NotRead{fn.name + ": other parameters"};
        fn.params = std::move(params);
        fn.needsEnv = scope;
        fn.needsThis = receiver;
        // A top level that awaits gives the promise of its body.
        const bool starts = std::any_of(fn.blocks.at(0).instructions.begin(), fn.blocks.at(0).instructions.end(), [](const il::Instruction& i) { return i.op == il::Op::CoroStart; });
        fn.returnType = fn.isEntryPoint && !starts ? il::Type::Void : il::Type::Dynamic;
        fn.valueCount = number<uint32_t>(c.at(3).atom);
        fn.blocks.clear();
        fn.replacedBy.clear();
        types_.clear();
        span_ = Span{fn.sourceBegin, fn.sourceEnd, fn.sourceFile};
        for (const Form& b : c.at(4).items) {
            il::Block block;
            block.id = static_cast<il::BlockId>(fn.blocks.size());
            if (b.at(0).atom != "none") block.handler = number<il::BlockId>(b.at(0).atom);
            for (const Form& p : b.at(1).items) block.params.push_back({number<il::ValueId>(p.atom), il::Type::Dynamic});
            for (const Form& i : b.at(2).items) block.instructions.push_back(instruction(i));
            fn.blocks.push_back(std::move(block));
        }
        lowered_.insert(index);
    }

    void finish() {
        for (uint32_t i = 0; i < module_.functions.size(); ++i) {
            il::Function& fn = module_.functions[i];
            if (fn.isExternal) continue;
            // One that is there only for what the others were compiled to is not called any more.
            if (!lowered_.contains(i)) {
                il::Instruction none, ret;
                none.op = il::Op::ConstUndefined;
                none.type = il::Type::Dynamic;
                none.result = static_cast<il::ValueId>(fn.params.size());
                ret.op = il::Op::Ret;
                ret.operands = {none.result};
                fn.returnType = il::Type::Dynamic;
                fn.valueCount = none.result + 1;
                fn.sourceEnd = 0;  // it is no function of the source's now
                fn.replacedBy.clear();
                fn.blocks.assign(1, il::Block{.id = 0});
                fn.blocks[0].instructions = {none, ret};
            }
            for (il::Block& b : fn.blocks) {
                for (il::Instruction& in : b.instructions) {
                    if (in.op != il::Op::CreateFunction) continue;
                    // The arity a call adapts to (lower_closure.cpp).
                    in.immI32 = static_cast<int32_t>(module_.functions.at(in.calleeIndex).adaptArity());
                }
            }
        }
        module_.slowSiteCount = 0;
        il::numberSlowSites(module_);
        module_.icLayoutDigest = il::icLayoutDigest(module_);
    }

private:
    uint32_t key(const std::string& s) {
        const auto [at, isNew] = keys_.emplace(s, static_cast<uint32_t>(module_.keyConstants.size()));
        if (isNew) module_.keyConstants.push_back(s);
        return at->second;
    }

    uint32_t external(const std::string& name, const il::Instruction& i) {
        if (const auto at = externals_.find(name); at != externals_.end()) return at->second;
        il::Function fn;
        fn.name = name;
        fn.isExternal = true;
        fn.returnType = i.type;
        for (size_t k = 0; k < i.operands.size(); ++k) {
            const auto type = types_.find(i.operands[k]);  // a parameter's is not among them
            fn.params.push_back({"arg" + std::to_string(k), type == types_.end() ? il::Type::Dynamic : type->second});
        }
        const auto index = static_cast<uint32_t>(module_.functions.size());
        module_.functions.push_back(std::move(fn));
        externals_.emplace(name, index);
        return index;
    }

    static il::BlockTarget target(const Form& f) {
        il::BlockTarget t;
        if (f.atom == "none") return t;
        t.block = number<il::BlockId>(f.at(0).atom);
        for (size_t i = 1; i < f.items.size(); ++i) t.args.push_back(number<il::ValueId>(f.items[i].atom));
        return t;
    }

    // `object` and each key after its length: js_export.cpp `instruction`
    int32_t literal(const std::string& says) {
        il::Module::ObjectLiteral made;
        size_t i = std::string_view("object").size();
        while (i < says.size()) {
            const size_t colon = says.find(':', i);
            if (says[i] != ' ' || colon == std::string::npos) throw NotRead{"an object literal of another kind"};
            const auto n = number<size_t>(std::string_view(says).substr(i + 1, colon - i - 1));
            made.keys.push_back(key(says.substr(colon + 1, n)));
            i = colon + 1 + n;
        }
        module_.objectLiterals.push_back(std::move(made));
        return static_cast<int32_t>(module_.objectLiterals.size() - 1);
    }

    il::Instruction instruction(const Form& f) {
        il::Instruction i;
        const std::string_view op = f.at(0).atom;
        i.op = op == "call.external" ? il::Op::Call : opNamed(op);
        i.span = span_;
        i.type = typeNamed(f.at(1).atom);
        i.boxType = typeNamed(f.at(2).atom);
        if (f.at(3).atom != "none") i.result = number<il::ValueId>(f.at(3).atom);
        i.immF64 = std::bit_cast<double>(number<uint64_t>(f.at(4).atom.substr(1)));
        i.immI32 = number<int32_t>(f.at(5).atom);
        i.envDepth = number<uint32_t>(f.at(6).atom);
        i.envIndex = number<uint32_t>(f.at(7).atom);
        for (const Form& a : f.at(9).items) i.operands.push_back(number<il::ValueId>(a.atom));
        i.target = target(f.at(10));
        i.elseTarget = target(f.at(11));
        if (i.result != il::kNoValue) types_[i.result] = i.type;
        if (f.at(8).atom != "none") {
            const std::string says = text(f.at(8).atom);
            if (i.op == il::Op::Call) i.calleeIndex = external(says, i);
            else if (i.op == il::Op::ObjectLiteral) i.immI32 = literal(says);
            else i.keyIndex = key(says);
        }
        if (i.op == il::Op::CreateFunction || i.op == il::Op::CoroStart) {
            i.calleeIndex = std::exchange(i.envIndex, 0);
            if (i.calleeIndex >= module_.functions.size()) throw NotRead{"no function " + std::to_string(i.calleeIndex)};
        }
        if (const auto at = templates_.find(i.immI32); i.op == il::Op::TemplateObject && at != templates_.end()) i.span = at->second;
        i.icIndex = module_.icSiteCount++;
        return i;
    }

    il::Module& module_;
    std::unordered_map<std::string, uint32_t> keys_, externals_;
    std::unordered_map<il::ValueId, il::Type> types_;  // of the function that is read
    std::set<uint32_t> lowered_;
    std::unordered_map<int32_t, Span> templates_;  // where each tagged template is written, by its number
    Span span_;
};

}  // namespace

std::string importFunctions(std::string_view text, il::Module& module) {
    try {
        Import import(module);
        Reader reader(text);
        while (!reader.atEnd()) import.function(reader.form());
        import.finish();
        return {};
    } catch (const NotRead& n) {
        return n.why;
    }
}

std::vector<std::string_view> importedPrograms(std::string_view text) {
    static constexpr std::string_view kHead = "(program)\n";
    std::vector<std::string_view> all;
    for (size_t at = text.find(kHead); at != std::string_view::npos;) {
        const size_t from = at + kHead.size();
        const size_t next = text.find(kHead, from);
        all.push_back(text.substr(from, next == std::string_view::npos ? next : next - from));
        at = next;
    }
    return all;
}

}  // namespace bronze::check
