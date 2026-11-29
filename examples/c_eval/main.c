#include <bronze/bronze_c_api.h>
#include <stdio.h>

int main(void) {
    printf("Bronze %s (ABI 0x%08x)\n",
           bronze_c_version_string(),
           bronze_c_abi_fingerprint());

    const char* script =
        "const nums = [1, 2, 3, 4, 5];\n"
        "const sum = nums.reduce((a, b) => a + b * b, 0);\n"
        "`sum_of_squares=${sum}`;\n";

    bronze_call_result_t res = bronze_c_eval_script(script, 0, NULL);
    if (res.thrown) {
        char* err = bronze_c_format_exception(res.value);
        fprintf(stderr, "Uncaught JS error: %s\n", err ? err : "<unknown>");
        bronze_c_free_string(err);
        bronze_c_stop_background_compiles();
        return 1;
    }

    char* text = bronze_c_to_utf8(res.value, NULL);
    printf("Result: %s\n", text ? text : "<null>");
    bronze_c_free_string(text);

    bronze_c_stop_background_compiles();
    return 0;
}
