#include <bronze/bronze_c_api.h>

int bronze_c_headers_check_anchor(void) {
    bronze_call_result_t r;
    r.value = bronze_c_undefined();
    r.thrown = 0;
    return r.thrown + BRONZE_VERSION_MAJOR + (bronze_c_is_undefined(r.value) ? 1 : 0);
}
