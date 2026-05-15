#ifndef RADAR_POOL_H
#define RADAR_POOL_H

#include <stdbool.h>
#include <pthread.h>
#include <jansson.h>

#define RADAR_DEFAULT_IP   "192.168.10.160"
#define RADAR_DEFAULT_OOB  "255.255.255.255"
#define RADAR_HOST_IP      "192.168.10.233"
#define RADAR_PORT         2105
#define RADAR_MAP_FILE     "radar_map.txt"
#define MAX_RADAR_COUNT    254

typedef struct {
    char serial[64];
    char ip[16];
    bool online;
    bool configured;    /* radar has been configured (IP changed from default) */
} radar_entry_t;

typedef struct {
    radar_entry_t radars[MAX_RADAR_COUNT];
    int count;
    int next_ip_suffix; /* 1, 2, 3, ... */
    pthread_mutex_t lock;
} radar_pool_t;

/* Lock/unlock the pool for thread-safe access. */
void pool_lock(radar_pool_t* pool);
void pool_unlock(radar_pool_t* pool);

/* Initialize the pool and load persisted mapping from file. */
void pool_init(radar_pool_t* pool);

/* Load serial-to-IP mapping from file. */
void pool_load_mapping(radar_pool_t* pool);

/* Save serial-to-IP mapping to file. */
void pool_save_mapping(const radar_pool_t* pool);

/* Find a radar by serial number. Returns index or -1. */
int pool_find_by_serial(const radar_pool_t* pool, const char* serial);

/* Find a radar by IP. Returns index or -1. */
int pool_find_by_ip(const radar_pool_t* pool, const char* ip);

/* Remove a radar from the pool by IP address. Returns 0 on success. */
int pool_remove_by_ip(radar_pool_t* pool, const char* ip);

/* Add a new radar entry (or update existing by serial). Returns index. */
int pool_add_radar(radar_pool_t* pool, const char* serial, const char* ip);

/* Mark a radar as online/offline. */
void pool_set_online(radar_pool_t* pool, int index, bool online);

/* Discover and configure a single radar at the default IP.
 * Returns 0 on success (new radar configured), 1 if already configured,
 * -1 on error. */
int pool_discover_one(radar_pool_t* pool);

/* Configure a radar with its assigned IP and OOB settings.
 * Returns 0 on success, -1 on error. */
int pool_configure_radar(const char* current_ip, const char* new_ip,
                          const char* oob_target, int oob_port);

/* Send a JSON-RPC request to a specific radar and parse the response.
 * Returns the parsed result (json_t*) on success, NULL on error.
 * Caller must json_decref the result. */
json_t* pool_query_radar(const char* ip, int port, const char* entry);

/* Restore all configured radars to default state (IP=192.168.10.160, OOB=255.255.255.255).
 * This is called on program exit. */
void pool_restore_all(const radar_pool_t* pool);

/* List all online radars to stdout. */
void pool_list_online(const radar_pool_t* pool);

/* Signal the pool to stop long-running operations (for graceful shutdown). */
void pool_request_stop(void);

/* Enable/disable quiet mode for discovery probing (suppress log noise). */
void pool_set_discovery_quiet(bool quiet);
bool pool_get_discovery_quiet(void);

#endif /* RADAR_POOL_H */
