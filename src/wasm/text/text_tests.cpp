#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "wasm/module.h"
#include "wasm/text/wat.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

using namespace bronze::wasm;

namespace {

std::string refusal(std::string_view source) {
    try {
        wat::assemble(source);
    } catch (const wat::TextError& e) {
        return e.what();
    }
    return "";
}

}  // namespace

TEST_CASE("a module's text is its binary form") {
    const std::vector<uint8_t> bytes = wat::assemble("(func (export \"f\") (param i32) (result i32)\n"
                                                     "  (i32.add (local.get 0) (i32.const -1)))");
    const std::vector<uint8_t> expected = {
        0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00,              // header
        0x01, 0x06, 0x01, 0x60, 0x01, 0x7F, 0x01, 0x7F,              // type
        0x03, 0x02, 0x01, 0x00,                                      // function
        0x07, 0x05, 0x01, 0x01, 'f',  0x00, 0x00,                    // export
        0x0A, 0x09, 0x01, 0x07, 0x00, 0x20, 0x00, 0x41, 0x7F, 0x6A, 0x0B,  // code
    };
    CHECK(bytes == expected);
}

TEST_CASE("printing and assembling again gives the same text") {
    const char* source = R"((module $m
      (type $pair (func (param i32 i64) (result f64)))
      (import "env" "log" (func $log (param f32)))
      (table $t 2 funcref)
      (memory 1 3)
      (global $g (mut i32) (i32.const 7))
      (func $f (type $pair) (local $x f64)
        (block $out
          (loop $again
            (br_if $out (i32.eqz (local.get 0)))
            (local.set 0 (i32.sub (local.get 0) (i32.const 1)))
            (br $again)))
        (if (local.get 0) (then (call $log (f32.const 0x1.8p1))) (else (nop)))
        (i32.store offset=4 (i32.const 0) (global.get $g))
        (f64.const nan:0x123))
      (elem (i32.const 0) $f $log)
      (data (i32.const 8) "a\00\"b")
      (export "f" (func $f))))";
    const std::string first = wat::disassemble(wat::assemble(source));
    CHECK(wat::disassemble(wat::assemble(first)) == first);
    CHECK(first.find("nan:0x123") != std::string::npos);
    CHECK(first.find("offset=4 align=4") != std::string::npos);
}

TEST_CASE("malformed text is refused") {
    CHECK(refusal("(func (local.get $x))") == "unknown local $x");
    CHECK(refusal("(func $f) (func $f)") == "duplicate function $f");
    CHECK(refusal("(func (i32.const 0x100000000))") == "constant out of range");
    CHECK(refusal("(func (i32.const 1_))") == "unknown operator 1_");
    CHECK(refusal("(func") == "unexpected end: a list is not closed");
    CHECK(refusal("(func block $a end $b)") == "mismatching label $b");
    CHECK(refusal("(data \"a\"\"b\")") != "");
    CHECK(refusal("(func (@note any ,; [tokens]) nop)") == "");
}
