#include "bronze/bronze_c_api.h"

#include <cstdlib>
#include <cstring>
#include <exception>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "embed/embed.h"
#include "eval/eval.h"

using namespace bronze;

struct bronze_persistent_t {
    embed::Persistent handle;
    explicit bronze_persistent_t(Value v) : handle(v) {}
};

namespace {

enum class PendingExceptionKind : uint8_t {
    None = 0,
    Error = 1,
    TypeError = 2,
    RangeError = 3,
    Value = 4,
};

struct PendingExceptionState {
    PendingExceptionKind kind = PendingExceptionKind::None;
    std::string message;
    uint64_t valueBits = 0;

    void clear() {
        kind = PendingExceptionKind::None;
        message.clear();
        valueBits = 0;
    }
};

thread_local std::string t_lastError;
thread_local PendingExceptionState t_pendingException;

void setLastError(std::string_view msg) {
    t_lastError.assign(msg);
}

void setLastError(const std::exception& e) {
    t_lastError = e.what();
}

char* dupCString(std::string_view s) {
    char* out = static_cast<char*>(std::malloc(s.size() + 1));
    if (!out) return nullptr;
    if (!s.empty()) std::memcpy(out, s.data(), s.size());
    out[s.size()] = '\0';
    return out;
}

std::string_view toView(const char* s, size_t len) {
    if (!s) return {};
    return len == 0 ? std::string_view(s) : std::string_view(s, len);
}

eval::EvalOptions toEvalOptions(const bronze_eval_options_t* opts) {
    eval::EvalOptions out;
    if (!opts) return out;
    if (opts->filename && opts->filename[0] != '\0') {
        out.filename = opts->filename;
    }
    out.classicScript = (opts->classic_script != 0);
    if (opts->host_globals && opts->host_global_count > 0) {
        out.hostGlobals.reserve(opts->host_global_count);
        for (size_t i = 0; i < opts->host_global_count; ++i) {
            if (opts->host_globals[i]) {
                out.hostGlobals.emplace_back(opts->host_globals[i]);
            }
        }
    }
    if (opts->code_cache_dir && opts->code_cache_dir[0] != '\0') {
        out.codeCacheDir = opts->code_cache_dir;
    }
    return out;
}

bronze_call_result_t toCallResult(const embed::CallResult& cr) {
    return bronze_call_result_t{cr.value.rawBits(), cr.thrown ? 1 : 0};
}

bronze_compartment_status_t toCCompartmentStatus(const embed::CompartmentStatus& st) {
    bronze_compartment_status_t out{};
    out.state = static_cast<int>(st.state);
    out.uncaught = st.uncaught.empty() ? nullptr : dupCString(st.uncaught);
    out.termination_reason = st.terminationReason.empty() ? nullptr : dupCString(st.terminationReason);
    out.termination_site = st.terminationSite.empty() ? nullptr : dupCString(st.terminationSite);
    return out;
}

struct CCallbackBox {
    bronze_c_native_fn fn = nullptr;
    void* userdata = nullptr;
    bronze_c_finalizer_fn dtor = nullptr;
};

void destroyCCallbackBox(void* p) {
    auto* box = static_cast<CCallbackBox*>(p);
    if (!box) return;
    if (box->dtor) box->dtor(box->userdata);
    delete box;
}

Value invokeCCallback(void* data, Value thisValue, std::span<const Value> args) {
    auto* box = static_cast<CCallbackBox*>(data);
    if (!box || !box->fn) return embed::undefined();

    t_pendingException.clear();
    bronze_value_t inlineArgs[embed::kFastInlineArgs];
    std::vector<bronze_value_t> heapArgs;
    const bronze_value_t* argPtr = nullptr;
    if (!args.empty()) {
        if (args.size() <= embed::kFastInlineArgs) {
            for (size_t i = 0; i < args.size(); ++i) inlineArgs[i] = args[i].rawBits();
            argPtr = inlineArgs;
        } else {
            heapArgs.resize(args.size());
            for (size_t i = 0; i < args.size(); ++i) heapArgs[i] = args[i].rawBits();
            argPtr = heapArgs.data();
        }
    }

    const bronze_value_t ret = box->fn(box->userdata, thisValue.rawBits(), argPtr, args.size());
    if (t_pendingException.kind != PendingExceptionKind::None) {
        const PendingExceptionKind kind = t_pendingException.kind;
        std::string msg = std::move(t_pendingException.message);
        const uint64_t bits = t_pendingException.valueBits;
        t_pendingException.clear();
        switch (kind) {
            case PendingExceptionKind::Error:
                return embed::throwError(msg);
            case PendingExceptionKind::TypeError:
                return embed::throwTypeError(msg);
            case PendingExceptionKind::RangeError:
                return embed::throwRangeError(msg);
            case PendingExceptionKind::Value:
                return embed::throwValue(Value::fromRawBits(bits));
            case PendingExceptionKind::None:
                break;
        }
    }
    return Value::fromRawBits(ret);
}

}  // namespace

extern "C" {

const char* bronze_c_version_string(void) {
    return BRONZE_VERSION_STRING;
}

uint32_t bronze_c_abi_fingerprint(void) {
    return embed::abiFingerprint();
}

void bronze_c_setup_io(void) {
    embed::setupIo();
}

void bronze_c_install_dynamic_hooks(void) {
    eval::installDefaultDynamicHooks();
}

void bronze_c_stop_background_compiles(void) {
    eval::stopBackgroundCompiles();
}

const char* bronze_c_last_error(void) {
    return t_lastError.c_str();
}

void bronze_c_free_string(char* str) {
    std::free(str);
}

char* bronze_c_format_exception(bronze_value_t thrown) {
    try {
        return dupCString(embed::uncaughtReport(Value::fromRawBits(thrown)));
    } catch (const std::exception& e) {
        setLastError(e);
        return nullptr;
    } catch (...) {
        setLastError("bronze_c_format_exception failed");
        return nullptr;
    }
}

bronze_call_result_t bronze_c_eval_script(
    const char* source, size_t len, const bronze_eval_options_t* opts) {
    if (!source) {
        setLastError("bronze_c_eval_script: null source");
        return bronze_call_result_t{embed::undefined().rawBits(), 0};
    }
    try {
        t_lastError.clear();
        return toCallResult(eval::evalScript(toView(source, len), toEvalOptions(opts)));
    } catch (const std::exception& e) {
        setLastError(e);
        return bronze_call_result_t{embed::undefined().rawBits(), 0};
    } catch (...) {
        setLastError("Unknown exception in bronze_c_eval_script");
        return bronze_call_result_t{embed::undefined().rawBits(), 0};
    }
}

bronze_call_result_t bronze_c_eval_file(
    const char* file_path, const bronze_eval_options_t* opts) {
    if (!file_path) {
        setLastError("bronze_c_eval_file: null file_path");
        return bronze_call_result_t{embed::undefined().rawBits(), 0};
    }
    try {
        t_lastError.clear();
        return toCallResult(eval::evalFile(file_path, toEvalOptions(opts)));
    } catch (const std::exception& e) {
        setLastError(e);
        return bronze_call_result_t{embed::undefined().rawBits(), 0};
    } catch (...) {
        setLastError("Unknown exception in bronze_c_eval_file");
        return bronze_call_result_t{embed::undefined().rawBits(), 0};
    }
}

int bronze_c_build_module(
    const char* source, size_t len, const bronze_eval_options_t* opts,
    const char* module_path, const char* record_path, char** err_out) {
    if (err_out) *err_out = nullptr;
    if (!source || !module_path || !record_path) {
        setLastError("bronze_c_build_module: null argument");
        if (err_out) *err_out = dupCString(t_lastError);
        return 0;
    }
    try {
        t_lastError.clear();
        eval::ModuleBuildResult res = eval::buildModule(
            toView(source, len), toEvalOptions(opts), module_path, record_path);
        if (!res.success) {
            setLastError(res.errorMessage.empty() ? "module build failed" : res.errorMessage);
            if (err_out) *err_out = dupCString(t_lastError);
            return 0;
        }
        return 1;
    } catch (const std::exception& e) {
        setLastError(e);
        if (err_out) *err_out = dupCString(t_lastError);
        return 0;
    } catch (...) {
        setLastError("Unknown exception in bronze_c_build_module");
        if (err_out) *err_out = dupCString(t_lastError);
        return 0;
    }
}

int bronze_c_load_and_run_module(
    const char* source, size_t len, const bronze_eval_options_t* opts,
    const char* record_path, bronze_call_result_t* out_result) {
    if (out_result) {
        out_result->value = embed::undefined().rawBits();
        out_result->thrown = 0;
    }
    if (!source || !record_path) {
        setLastError("bronze_c_load_and_run_module: null argument");
        return 0;
    }
    try {
        t_lastError.clear();
        const eval::EvalOptions evalOpts = toEvalOptions(opts);
        eval::LoadedModule loaded = eval::loadModule(toView(source, len), evalOpts, record_path);
        if (!loaded.ok) {
            setLastError(loaded.why.empty() ? "module load failed" : loaded.why);
            return 0;
        }
        embed::CallResult cr = eval::runModule(loaded, evalOpts);
        if (out_result) *out_result = toCallResult(cr);
        return 1;
    } catch (const std::exception& e) {
        setLastError(e);
        return 0;
    } catch (...) {
        setLastError("Unknown exception in bronze_c_load_and_run_module");
        return 0;
    }
}

bronze_value_t bronze_c_undefined(void) { return embed::undefined().rawBits(); }
bronze_value_t bronze_c_null(void) { return embed::null().rawBits(); }
bronze_value_t bronze_c_from_double(double d) { return embed::fromDouble(d).rawBits(); }
bronze_value_t bronze_c_from_bool(int b) { return embed::fromBool(b != 0).rawBits(); }

bronze_value_t bronze_c_from_cstr(const char* utf8) {
    if (!utf8) return embed::fromUtf8({}).rawBits();
    try {
        return embed::fromUtf8(utf8).rawBits();
    } catch (const std::exception& e) {
        setLastError(e);
        return embed::undefined().rawBits();
    }
}

bronze_value_t bronze_c_from_utf8(const char* utf8, size_t len) {
    try {
        return embed::fromUtf8(utf8 ? std::string_view(utf8, len) : std::string_view{}).rawBits();
    } catch (const std::exception& e) {
        setLastError(e);
        return embed::undefined().rawBits();
    }
}

int bronze_c_is_undefined(bronze_value_t v) { return embed::isUndefined(Value::fromRawBits(v)) ? 1 : 0; }
int bronze_c_is_null(bronze_value_t v) { return embed::isNull(Value::fromRawBits(v)) ? 1 : 0; }
int bronze_c_is_bool(bronze_value_t v) { return embed::isBool(Value::fromRawBits(v)) ? 1 : 0; }
int bronze_c_is_number(bronze_value_t v) { return embed::isNumber(Value::fromRawBits(v)) ? 1 : 0; }
int bronze_c_is_string(bronze_value_t v) { return embed::isString(Value::fromRawBits(v)) ? 1 : 0; }
int bronze_c_is_object(bronze_value_t v) { return embed::isObject(Value::fromRawBits(v)) ? 1 : 0; }
int bronze_c_is_function(bronze_value_t v) { return embed::isFunction(Value::fromRawBits(v)) ? 1 : 0; }
int bronze_c_is_symbol(bronze_value_t v) { return embed::isSymbol(Value::fromRawBits(v)) ? 1 : 0; }
int bronze_c_is_bigint(bronze_value_t v) { return embed::isBigInt(Value::fromRawBits(v)) ? 1 : 0; }
int bronze_c_is_promise(bronze_value_t v) { return embed::isPromise(Value::fromRawBits(v)) ? 1 : 0; }
int bronze_c_is_array_buffer(bronze_value_t v) { return embed::isArrayBuffer(Value::fromRawBits(v)) ? 1 : 0; }
int bronze_c_is_typed_array(bronze_value_t v) { return embed::isTypedArray(Value::fromRawBits(v)) ? 1 : 0; }

double bronze_c_to_double(bronze_value_t v) {
    try {
        return embed::toDouble(Value::fromRawBits(v));
    } catch (const std::exception& e) {
        setLastError(e);
        return 0.0;
    }
}

int64_t bronze_c_to_int64(bronze_value_t v) {
    try {
        return embed::toInt64(Value::fromRawBits(v));
    } catch (const std::exception& e) {
        setLastError(e);
        return 0;
    }
}

int bronze_c_to_bool(bronze_value_t v) {
    return embed::toBool(Value::fromRawBits(v)) ? 1 : 0;
}

char* bronze_c_to_utf8(bronze_value_t v, size_t* out_len) {
    if (out_len) *out_len = 0;
    try {
        std::string s = embed::toUtf8(Value::fromRawBits(v));
        if (out_len) *out_len = s.size();
        return dupCString(s);
    } catch (const std::exception& e) {
        setLastError(e);
        return nullptr;
    }
}

bronze_value_t bronze_c_create_object(void) {
    try {
        return embed::createObject().rawBits();
    } catch (const std::exception& e) {
        setLastError(e);
        return embed::undefined().rawBits();
    }
}

bronze_value_t bronze_c_create_array(uint32_t length) {
    try {
        return embed::makeArray(length).rawBits();
    } catch (const std::exception& e) {
        setLastError(e);
        return embed::undefined().rawBits();
    }
}

bronze_value_t bronze_c_get_property(bronze_value_t obj, const char* key) {
    if (!key) return embed::undefined().rawBits();
    try {
        return embed::getProperty(Value::fromRawBits(obj), key).rawBits();
    } catch (const std::exception& e) {
        setLastError(e);
        return embed::undefined().rawBits();
    }
}

bronze_value_t bronze_c_set_property(bronze_value_t obj, const char* key, bronze_value_t val) {
    if (!key) return obj;
    try {
        return embed::setProperty(Value::fromRawBits(obj), key, Value::fromRawBits(val)).rawBits();
    } catch (const std::exception& e) {
        setLastError(e);
        return obj;
    }
}

int bronze_c_delete_property(bronze_value_t obj, const char* key) {
    if (!key) return 0;
    try {
        return embed::deleteProperty(Value::fromRawBits(obj), key) ? 1 : 0;
    } catch (const std::exception& e) {
        setLastError(e);
        return 0;
    }
}

bronze_value_t bronze_c_get_element(bronze_value_t obj, uint32_t index) {
    try {
        return embed::getElement(Value::fromRawBits(obj), index).rawBits();
    } catch (const std::exception& e) {
        setLastError(e);
        return embed::undefined().rawBits();
    }
}

bronze_value_t bronze_c_set_element(bronze_value_t obj, uint32_t index, bronze_value_t val) {
    try {
        return embed::setElement(Value::fromRawBits(obj), index, Value::fromRawBits(val)).rawBits();
    } catch (const std::exception& e) {
        setLastError(e);
        return obj;
    }
}

bronze_call_result_t bronze_c_parse_json(const char* json_utf8, size_t len) {
    if (!json_utf8) {
        setLastError("bronze_c_parse_json: null input");
        return bronze_call_result_t{embed::undefined().rawBits(), 0};
    }
    try {
        return toCallResult(embed::parseJson(toView(json_utf8, len)));
    } catch (const std::exception& e) {
        setLastError(e);
        return bronze_call_result_t{embed::undefined().rawBits(), 0};
    }
}

void bronze_c_register_global(const char* name, bronze_value_t val) {
    if (!name) return;
    try {
        embed::registerGlobal(name, Value::fromRawBits(val));
    } catch (const std::exception& e) {
        setLastError(e);
    }
}

bronze_value_t bronze_c_make_function(
    bronze_c_native_fn fn, void* userdata, bronze_c_finalizer_fn dtor,
    uint32_t arity, const char* name) {
    if (!fn) return embed::undefined().rawBits();
    try {
        auto* box = new CCallbackBox{fn, userdata, dtor};
        return embed::makeFunction(
                   &invokeCCallback, box, &destroyCCallbackBox, arity,
                   name ? std::string_view(name) : std::string_view{})
            .rawBits();
    } catch (const std::exception& e) {
        setLastError(e);
        return embed::undefined().rawBits();
    }
}

void bronze_c_set_pending_error(const char* message) {
    t_pendingException.kind = PendingExceptionKind::Error;
    t_pendingException.message = message ? message : "";
    t_pendingException.valueBits = 0;
}

void bronze_c_set_pending_type_error(const char* message) {
    t_pendingException.kind = PendingExceptionKind::TypeError;
    t_pendingException.message = message ? message : "";
    t_pendingException.valueBits = 0;
}

void bronze_c_set_pending_range_error(const char* message) {
    t_pendingException.kind = PendingExceptionKind::RangeError;
    t_pendingException.message = message ? message : "";
    t_pendingException.valueBits = 0;
}

void bronze_c_set_pending_exception(bronze_value_t value) {
    t_pendingException.kind = PendingExceptionKind::Value;
    t_pendingException.message.clear();
    t_pendingException.valueBits = value;
}

bronze_call_result_t bronze_c_call(
    bronze_value_t fn, bronze_value_t this_val, const bronze_value_t* args, size_t argc) {
    try {
        std::vector<Value> vargs;
        vargs.reserve(argc);
        for (size_t i = 0; i < argc; ++i) {
            vargs.push_back(Value::fromRawBits(args ? args[i] : embed::undefined().rawBits()));
        }
        return toCallResult(
            embed::call(Value::fromRawBits(fn), Value::fromRawBits(this_val), vargs));
    } catch (const std::exception& e) {
        setLastError(e);
        return bronze_call_result_t{embed::undefined().rawBits(), 0};
    }
}

bronze_call_result_t bronze_c_construct(
    bronze_value_t fn, const bronze_value_t* args, size_t argc) {
    try {
        std::vector<Value> vargs;
        vargs.reserve(argc);
        for (size_t i = 0; i < argc; ++i) {
            vargs.push_back(Value::fromRawBits(args ? args[i] : embed::undefined().rawBits()));
        }
        return toCallResult(embed::construct(Value::fromRawBits(fn), vargs));
    } catch (const std::exception& e) {
        setLastError(e);
        return bronze_call_result_t{embed::undefined().rawBits(), 0};
    }
}

bronze_persistent_t* bronze_c_persistent_new(bronze_value_t v) {
    try {
        return new bronze_persistent_t(Value::fromRawBits(v));
    } catch (const std::exception& e) {
        setLastError(e);
        return nullptr;
    }
}

bronze_value_t bronze_c_persistent_get(const bronze_persistent_t* p) {
    return p ? p->handle.get().rawBits() : embed::undefined().rawBits();
}

void bronze_c_persistent_set(bronze_persistent_t* p, bronze_value_t v) {
    if (p) p->handle.set(Value::fromRawBits(v));
}

void bronze_c_persistent_free(bronze_persistent_t* p) {
    delete p;
}

void bronze_c_collect_garbage(void) {
    embed::collectGarbage();
}

void bronze_c_collect_young_garbage(void) {
    embed::collectYoungGarbage();
}

bronze_value_t bronze_c_create_promise(void) {
    try {
        return embed::createPromise().rawBits();
    } catch (const std::exception& e) {
        setLastError(e);
        return embed::undefined().rawBits();
    }
}

void bronze_c_resolve_promise(bronze_value_t promise, bronze_value_t value) {
    try {
        embed::resolvePromise(Value::fromRawBits(promise), Value::fromRawBits(value));
    } catch (const std::exception& e) {
        setLastError(e);
    }
}

void bronze_c_reject_promise(bronze_value_t promise, bronze_value_t reason) {
    try {
        embed::rejectPromise(Value::fromRawBits(promise), Value::fromRawBits(reason));
    } catch (const std::exception& e) {
        setLastError(e);
    }
}

void bronze_c_drain_microtasks(void) {
    try {
        embed::drainMicrotasks();
    } catch (const std::exception& e) {
        setLastError(e);
    }
}

int bronze_c_microtasks_pending(void) {
    return embed::microtasksPending() ? 1 : 0;
}

bronze_value_t bronze_c_create_array_buffer(size_t byte_length) {
    try {
        return embed::createArrayBuffer(byte_length).rawBits();
    } catch (const std::exception& e) {
        setLastError(e);
        return embed::undefined().rawBits();
    }
}

bronze_value_t bronze_c_create_typed_array(uint32_t element_kind, uint32_t length) {
    try {
        embed::CallResult cr = embed::catchThrow([&]() -> Value {
            return embed::createTypedArray(static_cast<ElementKind>(element_kind), length);
        });
        if (cr.thrown) {
            setLastError(embed::uncaughtReport(cr.value));
            return embed::undefined().rawBits();
        }
        return cr.value.rawBits();
    } catch (const std::exception& e) {
        setLastError(e);
        return embed::undefined().rawBits();
    }
}

int bronze_c_typed_array_info(bronze_value_t v, bronze_typed_array_info_t* out) {
    if (!out) return 0;
    *out = bronze_typed_array_info_t{};
    embed::TypedArrayInfo info = embed::typedArrayInfo(Value::fromRawBits(v));
    if (!info) return 0;
    out->data = info.data;
    out->byte_length = info.byteLength;
    out->element_count = info.elementCount;
    out->bytes_per_element = info.bytesPerElement;
    out->element_kind = static_cast<uint32_t>(info.elementKind);
    return 1;
}

int bronze_c_array_buffer_info(bronze_value_t v, uint8_t** out_data, uint32_t* out_len) {
    if (out_data) *out_data = nullptr;
    if (out_len) *out_len = 0;
    embed::ArrayBufferInfo info = embed::arrayBufferInfo(Value::fromRawBits(v));
    if (!info) return 0;
    if (out_data) *out_data = info.data;
    if (out_len) *out_len = info.byteLength;
    return 1;
}

bronze_realm_t* bronze_c_create_realm(void) {
    try {
        return reinterpret_cast<bronze_realm_t*>(embed::createRealm());
    } catch (const std::exception& e) {
        setLastError(e);
        return nullptr;
    }
}

void bronze_c_destroy_realm(bronze_realm_t* realm) {
    embed::destroyRealm(reinterpret_cast<Realm*>(realm));
}

void bronze_c_enter_realm(bronze_realm_t* realm) {
    embed::enterRealm(reinterpret_cast<Realm*>(realm));
}

void bronze_c_exit_realm(void) {
    embed::exitRealm();
}

bronze_value_t bronze_c_get_realm_global(bronze_realm_t* realm) {
    return embed::getRealmGlobal(reinterpret_cast<Realm*>(realm)).rawBits();
}

bronze_compartment_t* bronze_c_create_compartment(
    bronze_realm_t* realm, double slice_ms, size_t stack_bytes, const char* name) {
    try {
        embed::CompartmentOptions opts;
        opts.sliceMs = slice_ms;
        if (stack_bytes > 0) opts.stackBytes = stack_bytes;
        if (name) opts.name = name;
        return reinterpret_cast<bronze_compartment_t*>(
            embed::createCompartment(reinterpret_cast<Realm*>(realm), opts));
    } catch (const std::exception& e) {
        setLastError(e);
        return nullptr;
    }
}

void bronze_c_destroy_compartment(bronze_compartment_t* comp) {
    embed::destroyCompartment(reinterpret_cast<embed::Compartment*>(comp));
}

bronze_compartment_status_t bronze_c_compartment_run(
    bronze_compartment_t* comp, bronze_c_compartment_job_fn job, void* arg) {
    if (!comp || !job) return bronze_compartment_status_t{BRONZE_COMPARTMENT_TERMINATED, nullptr, nullptr, nullptr};
    try {
        return toCCompartmentStatus(
            embed::runInCompartment(reinterpret_cast<embed::Compartment*>(comp), job, arg));
    } catch (const std::exception& e) {
        setLastError(e);
        return bronze_compartment_status_t{BRONZE_COMPARTMENT_TERMINATED, dupCString(e.what()), nullptr, nullptr};
    }
}

bronze_compartment_status_t bronze_c_compartment_resume(bronze_compartment_t* comp) {
    if (!comp) return bronze_compartment_status_t{BRONZE_COMPARTMENT_TERMINATED, nullptr, nullptr, nullptr};
    try {
        return toCCompartmentStatus(
            embed::resumeCompartment(reinterpret_cast<embed::Compartment*>(comp)));
    } catch (const std::exception& e) {
        setLastError(e);
        return bronze_compartment_status_t{BRONZE_COMPARTMENT_TERMINATED, dupCString(e.what()), nullptr, nullptr};
    }
}

void bronze_c_compartment_terminate(bronze_compartment_t* comp, const char* reason) {
    if (!comp) return;
    embed::terminateCompartment(
        reinterpret_cast<embed::Compartment*>(comp), reason ? std::string(reason) : std::string{});
}

void bronze_c_compartment_request_terminate(bronze_compartment_t* comp, const char* reason) {
    if (!comp) return;
    embed::requestCompartmentTerminate(
        reinterpret_cast<embed::Compartment*>(comp), reason ? std::string(reason) : std::string{});
}

void bronze_c_compartment_status_free(bronze_compartment_status_t* status) {
    if (!status) return;
    std::free(status->uncaught);
    std::free(status->termination_reason);
    std::free(status->termination_site);
    status->uncaught = nullptr;
    status->termination_reason = nullptr;
    status->termination_site = nullptr;
}

}  // extern "C"
