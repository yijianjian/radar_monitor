#include "heartbeat.h"
#include "radar_conn.h"
#include "protocol.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#include <signal.h>

static radar_pool_t* g_hb_pool = NULL;
static int g_hb_interval = 60;
static volatile sig_atomic_t g_hb_running = 0;
static pthread_t g_hb_thread;

/* Copy of a radar entry used during heartbeat sampling (outside lock). */
typedef struct {
    char serial[64];
    char ip[16];
} hb_radar_t;

static int cmp_by_ip_suffix(const void* a, const void* b)
{
    const hb_radar_t* ra = (const hb_radar_t*)a;
    const hb_radar_t* rb = (const hb_radar_t*)b;
    int sa = 0, sb = 0;
    sscanf(ra->ip, "192.168.10.%d", &sa);
    sscanf(rb->ip, "192.168.10.%d", &sb);
    return sa - sb;
}

/* Build a sorted snapshot of configured radars. Returns count (max max_count). */
static int hb_snapshot(radar_pool_t* pool, hb_radar_t* radars, int max_count)
{
    int count = 0;
    pool_lock(pool);
    for (int i = 0; i < pool->count && count < max_count; i++) {
        if (pool->radars[i].configured) {
            strncpy(radars[count].serial, pool->radars[i].serial,
                    sizeof(radars[count].serial) - 1);
            strncpy(radars[count].ip, pool->radars[i].ip,
                    sizeof(radars[count].ip) - 1);
            count++;
        }
    }
    pool_unlock(pool);

    qsort(radars, count, sizeof(hb_radar_t), cmp_by_ip_suffix);
    return count;
}

static void* heartbeat_thread(void* arg)
{
    (void)arg;
    radar_pool_t* pool = g_hb_pool;

    /* Build filename with startup timestamp */
    time_t now = time(NULL);
    struct tm* tm = localtime(&now);
    char filename[256];
    snprintf(filename, sizeof(filename),
             "temperature_log_%04d-%02d-%02d_%02d-%02d-%02d.csv",
             tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday,
             tm->tm_hour, tm->tm_min, tm->tm_sec);

    FILE* f = NULL;
    int header_count = -1;  /* -1 = not written yet */
    hb_radar_t radars[MAX_RADAR_COUNT];

    printf("[heartbeat] Started, will write to %s (interval=%ds)\n",
           filename, g_hb_interval);

    while (g_hb_running) {
        /* Sleep in 1-second chunks to allow quick shutdown */
        for (int i = 0; i < g_hb_interval && g_hb_running; i++)
            sleep(1);

        if (!g_hb_running)
            break;

        /* Take a snapshot of currently configured radars */
        int count = hb_snapshot(pool, radars, MAX_RADAR_COUNT);

        /* Create or recreate file if needed */
        if (!f) {
            f = fopen(filename, "w");
            if (!f) {
                fprintf(stderr, "[heartbeat] Failed to create %s\n", filename);
                break;
            }
        }

        /* (Re)write header if count changed or first time */
        if (count != header_count) {
            /* Close and reopen to truncate */
            fclose(f);
            f = fopen(filename, "w");
            if (!f) { fprintf(stderr, "[heartbeat] Failed to reopen %s\n", filename); break; }

            for (int i = 0; i < count; i++) {
                fprintf(f, "# M%02d: %s SN:%s\n", i + 1, radars[i].ip, radars[i].serial);
            }
            fprintf(f, "时间");
            for (int i = 0; i < count; i++)
                fprintf(f, ",M%02d", i + 1);
            fprintf(f, "\n");

            if (header_count >= 0)
                printf("[heartbeat] Radar count changed: %d -> %d\n", header_count, count);
            else
                printf("[heartbeat] Writing header with %d radar(s)\n", count);
            header_count = count;
        }

        /* Collect temperatures */
        double temps[MAX_RADAR_COUNT];
        for (int i = 0; i < count; i++) {
            char* req = protocol_build_query("rangefinder.receiver.temperature", 500 + i);
            char* resp = NULL;
            double t = 0.0;

            if (radar_send_command(radars[i].ip, RADAR_PORT, req, &resp) == 0) {
                json_t* result = protocol_parse_response(resp);
                if (result) {
                    if (json_is_real(result))
                        t = json_real_value(result);
                    else if (json_is_integer(result))
                        t = (double)json_integer_value(result);
                    json_decref(result);
                }
                free(resp);
            }
            free(req);
            temps[i] = t;
        }

        /* Write data row */
        now = time(NULL);
        tm = localtime(&now);
        char time_str[32];
        strftime(time_str, sizeof(time_str), "%Y-%m-%d %H:%M:%S", tm);
        fprintf(f, "%s", time_str);

        for (int i = 0; i < count; i++)
            fprintf(f, ",%.1f", temps[i]);
        fprintf(f, "\n");
        fflush(f);
    }

    if (f) fclose(f);
    printf("[heartbeat] Stopped.\n");
    return NULL;
}

void heartbeat_start(radar_pool_t* pool, int interval_sec)
{
    g_hb_pool = pool;
    g_hb_interval = interval_sec > 0 ? interval_sec : 60;
    g_hb_running = 1;
    pthread_create(&g_hb_thread, NULL, heartbeat_thread, NULL);
}

void heartbeat_stop(void)
{
    g_hb_running = 0;
    pthread_join(g_hb_thread, NULL);
}
