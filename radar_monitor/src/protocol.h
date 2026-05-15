#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <jansson.h>

/* Build a generic JSON-RPC 2.0 request string. Caller must free() the result. */
char* protocol_build_request(const char* method, json_t* params, int id);

/* Build a device/queryInfo request for a specific entry. */
char* protocol_build_query(const char* entry, int id);

/* Build a settings/set request. value is a json_t (string, int, etc.) */
char* protocol_build_settings_set(const char* entry, json_t* value, int id);

/* Build a settings/get request. */
char* protocol_build_settings_get(const char* entry, int id);

/* Build a settings/persist request. */
char* protocol_build_persist(int id);

/* Build a device/reboot request. */
char* protocol_build_reboot(int id);

/* Parse a JSON-RPC response string. Returns the "result" value on success,
 * or NULL on error (with error message printed to stderr). */
json_t* protocol_parse_response(const char* response);

/* Get error message from a JSON-RPC response. Returns NULL if no error. */
const char* protocol_get_error_message(json_t* response_object);

#endif /* PROTOCOL_H */
