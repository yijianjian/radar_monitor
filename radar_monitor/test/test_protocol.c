#include "../src/protocol.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static int tests_run = 0;
static int tests_passed = 0;
static int tests_failed = 0;

#define TEST(name) do { \
    tests_run++; \
    printf("  TEST: %s ... ", #name); \
    fflush(stdout); \
    if (test_##name() == 0) { \
        tests_passed++; \
        printf("PASSED\n"); \
    } else { \
        tests_failed++; \
    } \
} while(0)

#define FAIL(msg) do { \
    printf("FAILED: %s\n", msg); \
    return 1; \
} while(0)

static int test_build_query(void)
{
    char* req = protocol_build_query("motor.frequency", 1);
    if (!req) FAIL("NULL request");

    json_error_t err;
    json_t* obj = json_loads(req, 0, &err);
    if (!obj) FAIL("Not valid JSON");

    const char* method = json_string_value(json_object_get(obj, "method"));
    if (!method || strcmp(method, "device/queryInfo") != 0)
        FAIL("Method mismatch");

    json_t* params = json_object_get(obj, "params");
    if (!params) FAIL("Missing params");

    const char* entry = json_string_value(json_object_get(params, "entry"));
    if (!entry || strcmp(entry, "motor.frequency") != 0)
        FAIL("Entry mismatch");

    if (json_integer_value(json_object_get(obj, "id")) != 1)
        FAIL("ID mismatch");

    json_decref(obj);
    free(req);
    return 0;
}

static int test_build_settings_set_string(void)
{
    char* req = protocol_build_settings_set("connectivity.network.ipv4.address",
                                            json_string("192.168.10.5"), 2);
    if (!req) FAIL("NULL request");

    json_error_t err;
    json_t* obj = json_loads(req, 0, &err);
    if (!obj) FAIL("Not valid JSON");

    const char* method = json_string_value(json_object_get(obj, "method"));
    if (!method || strcmp(method, "settings/set") != 0)
        FAIL("Method mismatch");

    json_t* params = json_object_get(obj, "params");
    if (!params) FAIL("Missing params");

    const char* entry = json_string_value(json_object_get(params, "entry"));
    if (!entry || strcmp(entry, "connectivity.network.ipv4.address") != 0)
        FAIL("Entry mismatch");

    const char* value = json_string_value(json_object_get(params, "value"));
    if (!value || strcmp(value, "192.168.10.5") != 0)
        FAIL("Value mismatch");

    json_decref(obj);
    free(req);
    return 0;
}

static int test_build_settings_set_int(void)
{
    char* req = protocol_build_settings_set("transport.oob.targetPort",
                                            json_integer(2105), 3);
    if (!req) FAIL("NULL request");

    json_error_t err;
    json_t* obj = json_loads(req, 0, &err);
    if (!obj) FAIL("Not valid JSON");

    json_t* params = json_object_get(obj, "params");
    int value = json_integer_value(json_object_get(params, "value"));
    if (value != 2105) FAIL("Value mismatch");

    json_decref(obj);
    free(req);
    return 0;
}

static int test_build_persist(void)
{
    char* req = protocol_build_persist(10);
    if (!req) FAIL("NULL request");

    json_error_t err;
    json_t* obj = json_loads(req, 0, &err);
    if (!obj) FAIL("Not valid JSON");

    const char* method = json_string_value(json_object_get(obj, "method"));
    if (!method || strcmp(method, "settings/persist") != 0)
        FAIL("Method mismatch");

    json_decref(obj);
    free(req);
    return 0;
}

static int test_build_reboot(void)
{
    char* req = protocol_build_reboot(20);
    if (!req) FAIL("NULL request");

    json_error_t err;
    json_t* obj = json_loads(req, 0, &err);
    if (!obj) FAIL("Not valid JSON");

    const char* method = json_string_value(json_object_get(obj, "method"));
    if (!method || strcmp(method, "device/reboot") != 0)
        FAIL("Method mismatch");

    json_decref(obj);
    free(req);
    return 0;
}

static int test_parse_response_success(void)
{
    const char* response = "{\"jsonrpc\":\"2.0\",\"result\":15.5,\"id\":1}";
    json_t* result = protocol_parse_response(response);
    if (!result) FAIL("Failed to parse valid response");

    if (!json_is_real(result)) FAIL("Result type mismatch");
    if (json_real_value(result) != 15.5) FAIL("Result value mismatch");

    json_decref(result);
    return 0;
}

static int test_parse_response_error(void)
{
    const char* response = "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32601,\"message\":\"Method not found\"},\"id\":1}";
    json_t* result = protocol_parse_response(response);
    if (result) {
        json_decref(result);
        FAIL("Should return NULL for error response");
    }
    return 0;
}

static int test_parse_response_invalid_json(void)
{
    json_t* result = protocol_parse_response("not valid json");
    if (result) {
        json_decref(result);
        FAIL("Should return NULL for invalid JSON");
    }
    return 0;
}

static int test_parse_response_null(void)
{
    json_t* result = protocol_parse_response(NULL);
    if (result) FAIL("Should return NULL for NULL input");
    return 0;
}

int main(void)
{
    printf("=== Protocol Unit Tests ===\n\n");

    TEST(build_query);
    TEST(build_settings_set_string);
    TEST(build_settings_set_int);
    TEST(build_persist);
    TEST(build_reboot);
    TEST(parse_response_success);
    TEST(parse_response_error);
    TEST(parse_response_invalid_json);
    TEST(parse_response_null);

    printf("\n=== Results: %d/%d passed, %d failed ===\n",
           tests_passed, tests_run, tests_failed);

    return tests_failed > 0 ? 1 : 0;
}
