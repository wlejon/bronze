#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "regex/chars.h"
#include "regex/pattern.h"

// A pattern tree flattened to instructions, which is what the matcher runs.
//
// The continuation 22.2.2 passes to every matcher is the instruction after
// the one that is running, so what is left to do needs no storage. What does
// is where to go when it fails, and that is the matcher's own stack
// (matcher.cpp).
//
// An instruction carries what the tree says lexically and the specification
// passes along: the direction (a lookbehind's body is emitted last term first,
// with every instruction in it marked `backward`) and the `i`, `m` and `s` in
// force, which `(?i:...)` changes for its body and nothing else.
namespace bronze::regex {

enum class Op : uint8_t {
    Match,
    // One character that `node` admits.
    One,
    // A `v` class with members that are not one character: tried in turn.
    ClassSet,
    // `node`, a quantifier over a single character: a scan, not a loop.
    RepeatOne,
    // Goes on, and to `target` when that fails.
    Split,
    Jump,
    Assertion,
    // Where a group whose width varies began, kept in register `reg`.
    Open,
    // Sets capture `index`: between register `reg` and here, or `count`
    // units long when `reg` is kNoRegister.
    Close,
    Backreference,
    // The registers of a loop: `reg` counts its turns and `mark` is where the
    // last one began, each kNoRegister when nothing asks.
    LoopStart,
    // Another turn of `node`'s loop (the next instruction), or out to
    // `target`.
    Loop,
    // The turn itself begins: counted, marked, and its captures cleared.
    LoopTurn,
    // The turn is over; the Loop is at `target`.
    LoopEnd,
    // A lookaround's body follows; past it is `target`.
    Look,
    // The body of the Look at `target` matched.
    LookEnd,
};

constexpr uint32_t kNoRegister = 0xFFFFFFFFu;

struct Inst {
    Op op = Op::Match;
    bool backward = false;
    bool ignoreCase = false;
    bool multiline = false;
    bool dotAll = false;
    // RepeatOne with a `follow` its atom does not admit: what follows can
    // only stand where the scan stops, so there is nothing to give back.
    bool followEnds = false;
    const Node* node = nullptr;
    uint32_t target = 0;
    uint32_t reg = kNoRegister;
    uint32_t mark = kNoRegister;
    uint32_t index = 0;
    uint32_t count = 0;
    // RepeatOne, when what follows it is one character that is one code unit:
    // that unit. The scan stops at no place where it is not.
    int32_t follow = -1;
};

struct Program {
    std::vector<Inst> insts;
    // The captures, two each, then the registers above.
    uint32_t registers = 0;
    uint32_t looks = 0;
    // Every match begins with `^`, which holds at 0 only.
    bool onlyAtStart = false;
};

inline bool isLineTerminator(uint32_t u) {
    return u == 0x000A || u == 0x000D || u == 0x2028 || u == 0x2029;
}

// 22.2.2.7.1: found is "the set holds SOME member whose canonicalization is
// the input's", which is not "the input's canonicalization is in the set".
// A set holding U+00B5 matches U+039C under `i` because Canonicalize(U+00B5)
// is U+039C, and no amount of canonicalizing the input alone finds that.
inline bool classAdmits(const Node& node, uint32_t code, bool ignoreCase, bool unicode) {
    bool found = rangesContain(node.ranges, code);
    if (!found && ignoreCase) {
        const uint32_t cc = canonicalize(code, true, unicode);
        found = rangesContain(node.ranges, cc);
        if (!found) {
            for (const uint32_t candidate : caseCandidates(cc, unicode)) {
                if (rangesContain(node.ranges, candidate)) {
                    found = true;
                    break;
                }
            }
        }
    }
    return node.negated ? !found : found;
}

// Whether a Char, Class or Dot admits one character. A Char's own character
// was canonicalized when it was parsed.
inline bool admitsCharacter(const Node& node, uint32_t code, bool ignoreCase, bool dotAll,
                            bool unicode) {
    switch (node.kind) {
        case NodeKind::Char: return canonicalize(code, ignoreCase, unicode) == node.ch;
        case NodeKind::Class: return classAdmits(node, code, ignoreCase, unicode);
        case NodeKind::Dot: return dotAll || !isLineTerminator(code);
        default: return false;
    }
}

Program compileProgram(const Pattern& pattern);

}  // namespace bronze::regex
