#include <bronze/bronze_c_api.h>
#include <stdio.h>

typedef struct {
    int multiplier;
} HostScaleCtx;

static bronze_value_t host_scale(
    void* userdata, bronze_value_t this_val, const bronze_value_t* args, size_t argc) {
    (void)this_val;
    HostScaleCtx* ctx = (HostScaleCtx*)userdata;
    if (argc < 1 || !bronze_c_is_number(args[0])) {
        bronze_c_set_pending_type_error("hostScale expects a number");
        return bronze_c_undefined();
    }
    return bronze_c_from_double(bronze_c_to_double(args[0]) * (double)ctx->multiplier);
}

int main(void) {
    HostScaleCtx scale_ctx = { 3 };
    bronze_value_t scale_fn = bronze_c_make_function(&host_scale, &scale_ctx, NULL, 1, "hostScale");
    bronze_c_register_global("hostScale", scale_fn);

    const char* globals[] = { "hostScale" };
    bronze_eval_options_t opts = { 0 };
    opts.filename = "host_example.js";
    opts.host_globals = globals;
    opts.host_global_count = 1;

    const char* js =
        "let errMsg = '';\n"
        "try { hostScale('bad'); } catch (e) { errMsg = e.name + ': ' + e.message; }\n"
        "({ scaled: hostScale(14), err: errMsg });\n";

    bronze_call_result_t res = bronze_c_eval_script(js, 0, &opts);
    if (res.thrown) {
        char* err = bronze_c_format_exception(res.value);
        fprintf(stderr, "JS threw: %s\n", err ? err : "<unknown>");
        bronze_c_free_string(err);
        bronze_c_stop_background_compiles();
        return 1;
    }

    double scaled = bronze_c_to_double(bronze_c_get_property(res.value, "scaled"));
    char* err_str = bronze_c_to_utf8(bronze_c_get_property(res.value, "err"), NULL);
    printf("scaled=%.0f err=\"%s\"\n", scaled, err_str ? err_str : "");
    bronze_c_free_string(err_str);

    bronze_c_stop_background_compiles();
    return (scaled == 42.0) ? 0 : 1;
}
