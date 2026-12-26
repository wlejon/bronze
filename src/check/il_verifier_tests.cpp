// Unit tests for Bronze IL structural, speculation, resume-rule, and module
// metadata verification invariants (il/verifier.cpp & il/verifier_module.cpp).

#include <doctest/doctest.h>

#include "il/feedback_site.h"
#include "il/il.h"
#include "il/verifier.h"
#include "support/diagnostics.h"

using namespace bronze;
using namespace bronze::il;

namespace {

Function makeSimpleVoidFn(std::string name) {
    Function fn;
    fn.name = std::move(name);
    fn.returnType = Type::Void;
    Block b0;
    b0.id = 0;
    Instruction ret;
    ret.op = Op::Ret;
    b0.instructions.push_back(ret);
    fn.blocks.push_back(std::move(b0));
    return fn;
}

bool hasDiagSubstr(const DiagnosticSink& diags, std::string_view needle) {
    for (const auto& d : diags.all()) {
        if (d.message.find(needle) != std::string::npos) return true;
    }
    return false;
}

}  // namespace

TEST_CASE("IL Verifier: enforces resume_rules on resume.point placement") {
    // 1. Valid resume.point in a regular generic function.
    {
        Function fn = makeSimpleVoidFn("generic_ok");
        Instruction rp;
        rp.op = Op::ResumePoint;
        rp.immI32 = 0;
        fn.blocks[0].instructions.insert(fn.blocks[0].instructions.begin(), rp);

        DiagnosticSink diags;
        CHECK(verifyFunction(fn, diags));
    }

    // 2. resume.point in an entry point -> rejected.
    {
        Function fn = makeSimpleVoidFn("entry_bad");
        fn.isEntryPoint = true;
        Instruction rp;
        rp.op = Op::ResumePoint;
        rp.immI32 = 0;
        fn.blocks[0].instructions.insert(fn.blocks[0].instructions.begin(), rp);

        DiagnosticSink diags;
        CHECK(!verifyFunction(fn, diags));
        CHECK(hasDiagSubstr(diags, "cannot resume"));
    }

    // 3. resume.point inside a handler-protected block -> accepted; inside the
    // handler block itself -> rejected.
    for (const bool inHandler : {false, true}) {
        Function fn;
        fn.name = "protected";
        fn.returnType = Type::Void;

        Block b0;
        b0.id = 0;
        b0.handler = 1;
        Instruction rp;
        rp.op = Op::ResumePoint;
        rp.immI32 = 0;
        if (!inHandler) b0.instructions.push_back(rp);
        Instruction ret0;
        ret0.op = Op::Ret;
        b0.instructions.push_back(ret0);

        Block b1;
        b1.id = 1;
        if (inHandler) b1.instructions.push_back(rp);
        Instruction ret1;
        ret1.op = Op::Ret;
        b1.instructions.push_back(ret1);

        fn.valueCount = 0;
        fn.blocks.push_back(std::move(b0));
        fn.blocks.push_back(std::move(b1));

        DiagnosticSink diags;
        CHECK(verifyFunction(fn, diags) == !inHandler);
        CHECK(hasDiagSubstr(diags, "exception handler") == inHandler);
    }

    // 4. resume.point inside an open concat.begin..concat.end chain -> rejected.
    {
        Function fn;
        fn.name = "concat_bad";
        fn.returnType = Type::Dynamic;
        fn.params.push_back({"s", Type::Dynamic});
        fn.valueCount = 3;

        Block b0;
        b0.id = 0;
        Instruction cb;
        cb.op = Op::ConcatBegin;
        cb.result = 1;
        cb.type = Type::Dynamic;
        cb.operands = {0};
        b0.instructions.push_back(cb);

        Instruction rp;
        rp.op = Op::ResumePoint;
        rp.immI32 = 0;
        b0.instructions.push_back(rp);

        Instruction ce;
        ce.op = Op::ConcatEnd;
        ce.result = 2;
        ce.type = Type::Dynamic;
        ce.operands = {1};
        b0.instructions.push_back(ce);

        Instruction ret;
        ret.op = Op::Ret;
        ret.operands = {2};
        b0.instructions.push_back(ret);
        fn.blocks.push_back(std::move(b0));

        DiagnosticSink diags;
        CHECK(!verifyFunction(fn, diags));
        CHECK(hasDiagSubstr(diags, "concat.begin..concat.end"));
    }

    // 5. leave inside a handler-protected block -> rejected.
    {
        Function fn;
        fn.name = "leave_protected_bad";
        fn.returnType = Type::Void;
        fn.speculatedFrom = 0;

        Block b0;
        b0.id = 0;
        b0.handler = 1;
        Instruction leave;
        leave.op = Op::Leave;
        leave.calleeIndex = 0;
        leave.immI32 = 0;
        b0.instructions.push_back(leave);

        Block b1;
        b1.id = 1;
        Instruction ret1;
        ret1.op = Op::Ret;
        b1.instructions.push_back(ret1);

        fn.valueCount = 0;
        fn.blocks.push_back(std::move(b0));
        fn.blocks.push_back(std::move(b1));

        DiagnosticSink diags;
        CHECK(!verifyFunction(fn, diags));
        CHECK(hasDiagSubstr(diags, "leave in handler-protected block"));
    }
}

TEST_CASE("IL Verifier: enforces slowSite bounds and module metadata cross-references") {
    // Out-of-bounds inst.slowSite.
    {
        Module mod;
        mod.slowSiteCount = kSlowSiteArms;
        Function fn = makeSimpleVoidFn("bad_slow_site");
        fn.blocks[0].instructions[0].slowSite = kSlowSiteArms;  // needs [slowSite, slowSite + kSlowSiteArms)
        mod.functions.push_back(std::move(fn));

        DiagnosticSink diags;
        CHECK(!verify(mod, diags));
        CHECK(hasDiagSubstr(diags, "names slow site"));
    }

    // Out-of-bounds fn.entrySlowSite.
    {
        Module mod;
        mod.slowSiteCount = 1;
        Function fn = makeSimpleVoidFn("bad_entry_slow");
        fn.entrySlowSite = 0;  // needs kFunctionSlowSites (2)
        mod.functions.push_back(std::move(fn));

        DiagnosticSink diags;
        CHECK(!verify(mod, diags));
        CHECK(hasDiagSubstr(diags, "entrySlowSite"));
    }

    // Out-of-bounds pretenureSites.
    {
        Module mod;
        mod.slowSiteCount = kSlowSiteArms;
        mod.pretenureSites.push_back(1);  // 1 + kSlowSiteArms > slowSiteCount
        mod.functions.push_back(makeSimpleVoidFn("ok"));

        DiagnosticSink diags;
        CHECK(!verify(mod, diags));
        CHECK(hasDiagSubstr(diags, "pretenure site"));
    }

    // Out-of-bounds protoCell shape cell reference.
    {
        Module mod;
        mod.keyConstants.push_back("x");
        mod.shapeCells.push_back({"S0"});
        mod.protoCells.push_back({0, 0, 1, 0});  // toCell=1 out of range
        mod.functions.push_back(makeSimpleVoidFn("ok"));

        DiagnosticSink diags;
        CHECK(!verify(mod, diags));
        CHECK(hasDiagSubstr(diags, "proto.cell 0"));
    }

    // Out-of-bounds memberCell group span.
    {
        Module mod;
        mod.keyConstants.push_back("m");
        mod.functions.push_back(makeSimpleVoidFn("ok"));
        mod.memberCells.push_back({Module::MemberKind::Method, 0, 0, 0, 2});  // groupSize=2 > 1

        DiagnosticSink diags;
        CHECK(!verify(mod, diags));
        CHECK(hasDiagSubstr(diags, "member.cell 0"));
    }

    // Out-of-bounds objectLiteral key.
    {
        Module mod;
        mod.keyConstants.push_back("a");
        mod.objectLiterals.push_back({{0, 1}, 0});  // key 1 out of range
        mod.functions.push_back(makeSimpleVoidFn("ok"));

        DiagnosticSink diags;
        CHECK(!verify(mod, diags));
        CHECK(hasDiagSubstr(diags, "object.literal 0"));
    }
}

TEST_CASE("IL Verifier: enforces unified kFixedArgOperandLimit on fixed-operand calls") {
    auto makeCallFn = [](size_t argCount) {
        Function fn;
        fn.name = "call_n";
        fn.returnType = Type::Dynamic;
        fn.params.push_back({"callee", Type::Dynamic});
        fn.params.push_back({"self", Type::Dynamic});
        fn.valueCount = 3;

        Block b0;
        b0.id = 0;
        Instruction call;
        call.op = Op::DynamicCall;
        call.result = 2;
        call.type = Type::Dynamic;
        call.operands.push_back(0);
        call.operands.push_back(1);
        for (size_t i = 0; i < argCount; ++i) call.operands.push_back(0);
        b0.instructions.push_back(call);

        Instruction ret;
        ret.op = Op::Ret;
        ret.operands = {2};
        b0.instructions.push_back(ret);
        fn.blocks.push_back(std::move(b0));
        return fn;
    };

    DiagnosticSink okDiags;
    CHECK(verifyFunction(makeCallFn(kFixedArgOperandLimit), okDiags));

    DiagnosticSink badDiags;
    CHECK(!verifyFunction(makeCallFn(kFixedArgOperandLimit + 1), badDiags));
    CHECK(hasDiagSubstr(badDiags, "the spread form carries them"));
}
