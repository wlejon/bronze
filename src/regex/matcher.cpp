// The matcher of ECMA-262 22.2.2: backtracking, over the instructions
// `program.cpp` flattens the pattern to.
//
// The specification writes a matcher as a function of a State and a
// continuation. The continuation is the next instruction here, and the State
// is the position and the registers (the captures first, then what groups and
// loops remember). What the functional form gets for free and this one has to
// keep is the way back: a stack on the heap, of the places left to try and of
// the register values to put back on the way to them. Failing pops it, so no
// pattern and no subject costs a level of the C++ stack, and the stack is
// limited by its size in memory.
//
// It stays small on ordinary patterns because a choice is recorded only when
// both ways are open: a loop whose body cannot begin at this character, or
// whose exit cannot, has no choice to record, and a register is saved once per
// choice however often it is written. A quantifier over a single character
// keeps one place for the whole scan.
//
// Direction is 22.2.2.6's, and exists for lookbehinds: an atom that consumes a
// character reads the one BEFORE the position and goes there, and a group's
// range is ordered rather than assumed. A character is a code unit, or a code
// point under `u`; the decodes in chars.h are the only place that knows.

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "regex/pattern.h"
#include "regex/program.h"
#include "regex/regex_jit.h"
#include "regex/unicode.h"

namespace bronze::regex {

namespace {

// How often a single attempt may go back before the matcher gives up and says
// so. A pattern like `/(a+)+b/` against a run of `a`s is exponential by
// construction, and the alternative to a budget is a compiled program that
// appears to hang. Going back once per character is ordinary, so the subject's
// length adds to it. Deterministic, so a case that trips it trips it everywhere.
constexpr uint64_t kStepBudget = 20000000;
constexpr uint64_t kStepsPerUnit = 32;
// How many characters of a scan count as one step.
constexpr size_t kScanPerStep = 64;

constexpr size_t kMaxStackBytes = size_t{64} << 20;
// A stack that grew past this is given back after the attempt.
constexpr size_t kKeptStackBytes = size_t{1} << 20;

constexpr uint32_t kUnsetRegister = 0xFFFFFFFFu;
constexpr uint32_t kNoMaximum = 0xFFFFFFFFu;

enum class Kind : uint32_t {
    // Register `index` had `value`.
    Undo,
    // The second value of the choice above it.
    Extra,
    // Instruction `index` is still to be tried at `value`.
    Goto,
    // The scan of RepeatOne `index` stood at `value`. Extra: the nearest place
    // it may go back to when greedy, the characters taken when lazy.
    Scan,
    // Members of ClassSet `index` from Extra on are still to be tried.
    Members,
    // The body of Look `index` began at `value`.
    Body,
};

struct Entry {
    uint32_t what = 0;
    uint32_t value = 0;
};

constexpr uint32_t kKindShift = 29;
constexpr uint32_t kIndexMask = (1u << kKindShift) - 1;
constexpr size_t kMaxEntries = kMaxStackBytes / sizeof(Entry);

constexpr uint32_t entryOf(Kind kind, uint32_t index) {
    return (static_cast<uint32_t>(kind) << kKindShift) | index;
}

// The matcher calls nothing that could start another match, so one stack per
// thread serves every attempt without an allocation each.
std::vector<Entry>& threadStack() {
    static thread_local std::vector<Entry> stack;
    return stack;
}

class Matcher {
public:
    static constexpr size_t kInlineRegisters = 32;

    Matcher(const Pattern& pattern, UnitsView input)
        : program_(*pattern.program),
          insts_(pattern.program->insts.data()),
          input_(input),
          unicode_(pattern.flags.unicodeMode()),
          captureSlots_(static_cast<size_t>(pattern.groupCount + 1) * 2),
          budget_(kStepBudget + kStepsPerUnit * input.size()),
          stack_(threadStack()) {
        if (program_.registers > kInlineRegisters) {
            heapRegisters_.resize(static_cast<size_t>(program_.registers) * 2);
            registers_ = heapRegisters_.data();
            savedAt_ = registers_ + program_.registers;
        }
        if (program_.looks > kInlineLooks) {
            heapLooks_.resize(program_.looks);
            bodies_ = heapLooks_.data();
        }
    }
    Matcher(const Matcher&) = delete;
    Matcher& operator=(const Matcher&) = delete;

    ~Matcher() {
        stack_.clear();
        if (stack_.capacity() * sizeof(Entry) > kKeptStackBytes) stack_.shrink_to_fit();
    }

    ExecStatus run(size_t at, MatchResult& out, std::string& error, bool extractCaptures) {
        // Positions are kept in 32 bits, with the last value meaning "none".
        if (input_.size() >= kUnsetRegister) {
            error = "this regular expression was given a string too long to match";
            return ExecStatus::Error;
        }
        std::fill_n(registers_, program_.registers, kUnsetRegister);
        stack_.clear();
        choiceTop_ = 0;
        steps_ = 0;
        failed_ = false;
        matched_ = false;

        uint32_t pc = 0;
        size_t pos = at;
        while (!matched_) {
            if (runInstruction(pc, pos)) continue;
            if (!goBack(pc, pos)) break;
        }
        if (failed_) {
            error = error_;
            return ExecStatus::Error;
        }
        if (!matched_) return ExecStatus::NoMatch;
        const size_t outSlots = extractCaptures ? captureSlots_ : 2;
        out.captures.resize(outSlots);
        out.captures[0] = static_cast<int64_t>(at);
        out.captures[1] = static_cast<int64_t>(pos);
        for (size_t i = 2; i < outSlots; ++i) {
            out.captures[i] = registers_[i] == kUnsetRegister ? MatchResult::kUnset
                                                              : static_cast<int64_t>(registers_[i]);
        }
        return ExecStatus::Match;
    }

private:
    static constexpr size_t kInlineLooks = 4;

    const Program& program_;
    const Inst* insts_;
    UnitsView input_;
    bool unicode_;
    size_t captureSlots_;
    uint64_t budget_;
    std::vector<Entry>& stack_;

    uint32_t inlineRegisters_[kInlineRegisters];
    uint32_t inlineSavedAt_[kInlineRegisters] = {};
    std::vector<uint32_t> heapRegisters_;
    uint32_t* registers_ = inlineRegisters_;
    // Per register, where on the stack it was last saved. Only a hint: the
    // entry found there says whether it is still that.
    uint32_t* savedAt_ = inlineSavedAt_;
    // Per lookaround, the entry its running body began with.
    size_t inlineLooks_[kInlineLooks] = {};
    std::vector<size_t> heapLooks_;
    size_t* bodies_ = inlineLooks_;

    // No choice is recorded at or above this height.
    size_t choiceTop_ = 0;
    uint64_t steps_ = 0;
    bool failed_ = false;
    bool matched_ = false;
    std::string error_;

    void giveUp(std::string message) {
        if (failed_) return;
        failed_ = true;
        error_ = std::move(message);
    }

    bool charge(uint64_t steps) {
        steps_ += steps;
        if (steps_ <= budget_) return true;
        giveUp("this regular expression exceeded bronze's backtracking budget of " +
               std::to_string(budget_) + " steps");
        return false;
    }

    // ---- the stack ----------------------------------------------------------

    void push(Kind kind, uint32_t index, size_t value) {
        if (stack_.size() >= kMaxEntries) {
            giveUp("this regular expression needed more than " +
                   std::to_string(kMaxStackBytes >> 20) +
                   " MB of backtracking state, which is bronze's limit");
            return;
        }
        stack_.push_back({entryOf(kind, index), static_cast<uint32_t>(value)});
    }

    void pushChoice(Kind kind, uint32_t index, size_t value) {
        push(kind, index, value);
        choiceTop_ = stack_.size();
    }

    void pushChoice(Kind kind, uint32_t index, size_t value, size_t extra) {
        push(Kind::Extra, 0, extra);
        pushChoice(kind, index, value);
    }

    void setRegister(uint32_t reg, size_t value) {
        const uint32_t now = static_cast<uint32_t>(value);
        const uint32_t old = registers_[reg];
        if (old == now) return;
        registers_[reg] = now;
        // With nothing to go back to there is nothing to restore, and a value
        // saved since the last choice is already the one that choice needs.
        if (stack_.empty()) return;
        const size_t saved = savedAt_[reg];
        if (saved >= choiceTop_ && saved < stack_.size() &&
            stack_[saved].what == entryOf(Kind::Undo, reg)) {
            return;
        }
        savedAt_[reg] = static_cast<uint32_t>(stack_.size());
        push(Kind::Undo, reg, old);
    }

    // Takes the nearest place still to be tried. False when there is none, or
    // when the matcher gave up.
    bool goBack(uint32_t& pc, size_t& pos) {
        while (!failed_ && !stack_.empty()) {
            const Entry entry = stack_.back();
            stack_.pop_back();
            const uint32_t index = entry.what & kIndexMask;
            switch (static_cast<Kind>(entry.what >> kKindShift)) {
                case Kind::Undo: registers_[index] = entry.value; continue;
                case Kind::Extra: continue;
                case Kind::Goto:
                    if (!charge(1)) return false;
                    choiceTop_ = stack_.size();
                    pc = index;
                    pos = entry.value;
                    return true;
                case Kind::Scan:
                case Kind::Members: {
                    const uint32_t extra = stack_.back().value;
                    stack_.pop_back();
                    if (!charge(1)) return false;
                    choiceTop_ = stack_.size();
                    const Inst& inst = insts_[index];
                    const bool found = inst.op == Op::RepeatOne
                                           ? resumeScan(inst, index, entry.value, extra, pos)
                                           : tryMembers(inst, index, entry.value, extra, pos);
                    if (!found) continue;
                    pc = index + 1;
                    return true;
                }
                case Kind::Body:
                    // The body has no match, which is what a negative
                    // lookaround asks for.
                    if (!insts_[index].node->lookaroundNegative) continue;
                    choiceTop_ = stack_.size();
                    pc = insts_[index].target;
                    pos = entry.value;
                    return true;
            }
        }
        return false;
    }

    // ---- characters ---------------------------------------------------------

    bool admits(const Inst& inst, const Node& atom, uint32_t code) const {
        return admitsCharacter(atom, code, inst.ignoreCase, inst.dotAll, unicode_);
    }

    // Moves `pos` over one character that `atom` admits, in the instruction's
    // direction.
    bool take(const Inst& inst, const Node& atom, size_t& pos) const {
        if (inst.backward) {
            if (pos == 0) return false;
            const CodePointStep step = codePointBefore(input_, pos, unicode_);
            if (!admits(inst, atom, step.code)) return false;
            pos -= step.width;
            return true;
        }
        if (pos >= input_.size()) return false;
        const CodePointStep step = codePointAt(input_, pos, unicode_);
        if (!admits(inst, atom, step.code)) return false;
        pos += step.width;
        return true;
    }

    // Whether what begins at instruction `pc` is sure to fail at `pos`, going
    // by the first character it has to consume.
    bool cannotBegin(uint32_t pc, size_t pos) const {
        for (int hops = 0; hops < 4; ++hops) {
            const Inst& inst = insts_[pc];
            switch (inst.op) {
                case Op::Open:
                case Op::Close:
                case Op::LoopTurn: ++pc; continue;
                case Op::Jump: pc = inst.target; continue;
                case Op::One: return !take(inst, *inst.node, pos);
                case Op::RepeatOne:
                    return inst.node->min != 0 && !take(inst, *inst.node->children[0], pos);
                default: return false;
            }
        }
        return false;
    }

    // 22.2.2.6 IsWordChar reads a CHARACTER under `u`, and this reads a code
    // UNIT in both modes. The two agree: with `u` and `i` the word characters
    // grow by exactly U+017F and U+212A, both in the BMP and neither a
    // surrogate, so no half of a pair is ever a word character.
    bool isWordAt(const Inst& inst, int64_t at) const {
        if (at < 0 || at >= static_cast<int64_t>(input_.size())) return false;
        return rangesContain(wordRanges(inst.ignoreCase, unicode_), input_[static_cast<size_t>(at)]);
    }

    bool assertionHolds(const Inst& inst, size_t pos) const {
        const int64_t here = static_cast<int64_t>(pos);
        switch (inst.node->assertion) {
            case AssertionKind::Start:
                return pos == 0 || (inst.multiline && isLineTerminator(input_[pos - 1]));
            case AssertionKind::End:
                return pos == input_.size() || (inst.multiline && isLineTerminator(input_[pos]));
            case AssertionKind::WordBoundary: return isWordAt(inst, here - 1) != isWordAt(inst, here);
            case AssertionKind::NotWordBoundary:
                return isWordAt(inst, here - 1) == isWordAt(inst, here);
        }
        return false;
    }

    // ---- a quantifier over one character ------------------------------------

    bool followedAt(const Inst& inst, size_t pos) const {
        return inst.follow < 0 ||
               (pos < input_.size() && input_[pos] == static_cast<char16_t>(inst.follow));
    }

    // Gives back one character of a greedy scan, and more until what follows
    // can begin. `nearest` is as far back as it may go.
    bool giveBack(const Inst& inst, size_t& cur, size_t nearest) {
        size_t moved = 0;
        while (cur != nearest) {
            if (inst.backward) {
                cur = std::min(cur + codePointAt(input_, cur, unicode_).width, nearest);
            } else {
                const size_t width = codePointBefore(input_, cur, unicode_).width;
                cur = cur - nearest < width ? nearest : cur - width;
            }
            ++moved;
            if (followedAt(inst, cur)) {
                charge(moved / kScanPerStep);
                return true;
            }
        }
        charge(moved / kScanPerStep);
        return false;
    }

    // Goes on with a lazy scan from `cur`, `count` characters in, to the first
    // place where what follows can begin.
    bool settleLazy(const Inst& inst, uint32_t index, size_t cur, uint32_t count, size_t& pos) {
        const Node& atom = *inst.node->children[0];
        size_t moved = 0;
        while (!followedAt(inst, cur)) {
            if (count == inst.node->max || !take(inst, atom, cur)) {
                charge(moved / kScanPerStep);
                return false;
            }
            ++count;
            ++moved;
        }
        charge(moved / kScanPerStep);
        if (count != inst.node->max && !inst.followEnds) pushChoice(Kind::Scan, index, cur, count);
        pos = cur;
        return true;
    }

    bool startScan(const Inst& inst, uint32_t index, size_t& pos) {
        const Node& node = *inst.node;
        const Node& atom = *node.children[0];
        size_t cur = pos;
        uint32_t count = 0;
        while (count < node.min) {
            if (!take(inst, atom, cur)) return false;
            ++count;
        }
        if (!node.greedy) return settleLazy(inst, index, cur, count, pos);

        const size_t nearest = cur;
        while (count != node.max && take(inst, atom, cur)) ++count;
        charge(count / kScanPerStep);
        if (!followedAt(inst, cur) && (inst.followEnds || !giveBack(inst, cur, nearest))) return false;
        if (cur != nearest && !inst.followEnds) pushChoice(Kind::Scan, index, cur, nearest);
        pos = cur;
        return true;
    }

    bool resumeScan(const Inst& inst, uint32_t index, size_t cur, uint32_t extra, size_t& pos) {
        if (!inst.node->greedy) {
            if (!take(inst, *inst.node->children[0], cur)) return false;
            return settleLazy(inst, index, cur, extra + 1, pos);
        }
        if (!giveBack(inst, cur, extra)) return false;
        if (cur != extra) pushChoice(Kind::Scan, index, cur, extra);
        pos = cur;
        return true;
    }

    // ---- a class with members that are not one character --------------------

    bool takeMember(const Inst& inst, const std::vector<uint32_t>& member, size_t& pos) const {
        size_t at = pos;
        for (size_t i = 0; i < member.size(); ++i) {
            if (inst.backward ? at == 0 : at >= input_.size()) return false;
            const CodePointStep step = inst.backward ? codePointBefore(input_, at, unicode_)
                                                     : codePointAt(input_, at, unicode_);
            // Read right to left, a member is consumed from its end.
            const uint32_t expected = member[inst.backward ? member.size() - 1 - i : i];
            if ((inst.ignoreCase ? simpleCaseFold(step.code) : step.code) != expected) return false;
            at = inst.backward ? at - step.width : at + step.width;
        }
        pos = at;
        return true;
    }

    // 22.2.2.7.1's answer for a CharSet whose members are not all characters:
    // longest first, each a whole alternative, and one whose continuation
    // fails is given back for the next. `/^[\q{abc|a}]bc$/v` matches "abc"
    // only because of that. The one-character members come after the strings
    // and the empty one last.
    bool tryMembers(const Inst& inst, uint32_t index, size_t from, size_t next, size_t& pos) {
        const Node& node = *inst.node;
        const size_t characters = node.strings.size();
        for (; next <= characters + 1; ++next) {
            size_t at = from;
            if (next < characters) {
                if (!takeMember(inst, node.strings[next], at)) continue;
            } else if (next == characters) {
                if (node.ranges.empty() || !take(inst, node, at)) continue;
            } else if (!node.matchesEmpty) {
                continue;
            }
            if (next <= characters) pushChoice(Kind::Members, index, from, next + 1);
            pos = at;
            return true;
        }
        return false;
    }

    // ---- backreferences -----------------------------------------------------

    bool matchBackreference(const Inst& inst, size_t& pos) {
        const Node& node = *inst.node;
        uint32_t start = kUnsetRegister;
        uint32_t end = kUnsetRegister;
        const auto read = [&](uint32_t group) {
            start = registers_[static_cast<size_t>(group) * 2];
            end = registers_[static_cast<size_t>(group) * 2 + 1];
            return start != kUnsetRegister && end != kUnsetRegister;
        };
        bool set = false;
        if (node.backreferences.empty()) {
            set = read(node.backreference);
        } else {
            for (const uint32_t group : node.backreferences) {
                set = read(group);
                if (set) break;
            }
        }
        // A group that never participated matches the empty string (22.2.2.9
        // BackreferenceMatcher step 2), which is NOT the same as failing:
        // `/(a)?\1b/.test("b")` is true.
        if (!set) return true;
        const size_t length = end - start;
        if (inst.backward ? pos < length : input_.size() - pos < length) return false;
        const size_t from = inst.backward ? pos - length : pos;
        if (!charge(length / kScanPerStep)) return false;
        // Compared CHARACTER by character: astral characters have case
        // foldings and the halves of their pairs have none.
        for (size_t i = 0; i < length;) {
            const CodePointStep a = codePointAt(input_, start + i, unicode_);
            const CodePointStep b = codePointAt(input_, from + i, unicode_);
            if (a.code != b.code) {
                // Nothing folds across the BMP boundary, so characters of
                // different widths are never equal.
                if (a.width != b.width || !inst.ignoreCase) return false;
                if (canonicalize(a.code, true, unicode_) != canonicalize(b.code, true, unicode_) &&
                    simpleCaseFold(a.code) != simpleCaseFold(b.code)) {
                    return false;
                }
            }
            i += a.width;
        }
        pos = inst.backward ? from : pos + length;
        return true;
    }

    // ---- lookarounds --------------------------------------------------------

    // 22.2.2.3: the body is matched once and never retried, so the choices it
    // left are dropped. What it captured stays for a positive one, and with it
    // the values to put back should what follows fail.
    bool finishLook(const Inst& inst, uint32_t& pc, size_t& pos) {
        const Inst& look = insts_[inst.target];
        const size_t base = bodies_[look.index];
        if (look.node->lookaroundNegative) {
            while (stack_.size() > base) {
                const Entry entry = stack_.back();
                stack_.pop_back();
                if (static_cast<Kind>(entry.what >> kKindShift) == Kind::Undo) {
                    registers_[entry.what & kIndexMask] = entry.value;
                }
            }
            choiceTop_ = base;
            return false;
        }
        pos = stack_[base].value;
        size_t kept = base;
        if (base != 0) {
            for (size_t i = base + 1; i < stack_.size(); ++i) {
                if (static_cast<Kind>(stack_[i].what >> kKindShift) == Kind::Undo) {
                    stack_[kept++] = stack_[i];
                }
            }
        }
        stack_.resize(kept);
        choiceTop_ = kept;
        pc = look.target;
        return true;
    }

    // ---- loops --------------------------------------------------------------

    // 22.2.2.5.1 RepeatMatcher: which of another turn and the way out comes
    // first, and whether the other is worth coming back for.
    bool chooseTurn(const Inst& inst, uint32_t& pc, size_t pos) {
        const Node& node = *inst.node;
        const uint32_t turns = inst.reg == kNoRegister ? 0 : registers_[inst.reg];
        const uint32_t turn = pc + 1;
        if (turns < node.min) {
            pc = turn;
            return true;
        }
        if ((node.max != kNoMaximum && turns >= node.max) || cannotBegin(turn, pos)) {
            pc = inst.target;
            return true;
        }
        if (cannotBegin(inst.target, pos)) {
            pc = turn;
            return true;
        }
        pushChoice(Kind::Goto, node.greedy ? inst.target : turn, pos);
        pc = node.greedy ? turn : inst.target;
        return true;
    }

    void beginTurn(const Inst& inst, size_t pos) {
        const Node& node = *inst.node;
        if (inst.reg != kNoRegister) {
            // Past the minimum of an open-ended loop the number says nothing
            // more than that.
            const uint32_t turns = registers_[inst.reg];
            if (node.max != kNoMaximum || turns <= node.min) setRegister(inst.reg, turns + 1);
        }
        if (inst.mark != kNoRegister) setRegister(inst.mark, pos);
        // Step 4: a turn does not inherit the captures of the one before,
        // which is what makes `/(?:(a)|b)*/.exec("ab")[1]` undefined.
        const uint32_t slot = node.firstCapture * 2;
        for (uint32_t i = 0; i < node.captureCount * 2; ++i) setRegister(slot + i, kUnsetRegister);
    }

    // Step 2.a: a turn that consumed nothing, with the minimum already met when
    // it began, ends that way of matching rather than repeating for ever.
    bool endTurn(const Inst& inst, size_t pos) {
        if (inst.mark == kNoRegister || registers_[inst.mark] != static_cast<uint32_t>(pos)) {
            return true;
        }
        if (inst.reg == kNoRegister || registers_[inst.reg] > inst.node->min) return false;
        return charge(1);
    }

    // ---- one instruction ----------------------------------------------------

    // Runs the instruction at `pc` and moves on. False when it fails.
    bool runInstruction(uint32_t& pc, size_t& pos) {
        const Inst& inst = insts_[pc];
        switch (inst.op) {
            case Op::Match: matched_ = true; return true;
            case Op::One:
                if (!take(inst, *inst.node, pos)) return false;
                ++pc;
                return true;
            case Op::ClassSet:
                if (!tryMembers(inst, pc, pos, 0, pos)) return false;
                ++pc;
                return true;
            case Op::RepeatOne:
                if (!startScan(inst, pc, pos)) return false;
                ++pc;
                return true;
            case Op::Split:
                if (cannotBegin(pc + 1, pos)) {
                    pc = inst.target;
                    return true;
                }
                if (!cannotBegin(inst.target, pos)) pushChoice(Kind::Goto, inst.target, pos);
                ++pc;
                return true;
            case Op::Jump: pc = inst.target; return true;
            case Op::Assertion:
                if (!assertionHolds(inst, pos)) return false;
                ++pc;
                return true;
            case Op::Open:
                setRegister(inst.reg, pos);
                ++pc;
                return true;
            case Op::Close: {
                // 22.2.2.8: the range is (began, here) forward and (here,
                // began) backward.
                const size_t began = inst.reg != kNoRegister ? registers_[inst.reg]
                                     : inst.backward         ? pos + inst.count
                                                             : pos - inst.count;
                setRegister(inst.index * 2, std::min(began, pos));
                setRegister(inst.index * 2 + 1, std::max(began, pos));
                ++pc;
                return true;
            }
            case Op::Backreference:
                if (!matchBackreference(inst, pos)) return false;
                ++pc;
                return true;
            case Op::LoopStart:
                setRegister(inst.reg, 0);
                ++pc;
                return true;
            case Op::Loop: return chooseTurn(inst, pc, pos);
            case Op::LoopTurn:
                beginTurn(inst, pos);
                ++pc;
                return true;
            case Op::LoopEnd:
                if (!endTurn(inst, pos)) return false;
                pc = inst.target;
                return true;
            case Op::Look:
                bodies_[inst.index] = stack_.size();
                pushChoice(Kind::Body, pc, pos);
                ++pc;
                return !failed_;
            case Op::LookEnd: return finishLook(inst, pc, pos);
        }
        return false;
    }
};

}  // namespace

ExecStatus matchAt(const Pattern& pattern, UnitsView input, size_t at, MatchResult& out,
                   std::string& error, bool extractCaptures) {
    if (at > input.size()) return ExecStatus::NoMatch;
    if (pattern.jitPlan && pattern.jitPlan->isSupported()) {
        ExecStatus jitStatus = ExecStatus::NoMatch;
        if (pattern.jitPlan->tryMatchAt(input, at, out, jitStatus)) {
            if (jitStatus != ExecStatus::Match || !extractCaptures ||
                !pattern.jitPlan->requiresCaptureExtraction()) {
                return jitStatus;
            }
        }
    }
    Matcher matcher(pattern, input);
    return matcher.run(at, out, error, extractCaptures);
}

size_t firstCandidateIndex(const Pattern& pattern, UnitsView input, size_t from) {
    const FirstUnits& first = pattern.firstUnits;
    if (!first.usable) return from;
    while (from < input.size() && !first.admits(input[from])) ++from;
    return from < input.size() ? from : input.size();
}

ExecStatus search(const Pattern& pattern, UnitsView input, size_t from, MatchResult& out,
                  std::string& error, bool extractCaptures) {
    if (from > input.size()) return ExecStatus::NoMatch;
    if (pattern.jitPlan && pattern.jitPlan->isSupported()) {
        ExecStatus jitStatus = ExecStatus::NoMatch;
        if (pattern.jitPlan->trySearch(input, from, out, jitStatus)) {
            if (jitStatus != ExecStatus::Match || !extractCaptures ||
                !pattern.jitPlan->requiresCaptureExtraction()) {
                return jitStatus;
            }
            Matcher matcher(pattern, input);
            return matcher.run(static_cast<size_t>(out.start()), out, error, extractCaptures);
        }
    }
    // `^` without `m` holds at 0 and nowhere else.
    if (pattern.program->onlyAtStart) {
        if (from != 0) return ExecStatus::NoMatch;
        Matcher matcher(pattern, input);
        return matcher.run(0, out, error, extractCaptures);
    }
    // An index whose unit cannot begin a match is one the matcher would
    // refuse; when none of them can, there is no matcher to set up. The index
    // past the end is a candidate only for a pattern that matches the empty
    // string, and such a pattern has no usable set.
    const FirstUnits& first = pattern.firstUnits;
    if (first.usable) {
        from = firstCandidateIndex(pattern, input, from);
        if (from >= input.size()) return ExecStatus::NoMatch;
    }
    Matcher matcher(pattern, input);
    // The scan is the spec's own: 22.2.7.2 step 12 advances the start index by
    // AdvanceStringIndex and tries again. `<= size()` because a pattern can
    // match the empty string at the very end.
    //
    // Under `u` that step is a CHARACTER, so no attempt ever begins between the
    // halves of a surrogate pair: `/\uDE00/u` does not find the trailing half of
    // an astral character, because index 1 of a two-unit character is not a
    // position the scan visits.
    const bool unicode = pattern.flags.unicodeMode();
    for (size_t at = from; at <= input.size(); at = advanceStringIndex(input, at, unicode)) {
        if (first.usable && (at == input.size() || !first.admits(input[at]))) continue;
        const ExecStatus status = matcher.run(at, out, error, extractCaptures);
        if (status != ExecStatus::NoMatch) return status;
    }
    return ExecStatus::NoMatch;
}

}  // namespace bronze::regex
