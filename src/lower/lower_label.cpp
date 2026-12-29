// Labels, and the one stack every `break` and `continue` searches.
//
// A label is not a binding and produces no value: it names a statement so
// that a jump inside it can say which statement it means. So the whole of the
// feature is (a) recording the name on the jump target the labelled statement
// pushes, and (b) the search rules — which are three, and are what make
// `break` and `continue` different statements rather than two spellings of
// one:
//
//   - unlabelled `break`    -> the innermost LOOP OR SWITCH;
//   - unlabelled `continue` -> the innermost LOOP;
//   - labelled either       -> the entry carrying that label, and for
//                              `continue` that entry must be a loop.
//
// The third rule is why a labelled block is on the same stack as a loop: it
// is a legal `break` target and an illegal `continue` one, and only one stack
// can answer both questions in the same nesting order.

#include <string>
#include <vector>

#include "ast/assigned.h"
#include "ast/ast.h"
#include "lower/lowerer.h"

namespace bronze::lower {

namespace {

// A loop or a switch can stand behind several labels, `a: b: for (;;)`, and
// each of them names it (14.13.4 LabelledEvaluation's labelSet): its jump
// target's label is all of them, one to a line.
bool labelsInclude(const std::string& labels, const std::string& label) {
    size_t at = 0;
    for (;;) {
        const size_t end = labels.find('\n', at);
        const size_t length = (end == std::string::npos ? labels.size() : end) - at;
        if (length == label.size() && labels.compare(at, length, label) == 0) return true;
        if (end == std::string::npos) return false;
        at = end + 1;
    }
}

}  // namespace

std::string Lowerer::takePendingLabel() {
    std::string label;
    label.swap(pendingLabel_);
    return label;
}

const Lowerer::JumpTarget* Lowerer::findJumpTarget(const std::string& label, bool forContinue,
                                                   Span span) {
    if (label.empty()) {
        for (size_t i = jumpStack_.size(); i-- > 0;) {
            const JumpTarget& t = jumpStack_[i];
            if (t.kind == JumpKind::Loop) return &t;
            // A switch is breakable and is not an iteration statement, so a
            // `break` inside one leaves the switch while a `continue` inside
            // one goes on to the enclosing loop (ECMA-262 14.12, 14.9).
            if (!forContinue && t.kind == JumpKind::Switch) return &t;
        }
        diags_.error(span, forContinue ? "continue statement outside of a loop"
                                       : "break statement outside of a loop or switch");
        return nullptr;
    }
    for (size_t i = jumpStack_.size(); i-- > 0;) {
        const JumpTarget& t = jumpStack_[i];
        if (!labelsInclude(t.label, label)) continue;
        if (forContinue && t.kind != JumpKind::Loop) {
            // ECMA-262 14.9.1 makes this an early error, and it is worth
            // naming rather than treating as "jump to the end": a `continue`
            // that reached a block's exit would be a `break` wearing the
            // wrong word.
            diags_.error(span, "continue label '" + label +
                                   "' does not name an enclosing loop (only a loop can be "
                                   "continued)");
            return nullptr;
        }
        return &t;
    }
    diags_.error(span, (forContinue ? "continue label '" : "break label '") + label +
                           "' does not name an enclosing labelled statement");
    return nullptr;
}

void Lowerer::emitJumpToTarget(const JumpTarget& target, il::BlockId block,
                               const std::vector<il::ValueId>& extraArgs, il::Function& ilFn) {
    auto args = collectEdgeArgs(target.vars, block, ilFn, target.scopeDepth);
    // A `continue` is an edge into the update block like the body's
    // fall-through, so it hands over the same list — and for a `for` whose
    // head binding is copied per iteration (14.7.4.9) that list ends with the
    // environment record. The `break` edge into the exit block does not: the
    // loop's scope is over there.
    if (block == target.updateBlock && target.perIterationEnv != il::kNoValue) {
        args.push_back(target.perIterationEnv);
    }
    for (il::ValueId extra : extraArgs) args.push_back(extra);
    il::Instruction jmpInst;
    jmpInst.op = il::Op::Jump;
    jmpInst.type = il::Type::Void;
    jmpInst.result = il::kNoValue;
    jmpInst.target = il::BlockTarget{.block = block, .args = std::move(args)};
    emitInst(ilFn, jmpInst);

    // Statements after the jump in the same clause are unreachable and have
    // nowhere to go; a dead block gives them a home the verifier accepts.
    il::BlockId deadBlock = createBlock(ilFn);
    setCurrentBlock(deadBlock);
}

bool Lowerer::lowerLabeledStmt(const ast::LabeledStmt* labeled, il::Function& ilFn) {
    // ECMA-262 14.13.1: a label may not shadow one already in scope, because
    // the inner `break lbl` would then be unable to name the outer statement
    // at all. Two SIBLING statements may share a label, which is why this
    // checks the enclosing labels and not every label in the function.
    for (const auto& active : labelStack_) {
        if (active == labeled->label) {
            diags_.error(labeled->span,
                         "duplicate label '" + labeled->label + "' (it is already in scope)");
            return false;
        }
    }
    if (!labeled->body) {
        diags_.error(labeled->span, "internal: a label with no statement");
        return false;
    }

    labelStack_.push_back(labeled->label);
    // A loop or a switch already builds an exit block and pushes a jump
    // target; handing it the label is the whole of labelling it. Anything
    // else needs an exit block of its own.
    const ast::Stmt* target = labeled->body.get();
    while (const auto* inner = ast::exactAs<const ast::LabeledStmt*>(target)) target = inner->body.get();
    const bool ownsTarget = ast::exactAs<const ast::WhileStmt*>(target) ||
                            ast::exactAs<const ast::DoWhileStmt*>(target) ||
                            ast::exactAs<const ast::ForStmt*>(target) ||
                            ast::exactAs<const ast::ForOfStmt*>(target) ||
                            ast::exactAs<const ast::ForInStmt*>(target) ||
                            ast::exactAs<const ast::SwitchStmt*>(target);
    bool ok = false;
    if (ownsTarget) {
        if (!pendingLabel_.empty()) pendingLabel_ += '\n';
        pendingLabel_ += labeled->label;
        ok = lowerStmt(*labeled->body, ilFn);
        // A statement that did not claim the label is a drift between this
        // list and the statements that call takePendingLabel().
        pendingLabel_.clear();
    } else {
        ok = lowerLabeledBlock(labeled, ilFn);
    }
    labelStack_.pop_back();
    return ok;
}

bool Lowerer::lowerLabeledBlock(const ast::LabeledStmt* labeled, il::Function& ilFn) {
    // The exit block joins the fall-through off the end of the statement with
    // every `break lbl` inside it, so it takes a parameter per variable the
    // statement assigns — the same shape a loop's exit block has, and for the
    // same reason.
    const auto params = collectLoopParams(*labeled, ast::getAssignedNames(*labeled->body));
    std::vector<std::string> vars;
    for (const auto& p : params) vars.push_back(p.name);

    il::BlockId bExit = createBlock(ilFn);
    auto exitParamMap = addLoopBlockParams(params, bExit, ilFn);

    jumpStack_.push_back(
        JumpTarget{JumpKind::LabeledBlock, labeled->label, il::kNoBlock, il::kNoBlock, bExit,
                   vars, cleanupStack_.size(), cleanupStack_.size()});
    jumpStack_.back().scopeDepth = currentScopeDepth_;
    const bool ok = lowerStmt(*labeled->body, ilFn);
    jumpStack_.pop_back();
    if (!ok) return false;

    if (!currentBlockIsTerminated(ilFn)) {
        il::Instruction jmpInst;
        jmpInst.op = il::Op::Jump;
        jmpInst.type = il::Type::Void;
        jmpInst.result = il::kNoValue;
        jmpInst.target =
            il::BlockTarget{.block = bExit, .args = collectEdgeArgs(vars, bExit, ilFn)};
        emitInst(ilFn, jmpInst);
    }
    setCurrentBlock(bExit);
    bindLoopBlockParams(params, exitParamMap);
    return true;
}

}  // namespace bronze::lower
