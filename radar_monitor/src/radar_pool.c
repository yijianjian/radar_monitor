#include "radar_pool.h"
#include "protocol.h"
#include "radar_conn.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <jansson.h>

#define DISCOVER_RETRY_SLEEP 2
#define REBOOT_WAIT_SLEEP    8

static volatile sig_atomic_t g_pool_stop = 0;
static volatile sig_atomic_t g_discovery_quiet = 0;

void pool_request_stop(void)
{
    g_pool_stop = 1;
}

void pool_set_discovery_quiet(bool quiet)
{
    g_discovery_quiet = quiet ? 1 : 0;
}

bool pool_get_discovery_quiet(void)
{
    return g_discovery_quiet != 0;
}

/* Sleep in 1s chunks, checking for stop signal. Returns true if stopped. */
static bool pool_sleep(int seconds)
{
    for (int i = 0; i < seconds && !g_pool_stop; i++)
        sleep(1);
    return g_pool_stop != 0;
}

static const char* get_mapping_path(void)
{
    return RADAR_MAP_FILE;
}

void pool_lock(radar_pool_t* pool)
{
    pthread_mutex_lock(&pool->lock);
}

void pool_unlock(radar_pool_t* pool)
{
    pthread_mutex_unlock(&pool->lock);
}

void pool_init(radar_pool_t* pool)
{
    memset(pool, 0, sizeof(*pool));
    pool->next_ip_suffix = 1;
    pthread_mutex_init(&pool->lock, NULL);
    pool_load_mapping(pool);
}

void pool_load_mapping(radar_pool_t* pool)
{
    FILE* f = fopen(get_mapping_path(), "r");
    if (!f)
        return; /* No mapping file yet, that's OK */

    char line[128];
    while (fgets(line, sizeof(line), f)) {
        char serial[64], ip[16];
        if (sscanf(line, "%63s %15s", serial, ip) == 2) {
            int index = pool_add_radar(pool, serial, ip);
            if (index >= 0)
                pool->radars[index].configured = true;

            /* Update next_ip_suffix to be past the highest assigned */
            int suffix;
            if (sscanf(ip, "192.168.10.%d", &suffix) == 1 && suffix >= pool->next_ip_suffix)
                pool->next_ip_suffix = suffix + 1;
        }
    }
    fclose(f);

    if (pool->next_ip_suffix < 1)
        pool->next_ip_suffix = 1;

    printf("[pool] Loaded %d radar(s) from mapping file, next IP suffix: %d\n",
           pool->count, pool->next_ip_suffix);
}

void pool_save_mapping(const radar_pool_t* pool)
{
    FILE* f = fopen(get_mapping_path(), "w");
    if (!f) {
        fprintf(stderr, "[pool] Failed to save mapping file\n");
        return;
    }

    for (int i = 0; i < pool->count; i++) {
        if (pool->radars[i].configured)
            fprintf(f, "%s %s\n", pool->radars[i].serial, pool->radars[i].ip);
    }
    fclose(f);
}

int pool_find_by_serial(const radar_pool_t* pool, const char* serial)
{
    for (int i = 0; i < pool->count; i++) {
        if (strcmp(pool->radars[i].serial, serial) == 0)
            return i;
    }
    return -1;
}

int pool_find_by_ip(const radar_pool_t* pool, const char* ip)
{
    for (int i = 0; i < pool->count; i++) {
        if (strcmp(pool->radars[i].ip, ip) == 0)
            return i;
    }
    return -1;
}

int pool_remove_by_ip(radar_pool_t* pool, const char* ip)
{
    int idx = pool_find_by_ip(pool, ip);
    if (idx < 0)
        return -1;

    /* Shift remaining entries down */
    for (int i = idx; i < pool->count - 1; i++)
        pool->radars[i] = pool->radars[i + 1];
    pool->count--;
    pool_save_mapping(pool);
    return 0;
}

int pool_add_radar(radar_pool_t* pool, const char* serial, const char* ip)
{
    if (pool->count >= MAX_RADAR_COUNT)
        return -1;

    int idx = pool_find_by_serial(pool, serial);
    if (idx >= 0) {
        /* Update existing entry */
        strncpy(pool->radars[idx].ip, ip, sizeof(pool->radars[idx].ip) - 1);
        return idx;
    }

    /* New radar */
    idx = pool->count;
    strncpy(pool->radars[idx].serial, serial, sizeof(pool->radars[idx].serial) - 1);
    strncpy(pool->radars[idx].ip, ip, sizeof(pool->radars[idx].ip) - 1);
    pool->radars[idx].online = false;
    pool->radars[idx].configured = false;
    pool->count++;
    return idx;
}

void pool_set_online(radar_pool_t* pool, int index, bool online)
{
    if (index >= 0 && index < pool->count)
        pool->radars[index].online = online;
}

#define CMD_RETRIES 5
#define CMD_RETRY_DELAY 1

/* Send a command with retries (radar needs time to restart listener between connections) */
static int send_cmd(const char* ip, const char* req, char** resp)
{
    for (int i = 0; i < CMD_RETRIES; i++) {
        if (radar_send_command(ip, RADAR_PORT, req, resp) == 0)
            return 0;
        if (i < CMD_RETRIES - 1) {
            printf("[pool] Retry %d/%d after delay...\n", i + 1, CMD_RETRIES - 1);
            sleep(CMD_RETRY_DELAY);
        }
    }
    return -1;
}

int pool_configure_radar(const char* current_ip, const char* new_ip,
                          const char* oob_target, int oob_port)
{
    (void)oob_port; /* not used — OOB port is left at factory default */
    printf("[pool] Configuring radar at %s -> new IP: %s, OOB target: %s\n",
           current_ip, new_ip, oob_target);

    char* req = NULL;
    char* resp = NULL;
    json_t* result = NULL;

    /* Set IP address */
    req = protocol_build_settings_set("connectivity.network.ipv4.address",
                                      json_string(new_ip), 1);
    if (send_cmd(current_ip, req, &resp) != 0) {
        fprintf(stderr, "[pool] Failed to set IP address\n");
        free(req);
        return -1;
    }
    free(req);
    result = protocol_parse_response(resp);
    free(resp);
    if (!result) { fprintf(stderr, "[pool] Bad IP set response\n"); return -1; }
    json_decref(result);
    printf("[pool] IP set OK, waiting for radar listener...\n");
    sleep(1);

    /* Set OOB target address */
    req = protocol_build_settings_set("transport.oob.targetAddress",
                                      json_string(oob_target), 2);
    if (send_cmd(current_ip, req, &resp) != 0) {
        fprintf(stderr, "[pool] Failed to set OOB target address\n");
        free(req);
        return -1;
    }
    free(req);
    result = protocol_parse_response(resp);
    free(resp);
    if (!result) { fprintf(stderr, "[pool] Bad OOB address response\n"); return -1; }
    json_decref(result);
    printf("[pool] OOB set OK, waiting for radar listener...\n");
    sleep(1);

    /* Persist settings */
    req = protocol_build_persist(3);
    if (send_cmd(current_ip, req, &resp) != 0) {
        fprintf(stderr, "[pool] Failed to persist settings\n");
        free(req);
        return -1;
    }
    free(req);
    result = protocol_parse_response(resp);
    free(resp);
    if (!result) { fprintf(stderr, "[pool] Bad persist response\n"); return -1; }
    json_decref(result);
    printf("[pool] Persist OK, waiting for radar listener...\n");
    sleep(1);

    /* Reboot to apply new IP */
    printf("[pool] Rebooting radar...\n");
    req = protocol_build_reboot(4);
    radar_send_command(current_ip, RADAR_PORT, req, &resp);
    free(req);
    free(resp);

    return 0;
}

int pool_discover_one(radar_pool_t* pool)
{
    static int last_result = -2;      /* track state across calls */
    static int consecutive_failures = 0;

    /* Only announce probing when not in quiet mode */
    if (!g_discovery_quiet) {
        if (last_result != -1) {
            printf("[pool] Probing for unconfigured radar at %s:%d...\n", RADAR_DEFAULT_IP, RADAR_PORT);
        } else if (++consecutive_failures % 10 == 0) {
            printf("[pool] Still probing %s:%d... (%d attempts)\n",
                   RADAR_DEFAULT_IP, RADAR_PORT, consecutive_failures);
        }
    }

    /* --- Phase 1: Query identity (no lock needed - network I/O) --- */
    char* req = protocol_build_query("identity.serial", 100);
    char* resp = NULL;
    char identity[64] = {0};

    if (radar_send_command(RADAR_DEFAULT_IP, RADAR_PORT, req, &resp) != 0) {
        free(req);
        last_result = -1;
        return -1;
    }
    free(req);

    json_t* result = protocol_parse_response(resp);
    free(resp);

    if (result) {
        const char* serial = json_string_value(result);
        if (serial && *serial)
            strncpy(identity, serial, sizeof(identity) - 1);
        json_decref(result);
    }

    /* If serial is empty, try lot number */
    if (!identity[0]) {
        req = protocol_build_query("identity.lot", 101);
        if (radar_send_command(RADAR_DEFAULT_IP, RADAR_PORT, req, &resp) == 0) {
            result = protocol_parse_response(resp);
            if (result) {
                const char* lot = json_string_value(result);
                if (lot && *lot)
                    strncpy(identity, lot, sizeof(identity) - 1);
                json_decref(result);
            }
        }
        free(req);
        free(resp);
    }

    /* --- Phase 2: Determine IP assignment (brief lock for pool data) --- */
    pool_lock(pool);
    if (!identity[0]) {
        snprintf(identity, sizeof(identity), "radar-%d", pool->next_ip_suffix);
        printf("[pool] Warning: radar has no serial or lot, using generated ID: %s\n", identity);
    }

    printf("[pool] Discovered radar, identity: %s\n", identity);

    int idx = pool_find_by_serial(pool, identity);
    char new_ip[16];
    bool is_known = (idx >= 0 && pool->radars[idx].configured);

    if (is_known) {
        strncpy(new_ip, pool->radars[idx].ip, sizeof(new_ip) - 1);
        printf("[pool] Known radar, reusing IP: %s\n", new_ip);
    } else {
        snprintf(new_ip, sizeof(new_ip), "192.168.10.%d", pool->next_ip_suffix);
        printf("[pool] New radar, candidate IP: %s\n", new_ip);
    }
    pool_unlock(pool);

    /* --- Phase 3: Configure radar (no lock - network I/O with delays) --- */
    printf("[pool] Waiting for radar listener to restart...\n");
    if (pool_sleep(1)) return -1;

    if (pool_configure_radar(RADAR_DEFAULT_IP, new_ip, RADAR_HOST_IP, RADAR_PORT) != 0) {
        fprintf(stderr, "[pool] Failed to configure radar %s\n", identity);
        return -1;
    }

    /* --- Phase 4: Commit assignment (brief lock for pool update) --- */
    pool_lock(pool);
    if (!is_known) {
        idx = pool_add_radar(pool, identity, new_ip);
        pool->next_ip_suffix++;
    }
    pool->radars[idx].configured = true;
    pool_save_mapping(pool);
    pool_unlock(pool);

    /* --- Phase 5: Wait for reboot and verify (no lock - network I/O) --- */
    printf("[pool] Waiting for radar to reboot on %s...\n", new_ip);
    if (pool_sleep(REBOOT_WAIT_SLEEP)) return -1;

    req = protocol_build_query("identity.serial", 101);
    int verified = 0;
    for (int retry = 0; retry < 10 && !g_pool_stop; retry++) {
        if (radar_send_command(new_ip, RADAR_PORT, req, &resp) == 0) {
            json_t* verify_result = protocol_parse_response(resp);
            free(resp);
            if (verify_result) {
                printf("[pool] Radar %s verified online at %s\n", identity, new_ip);
                json_decref(verify_result);
                pool_lock(pool);
                pool_set_online(pool, idx, true);
                pool_unlock(pool);
                verified = 1;
                break;
            }
        }
        if (retry < 9) {
            printf("[pool] Verify retry %d/10 connecting to %s...\n", retry + 1, new_ip);
            if (pool_sleep(1)) { free(req); return -1; }
        }
    }
    free(req);

    if (!verified) {
        printf("[pool] WARNING: Radar %s unreachable at %s after reboot.\n",
               identity, new_ip);
        printf("[pool] It may still be at %s or need more time to boot.\n",
               RADAR_DEFAULT_IP);
    }
    last_result = verified ? 0 : 1;
    consecutive_failures = 0;
    return verified ? 0 : 1;
}

json_t* pool_query_radar(const char* ip, int port, const char* entry)
{
    char* req = protocol_build_query(entry, 200);
    char* resp = NULL;

    if (radar_send_command(ip, port, req, &resp) != 0) {
        free(req);
        return NULL;
    }
    free(req);

    json_t* result = protocol_parse_response(resp);
    free(resp);
    return result;
}

/* Try to reach a radar at a given IP. Returns true if reachable. */
static bool radar_is_reachable(const char* ip, int id)
{
    char* req = protocol_build_query("identity.serial", id);
    char* resp = NULL;
    bool ok = (radar_send_command(ip, RADAR_PORT, req, &resp) == 0);
    free(req);
    if (resp) {
        json_t* r = protocol_parse_response(resp);
        if (r) json_decref(r);
        free(resp);
    }
    return ok;
}

/* Send a settings set+persist+reboot sequence to a radar at a given IP. */
static bool radar_restore_at_ip(const char* ip, const char* target_ip,
                                 const char* target_oob, int id_base)
{
    char* req = NULL;
    char* resp = NULL;

    req = protocol_build_settings_set("connectivity.network.ipv4.address",
                                      json_string(target_ip), id_base);
    if (send_cmd(ip, req, &resp) != 0) {
        free(req);
        return false;
    }
    free(req);
    if (resp) { json_t* r = protocol_parse_response(resp); if (r) json_decref(r); free(resp); resp = NULL; }
    sleep(1);

    req = protocol_build_settings_set("transport.oob.targetAddress",
                                      json_string(target_oob), id_base + 1);
    if (send_cmd(ip, req, &resp) != 0) {
        free(req);
        return false;
    }
    free(req);
    if (resp) { json_t* r = protocol_parse_response(resp); if (r) json_decref(r); free(resp); resp = NULL; }
    sleep(1);

    req = protocol_build_persist(id_base + 2);
    if (send_cmd(ip, req, &resp) != 0) {
        free(req);
        return false;
    }
    free(req);
    if (resp) { json_t* r = protocol_parse_response(resp); if (r) json_decref(r); free(resp); resp = NULL; }
    sleep(1);

    req = protocol_build_reboot(id_base + 3);
    radar_send_command(ip, RADAR_PORT, req, &resp);
    free(req);
    free(resp);

    return true;
}

void pool_restore_all(const radar_pool_t* pool)
{
    int restored = 0, failed = 0, skipped = 0;

    /* Track failed radars for final report */
    char failed_serials[MAX_RADAR_COUNT][64];
    char failed_ips[MAX_RADAR_COUNT][16];
    int failed_count = 0;

    printf("\n");
    printf("========================================\n");
    printf("  RESTORING ALL RADARS TO FACTORY DEFAULTS\n");
    printf("  Target IP: %s, OOB: %s\n", RADAR_DEFAULT_IP, RADAR_DEFAULT_OOB);
    printf("========================================\n");

    for (int i = 0; i < pool->count; i++) {
        if (!pool->radars[i].configured) {
            skipped++;
            continue;
        }

        printf("\n[restore] Radar %s (assigned IP: %s)...\n",
               pool->radars[i].serial, pool->radars[i].ip);

        /* Try configured IP first, then default IP */
        const char* try_ip = pool->radars[i].ip;
        if (!radar_is_reachable(try_ip, 300 + i)) {
            printf("[restore]   Not reachable at %s, trying %s...\n",
                   try_ip, RADAR_DEFAULT_IP);
            try_ip = RADAR_DEFAULT_IP;
            if (!radar_is_reachable(try_ip, 350 + i)) {
                printf("[restore]   FAILED: Cannot reach radar at either IP.\n");
                printf("[restore]   Radar may need manual reset (power cycle).\n");
                strncpy(failed_serials[failed_count], pool->radars[i].serial, 63);
                strncpy(failed_ips[failed_count], pool->radars[i].ip, 15);
                failed_count++;
                failed++;
                continue;
            }
        }

        printf("[restore]   Found at %s, restoring...\n", try_ip);

        if (radar_restore_at_ip(try_ip, RADAR_DEFAULT_IP, RADAR_DEFAULT_OOB, 400 + i * 10)) {
            printf("[restore]   SUCCESS: Radar restored to %s and rebooting.\n",
                   RADAR_DEFAULT_IP);
            restored++;
        } else {
            printf("[restore]   FAILED: Could not complete restore sequence.\n");
            strncpy(failed_serials[failed_count], pool->radars[i].serial, 63);
            strncpy(failed_ips[failed_count], pool->radars[i].ip, 15);
            failed_count++;
            failed++;
        }
    }

    printf("\n========================================\n");
    printf("  RESTORE SUMMARY: %d restored, %d failed, %d skipped\n",
           restored, failed, skipped);

    if (failed_count > 0) {
        printf("  ----------------------------------------\n");
        printf("  FAILED RADARS (need manual recovery):\n");
        for (int i = 0; i < failed_count; i++) {
            printf("    SN: %-20s  IP: %s\n", failed_serials[i], failed_ips[i]);
        }

        /* Also write failed radars to CSV */
        time_t now = time(NULL);
        struct tm* tm = localtime(&now);
        char fname[128];
        snprintf(fname, sizeof(fname),
                 "restore_failed_%04d-%02d-%02d_%02d-%02d-%02d.csv",
                 tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday,
                 tm->tm_hour, tm->tm_min, tm->tm_sec);
        FILE* ff = fopen(fname, "w");
        if (ff) {
            fprintf(ff, "序列号,当前IP,目标IP,状态\n");
            for (int i = 0; i < failed_count; i++) {
                fprintf(ff, "%s,%s,%s,恢复失败\n",
                        failed_serials[i], failed_ips[i], RADAR_DEFAULT_IP);
            }
            fclose(ff);
            printf("  Failed radars written to %s\n", fname);
        }
    }
    printf("========================================\n");

    /* Always clear mapping file so next run starts fresh from .1 */
    FILE* f = fopen(get_mapping_path(), "w");
    if (f) fclose(f);
}

void pool_list_online(const radar_pool_t* pool)
{
    int online_count = 0;
    printf("\n=== Online Radars ===\n");
    for (int i = 0; i < pool->count; i++) {
        if (pool->radars[i].online) {
            printf("  %s  SN: %s  [configured: %s]\n",
                   pool->radars[i].ip,
                   pool->radars[i].serial,
                   pool->radars[i].configured ? "yes" : "no");
            online_count++;
        }
    }
    if (online_count == 0)
        printf("  (no radars online)\n");
    printf("Total: %d online / %d known\n", online_count, pool->count);
}
