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

TEST_CASE("the older exception instructions, folded and flat") {
    const std::vector<uint8_t> folded = wat::assemble(R"((tag $e (param i32))
      (func (result i32)
        (try $t (result i32)
          (do (try (do (throw $e (i32.const 1))) (delegate $t)) (i32.const 2))
          (catch $e)
          (catch_all (rethrow $t)))))");
    const std::vector<uint8_t> flat = wat::assemble(R"((tag $e (param i32))
      (func (result i32)
        try $t (result i32)
          try
            i32.const 1
            throw $e
          delegate $t
          i32.const 2
        catch $e
        catch_all
          rethrow $t
        end))");
    CHECK(folded == flat);
    const std::string text = wat::disassemble(folded);
    CHECK(wat::disassemble(wat::assemble(text)) == text);
    CHECK(refusal("(func catch_all end)") == "unexpected token catch_all");
}

TEST_CASE("declared types print with the indices they have") {
    // The second group is the first again: its own indices must stay.
    const char* source = R"((module
      (rec (type $a (sub (struct (field (mut i32)) (field (ref null $b))))) (type $b (array (mut i8))))
      (rec (type $c (sub (struct (field (mut i32)) (field (ref null $d))))) (type $d (array (mut i8))))
      (type $e (sub final $a (struct (field (mut i32)) (field (ref null $b)))))
      (global $g (ref $a) (struct.new $a (i32.const 1) (ref.null $b)))
      (table 1 (ref null $a) (ref.null $a))
      (func (param (ref null $c)) (result i32)
        (block $l (result (ref $e))
          (br_on_cast $l (ref null $c) (ref $e) (local.get 0))
          (drop)
          (return (ref.test (ref null $a) (global.get $g))))
        (struct.get $e 0))
      (func (result (ref array)) (array.new_fixed $b 2 (i32.const 1) (i32.const 2)))))";
    const std::vector<uint8_t> bytes = wat::assemble(source);
    const std::string first = wat::disassemble(bytes);
    CHECK(wat::disassemble(wat::assemble(first)) == first);
    CHECK(first.find("(type (;2;) (sub (struct (field (mut i32)) (field (ref null 3)))))") != std::string::npos);
    CHECK(first.find("(type (;4;) (sub final 0 (struct") != std::string::npos);
    CHECK(first.find("br_on_cast 0 (ref null 2) (ref 4)") != std::string::npos);
    CHECK(first.find("array.new_fixed 1 2") != std::string::npos);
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
