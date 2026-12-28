#include <doctest/doctest.h>

#include <atomic>
#include <cstring>
#include <string>

#include "bronze/bronze_c_api.h"

namespace {

struct CallbackCounter {
    std::atomic<int>* dtorCount = nullptr;
    int bias = 0;
};

void destroyCounter(void* p) {
    auto* c = static_cast<CallbackCounter*>(p);
    if (c && c->dtorCount) c->dtorCount->fetch_add(1, std::memory_order_relaxed);
    delete c;
}

bronze_value_t cHostAdd(
    void* userdata, bronze_value_t, const bronze_value_t* args, size_t argc) {
    auto* c = static_cast<CallbackCounter*>(userdata);
    double sum = c ? static_cast<double>(c->bias) : 0.0;
    for (size_t i = 0; i < argc; ++i) {
        sum += bronze_c_to_double(args[i]);
    }
    return bronze_c_from_double(sum);
}

bronze_value_t cHostThrow(void*, bronze_value_t, const bronze_value_t*, size_t) {
    bronze_c_set_pending_type_error("invalid C host argument");
    return bronze_c_undefined();
}

struct CompartmentJobCtx {
    double out = 0.0;
};

void compartmentEvalJob(void* arg) {
    auto* ctx = static_cast<CompartmentJobCtx*>(arg);
    bronze_call_result_t res = bronze_c_eval_script("let s = 0; for (let i = 1; i <= 5; i++) s += i; s;", 0, nullptr);
    if (!res.thrown) ctx->out = bronze_c_to_double(res.value);
}

}  // namespace

TEST_CASE("bronze_c_api version, eval, values, and exceptions") {
    CHECK(std::strcmp(bronze_c_version_string(), BRONZE_VERSION_STRING) == 0);
    CHECK(bronze_c_abi_fingerprint() != 0);

    bronze_call_result_t r1 = bronze_c_eval_script("20 + 22", 0, nullptr);
    CHECK(r1.thrown == 0);
    CHECK(bronze_c_is_number(r1.value) == 1);
    CHECK(bronze_c_to_double(r1.value) == doctest::Approx(42.0));
    CHECK(bronze_c_to_int64(r1.value) == 42);

    bronze_call_result_t rStr = bronze_c_eval_script("'hello ' + 'bronze'", 0, nullptr);
    CHECK(rStr.thrown == 0);
    CHECK(bronze_c_is_string(rStr.value) == 1);
    size_t len = 0;
    char* utf8 = bronze_c_to_utf8(rStr.value, &len);
    REQUIRE(utf8 != nullptr);
    CHECK(len == 12);
    CHECK(std::string(utf8, len) == "hello bronze");
    bronze_c_free_string(utf8);

    bronze_call_result_t rErr = bronze_c_eval_script("throw new RangeError('boom')", 0, nullptr);
    CHECK(rErr.thrown == 1);
    char* msg = bronze_c_format_exception(rErr.value);
    REQUIRE(msg != nullptr);
    CHECK(std::string(msg).find("RangeError: boom") != std::string::npos);
    bronze_c_free_string(msg);
}

TEST_CASE("bronze_c_api objects, arrays, JSON, host callbacks, and FFI throws") {
    bronze_value_t obj = bronze_c_create_object();
    CHECK(bronze_c_is_object(obj) == 1);
    bronze_c_set_property(obj, "answer", bronze_c_from_double(42));
    CHECK(bronze_c_to_double(bronze_c_get_property(obj, "answer")) == doctest::Approx(42.0));
    CHECK(bronze_c_delete_property(obj, "answer") == 1);
    CHECK(bronze_c_is_undefined(bronze_c_get_property(obj, "answer")) == 1);

    bronze_value_t arr = bronze_c_create_array(2);
    bronze_c_set_element(arr, 0, bronze_c_from_cstr("a"));
    bronze_c_set_element(arr, 1, bronze_c_from_bool(1));
    CHECK(bronze_c_to_bool(bronze_c_get_element(arr, 1)) == 1);

    bronze_call_result_t parsed = bronze_c_parse_json("{\"x\":7,\"y\":8}", 0);
    CHECK(parsed.thrown == 0);
    CHECK(bronze_c_to_double(bronze_c_get_property(parsed.value, "y")) == doctest::Approx(8.0));

    std::atomic<int> dtorCount{0};
    auto* box = new CallbackCounter{&dtorCount, 100};
    bronze_value_t addFn = bronze_c_make_function(&cHostAdd, box, &destroyCounter, 2, "cAdd");
    bronze_value_t throwFn = bronze_c_make_function(&cHostThrow, nullptr, nullptr, 0, "cThrow");
    CHECK(bronze_c_is_function(addFn) == 1);

    bronze_c_register_global("cAdd", addFn);
    bronze_c_register_global("cThrow", throwFn);

    const char* globals[] = {"cAdd", "cThrow"};
    bronze_eval_options_t opts{};
    opts.filename = "c_api_host_test.js";
    opts.host_globals = globals;
    opts.host_global_count = 2;

    bronze_call_result_t res = bronze_c_eval_script(
        "let caught = '';\n"
        "try { cThrow(); } catch (e) { caught = e.name + ':' + e.message; }\n"
        "({ sum: cAdd(3, 4), caught });\n",
        0, &opts);
    CHECK(res.thrown == 0);
    CHECK(bronze_c_to_double(bronze_c_get_property(res.value, "sum")) == doctest::Approx(107.0));
    char* caught = bronze_c_to_utf8(bronze_c_get_property(res.value, "caught"), nullptr);
    REQUIRE(caught != nullptr);
    CHECK(std::string(caught) == "TypeError:invalid C host argument");
    bronze_c_free_string(caught);
}

TEST_CASE("bronze_c_api persistent handles, promises, typed arrays, and compartments") {
    bronze_value_t obj = bronze_c_create_object();
    bronze_c_set_property(obj, "k", bronze_c_from_double(99));
    bronze_persistent_t* p = bronze_c_persistent_new(obj);
    REQUIRE(p != nullptr);
    bronze_c_collect_garbage();
    CHECK(bronze_c_to_double(bronze_c_get_property(bronze_c_persistent_get(p), "k")) ==
          doctest::Approx(99.0));
    bronze_c_persistent_free(p);

    bronze_value_t ta = bronze_c_create_typed_array(BRONZE_ELEM_FLOAT32, 4);
    CHECK(bronze_c_is_typed_array(ta) == 1);
    bronze_typed_array_info_t info{};
    CHECK(bronze_c_typed_array_info(ta, &info) == 1);
    REQUIRE(info.data != nullptr);
    CHECK(info.element_count == 4);
    CHECK(info.bytes_per_element == 4);
    CHECK(info.element_kind == BRONZE_ELEM_FLOAT32);
    reinterpret_cast<float*>(info.data)[2] = 3.5f;
    CHECK(bronze_c_to_double(bronze_c_get_element(ta, 2)) == doctest::Approx(3.5));

    bronze_value_t ab = bronze_c_create_array_buffer(16);
    CHECK(bronze_c_is_array_buffer(ab) == 1);
    uint8_t* abData = nullptr;
    uint32_t abLen = 0;
    CHECK(bronze_c_array_buffer_info(ab, &abData, &abLen) == 1);
    CHECK(abData != nullptr);
    CHECK(abLen == 16);

    bronze_value_t prom = bronze_c_create_promise();
    CHECK(bronze_c_is_promise(prom) == 1);
    bronze_c_register_global("__testProm", prom);
    const char* pglobals[] = {"__testProm"};
    bronze_eval_options_t popts{};
    popts.host_globals = pglobals;
    popts.host_global_count = 1;
    bronze_call_result_t pRes = bronze_c_eval_script(
        "globalThis.__got = 0; __testProm.then(v => { globalThis.__got = v * 2; });", 0, &popts);
    CHECK(pRes.thrown == 0);
    bronze_c_resolve_promise(prom, bronze_c_from_double(21));
    bronze_c_drain_microtasks();
    CHECK(bronze_c_microtasks_pending() == 0);
    bronze_call_result_t got = bronze_c_eval_script("globalThis.__got", 0, nullptr);
    CHECK(bronze_c_to_double(got.value) == doctest::Approx(42.0));

    bronze_realm_t* realm = bronze_c_create_realm();
    REQUIRE(realm != nullptr);
    bronze_compartment_t* comp = bronze_c_create_compartment(realm, 5000.0, 0, "c_api_comp");
    REQUIRE(comp != nullptr);
    CompartmentJobCtx jobCtx{};
    bronze_compartment_status_t st = bronze_c_compartment_run(comp, &compartmentEvalJob, &jobCtx);
    CHECK(st.state == BRONZE_COMPARTMENT_IDLE);
    CHECK(jobCtx.out == doctest::Approx(15.0));
    bronze_c_compartment_status_free(&st);
    bronze_c_destroy_compartment(comp);
    bronze_c_destroy_realm(realm);
}
