#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "runtime/exception.h"
#include "runtime/gc.h"
#include "runtime/heap.h"
#include "runtime/pc_table.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_state.h"
#include "runtime/stack_trace.h"
#include "runtime/string.h"
#include "runtime/typed_array.h"
#include "wasm/compile/compile.h"
#include "wasm/module.h"
#include "wasm/rt/runtime.h"

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Small modules, built from bytes, compiled and run.

using namespace bronze::wasm;
namespace runtime = bronze::runtime;
using bronze::ArrayBufferHeader;
using bronze::Rooted;
using bronze::ShadowStackFrame;
using bronze::StringHeader;
using bronze::Value;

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

// The code section: each function's local declarations and instructions.
Bytes code(std::initializer_list<Bytes> bodies) {
    Bytes payload{static_cast<uint8_t>(bodies.size())};
    for (const Bytes& body : bodies) append(payload, sized(body));
    return section(10, payload);
}

const Bytes kI32ToI32 = section(1, {0x01, 0x60, 0x01, 0x7F, 0x01, 0x7F});
const Bytes kToI32 = section(1, {0x01, 0x60, 0x00, 0x01, 0x7F});
const Bytes kOneFunction = section(3, {0x01, 0x00});
const Bytes kExportFirst = section(7, {0x01, 0x01, 'f', 0x00, 0x00});

std::shared_ptr<const CompiledModule> compile(const Bytes& bytes) {
    CompileError invalid;
    std::unique_ptr<Module> module = decodeModule(bytes, invalid);
    REQUIRE_MESSAGE(module != nullptr, invalid.message.c_str());
    CompileOptions options;
    options.verify = true;
    std::string error;
    std::shared_ptr<const CompiledModule> compiled = compileModule(std::move(module), error, options);
    REQUIRE_MESSAGE(compiled != nullptr, error.c_str());
    return compiled;
}

Pinned<Instance> instantiate(const Bytes& bytes, const std::vector<Extern>& imports = {}) {
    return Instance::instantiate(compile(bytes), imports);
}

std::vector<Slot> call(const Func* func, const std::vector<Slot>& args = {}) {
    std::vector<Slot> results(func->signature->results.size());
    callFunc(func, args, results);
    return results;
}

int32_t callI32(const Func* func, std::initializer_list<int32_t> args = {}) {
    std::vector<Slot> slots;
    for (int32_t v : args) slots.push_back(Slot::fromI32(v));
    return call(func, slots).at(0).i32();
}

// What the call throws, as "Name: message"; empty if it returns.
std::string thrownBy(const Func* func, std::initializer_list<int32_t> args = {}) {
    Value thrown;
    if (!runtime::rtTryCatch([&] { callI32(func, args); }, thrown)) return "";
    std::string text;
    return runtime::rtErrorText(thrown, text) ? text : "not an error";
}

void doubleIt(HostCall& host) {
    const int32_t v = host.arg(0).i32();
    if (v < 0) runtime::rtThrowTypeError("negative");
    host.setResult(0, Slot::fromI32(v * 2));
}

}  // namespace

TEST_CASE("a loop over locals") {
    ShadowStackFrame frame;
    // loop; sum += n; br_if 0 (n -= 1); end; sum
    const Pinned<Instance> instance = instantiate(
        wasm({kI32ToI32, kOneFunction, kExportFirst,
              code({{0x01, 0x01, 0x7F, 0x03, 0x40, 0x20, 0x01, 0x20, 0x00, 0x6A, 0x21, 0x01, 0x20, 0x00,
                     0x41, 0x01, 0x6B, 0x22, 0x00, 0x0D, 0x00, 0x0B, 0x20, 0x01, 0x0B}})}));
    CHECK(callI32(instance->exportAt(0).func, {10}) == 55);
    CHECK(callI32(instance->exportAt(0).func, {100000}) == 705082704);
}

TEST_CASE("division traps") {
    ShadowStackFrame frame;
    const Pinned<Instance> instance =
        instantiate(wasm({section(1, {0x01, 0x60, 0x02, 0x7F, 0x7F, 0x01, 0x7F}), kOneFunction, kExportFirst,
                          code({{0x00, 0x20, 0x00, 0x20, 0x01, 0x6D, 0x0B}})}));
    const Func* divide = instance->exportAt(0).func;
    CHECK(callI32(divide, {-7, 2}) == -3);
    CHECK(thrownBy(divide, {1, 0}) == "Error: divide by zero");
    CHECK(thrownBy(divide, {INT32_MIN, -1}) == "Error: divide result unrepresentable");
}

TEST_CASE("memory is checked, also where the address does not change in a loop") {
    ShadowStackFrame frame;
    // f: load n. g: loop; sum += load n; br_if 0 ((i += 1) < 3); end; sum
    const Pinned<Instance> instance = instantiate(wasm(
        {kI32ToI32, section(3, {0x02, 0x00, 0x00}), section(5, {0x01, 0x00, 0x01}),
         section(7, {0x02, 0x01, 'f', 0x00, 0x00, 0x01, 'g', 0x00, 0x01}),
         code({{0x00, 0x20, 0x00, 0x28, 0x02, 0x00, 0x0B},
               {0x01, 0x02, 0x7F, 0x03, 0x40, 0x20, 0x01, 0x20, 0x00, 0x28, 0x02, 0x00, 0x6A, 0x21, 0x01,
                0x20, 0x02, 0x41, 0x01, 0x6A, 0x22, 0x02, 0x41, 0x03, 0x48, 0x0D, 0x00, 0x0B, 0x20, 0x01,
                0x0B}}),
         section(11, {0x01, 0x00, 0x41, 0x00, 0x0B, 0x04, 0x2A, 0x00, 0x00, 0x00})}));
    const Func* load = instance->exportAt(0).func;
    const Func* loop = instance->exportAt(1).func;
    CHECK(callI32(load, {0}) == 42);
    CHECK(callI32(load, {65532}) == 0);
    CHECK(thrownBy(load, {65533}) == "Error: memory access out of bounds");
    CHECK(thrownBy(load, {-1}) == "Error: memory access out of bounds");
    CHECK(callI32(loop, {0}) == 126);
    CHECK(thrownBy(loop, {-4}) == "Error: memory access out of bounds");
}

TEST_CASE("growth detaches the memory's buffer") {
    ShadowStackFrame frame;
    const Pinned<Instance> instance = instantiate(
        wasm({kI32ToI32, kOneFunction, section(5, {0x01, 0x01, 0x01, 0x03}),
              section(7, {0x02, 0x01, 'f', 0x00, 0x00, 0x01, 'm', 0x02, 0x00}),
              code({{0x00, 0x20, 0x00, 0x40, 0x00, 0x0B}})}));
    const Func* grow = instance->exportAt(0).func;
    auto* memory = static_cast<MemoryObject*>(instance->exportAt(1).entity);
    Rooted<Value> before{memory->buffer()};
    CHECK(memory->buffer().rawBits() == before.get().rawBits());
    CHECK(isMemoryBuffer(before.get()));
    CHECK(callI32(grow, {1}) == 1);
    CHECK(before.get().asObject<ArrayBufferHeader>()->isDetached());
    CHECK(memory->buffer().asObject<ArrayBufferHeader>()->byteLength == 2u * 65536u);
    CHECK(callI32(grow, {2}) == -1);
}

TEST_CASE("host functions are called and may throw") {
    ShadowStackFrame frame;
    // h(n) + 1
    const Bytes bytes = wasm({kI32ToI32, section(2, {0x01, 0x01, 'm', 0x01, 'h', 0x00, 0x00}), kOneFunction,
                              section(7, {0x01, 0x01, 'f', 0x00, 0x01}),
                              code({{0x00, 0x20, 0x00, 0x10, 0x00, 0x41, 0x01, 0x6A, 0x0B}})});
    const ValType i32[1] = {ValType::I32};
    const Pinned<HostFunction> host =
        HostFunction::create(internSignature(i32, i32), &doubleIt, Value::fromUndefined());
    const Pinned<Instance> instance = instantiate(bytes, {Extern::of(host->func())});
    CHECK(callI32(instance->exportAt(0).func, {20}) == 41);
    CHECK(thrownBy(instance->exportAt(0).func, {-1}) == "TypeError: negative");

    const Pinned<HostFunction> wrong = HostFunction::create(internSignature(i32, {}), &doubleIt, Value::fromUndefined());
    Value thrown;
    REQUIRE(runtime::rtTryCatch([&] { instantiate(bytes, {Extern::of(wrong->func())}); }, thrown));
    std::string text;
    REQUIRE(runtime::rtErrorText(thrown, text));
    CHECK(text == "Error: WebAssembly.Instance(): Import #0 \"m\" \"h\": "
                  "imported function does not match the expected type");
}

TEST_CASE("indirect calls check signatures between modules") {
    ShadowStackFrame frame;
    // A table of two, the first a function returning 7.
    const Pinned<Instance> owner = instantiate(
        wasm({kToI32, kOneFunction, section(4, {0x01, 0x70, 0x00, 0x02}),
              section(7, {0x01, 0x01, 't', 0x01, 0x00}), section(9, {0x01, 0x00, 0x41, 0x00, 0x0B, 0x01, 0x00}),
              code({{0x00, 0x41, 0x07, 0x0B}})}));
    // f(n) = table[n] called as () -> i32, g(n) the same as () -> i64.
    const Pinned<Instance> caller = instantiate(
        wasm({section(1, {0x03, 0x60, 0x01, 0x7F, 0x01, 0x7F, 0x60, 0x00, 0x01, 0x7F, 0x60, 0x00, 0x01, 0x7E}),
              section(2, {0x01, 0x01, 'm', 0x01, 't', 0x01, 0x70, 0x00, 0x02}), section(3, {0x02, 0x00, 0x00}),
              section(7, {0x02, 0x01, 'f', 0x00, 0x00, 0x01, 'g', 0x00, 0x01}),
              code({{0x00, 0x20, 0x00, 0x11, 0x01, 0x00, 0x0B}, {0x00, 0x20, 0x00, 0x11, 0x02, 0x00, 0xA7, 0x0B}})}),
        {owner->exportAt(0)});
    const Func* right = caller->exportAt(0).func;
    CHECK(callI32(right, {0}) == 7);
    CHECK(thrownBy(right, {1}) == "Error: null function or function signature mismatch");
    CHECK(thrownBy(right, {2}) == "Error: table index is out of bounds");
    CHECK(thrownBy(caller->exportAt(1).func, {0}) == "Error: null function or function signature mismatch");
}

TEST_CASE("tail calls use no stack") {
    ShadowStackFrame frame;
    // even(n) = n == 0 ? 1 : odd(n - 1), and odd(n) = n == 0 ? 0 : even(n - 1)
    const Pinned<Instance> instance = instantiate(
        wasm({kI32ToI32, section(3, {0x02, 0x00, 0x00}), kExportFirst,
              code({{0x00, 0x20, 0x00, 0x45, 0x04, 0x40, 0x41, 0x01, 0x0F, 0x0B, 0x20, 0x00, 0x41, 0x01, 0x6B,
                     0x12, 0x01, 0x0B},
                    {0x00, 0x20, 0x00, 0x45, 0x04, 0x40, 0x41, 0x00, 0x0F, 0x0B, 0x20, 0x00, 0x41, 0x01, 0x6B,
                     0x12, 0x00, 0x0B}})}));
    CHECK(callI32(instance->exportAt(0).func, {1000000}) == 1);
    CHECK(callI32(instance->exportAt(0).func, {1000001}) == 0);
}

TEST_CASE("exceptions are caught by tag, and traps are not") {
    ShadowStackFrame frame;
    // f(n): the payload of what g(n) throws, caught by a try_table
    const Pinned<Instance> caught = instantiate(
        wasm({section(1, {0x02, 0x60, 0x01, 0x7F, 0x01, 0x7F, 0x60, 0x01, 0x7F, 0x00}),
              section(3, {0x02, 0x00, 0x01}), section(13, {0x01, 0x00, 0x01}),
              section(7, {0x02, 0x01, 'f', 0x00, 0x00, 0x01, 'g', 0x00, 0x01}),
              code({{0x00, 0x02, 0x7F, 0x1F, 0x40, 0x01, 0x00, 0x00, 0x00, 0x20, 0x00, 0x10, 0x01, 0x0B, 0x41,
                     0x7F, 0x0F, 0x0B, 0x0B},
                    {0x00, 0x20, 0x00, 0x08, 0x00, 0x0B}})}));
    CHECK(callI32(caught->exportAt(0).func, {9}) == 9);

    Value thrown;
    REQUIRE(runtime::rtTryCatch([&] { call(caught->exportAt(1).func, {Slot::fromI32(5)}); }, thrown));
    const ExceptionData* data = exceptionOf(thrown);
    REQUIRE(data != nullptr);
    REQUIRE(data->payload.size() == 1u);
    CHECK(data->payload[0].i32() == 5);

    // catch_all around a call that traps
    const Pinned<Instance> trapped = instantiate(
        wasm({section(1, {0x02, 0x60, 0x00, 0x01, 0x7F, 0x60, 0x00, 0x00}), section(3, {0x02, 0x00, 0x01}),
              kExportFirst,
              code({{0x00, 0x02, 0x40, 0x1F, 0x40, 0x01, 0x02, 0x00, 0x10, 0x01, 0x0B, 0x0B, 0x41, 0x05, 0x0B},
                    {0x00, 0x00, 0x0B}})}));
    CHECK(thrownBy(trapped->exportAt(0).func) == "Error: unreachable");
}

TEST_CASE("the older try, catch, rethrow and delegate") {
    ShadowStackFrame frame;
    const Pinned<Instance> instance = instantiate(
        wasm({section(1, {0x02, 0x60, 0x01, 0x7F, 0x01, 0x7F, 0x60, 0x01, 0x7F, 0x00}),
              section(3, {0x04, 0x00, 0x01, 0x00, 0x00}), section(13, {0x01, 0x00, 0x01}),
              section(7, {0x03, 0x01, 'f', 0x00, 0x00, 0x01, 'h', 0x00, 0x02, 0x01, 'd', 0x00, 0x03}),
              code({// f: try g(n); -1 catch 0 (payload + 100) catch_all -2 end
                    {0x00, 0x06, 0x7F, 0x20, 0x00, 0x10, 0x01, 0x41, 0x7F, 0x07, 0x00, 0x41, 0xE4, 0x00, 0x6A,
                     0x19, 0x41, 0x7E, 0x0B, 0x0B},
                    // g: throws a nonzero n
                    {0x00, 0x20, 0x00, 0x04, 0x40, 0x20, 0x00, 0x08, 0x00, 0x0B, 0x0B},
                    // h: try (try g(n); 1 catch_all rethrow 0 end) catch 0 (payload + 10) end
                    {0x00, 0x06, 0x7F, 0x06, 0x7F, 0x20, 0x00, 0x10, 0x01, 0x41, 0x01, 0x19, 0x09, 0x00, 0x0B,
                     0x07, 0x00, 0x41, 0x0A, 0x6A, 0x0B, 0x0B},
                    // d: try (try (try g(n); 1 delegate 1) catch_all -5 end) catch 0 (payload + 20) end
                    {0x00, 0x06, 0x7F, 0x06, 0x7F, 0x06, 0x7F, 0x20, 0x00, 0x10, 0x01, 0x41, 0x01, 0x18, 0x01,
                     0x19, 0x41, 0x7B, 0x0B, 0x07, 0x00, 0x41, 0x14, 0x6A, 0x0B, 0x0B}})}));
    const Func* caught = instance->exportAt(0).func;
    const Func* rethrown = instance->exportAt(1).func;
    const Func* delegated = instance->exportAt(2).func;
    CHECK(callI32(caught, {0}) == -1);
    CHECK(callI32(caught, {5}) == 105);
    CHECK(callI32(rethrown, {0}) == 1);
    CHECK(callI32(rethrown, {7}) == 17);
    CHECK(callI32(delegated, {0}) == 1);
    CHECK(callI32(delegated, {3}) == 23);
}

TEST_CASE("vectors") {
    ShadowStackFrame frame;
    // Lane 0 of 0..15 reversed.
    Bytes reversed{0x00, 0xFD, 0x0C};
    for (uint8_t i = 0; i < 16; ++i) reversed.push_back(i);
    append(reversed, {0xFD, 0x0C});
    for (uint8_t i = 0; i < 16; ++i) reversed.push_back(i);
    append(reversed, {0xFD, 0x0D});
    for (uint8_t i = 0; i < 16; ++i) reversed.push_back(static_cast<uint8_t>(15 - i));
    append(reversed, {0xFD, 0x16, 0x00, 0x20, 0x00, 0x6A, 0x0B});
    const Pinned<Instance> instance = instantiate(
        wasm({kI32ToI32, section(3, {0x03, 0x00, 0x00, 0x00}),
              section(7, {0x03, 0x01, 'f', 0x00, 0x00, 0x01, 'g', 0x00, 0x01, 0x01, 'h', 0x00, 0x02}),
              code({reversed,
                    // i8x16 n + n, saturating; lane 3
                    {0x00, 0x20, 0x00, 0xFD, 0x0F, 0x20, 0x00, 0xFD, 0x0F, 0xFD, 0x6F, 0xFD, 0x15, 0x03, 0x0B},
                    // the sign bits of sixteen lanes of n
                    {0x00, 0x20, 0x00, 0xFD, 0x0F, 0xFD, 0x64, 0x0B}})}));
    CHECK(callI32(instance->exportAt(0).func, {0}) == 15);
    CHECK(callI32(instance->exportAt(1).func, {100}) == 127);
    CHECK(callI32(instance->exportAt(1).func, {-100}) == -128);
    CHECK(callI32(instance->exportAt(1).func, {3}) == 6);
    CHECK(callI32(instance->exportAt(2).func, {-1}) == 0xFFFF);
    CHECK(callI32(instance->exportAt(2).func, {1}) == 0);
}

TEST_CASE("a table keeps its JS values through collections") {
    ShadowStackFrame frame;
    // f(v): table[0] = v. g(): table[0]
    const Pinned<Instance> instance = instantiate(
        wasm({section(1, {0x02, 0x60, 0x01, 0x6F, 0x00, 0x60, 0x00, 0x01, 0x6F}), section(3, {0x02, 0x00, 0x01}),
              section(4, {0x01, 0x6F, 0x00, 0x01}),
              section(7, {0x02, 0x01, 'f', 0x00, 0x00, 0x01, 'g', 0x00, 0x01}),
              code({{0x00, 0x41, 0x00, 0x20, 0x00, 0x26, 0x00, 0x0B}, {0x00, 0x41, 0x00, 0x25, 0x00, 0x0B}})}));
    const Func* set = instance->exportAt(0).func;
    const Func* get = instance->exportAt(1).func;
    CHECK(call(get).at(0).lo == kNullExternBits);
    const std::string_view text = "a string only the table holds";
    call(set, {Slot::fromBits(runtime::rtMakeString(text).rawBits())});
    runtime::rtHeap().collect_minor();
    runtime::rtHeap().collect();
    const Value kept(call(get).at(0).lo);
    REQUIRE(kept.isString());
    const auto* string = kept.asString<StringHeader>();
    CHECK((std::string_view(string->latin1Data(), string->length) == text));
}

TEST_CASE("endless recursion is a stack overflow") {
    ShadowStackFrame frame;
    // f() + 1
    const Pinned<Instance> instance = instantiate(
        wasm({kToI32, kOneFunction, kExportFirst, code({{0x00, 0x10, 0x00, 0x41, 0x01, 0x6A, 0x0B}})}));
    CHECK(thrownBy(instance->exportAt(0).func) == "RangeError: Maximum call stack size exceeded");
}

TEST_CASE("a frame has its function's name, index and offset") {
    ShadowStackFrame frame;
    // Module "m", whose f is `unreachable` at offset 31.
    const Pinned<Instance> instance = instantiate(
        wasm({kToI32, kOneFunction, kExportFirst, code({{0x00, 0x00, 0x0B}}),
              section(0, {0x04, 'n', 'a', 'm', 'e', 0x00, 0x02, 0x01, 'm', 0x01, 0x04, 0x01, 0x00, 0x01, 'f'})}));
    runtime::CodeSite site;
    REQUIRE(runtime::find_code_site(instance->exportAt(0).func->code, site));
    CHECK((std::string_view(site.desc->name) == "m.f"));
    const std::string_view file = site.file;
    CHECK(file.starts_with("wasm://wasm/m-"));
    CHECK(file.ends_with(":wasm-function[0]"));
    bronze::pctable::Reader positions(site.range->pc_table, site.range->pc_count);
    bronze_pc_entry position{};
    bool trapFound = false;
    while (positions.next(position)) trapFound = trapFound || position.line == 31;
    CHECK(trapFound);
}
