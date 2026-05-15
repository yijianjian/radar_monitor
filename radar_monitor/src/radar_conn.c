#include "radar_conn.h"
#include "radar_pool.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>

#define RECV_BUFFER_SIZE 4096
#define CONNECT_TIMEOUT_SEC 3

static int connect_with_timeout(int sock, const struct sockaddr* addr, socklen_t addrlen)
{
    /* Set non-blocking for connect with timeout */
    int flags = fcntl(sock, F_GETFL, 0);
    fcntl(sock, F_SETFL, flags | O_NONBLOCK);

    int result = connect(sock, addr, addrlen);
    if (result < 0 && errno == EINPROGRESS) {
        fd_set fdset;
        FD_ZERO(&fdset);
        FD_SET(sock, &fdset);

        struct timeval tv;
        tv.tv_sec = CONNECT_TIMEOUT_SEC;
        tv.tv_usec = 0;

        result = select(sock + 1, NULL, &fdset, NULL, &tv);
        if (result > 0) {
            int so_error;
            socklen_t len = sizeof(so_error);
            getsockopt(sock, SOL_SOCKET, SO_ERROR, &so_error, &len);
            if (so_error != 0) {
                errno = so_error;
                result = -1;
            } else {
                result = 0;
            }
        } else if (result == 0) {
            errno = ETIMEDOUT;
            result = -1;
        }
    }

    /* Restore blocking mode */
    fcntl(sock, F_SETFL, flags);
    return result;
}

int radar_send_command(const char* ip, int port, const char* request, char** response_out)
{
    if (!ip || !request || !response_out)
        return -1;

    *response_out = NULL;

    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
        perror("[radar_conn] socket");
        return -1;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);

    if (inet_pton(AF_INET, ip, &addr.sin_addr) <= 0) {
        fprintf(stderr, "[radar_conn] Invalid IP: %s\n", ip);
        close(sock);
        return -1;
    }

    if (connect_with_timeout(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        if (!pool_get_discovery_quiet()) {
            static char last_err_ip[16] = "";
            static int last_err_errno = 0;
            static int err_repeat_count = 0;

            if (strcmp(last_err_ip, ip) != 0 || errno != last_err_errno) {
                if (err_repeat_count > 0)
                    fprintf(stderr, "[radar_conn] (last error repeated %d times)\n", err_repeat_count);
                fprintf(stderr, "[radar_conn] Connect to %s:%d failed: %s\n", ip, port, strerror(errno));
                strncpy(last_err_ip, ip, sizeof(last_err_ip) - 1);
                last_err_errno = errno;
                err_repeat_count = 0;
            } else {
                err_repeat_count++;
            }
        }
        close(sock);
        return -1;
    }

    /* Build message with \r\n terminator */
    size_t req_len = strlen(request);
    size_t msg_len = req_len + 2;
    char* message = malloc(msg_len + 1);
    if (!message) {
        close(sock);
        return -1;
    }
    memcpy(message, request, req_len);
    message[req_len] = '\r';
    message[req_len + 1] = '\n';
    message[msg_len] = '\0';

    ssize_t sent = send(sock, message, msg_len, 0);
    free(message);

    if (sent < 0 || (size_t)sent != msg_len) {
        fprintf(stderr, "[radar_conn] Send failed: %s\n", strerror(errno));
        close(sock);
        return -1;
    }

    /* Set receive timeout (radar may not respond to reboot, etc.) */
    struct timeval rcv_timeout;
    rcv_timeout.tv_sec = 3;
    rcv_timeout.tv_usec = 0;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &rcv_timeout, sizeof(rcv_timeout));

    /* Receive response */
    char buffer[RECV_BUFFER_SIZE];
    ssize_t received = recv(sock, buffer, sizeof(buffer) - 1, 0);
    close(sock);

    if (received < 0) {
        static int recv_err_count = 0;
        if (recv_err_count++ % 20 == 0)
            fprintf(stderr, "[radar_conn] Receive failed: %s (x%d)\n", strerror(errno), recv_err_count);
        return -1;
    }

    buffer[received] = '\0';

    /* Strip trailing \r\n from response */
    while (received > 0 && (buffer[received - 1] == '\r' || buffer[received - 1] == '\n'))
        buffer[--received] = '\0';

    *response_out = malloc(strlen(buffer) + 1);
    if (!*response_out)
        return -1;
    strcpy(*response_out, buffer);

    return 0;
}
