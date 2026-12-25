#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "wasm/module.h"

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <string>
#include <vector>

using namespace bronze::wasm;

namespace {

using Bytes = std::vector<uint8_t>;

void append(Bytes& to, const Bytes& from) { to.insert(to.end(), from.begin(), from.end()); }

Bytes sized(const Bytes& payload) {
    Bytes out;
    size_t n = payload.size();
    while (n >= 0x80) {
        out.push_back(static_cast<uint8_t>(0x80 | (n & 0x7F)));
        n >>= 7;
    }
    out.push_back(static_cast<uint8_t>(n));
    append(out, payload);
    return out;
}

Bytes section(uint8_t id, const Bytes& payload) {
    Bytes out{id};
    append(out, sized(payload));
    return out;
}

Bytes wasm(std::initializer_list<Bytes> sections) {
    Bytes out{0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00};
    for (const Bytes& s : sections) append(out, s);
    return out;
}

// The code section of one function: its local declarations and instructions.
Bytes code(const Bytes& body) {
    Bytes payload{0x01};
    append(payload, sized(body));
    return section(10, payload);
}

const Bytes kVoidType = section(1, {0x01, 0x60, 0x00, 0x00});
const Bytes kI32Result = section(1, {0x01, 0x60, 0x00, 0x01, 0x7F});
const Bytes kOneFunction = section(3, {0x01, 0x00});

std::string errorOf(const Bytes& bytes) {
    CompileError error;
    if (decodeModule(bytes, error)) return "";
    return error.format();
}

struct Decoded {
    std::unique_ptr<Module> source;
    FunctionBody body;
};

Decoded decode(const Bytes& bytes, uint32_t function = 0) {
    Decoded out;
    CompileError error;
    out.source = decodeModule(bytes, error);
    REQUIRE_MESSAGE(out.source != nullptr, error.message.c_str());
    REQUIRE(decodeFunction(*out.source, function, out.body, error));
    return out;
}

std::vector<Op> ops(const FunctionBody& body) {
    std::vector<Op> out;
    for (const Instr& in : body.code) out.push_back(in.op);
    return out;
}

}  // namespace

TEST_CASE("a loop's control structure is resolved") {
    // block; loop; br_if 1 (n == 0); n = n - 1; br 0; end; end; n
    const Decoded d = decode(wasm({section(1, {0x01, 0x60, 0x01, 0x7F, 0x01, 0x7F}), kOneFunction,
                                   code({0x00, 0x02, 0x40, 0x03, 0x40, 0x20, 0x00, 0x45, 0x0D, 0x01,
                                         0x20, 0x00, 0x41, 0x01, 0x6B, 0x21, 0x00, 0x0C, 0x00, 0x0B,
                                         0x0B, 0x20, 0x00, 0x0B})}));
    const std::vector<Op> want{Op::Block,    Op::Loop,   Op::LocalGet, Op::I32Eqz, Op::BrIf,
                               Op::LocalGet, Op::I32Const, Op::I32Sub, Op::LocalSet, Op::Br,
                               Op::End,      Op::End,    Op::LocalGet, Op::End};
    CHECK((ops(d.body) == want));
    REQUIRE(d.body.controls.size() == 3u);
    const Control& block = d.body.controls[1];
    const Control& loop = d.body.controls[2];
    CHECK((loop.kind == ControlKind::Loop));
    CHECK(loop.parent == 1u);
    CHECK(loop.begin == 1u);
    CHECK(loop.end == 10u);
    CHECK(loop.branches == 1u);
    CHECK_FALSE(loop.endReachable);
    CHECK(block.endReachable);
    CHECK(d.body.code[4].index == 1u);
    CHECK(d.body.code[9].index == 2u);
    CHECK_FALSE(d.body.code[10].fallsThrough());
    CHECK(d.body.code[13].fallsThrough());
    REQUIRE(d.body.localWrites.size() == 1u);
    CHECK(d.body.localWrites[0].instr == 8u);
    CHECK(loop.endLocalWrite - loop.firstLocalWrite == 1u);
    CHECK(d.body.maxHeight == 2u);
}

TEST_CASE("dead code is validated and left out") {
    // unreachable; i32.add; drop; i32.const 1
    const Decoded d = decode(wasm(
        {kI32Result, kOneFunction, code({0x00, 0x00, 0x6A, 0x1A, 0x41, 0x01, 0x0B})}));
    CHECK((ops(d.body) == std::vector<Op>{Op::Unreachable, Op::End}));
    CHECK_FALSE(d.body.controls[0].endReachable);

    // The polymorphic stack still has known types on it.
    CHECK(errorOf(wasm({kI32Result, kOneFunction,
                        code({0x00, 0x00, 0x42, 0x00, 0x6A, 0x0B})})) ==
          "WebAssembly.Module(): Compiling function #0 failed: "
          "i32.add[1] expected type i32, found i64.const of type i64 @+25");
    // An open construct is named by where it begins.
    CHECK(errorOf(wasm({kVoidType, kOneFunction, code({0x00, 0x02, 0x40})})) ==
          "WebAssembly.Module(): Compiling function #0 failed: unterminated control structure @+23");
}

TEST_CASE("an if joins its arms, and br_table names controls") {
    // i32.const 1; if (result i32); i32.const 2; br 0; else; i32.const 3; end
    const Decoded arms = decode(wasm({kI32Result, kOneFunction,
                                      code({0x00, 0x41, 0x01, 0x04, 0x7F, 0x41, 0x02, 0x0C, 0x00,
                                            0x05, 0x41, 0x03, 0x0B, 0x0B})}));
    const Control& branch = arms.body.controls[1];
    REQUIRE(branch.elseAt != kNoIndex);
    CHECK_FALSE(arms.body.code[branch.elseAt].fallsThrough());
    CHECK(arms.body.code[branch.end].fallsThrough());
    CHECK(branch.branches == 1u);
    CHECK(branch.results.size() == 1u);

    // block; block; i32.const 0; br_table 0 1 0; end; end
    const Decoded table = decode(wasm({kVoidType, kOneFunction,
                                       code({0x00, 0x02, 0x40, 0x02, 0x40, 0x41, 0x00, 0x0E, 0x02,
                                             0x00, 0x01, 0x00, 0x0B, 0x0B, 0x0B})}));
    CHECK((table.body.branchTargets == std::vector<uint32_t>{2, 1, 2}));
    CHECK(table.body.controls[2].branches == 2u);
}

TEST_CASE("exception handlers name their targets") {
    // block (result i32); try_table (catch 0 0); i32.const 7; throw 0; end; i32.const 1; end
    const Decoded d = decode(
        wasm({section(1, {0x02, 0x60, 0x01, 0x7F, 0x00, 0x60, 0x00, 0x01, 0x7F}),
              section(3, {0x01, 0x01}), section(13, {0x01, 0x00, 0x00}),
              code({0x00, 0x02, 0x7F, 0x1F, 0x40, 0x01, 0x00, 0x00, 0x00, 0x41, 0x07, 0x08, 0x00,
                    0x0B, 0x41, 0x01, 0x0B, 0x0B})}));
    CHECK((ops(d.body) == std::vector<Op>{Op::Block, Op::TryTable, Op::I32Const, Op::Throw, Op::End,
                                          Op::End, Op::End}));
    REQUIRE(d.body.catches.size() == 1u);
    CHECK(d.body.catches[0].target == 1u);
    CHECK(d.body.controls[2].tryScope == 2u);
    CHECK(d.body.controls[1].tryScope == kNoIndex);
    CHECK(d.body.controls[1].endReachable);
}

TEST_CASE("the older exception instructions come out as a try_table") {
    // try; nop; catch_all; br 0; end. Labels count the try alone.
    const Decoded d = decode(wasm({kVoidType, kOneFunction,
                                   code({0x00, 0x06, 0x40, 0x01, 0x19, 0x0C, 0x00, 0x0B, 0x0B})}));
    CHECK((ops(d.body) == std::vector<Op>{Op::Block, Op::Block, Op::TryTable, Op::End, Op::Br, Op::End, Op::Br,
                                          Op::End, Op::End}));
    REQUIRE(d.body.catches.size() == 1u);
    CHECK(d.body.catches[0].target == 2u);
    CHECK(d.body.code[6].index == 1u);

    const auto refusal = [](const Bytes& body) { return errorOf(wasm({kVoidType, kOneFunction, code(body)})); };
    const auto says = [&](const Bytes& body, const char* what) {
        return refusal(body).find(what) != std::string::npos;
    };
    CHECK(says({0x00, 0x19, 0x0B}, "catch-all does not match a try"));
    CHECK(says({0x00, 0x06, 0x40, 0x19, 0x19, 0x0B, 0x0B}, "catch-all already present for try"));
    CHECK(says({0x00, 0x06, 0x40, 0x07, 0x00, 0x0B, 0x0B}, "Invalid tag index: 0"));
    CHECK(says({0x00, 0x06, 0x40, 0x09, 0x00, 0x19, 0x0B, 0x0B}, "rethrow not targeting catch or catch-all"));
    CHECK(says({0x00, 0x06, 0x40, 0x18, 0x01, 0x0B}, "invalid branch depth: 1"));
    CHECK(says({0x00, 0x18, 0x00, 0x0B}, "delegate does not match a try"));
    // The local a rethrow uses is not the program's to name.
    CHECK(says({0x00, 0x06, 0x40, 0x19, 0x20, 0x00, 0x09, 0x00, 0x0B, 0x0B}, "invalid local index: 0"));
}

TEST_CASE("vector and 64-bit memory instructions") {
    const auto load = [](uint8_t constOp) {
        return wasm({kVoidType, kOneFunction, section(5, {0x01, 0x04, 0x01}),
                     code({0x00, constOp, 0x00, 0xFD, 0x00, 0x04, 0x10, 0xFD, 0x15, 0x03, 0x1A,
                           0x0B})});
    };
    const Decoded d = decode(load(0x42));
    CHECK((d.body.code[1].op == Op::V128Load));
    CHECK(d.body.code[1].value == 16u);
    CHECK(d.body.code[1].aux == 4);
    CHECK(d.body.code[2].lane == 3);
    CHECK((d.body.code[3].type() == ValType::I32));
    CHECK(d.body.usesMemory);
    CHECK(errorOf(load(0x41)) ==
          "WebAssembly.Module(): Compiling function #0 failed: "
          "v128.load[0] expected type i64, found i32.const of type i32 @+28");
}

TEST_CASE("module errors name the fault and its offset") {
    CHECK(errorOf({}) == "WebAssembly.Module(): BufferSource argument is empty @+0");
    CHECK(errorOf({0x00, 0x61, 0x73, 0x6E, 0x01, 0x00, 0x00, 0x00}) ==
          "WebAssembly.Module(): expected magic word 00 61 73 6d, found 00 61 73 6e @+0");
    CHECK(errorOf(wasm({kOneFunction, kVoidType})) ==
          "WebAssembly.Module(): type index 0 out of bounds (0 entries) @+11");
    CHECK(errorOf(wasm({section(5, {0x00}), kVoidType})) ==
          "WebAssembly.Module(): unexpected section <Type> @+11");
    CHECK(errorOf(wasm({kVoidType, kOneFunction})) ==
          "WebAssembly.Module(): function count is 1, but code section is absent @+18");
    CHECK(errorOf(wasm({section(5, {0x01, 0x00, 0x81, 0x80, 0x80, 0x80, 0x10})})) ==
          "WebAssembly.Module(): extra bits in leb128 initial memory size @+12");
    // ref.func 0; drop, with nothing declaring the reference
    CHECK(errorOf(wasm({kVoidType, kOneFunction, code({0x00, 0xD2, 0x00, 0x1A, 0x0B})})) ==
          "WebAssembly.Module(): Compiling function #0 failed: "
          "undeclared reference to function #0 @+24");
    CHECK(errorOf(wasm({kVoidType, kOneFunction,
                        section(7, {0x02, 0x01, 'a', 0x00, 0x00, 0x01, 'a', 0x00, 0x00}),
                        code({0x00, 0x0B})})) ==
          "WebAssembly.Module(): Duplicate export name 'a' for function 0 @+25");
}

TEST_CASE("names and custom sections") {
    const Bytes names =
        section(0, {0x04, 'n', 'a', 'm', 'e', 0x01, 0x04, 0x01, 0x00, 0x01, 'f'});
    const Decoded d = decode(wasm({kVoidType, kOneFunction, code({0x00, 0x0B}), names}));
    CHECK((d.source->name(NameKind::Function, 0) == "f"));
    CHECK(d.source->name(NameKind::Function, 1).empty());
    REQUIRE(d.source->customSections.size() == 1u);
    CHECK((d.source->text(d.source->customSections[0].name) == "name"));
    CHECK(errorOf(wasm({kVoidType, kOneFunction, code({0x00, 0x1A, 0x0B}), names})) ==
          "WebAssembly.Module(): Compiling function #0:\"f\" failed: "
          "not enough arguments on the stack for drop (need 1, got 0) @+23");
}

TEST_CASE("equal signatures share a canonical type") {
    CompileError error;
    const auto source = decodeModule(
        wasm({section(1, {0x03, 0x60, 0x01, 0x7F, 0x00, 0x60, 0x00, 0x01, 0x7F, 0x60, 0x01, 0x7F,
                          0x00})}),
        error);
    REQUIRE(source != nullptr);
    CHECK(source->types[1].canonical == 1u);
    CHECK(source->types[2].canonical == 0u);
}

TEST_CASE("deep nesting is bounded") {
    const auto nested = [](size_t depth) {
        Bytes body{0x00};
        for (size_t i = 0; i < depth; ++i) append(body, {0x02, 0x40});
        body.insert(body.end(), depth + 1, 0x0B);
        return wasm({kVoidType, kOneFunction, code(body)});
    };
    CHECK(errorOf(nested(kMaxControlDepth - 1)) == "");
    CHECK(errorOf(nested(kMaxControlDepth)).find("control nesting") != std::string::npos);
}

TEST_CASE("truncated and altered modules are refused or accepted, never misread") {
    const Bytes good = wasm(
        {section(1, {0x02, 0x60, 0x01, 0x7F, 0x00, 0x60, 0x00, 0x01, 0x7F}),
         section(3, {0x01, 0x01}), section(4, {0x01, 0x70, 0x00, 0x02}),
         section(5, {0x01, 0x00, 0x01}), section(13, {0x01, 0x00, 0x00}),
         section(6, {0x01, 0x7F, 0x00, 0x41, 0x05, 0x0B}),
         section(7, {0x01, 0x01, 'a', 0x00, 0x00}),
         section(9, {0x01, 0x00, 0x41, 0x00, 0x0B, 0x01, 0x00}), section(12, {0x01}),
         code({0x01, 0x01, 0x7E, 0x02, 0x7F, 0x1F, 0x40, 0x01, 0x00, 0x00, 0x00, 0x41, 0x07, 0x08,
               0x00, 0x0B, 0x41, 0x01, 0x0B, 0x0B}),
         section(11, {0x01, 0x00, 0x41, 0x00, 0x0B, 0x01, 0xFF})});
    REQUIRE(errorOf(good) == "");
    for (size_t i = 0; i < good.size(); ++i) {
        CompileError error;
        const Bytes prefix(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(i));
        if (!decodeModule(prefix, error)) {
            CHECK_FALSE(error.message.empty());
            CHECK(error.offset <= i);
        }
        for (unsigned value = 0; value < 256; ++value) {
            Bytes altered = good;
            altered[i] = static_cast<uint8_t>(value);
            CompileError fault;
            if (!decodeModule(altered, fault)) {
                CHECK_FALSE(fault.message.empty());
                CHECK(fault.offset <= good.size());
            }
        }
    }
}
