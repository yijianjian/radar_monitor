#include "protocol.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

char* protocol_build_request(const char* method, json_t* params, int id)
{
    json_t* request = json_object();
    json_object_set_new(request, "jsonrpc", json_string("2.0"));
    json_object_set_new(request, "method", json_string(method));
    if (params)
        json_object_set_new(request, "params", params);
    json_object_set_new(request, "id", json_integer(id));

    char* result = json_dumps(request, JSON_COMPACT);
    json_decref(request);
    return result;
}

char* protocol_build_query(const char* entry, int id)
{
    json_t* params = json_object();
    json_object_set_new(params, "entry", json_string(entry));
    return protocol_build_request("device/queryInfo", params, id);
}

char* protocol_build_settings_set(const char* entry, json_t* value, int id)
{
    json_t* params = json_object();
    json_object_set_new(params, "entry", json_string(entry));
    json_object_set_new(params, "value", value);
    return protocol_build_request("settings/set", params, id);
}

char* protocol_build_settings_get(const char* entry, int id)
{
    json_t* params = json_object();
    json_object_set_new(params, "entry", json_string(entry));
    return protocol_build_request("settings/get", params, id);
}

char* protocol_build_persist(int id)
{
    return protocol_build_request("settings/persist", NULL, id);
}

char* protocol_build_reboot(int id)
{
    return protocol_build_request("device/reboot", NULL, id);
}

json_t* protocol_parse_response(const char* response)
{
    if (!response || !*response) {
        fprintf(stderr, "[protocol] Empty response\n");
        return NULL;
    }

    json_error_t json_error;
    json_t* obj = json_loads(response, 0, &json_error);
    if (!obj) {
        fprintf(stderr, "[protocol] JSON parse error: %s\n", json_error.text);
        return NULL;
    }

    /* Check for JSON-RPC error */
    const char* err_msg = protocol_get_error_message(obj);
    if (err_msg) {
        fprintf(stderr, "[protocol] JSON-RPC error: %s\n", err_msg);
        json_decref(obj);
        return NULL;
    }

    json_t* result = json_object_get(obj, "result");
    if (!result) {
        fprintf(stderr, "[protocol] Response missing 'result' field\n");
        json_decref(obj);
        return NULL;
    }

    /* Increment ref so caller can use after obj is decref'd */
    json_incref(result);
    json_decref(obj);
    return result;
}

const char* protocol_get_error_message(json_t* response_object)
{
    json_t* error = json_object_get(response_object, "error");
    if (!error)
        return NULL;
    json_t* msg = json_object_get(error, "message");
    return json_string_value(msg);
}
