#include "regex/program.h"

#include <memory>
#include <utility>

namespace bronze::regex {

namespace {

// A quantifier's `max` when it has none (the parser's own value).
constexpr uint32_t kNoMaximum = 0xFFFFFFFFu;
constexpr int64_t kVaries = -1;
constexpr int64_t kWidest = 1 << 20;

struct Modes {
    bool ignoreCase = false;
    bool multiline = false;
    bool dotAll = false;
};

class Compiler {
public:
    explicit Compiler(const Pattern& pattern)
        : unicode_(pattern.flags.unicodeMode()),
          modes_{pattern.flags.ignoreCase, pattern.flags.multiline, pattern.flags.dotAll} {
        out_.registers = (pattern.groupCount + 1) * 2;
    }

    Program compile(const Node& root) {
        emit(root, /*backward=*/false);
        add(Op::Match, false);
        for (size_t i = 0; i + 1 < out_.insts.size(); ++i) {
            Inst& inst = out_.insts[i];
            if (inst.op != Op::RepeatOne) continue;
            inst.follow = followOf(i);
            inst.followEnds = inst.follow >= 0 &&
                              !admitsCharacter(*inst.node->children[0], static_cast<uint32_t>(inst.follow),
                                               inst.ignoreCase, inst.dotAll, unicode_);
        }
        out_.onlyAtStart = startsAtStart();
        return std::move(out_);
    }

private:
    uint32_t here() const { return static_cast<uint32_t>(out_.insts.size()); }
    uint32_t newRegister() { return out_.registers++; }

    uint32_t add(Op op, bool backward, const Node* node = nullptr) {
        Inst inst;
        inst.op = op;
        inst.backward = backward;
        inst.ignoreCase = modes_.ignoreCase;
        inst.multiline = modes_.multiline;
        inst.dotAll = modes_.dotAll;
        inst.node = node;
        out_.insts.push_back(inst);
        return here() - 1;
    }

    // Whether a match of `node` may consume nothing.
    static bool mayBeEmpty(const Node& node) {
        switch (node.kind) {
            case NodeKind::Char:
            case NodeKind::Dot: return false;
            case NodeKind::Class: return node.matchesEmpty;
            case NodeKind::Alternation:
                for (const NodePtr& c : node.children) {
                    if (mayBeEmpty(*c)) return true;
                }
                return node.children.empty();
            case NodeKind::Sequence:
                for (const NodePtr& c : node.children) {
                    if (!mayBeEmpty(*c)) return false;
                }
                return true;
            case NodeKind::Group: return mayBeEmpty(*node.children[0]);
            case NodeKind::Repeat: return node.min == 0 || mayBeEmpty(*node.children[0]);
            case NodeKind::Assertion:
            case NodeKind::Lookahead:
            case NodeKind::Lookbehind:
            case NodeKind::Backreference: return true;
        }
        return true;
    }

    // How many units every match of `node` consumes, or kVaries.
    int64_t widthOf(const Node& node) const {
        switch (node.kind) {
            case NodeKind::Char: return unicode_ && node.ch > 0xFFFF ? 2 : 1;
            case NodeKind::Class:
                if (!node.strings.empty() || node.matchesEmpty) return kVaries;
                return unicode_ ? kVaries : 1;
            case NodeKind::Dot: return unicode_ ? kVaries : 1;
            case NodeKind::Sequence: {
                int64_t total = 0;
                for (const NodePtr& c : node.children) {
                    const int64_t w = widthOf(*c);
                    if (w == kVaries) return kVaries;
                    total += w;
                    if (total > kWidest) return kVaries;
                }
                return total;
            }
            case NodeKind::Alternation: {
                if (node.children.empty()) return kVaries;
                const int64_t first = widthOf(*node.children[0]);
                for (const NodePtr& c : node.children) {
                    if (widthOf(*c) != first) return kVaries;
                }
                return first;
            }
            case NodeKind::Group: return widthOf(*node.children[0]);
            case NodeKind::Repeat: {
                if (node.min != node.max || node.max > kWidest) return kVaries;
                const int64_t w = widthOf(*node.children[0]);
                return w == kVaries || w * node.min > kWidest ? kVaries : w * node.min;
            }
            case NodeKind::Assertion:
            case NodeKind::Lookahead:
            case NodeKind::Lookbehind: return 0;
            case NodeKind::Backreference: return kVaries;
        }
        return kVaries;
    }

    void emit(const Node& node, bool backward) {
        switch (node.kind) {
            case NodeKind::Alternation: emitAlternation(node, backward); return;
            case NodeKind::Sequence:
                // 22.2.2.4: last term first when matching backward.
                for (size_t i = 0; i < node.children.size(); ++i) {
                    emit(*node.children[backward ? node.children.size() - 1 - i : i], backward);
                }
                return;
            case NodeKind::Char:
            case NodeKind::Dot: add(Op::One, backward, &node); return;
            case NodeKind::Class:
                add(node.strings.empty() && !node.matchesEmpty ? Op::One : Op::ClassSet, backward, &node);
                return;
            case NodeKind::Assertion: add(Op::Assertion, backward, &node); return;
            case NodeKind::Backreference: add(Op::Backreference, backward, &node); return;
            case NodeKind::Group: emitGroup(node, backward); return;
            case NodeKind::Lookahead:
            case NodeKind::Lookbehind: emitLook(node, backward); return;
            case NodeKind::Repeat: emitRepeat(node, backward); return;
        }
    }

    void emitAlternation(const Node& node, bool backward) {
        std::vector<uint32_t> jumps;
        for (size_t i = 0; i < node.children.size(); ++i) {
            const bool last = i + 1 == node.children.size();
            const uint32_t split = last ? 0 : add(Op::Split, backward);
            emit(*node.children[i], backward);
            if (last) break;
            jumps.push_back(add(Op::Jump, backward));
            out_.insts[split].target = here();
        }
        for (const uint32_t j : jumps) out_.insts[j].target = here();
    }

    void emitGroup(const Node& node, bool backward) {
        const Node& body = *node.children[0];
        const Modes outer = modes_;
        if (node.hasModifiers) modes_ = {node.modIgnoreCase, node.modMultiline, node.modDotAll};
        if (node.captureIndex == 0) {
            emit(body, backward);
            modes_ = outer;
            return;
        }
        const int64_t width = widthOf(body);
        uint32_t reg = kNoRegister;
        if (width == kVaries) {
            reg = newRegister();
            out_.insts[add(Op::Open, backward)].reg = reg;
        }
        emit(body, backward);
        Inst& close = out_.insts[add(Op::Close, backward)];
        close.reg = reg;
        close.index = node.captureIndex;
        close.count = width == kVaries ? 0 : static_cast<uint32_t>(width);
        modes_ = outer;
    }

    void emitLook(const Node& node, bool backward) {
        const uint32_t look = add(Op::Look, backward, &node);
        out_.insts[look].index = out_.looks++;
        emit(*node.children[0], node.kind == NodeKind::Lookbehind);
        const uint32_t end = add(Op::LookEnd, backward, &node);
        out_.insts[end].target = look;
        out_.insts[look].target = here();
    }

    void emitRepeat(const Node& node, bool backward) {
        if (node.max == 0) return;
        if (node.simpleAtom) {
            add(Op::RepeatOne, backward, &node);
            return;
        }
        const Node& atom = *node.children[0];
        // `*` has no number to keep; a body that always consumes something
        // cannot make an empty turn.
        const uint32_t counter = node.min != 0 || node.max != kNoMaximum ? newRegister() : kNoRegister;
        const uint32_t mark = mayBeEmpty(atom) ? newRegister() : kNoRegister;
        const auto withRegisters = [&](uint32_t at) {
            out_.insts[at].reg = counter;
            out_.insts[at].mark = mark;
            return at;
        };
        if (counter != kNoRegister) withRegisters(add(Op::LoopStart, backward, &node));
        const uint32_t loop = withRegisters(add(Op::Loop, backward, &node));
        withRegisters(add(Op::LoopTurn, backward, &node));
        emit(atom, backward);
        const uint32_t end = withRegisters(add(Op::LoopEnd, backward, &node));
        out_.insts[end].target = loop;
        out_.insts[loop].target = here();
    }

    // The unit a match must have where the instruction after `at` begins.
    int32_t followOf(size_t at) const {
        size_t after = at + 1;
        for (;;) {
            const Op op = out_.insts[after].op;
            if (op == Op::Jump) {
                after = out_.insts[after].target;
            } else if (op == Op::Open || op == Op::Close) {
                ++after;
            } else {
                break;
            }
        }
        const Inst& next = out_.insts[after];
        if (out_.insts[at].backward || next.op != Op::One || next.backward || next.ignoreCase ||
            next.node->kind != NodeKind::Char) {
            return -1;
        }
        const uint32_t ch = next.node->ch;
        // A lone surrogate is not every unit that looks like one under `u`.
        if (ch > 0xFFFF || (ch >= 0xD800 && ch <= 0xDFFF)) return -1;
        return static_cast<int32_t>(ch);
    }

    bool startsAtStart() const {
        for (const Inst& inst : out_.insts) {
            if (inst.op == Op::Open) continue;
            return inst.op == Op::Assertion && inst.node->assertion == AssertionKind::Start && !inst.multiline;
        }
        return false;
    }

    Program out_;
    bool unicode_;
    Modes modes_;
};

}  // namespace

Program compileProgram(const Pattern& pattern) { return Compiler(pattern).compile(*pattern.root); }

std::shared_ptr<const Program> makeProgram(const Pattern& pattern) {
    return std::make_shared<const Program>(compileProgram(pattern));
}

}  // namespace bronze::regex
