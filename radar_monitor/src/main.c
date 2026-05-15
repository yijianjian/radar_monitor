#include "radar_pool.h"
#include "radar_conn.h"
#include "protocol.h"
#include "heartbeat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <jansson.h>
#include <arpa/inet.h>
#include <getopt.h>

#define DISCOVER_INTERVAL_SEC 3

static bool is_valid_ip(const char* s)
{
    struct sockaddr_in sa;
    return inet_pton(AF_INET, s, &(sa.sin_addr)) == 1;
}

static volatile sig_atomic_t g_running = 1;
static radar_pool_t g_pool;

static void signal_handler(int sig)
{
    (void)sig;
    g_running = 0;
    pool_request_stop();
}

static void* discovery_thread(void* arg)
{
    (void)arg;
    int fail_count = 0;
    int quiet_after = 1;  /* after 1st failure, suppress probe noise */

    while (g_running) {
        int result = pool_discover_one(&g_pool);

        if (result >= 0) {
            /* Radar found! Disable quiet mode, reset failure counter */
            if (pool_get_discovery_quiet()) {
                printf("[discovery] Radar detected, resuming log output.\n");
                pool_set_discovery_quiet(false);
            }
            fail_count = 0;
            if (result == 0)
                printf("[discovery] New radar configured and verified.\n");
            else
                printf("[discovery] Radar configured but verification pending.\n");
        } else {
            fail_count++;
            if (fail_count == quiet_after) {
                printf("[discovery] No radar found, suppressing probe messages until a radar is detected.\n");
                pool_set_discovery_quiet(true);
            }
        }

        int sleep_sec = (result >= 0) ? DISCOVER_INTERVAL_SEC * 5
                                      : DISCOVER_INTERVAL_SEC;
        for (int i = 0; i < sleep_sec && g_running; i++)
            sleep(1);
    }

    return NULL;
}

static void cmd_query(const char* ip, const char* entry)
{
    printf("Querying %s for %s...\n", ip, entry);

    json_t* result = pool_query_radar(ip, RADAR_PORT, entry);
    if (result) {
        char* result_str = json_dumps(result, JSON_ENCODE_ANY);
        printf("  %s.%s = %s\n", ip, entry, result_str);
        free(result_str);
        json_decref(result);
    } else {
        printf("  Query failed. Is the radar online at %s?\n", ip);
    }
}

static void cmd_list(void)
{
    pool_lock(&g_pool);
    pool_list_online(&g_pool);
    pool_unlock(&g_pool);
}

static void cmd_discover(void)
{
    printf("Manual discovery triggered...\n");
    int result = pool_discover_one(&g_pool);

    if (result == 0)
        printf("New radar configured and verified.\n");
    else if (result > 0)
        printf("Radar configured but verification pending.\n");
    else
        printf("No unconfigured radar found at %s:%d\n", RADAR_DEFAULT_IP, RADAR_PORT);
}

static void cmd_help(void)
{
    printf("\nCommands:\n");
    printf("  query <ip> <entry>   Query a radar by IP address\n");
    printf("                       Example: query 192.168.10.1 motor.frequency\n");
    printf("  list                 List all online radars\n");
    printf("  discover             Trigger manual radar discovery\n");
    printf("  restore <ip>         Restore radar at IP to factory defaults\n");
    printf("  help                 Show this help\n");
    printf("  quit / exit          Exit the program\n");
    printf("\nCommon query entries:\n");
    printf("  identity.serial          Radar serial number\n");
    printf("  identity.model           Radar model\n");
    printf("  version.firmware         Firmware version\n");
    printf("  version.hardware         Hardware version\n");
    printf("  motor.frequency          Motor rotation frequency (Hz)\n");
    printf("  rangefinder.receiver.temperature  Receiver temperature (C)\n");
    printf("  encoder.frequency        Encoder frequency (Hz)\n");
    printf("  status.state             Device status\n");
    printf("  connectivity.network.ipv4.address   Current IP address\n");
    printf("  transport.oob.targetAddress         OOB target address\n");
    printf("\n");
}

static void cmd_exit(void)
{
    g_running = 0;
}

int main(int argc, char* argv[])
{
    int heartbeat_interval = 60;  /* default 60 seconds */

    /* Parse command-line arguments */
    int opt;
    while ((opt = getopt(argc, argv, "i:h")) != -1) {
        switch (opt) {
        case 'i':
            heartbeat_interval = atoi(optarg);
            if (heartbeat_interval <= 0) {
                fprintf(stderr, "Invalid interval: %s (must be > 0)\n", optarg);
                return 1;
            }
            break;
        case 'h':
        default:
            printf("Usage: %s [-i interval_seconds]\n", argv[0]);
            printf("  -i  Heartbeat temperature sampling interval (default: 60s)\n");
            printf("  -h  Show this help\n");
            return (opt == 'h') ? 0 : 1;
        }
    }

    printf("=== Radar Monitor ===\n");
    printf("Host IP: %s, Default Radar IP: %s:%d\n", RADAR_HOST_IP, RADAR_DEFAULT_IP, RADAR_PORT);
    printf("Heartbeat interval: %ds\n\n", heartbeat_interval);

    pool_init(&g_pool);

    /* Register signal handlers for graceful shutdown */
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);

    /* Start discovery thread */
    pthread_t disc_thread;
    if (pthread_create(&disc_thread, NULL, discovery_thread, NULL) != 0) {
        fprintf(stderr, "Failed to create discovery thread\n");
        return 1;
    }

    /* Start heartbeat thread */
    heartbeat_start(&g_pool, heartbeat_interval);

    printf("Discovery and heartbeat threads started. Type 'help' for commands.\n");

    /* Command loop */
    char line[512];
    while (g_running) {
        printf("> ");
        fflush(stdout);

        if (!fgets(line, sizeof(line), stdin))
            break;

        /* Strip newline */
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
            line[--len] = '\0';
        if (len == 0)
            continue;

        /* Parse command */
        char cmd[64] = {0}, arg1[64] = {0}, arg2[128] = {0};
        int n = sscanf(line, "%63s %63s %127[^\n]", cmd, arg1, arg2);

        if (strcmp(cmd, "query") == 0) {
            if (n >= 3 && is_valid_ip(arg1))
                cmd_query(arg1, arg2);
            else
                printf("Usage: query <ip> <entry>\n");
        } else if (strcmp(cmd, "list") == 0) {
            cmd_list();
        } else if (strcmp(cmd, "discover") == 0) {
            cmd_discover();
        } else if (strcmp(cmd, "help") == 0) {
            cmd_help();
        } else if (strcmp(cmd, "quit") == 0 || strcmp(cmd, "exit") == 0) {
            cmd_exit();
        } else if (strcmp(cmd, "restore") == 0 && n >= 2 && is_valid_ip(arg1)) {
            /* Restore a radar at the given IP back to factory defaults */
            printf("Restoring radar at %s to factory defaults...\n", arg1);
            if (pool_configure_radar(arg1, RADAR_DEFAULT_IP,
                                     RADAR_DEFAULT_OOB, 0) == 0) {
                printf("Radar at %s restored to %s, rebooting...\n", arg1, RADAR_DEFAULT_IP);
                /* Remove from pool so discovery thread treats it as new */
                pool_lock(&g_pool);
                pool_remove_by_ip(&g_pool, arg1);
                pool_unlock(&g_pool);
            } else
                printf("Failed to restore radar at %s.\n", arg1);
        } else if (strcmp(cmd, "reboot") == 0 && n >= 2) {
            /* Hidden command: reboot a radar at specific IP */
            printf("Rebooting radar at %s...\n", arg1);
            char* req = protocol_build_reboot(900);
            char* resp = NULL;
            if (radar_send_command(arg1, RADAR_PORT, req, &resp) == 0)
                printf("Reboot command sent.\n");
            else
                printf("Failed to reach radar at %s.\n", arg1);
            free(req);
            free(resp);
        } else {
            printf("Unknown command: %s (type 'help' for available commands)\n", cmd);
        }
    }

    printf("\nShutting down...\n");

    /* Stop heartbeat thread first */
    heartbeat_stop();

    /* Signal discovery thread to stop and wait for it */
    g_running = 0;
    pool_request_stop();
    pthread_join(disc_thread, NULL);

    /* Restore all radars to default state */
    pool_restore_all(&g_pool);

    printf("Goodbye.\n");
    return 0;
}
